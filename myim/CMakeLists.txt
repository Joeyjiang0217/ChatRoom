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

set(PROTO_FILES file.proto)

set(PROTO_SRCS "")
foreach(pf ${PROTO_FILES})
    get_filename_component(pname ${pf} NAME_WE)
    set(pb_cc ${GEN_DIR}/${pname}.pb.cc)
    set(pb_h  ${GEN_DIR}/${pname}.pb.h)
    add_custom_command(
        OUTPUT  ${pb_cc} ${pb_h}
        COMMAND ${PROTOC_EXE} --proto_path=${PROTO_DIR} --cpp_out=${GEN_DIR} ${pf}
        DEPENDS ${PROTO_DIR}/${pf}
        COMMENT "[protoc] ${pf} -> ${pname}.pb.{h,cc}"
        VERBATIM)
    list(APPEND PROTO_SRCS ${pb_cc})
endforeach()

add_library(myim_proto STATIC ${PROTO_SRCS})
target_include_directories(myim_proto PUBLIC ${GEN_DIR})
target_link_libraries(myim_proto PUBLIC protobuf)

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

# ============================================================================
#  3. Targets, guarded by EXISTS so the same CMakeLists works at every phase
#     of the incremental build-up.
# ============================================================================

# Local unit tests: no brpc, no etcd, no network.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/file/test/unit_test.cc)
    add_executable(unit_test file/test/unit_test.cc)
    target_include_directories(unit_test PRIVATE ${COMMON_INC})
    target_link_libraries(unit_test PRIVATE ${GTEST_LIBS} ${LOG_LIBS})
endif()

# Direct-connect server: brpc only, no service registration. Used to validate
# the core request path before layering service discovery on top.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/file/test/direct_server.cc)
    add_executable(direct_server file/test/direct_server.cc)
    target_include_directories(direct_server PRIVATE ${COMMON_INC} ${CMAKE_CURRENT_SOURCE_DIR}/file/source)
    target_link_libraries(direct_server PRIVATE myim_proto ${BRPC_LIBS} ${LOG_LIBS})
endif()

# Direct-connect client: hardcoded ip:port, bypasses service discovery.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/file/test/direct_client.cc)
    add_executable(direct_client file/test/direct_client.cc)
    target_include_directories(direct_client PRIVATE ${COMMON_INC})
    target_link_libraries(direct_client PRIVATE myim_proto ${BRPC_LIBS} ${LOG_LIBS})
endif()

# Production server: builder pattern + etcd registration + gflags config.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/file/source/file_server.cc)
    add_executable(file_server file/source/file_server.cc)
    target_include_directories(file_server PRIVATE ${COMMON_INC} ${CMAKE_CURRENT_SOURCE_DIR}/file/source)
    target_link_libraries(file_server PRIVATE myim_proto ${BRPC_LIBS} ${ETCD_LIBS} ${LOG_LIBS})
endif()

# Integration test client: service discovery + full gtest matrix.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/file/test/file_client.cc)
    add_executable(file_client file/test/file_client.cc)
    target_include_directories(file_client PRIVATE ${COMMON_INC})
    target_link_libraries(file_client PRIVATE myim_proto ${BRPC_LIBS} ${ETCD_LIBS} ${GTEST_LIBS} ${LOG_LIBS})
endif()
