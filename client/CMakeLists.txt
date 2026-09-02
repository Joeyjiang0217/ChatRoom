cmake_minimum_required(VERSION 3.16)

project(chat_client LANGUAGES CXX)

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# * The .proto files are read straight out of server/proto/ rather than copied here.
#   gateway.proto is the route table and notify.proto is the push contract, so the
#   client and the server have to be reading the same file. A copy drifts: the server
#   renumbers a field, the copy does not follow, everything still compiles, and the
#   only symptom is wrong data on the wire. Referencing makes that impossible.
set(PROTO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../server/proto")
file(GLOB PB_FILES "${PROTO_DIR}/*.proto")
if(NOT PB_FILES)
    message(FATAL_ERROR
        "No .proto files under ${PROTO_DIR} -- client/ has to be built inside the "
        "repository, next to server/.")
endif()

find_package(QT NAMES Qt6 REQUIRED COMPONENTS Widgets)
find_package(Qt${QT_VERSION_MAJOR} REQUIRED
             COMPONENTS Widgets Network WebSockets Protobuf Multimedia LinguistTools)

# ⚠️ qt_add_protobuf drives an EXTERNAL protoc; qtprotobufgen is only a protoc plugin
#    and Qt does not ship protoc itself. Say so plainly instead of letting CMake fail
#    somewhere deep with a message nobody can act on.
if(NOT TARGET WrapProtoc::WrapProtoc)
    find_package(WrapProtoc QUIET)
endif()
if(NOT TARGET WrapProtoc::WrapProtoc)
    message(FATAL_ERROR
        "protoc not found, so the code cannot be generated from server/proto/*.proto.\n"
        "  Qt's qt_add_protobuf needs an external protoc executable.\n"
        "  Download one from https://github.com/protocolbuffers/protobuf/releases\n"
        "  and put its bin directory on PATH, then delete the build directory and "
        "re-configure.")
endif()

# ------------------------------------------------------- protocol + state (no GUI)
# ⚠️ Named chatclient_core, not chatclient: the executable below is ChatClient, and on
#    a case-insensitive filesystem two targets differing only in case collide over
#    <target>_autogen, which fails at generate time with "already has a custom rule".
# Kept as its own library so the console programs below can link it without dragging
# in a single widget, which is what makes the protocol testable on its own.
qt_add_library(chatclient_core STATIC
    model/data.h
    model/datacenter.h  model/datacenter.cpp
    network/netclient.h network/netclient.cpp
    pcmconvert.h
)

qt_add_protobuf(chatclient_core
    PROTO_FILES  ${PB_FILES}
    PROTO_INCLUDES "${PROTO_DIR}"
)

target_include_directories(chatclient_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(chatclient_core PUBLIC
    Qt${QT_VERSION_MAJOR}::Widgets
    Qt${QT_VERSION_MAJOR}::Network
    Qt${QT_VERSION_MAJOR}::WebSockets
    Qt${QT_VERSION_MAJOR}::Protobuf
    Qt${QT_VERSION_MAJOR}::Multimedia
)

# The sources are UTF-8 and carry Chinese user-facing strings, so MSVC has to be told;
# without this it warns C4819 and mangles them.
if(MSVC)
    target_compile_options(chatclient_core PUBLIC /utf-8)
endif()

# ------------------------------------------------------------------ the desktop app
qt_add_executable(ChatClient
    main.cpp
    mainwidget.h mainwidget.cpp mainwidget.ui
    debug.h
    language.h language.cpp
    toast.h toast.cpp
    sessionfriendarea.h sessionfriendarea.cpp
    messageshowarea.h messageshowarea.cpp
    messageeditarea.h messageeditarea.cpp
    selfinfowidget.h selfinfowidget.cpp
    userinfowidget.h userinfowidget.cpp
    sessiondetailwidget.h sessiondetailwidget.cpp
    choosefrienddialog.h choosefrienddialog.cpp
    groupsessiondetailwidget.h groupsessiondetailwidget.cpp
    addfrienddialog.h addfrienddialog.cpp
    historymessagewidget.h historymessagewidget.cpp
    loginwidget.h loginwidget.cpp
    phoneloginwidget.h phoneloginwidget.cpp
    soundrecorder.h soundrecorder.cpp
    resource.qrc
)
target_link_libraries(ChatClient PRIVATE chatclient_core)

# ------------------------------------------------------------------- translations
# The UI is written in Chinese, which is the source language; English is a translation
# of it. lrelease compiles the .ts into a .qm, and the .qm is baked into the binary so
# that switching languages needs no file shipped alongside the executable.
#
# qt_add_translations() is the one-call version of these two; they are spelled out here
# so the .qm ends up in a resource under a prefix this code controls, which is what
# Language::install() loads.
qt_add_lrelease(ChatClient
    TS_FILES i18n/chatclient_en.ts
    QM_FILES_OUTPUT_VARIABLE QM_FILES
)
qt_add_resources(ChatClient "translations"
    PREFIX "/i18n"
    BASE "${CMAKE_CURRENT_BINARY_DIR}"
    FILES ${QM_FILES}
)

# ------------------------------------------------------------------------- programs
# A console program that drives the real gateway end to end: log in, pull the friend
# and session lists, open the push socket, send a message. This is what the protocol
# work was verified with, so it ships with it.
qt_add_executable(chat_demo demo/main.cpp)
target_link_libraries(chat_demo PRIVATE chatclient_core)
set_target_properties(chat_demo PROPERTIES WIN32_EXECUTABLE FALSE)

# Numeric test for the PCM conversion. It needs no server and no audio hardware.
qt_add_executable(pcm_test demo/pcm_test.cpp)
target_link_libraries(pcm_test PRIVATE chatclient_core)
set_target_properties(pcm_test PROPERTIES WIN32_EXECUTABLE FALSE)

enable_testing()
add_test(NAME pcm_conversion COMMAND pcm_test)

set_target_properties(ChatClient PROPERTIES WIN32_EXECUTABLE TRUE)

include(GNUInstallDirs)
install(TARGETS ChatClient
    BUNDLE  DESTINATION .
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
