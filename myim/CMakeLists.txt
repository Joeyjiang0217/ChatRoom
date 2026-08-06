cmake_minimum_required(VERSION 3.16)
project(myim CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Debug)
endif()

# ============================================================================
#  1. Code generation: proto/*.proto -> build/generated/*.pb.{h,cc}
#     Generated files stay out of the source tree to keep git clean.
# ============================================================================
find_program(PROTOC_EXE protoc REQUIRED)

set(PROTO_DIR ${CMAKE_CURRENT_SOURCE_DIR}/proto)
set(GEN_DIR   ${CMAKE_CURRENT_BINARY_DIR}/generated)
file(MAKE_DIRECTORY ${GEN_DIR})

set(PROTO_FILES base.proto file.proto speech.proto message.proto user.proto transmit.proto)

set(PROTO_SRCS "")
set(PROTO_HDRS "")
set(PROTO_PATHS "")
foreach(pf ${PROTO_FILES})
    get_filename_component(pname ${pf} NAME_WE)
    list(APPEND PROTO_SRCS  ${GEN_DIR}/${pname}.pb.cc)
    list(APPEND PROTO_HDRS  ${GEN_DIR}/${pname}.pb.h)
    list(APPEND PROTO_PATHS ${PROTO_DIR}/${pf})
endforeach()

# One command for all protos rather than one per file. message.proto and
# user.proto import base.proto, so their generated headers include base.pb.h;
# with per-file commands a parallel build is free to compile message.pb.cc
# before base.pb.h has been written. Generating everything in a single step
# removes the ordering problem instead of trying to describe it.
add_custom_command(
    OUTPUT  ${PROTO_SRCS} ${PROTO_HDRS}
    COMMAND ${PROTOC_EXE} --proto_path=${PROTO_DIR} --cpp_out=${GEN_DIR} ${PROTO_FILES}
    DEPENDS ${PROTO_PATHS}
    COMMENT "[protoc] ${PROTO_FILES}"
    VERBATIM)

add_library(myim_proto STATIC ${PROTO_SRCS})
target_include_directories(myim_proto PUBLIC ${GEN_DIR})
target_link_libraries(myim_proto PUBLIC protobuf)

# ============================================================================
#  1b. ODB code generation: odb/*.hxx -> build/generated/*-odb.{hxx,ixx,cxx}
#      Same rule as protoc: generated sources stay out of the source tree.
#
#      --schema-format is given TWICE on purpose:
#        sql      -> a .sql file, for deploying/inspecting the schema by hand;
#        embedded -> the DDL is compiled into the C++ so a test can call
#                    odb::schema_catalog::create_schema(db) and build its own
#                    tables. Without it every test would have to shell out to
#                    the mysql client, which makes tests depend on a CLI tool
#                    and on credentials living somewhere outside the test.
#
#      No --profile boost/date-time here: timestamps are stored as int64
#      seconds (see odb/message.hxx), which drops the boost dependency along
#      with a conversion that only ever converted back to where it started.
# ============================================================================
find_program(ODB_EXE odb REQUIRED)

set(ODB_DIR   ${CMAKE_CURRENT_SOURCE_DIR}/odb)
set(ODB_FILES message.hxx chat_session_member.hxx index_backlog.hxx)

set(ODB_SRCS "")
set(ODB_OUTS "")
set(ODB_PATHS "")
foreach(of ${ODB_FILES})
    get_filename_component(oname ${of} NAME_WE)
    list(APPEND ODB_SRCS  ${GEN_DIR}/${oname}-odb.cxx)
    list(APPEND ODB_OUTS  ${GEN_DIR}/${oname}-odb.hxx ${GEN_DIR}/${oname}-odb.ixx ${GEN_DIR}/${oname}.sql)
    list(APPEND ODB_PATHS ${ODB_DIR}/${of})
endforeach()

add_custom_command(
    OUTPUT  ${ODB_SRCS} ${ODB_OUTS}
    COMMAND ${ODB_EXE} -d mysql --std c++11
                       --generate-query --generate-schema
                       --schema-format sql --schema-format embedded
                       --output-dir ${GEN_DIR} -I ${ODB_DIR} ${ODB_PATHS}
    DEPENDS ${ODB_PATHS}
    COMMENT "[odb] ${ODB_FILES}"
    VERBATIM)

add_library(myim_odb STATIC ${ODB_SRCS})
# GEN_DIR for the generated headers, ODB_DIR because <name>-odb.hxx includes
# the hand-written "<name>.hxx" next to it.
target_include_directories(myim_odb PUBLIC ${GEN_DIR} ${ODB_DIR})
target_link_libraries(myim_odb PUBLIC odb odb-mysql)

# Workaround for a packaging bug in Ubuntu 22.04's libmysqlclient-dev 8.0.46:
# <mysql/mysql.h> declares several functions returning `enum net_async_status`
# but never includes the header that defines it (<mysql/plugin_auth_common.h>),
# so any translation unit reaching mysql.h fails with "use of enum
# 'net_async_status' without previous declaration". odb/mysql/query.hxx pulls in
# mysql.h, so every generated -odb.cxx trips over it.
#
# Force-including the missing header is the only fix available from outside the
# system headers. PUBLIC so it propagates to every target linking this library:
# they include the same ODB headers and would hit the same error. Re-check on
# any libmysqlclient upgrade -- this is a defect in the distribution package,
# not something the project needs permanently.
target_compile_options(myim_odb PUBLIC -include mysql/plugin_auth_common.h)

# ============================================================================
#  2. Dependency groups
#     spdlog is used header-only, but the Ubuntu package defines
#     SPDLOG_FMT_EXTERNAL, so libfmt must be linked explicitly (otherwise you
#     get a wall of undefined fmt::v8 symbols).
# ============================================================================
set(COMMON_INC ${CMAKE_CURRENT_SOURCE_DIR}/common)
set(LOG_LIBS   fmt)
set(BRPC_LIBS  brpc protobuf gflags leveldb ssl crypto dl z pthread rt)
set(ETCD_LIBS  etcd-cpp-api cpprest ssl crypto pthread)
set(GTEST_LIBS gtest pthread)

# The speech service talks to a third-party HTTP API. Resolved through CMake's
# package config rather than a hardcoded library path: the reference build links
# /usr/lib/x86_64-linux-gnu/libjsoncpp.so.19 literally, which breaks on any
# machine with a different distribution or soname.
find_package(CURL REQUIRED)
find_package(jsoncpp REQUIRED)
set(ASR_LIBS   CURL::libcurl JsonCpp::JsonCpp ssl crypto)
# Vendored, header-only Baidu SDK. See third/README.md.
set(THIRD_INC  ${CMAKE_CURRENT_SOURCE_DIR}/third)

# The message service is the first one that is stateful AND has upstreams: it
# owns tables in MySQL, a derived index in Elasticsearch, and consumes from
# RabbitMQ. Declared after find_package(CURL/jsoncpp) above because elasticlient
# reaches Elasticsearch over HTTP through cpr, which is a curl wrapper.
set(MYSQL_LIBS myim_odb odb odb-mysql mysqlclient)

# ⚠️ Plain `jsoncpp`, NOT the JsonCpp::JsonCpp imported target, even though that
# target is already used by the speech service further up.
#
# This machine has two jsoncpp installations:
#   /usr/include/json/         + libjsoncpp.so.19 -> 1.8.4  (built from source)
#   /usr/include/jsoncpp/json/ + libjsoncpp.so.25 -> 1.9.5  (distro package)
# and JsonCpp::JsonCpp points at the 1.9.5 pair. But libelasticlient.so is
# linked against libjsoncpp.so.19, so using that target here would compile
# against 1.9.5 headers while elasticlient inside the same process uses 1.8.4 --
# two incompatible ABIs for the same type in one binary. It fails at link time
# if a symbol happens to differ and, worse, silently corrupts memory if it does
# not.
#
# `jsoncpp` resolves to libjsoncpp.so -> .so.19 (1.8.4) and leaves the include
# path at the default /usr/include/json, so headers and library and elasticlient
# all agree. The speech service is unaffected: it never links elasticlient, and
# no target links both sets.
set(ES_LIBS    elasticlient cpr jsoncpp CURL::libcurl)
set(MQ_LIBS    amqpcpp ev ssl crypto pthread)

set(FILE_INC    ${CMAKE_CURRENT_SOURCE_DIR}/file/source)
set(SPEECH_INC   ${CMAKE_CURRENT_SOURCE_DIR}/speech/source)
set(MESSAGE_INC  ${CMAKE_CURRENT_SOURCE_DIR}/message/source)
set(TRANSMIT_INC ${CMAKE_CURRENT_SOURCE_DIR}/transmit/source)
# SHA-256 for the derived message id. OpenSSL is already pulled in by brpc; named
# explicitly here so the transmit targets do not depend on that being true.
set(CRYPTO_LIBS crypto)

# ============================================================================
#  3. Targets. Every target is prefixed with its service name so services can
#     coexist in one build tree (a bare `unit_test` would collide the moment a
#     second service needed one). Guarded by EXISTS so the same CMakeLists works
#     at every phase of the incremental build-up.
# ============================================================================

# ------------------------------------------------------------- file service
# Local unit tests: no brpc, no etcd, no network.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/file/test/unit_test.cc)
    add_executable(file_unit_test file/test/unit_test.cc)
    target_include_directories(file_unit_test PRIVATE ${COMMON_INC})
    target_link_libraries(file_unit_test PRIVATE ${GTEST_LIBS} ${LOG_LIBS})
endif()

# Direct-connect server: brpc only, no service registration. Used to validate
# the core request path before layering service discovery on top.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/file/test/direct_server.cc)
    add_executable(file_direct_server file/test/direct_server.cc)
    target_include_directories(file_direct_server PRIVATE ${COMMON_INC} ${FILE_INC})
    target_link_libraries(file_direct_server PRIVATE myim_proto ${BRPC_LIBS} ${LOG_LIBS})
endif()

# Direct-connect client: hardcoded ip:port, bypasses service discovery.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/file/test/direct_client.cc)
    add_executable(file_direct_client file/test/direct_client.cc)
    target_include_directories(file_direct_client PRIVATE ${COMMON_INC})
    target_link_libraries(file_direct_client PRIVATE myim_proto ${BRPC_LIBS} ${LOG_LIBS})
endif()

# Production server: builder pattern + etcd registration + gflags config.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/file/source/file_server.cc)
    add_executable(file_server file/source/file_server.cc)
    target_include_directories(file_server PRIVATE ${COMMON_INC} ${FILE_INC})
    target_link_libraries(file_server PRIVATE myim_proto ${BRPC_LIBS} ${ETCD_LIBS} ${LOG_LIBS})
endif()

# Integration test client: service discovery + full gtest matrix.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/file/test/file_client.cc)
    add_executable(file_client file/test/file_client.cc)
    target_include_directories(file_client PRIVATE ${COMMON_INC})
    target_link_libraries(file_client PRIVATE myim_proto ${BRPC_LIBS} ${ETCD_LIBS} ${GTEST_LIBS} ${LOG_LIBS})
endif()

# ----------------------------------------------------------- speech service
# Local unit tests: validation, error mapping, credential cache, throttle.
# No brpc, no etcd, no network and no upstream calls -- free to run, safe in CI.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/speech/test/unit_test.cc)
    add_executable(speech_unit_test speech/test/unit_test.cc)
    target_include_directories(speech_unit_test PRIVATE ${COMMON_INC} ${SPEECH_INC})
    target_link_libraries(speech_unit_test PRIVATE myim_proto ${GTEST_LIBS} ${ASR_LIBS} ${LOG_LIBS})
endif()

# Direct-connect server with a FAKE upstream: exercises the full RPC path with
# scriptable failures and without spending any quota.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/speech/test/direct_server.cc)
    add_executable(speech_direct_server speech/test/direct_server.cc)
    target_include_directories(speech_direct_server PRIVATE ${COMMON_INC} ${SPEECH_INC})
    # etcd is linked here only for the optional --with_etcd registration, which
    # lets the discovery-based test client run against fake upstreams.
    target_link_libraries(speech_direct_server PRIVATE myim_proto ${BRPC_LIBS} ${ETCD_LIBS} ${ASR_LIBS} ${LOG_LIBS})
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/speech/test/direct_client.cc)
    add_executable(speech_direct_client speech/test/direct_client.cc)
    target_include_directories(speech_direct_client PRIVATE ${COMMON_INC} ${SPEECH_INC})
    target_link_libraries(speech_direct_client PRIVATE myim_proto ${BRPC_LIBS} ${GTEST_LIBS} ${LOG_LIBS})
endif()

# Production server: the only target that links the vendored SDK.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/speech/source/speech_server.cc)
    add_executable(speech_server speech/source/speech_server.cc speech/source/baidu_asr_client.cc)
    target_include_directories(speech_server PRIVATE ${COMMON_INC} ${SPEECH_INC} ${THIRD_INC})
    target_link_libraries(speech_server PRIVATE myim_proto ${BRPC_LIBS} ${ETCD_LIBS} ${ASR_LIBS} ${LOG_LIBS})
endif()

# Integration test client: service discovery + full gtest matrix.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/speech/test/speech_client.cc)
    add_executable(speech_client speech/test/speech_client.cc)
    target_include_directories(speech_client PRIVATE ${COMMON_INC} ${SPEECH_INC})
    target_link_libraries(speech_client PRIVATE myim_proto ${BRPC_LIBS} ${ETCD_LIBS} ${GTEST_LIBS} ${LOG_LIBS})
endif()

# Manual smoke test: the ONE target that really calls the metered upstream.
# Never part of an automated run -- every execution costs one unit of quota.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/speech/test/smoke_upstream.cc)
    add_executable(speech_smoke speech/test/smoke_upstream.cc speech/source/baidu_asr_client.cc)
    target_include_directories(speech_smoke PRIVATE ${COMMON_INC} ${SPEECH_INC} ${THIRD_INC})
    target_link_libraries(speech_smoke PRIVATE myim_proto ${ASR_LIBS} ${LOG_LIBS} gflags)
endif()

# ---------------------------------------------------------- message service
# Local unit tests: cursor ordering, message validation, error classification,
# retry policy. No MySQL, no Elasticsearch, no RabbitMQ, no network -- these are
# pure decision functions, deliberately factored out of the I/O code so they can
# be tested without standing up three servers.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/message/test/unit_test.cc)
    add_executable(message_unit_test message/test/unit_test.cc)
    target_include_directories(message_unit_test PRIVATE ${COMMON_INC} ${MESSAGE_INC})
    target_link_libraries(message_unit_test PRIVATE myim_proto ${MYSQL_LIBS} ${GTEST_LIBS} ${LOG_LIBS})
endif()

# Contract stub for the user service, which is not implemented in this repo.
# Scriptable failures are the point: making a real service fail on cue is hard,
# and the degradation and circuit-breaker paths cannot be tested otherwise.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/message/test/fake_user_server.cc)
    add_executable(message_fake_user message/test/fake_user_server.cc)
    target_include_directories(message_fake_user PRIVATE ${COMMON_INC})
    target_link_libraries(message_fake_user PRIVATE myim_proto ${BRPC_LIBS} ${ETCD_LIBS} ${LOG_LIBS})
endif()

# Integration against real MySQL/ES/RabbitMQ but WITHOUT etcd: validates the
# storage and query paths before service discovery is layered on top.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/message/test/direct_test.cc)
    add_executable(message_direct_test message/test/direct_test.cc)
    target_include_directories(message_direct_test PRIVATE ${COMMON_INC} ${MESSAGE_INC})
    target_link_libraries(message_direct_test PRIVATE myim_proto
        ${MYSQL_LIBS} ${ES_LIBS} ${MQ_LIBS} ${BRPC_LIBS} ${GTEST_LIBS} ${LOG_LIBS})
endif()

# Production server: builder pattern + etcd registration + gflags config.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/message/source/message_server.cc)
    add_executable(message_server message/source/message_server.cc)
    target_include_directories(message_server PRIVATE ${COMMON_INC} ${MESSAGE_INC})
    target_link_libraries(message_server PRIVATE myim_proto
        ${MYSQL_LIBS} ${ES_LIBS} ${MQ_LIBS} ${BRPC_LIBS} ${ETCD_LIBS} ${LOG_LIBS})
endif()

# Integration test client: service discovery + full gtest matrix.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/message/test/message_client.cc)
    add_executable(message_client message/test/message_client.cc)
    target_include_directories(message_client PRIVATE ${COMMON_INC} ${MESSAGE_INC})
    target_link_libraries(message_client PRIVATE myim_proto
        ${MYSQL_LIBS} ${ES_LIBS} ${MQ_LIBS} ${BRPC_LIBS} ${ETCD_LIBS} ${GTEST_LIBS} ${LOG_LIBS})
endif()

# --------------------------------------------------------- transmit service
# Local unit tests: message-id derivation and request validation. No database,
# no broker, no network -- the derivation rules are the part most worth
# exhausting, and they are pure functions precisely so that this is possible.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/transmit/test/unit_test.cc)
    add_executable(transmit_unit_test transmit/test/unit_test.cc)
    target_include_directories(transmit_unit_test PRIVATE ${COMMON_INC} ${TRANSMIT_INC})
    target_link_libraries(transmit_unit_test PRIVATE myim_proto
        ${MYSQL_LIBS} ${CRYPTO_LIBS} ${GTEST_LIBS} ${LOG_LIBS})
endif()

# Integration against real MySQL and RabbitMQ but WITHOUT etcd. This one has to
# stand up its own CONSUMER: the service under test is a producer, so the only
# way to assert what it actually published is to read it back off the queue.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/transmit/test/direct_test.cc)
    add_executable(transmit_direct_test transmit/test/direct_test.cc)
    target_include_directories(transmit_direct_test PRIVATE ${COMMON_INC} ${TRANSMIT_INC})
    target_link_libraries(transmit_direct_test PRIVATE myim_proto
        ${MYSQL_LIBS} ${MQ_LIBS} ${BRPC_LIBS} ${CRYPTO_LIBS} ${GTEST_LIBS} ${LOG_LIBS})
endif()

# Production server: builder pattern + etcd registration + gflags config.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/transmit/source/transmit_server.cc)
    add_executable(transmit_server transmit/source/transmit_server.cc)
    target_include_directories(transmit_server PRIVATE ${COMMON_INC} ${TRANSMIT_INC})
    target_link_libraries(transmit_server PRIVATE myim_proto
        ${MYSQL_LIBS} ${MQ_LIBS} ${BRPC_LIBS} ${ETCD_LIBS} ${CRYPTO_LIBS} ${LOG_LIBS})
endif()

# Integration test client: service discovery + full gtest matrix. Contains no ip
# address at all -- finding the service through etcd is part of what it tests.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/transmit/test/transmit_client.cc)
    add_executable(transmit_client transmit/test/transmit_client.cc)
    target_include_directories(transmit_client PRIVATE ${COMMON_INC} ${TRANSMIT_INC})
    target_link_libraries(transmit_client PRIVATE myim_proto
        ${MYSQL_LIBS} ${MQ_LIBS} ${BRPC_LIBS} ${ETCD_LIBS} ${CRYPTO_LIBS} ${GTEST_LIBS} ${LOG_LIBS})
endif()
