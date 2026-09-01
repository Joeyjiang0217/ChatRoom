cmake_minimum_required(VERSION 3.16)

project(chat_client LANGUAGES CXX)

set(CMAKE_AUTOMOC ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# * The .proto files are read straight out of myim/proto/ rather than copied here.
#   gateway.proto is the route table and notify.proto is the push contract, so the
#   client and the server have to be reading the same file. A copy drifts: the server
#   renumbers a field, the copy does not follow, everything still compiles, and the
#   only symptom is wrong data on the wire. Referencing makes that impossible.
set(PROTO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../myim/proto")
file(GLOB PB_FILES "${PROTO_DIR}/*.proto")
if(NOT PB_FILES)
    message(FATAL_ERROR
        "No .proto files under ${PROTO_DIR} -- client/ has to be built inside the "
        "repository, next to myim/.")
endif()

find_package(QT NAMES Qt6 REQUIRED COMPONENTS Widgets)
find_package(Qt${QT_VERSION_MAJOR} REQUIRED
             COMPONENTS Widgets Network WebSockets Protobuf Multimedia)

# ⚠️ qt_add_protobuf drives an EXTERNAL protoc; qtprotobufgen is only a protoc plugin
#    and Qt does not ship protoc itself. Say so plainly instead of letting CMake fail
#    somewhere deep with a message nobody can act on.
if(NOT TARGET WrapProtoc::WrapProtoc)
    find_package(WrapProtoc QUIET)
endif()
if(NOT TARGET WrapProtoc::WrapProtoc)
    message(FATAL_ERROR
        "protoc not found, so the code cannot be generated from myim/proto/*.proto.\n"
        "  Qt's qt_add_protobuf needs an external protoc executable.\n"
        "  Download one from https://github.com/protocolbuffers/protobuf/releases\n"
        "  and put its bin directory on PATH, then delete the build directory and "
        "re-configure.")
endif()

# ---------------------------------------------------------------- the client itself
qt_add_library(chatclient STATIC
    model/data.h
    model/datacenter.h  model/datacenter.cpp
    network/netclient.h network/netclient.cpp
    pcmconvert.h
)

qt_add_protobuf(chatclient
    PROTO_FILES  ${PB_FILES}
    PROTO_INCLUDES "${PROTO_DIR}"
)

target_include_directories(chatclient PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(chatclient PUBLIC
    Qt${QT_VERSION_MAJOR}::Widgets
    Qt${QT_VERSION_MAJOR}::Network
    Qt${QT_VERSION_MAJOR}::WebSockets
    Qt${QT_VERSION_MAJOR}::Protobuf
    Qt${QT_VERSION_MAJOR}::Multimedia
)

# The sources are UTF-8 and contain Chinese user-facing strings, so MSVC has to be
# told; without this it warns C4819 and mangles them.
if(MSVC)
    target_compile_options(chatclient PUBLIC /utf-8)
endif()

# ------------------------------------------------------------------------- programs
# A console program that drives the real gateway end to end: log in, pull the friend
# and session lists, open the push socket, send a message. This is what the protocol
# work was verified with, so it ships with it.
qt_add_executable(chat_demo demo/main.cpp)
target_link_libraries(chat_demo PRIVATE chatclient)
set_target_properties(chat_demo PROPERTIES WIN32_EXECUTABLE FALSE)

# Numeric test for the PCM conversion. It needs no server and no audio hardware.
qt_add_executable(pcm_test demo/pcm_test.cpp)
target_link_libraries(pcm_test PRIVATE chatclient)
set_target_properties(pcm_test PROPERTIES WIN32_EXECUTABLE FALSE)

enable_testing()
add_test(NAME pcm_conversion COMMAND pcm_test)
