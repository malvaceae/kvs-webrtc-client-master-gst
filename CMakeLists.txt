cmake_minimum_required(VERSION 3.24)
project(kvs-webrtc-client-master-gst VERSION 0.1.0 LANGUAGES C CXX)

include(CTest)
include(FetchContent)
find_program(PATCH_EXECUTABLE patch REQUIRED)
find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
pkg_check_modules(GST REQUIRED IMPORTED_TARGET gstreamer-app-1.0>=1.20 gstreamer-video-1.0>=1.20)
pkg_check_modules(LWS REQUIRED IMPORTED_TARGET libwebsockets)

set(BUILD_SAMPLE OFF CACHE BOOL "")
set(BUILD_DEPENDENCIES OFF CACHE BOOL "")
set(USE_OPENSSL3 ON CACHE BOOL "")
set(ENABLE_DATA_CHANNEL OFF CACHE BOOL "")
set(OPEN_SRC_INSTALL_PREFIX "${CMAKE_BINARY_DIR}/kvs-deps" CACHE PATH "")
set(KVS_CA_CERT_PATH "/etc/ssl/certs/ca-certificates.crt" CACHE FILEPATH "")
FetchContent_Declare(kvs
    URL https://github.com/awslabs/amazon-kinesis-video-streams-webrtc-sdk-c/archive/refs/tags/v1.20.2.tar.gz
    URL_HASH SHA256=528024c10a047a17480193d7dbe5314f31a4ace14f6a7697791a6bb1ac4fa845
    DOWNLOAD_EXTRACT_TIMESTAMP FALSE)
FetchContent_MakeAvailable(kvs)

# 取得済みのv1.20.2にも未適用分を反映し、外部から指定したソースは変更しない。
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${kvs_SOURCE_DIR}/src/source/Signaling/LwsApiCalls.c")
foreach(fix IN ITEMS wakeup reconnect)
    set(kvs_patch "${CMAKE_CURRENT_SOURCE_DIR}/patches/kvs-signaling-${fix}.patch")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${kvs_patch}")
    set(kvs_patch_command "${PATCH_EXECUTABLE}" -p1 --fuzz=0 --input "${kvs_patch}")
    execute_process(COMMAND ${kvs_patch_command} --reverse --force --dry-run
        WORKING_DIRECTORY "${kvs_SOURCE_DIR}" RESULT_VARIABLE kvs_patch_check OUTPUT_QUIET)
    if(NOT kvs_patch_check STREQUAL "0")
        if(FETCHCONTENT_SOURCE_DIR_KVS)
            message(FATAL_ERROR "指定されたKVS SDKにシグナリングの修正 (${fix}) がありません。")
        endif()
        execute_process(COMMAND ${kvs_patch_command} --forward
            WORKING_DIRECTORY "${kvs_SOURCE_DIR}" COMMAND_ERROR_IS_FATAL ANY)
    endif()
endforeach()

add_library(kvs_master_core STATIC src/config.cpp src/media.cpp src/session.cpp src/signaling.cpp)
target_compile_features(kvs_master_core PUBLIC cxx_std_20)
set_target_properties(kvs_master_core PROPERTIES CXX_EXTENSIONS OFF)
target_compile_options(kvs_master_core PRIVATE -Wall -Wextra -Wpedantic)
target_include_directories(kvs_master_core PUBLIC src)
target_include_directories(kvs_master_core SYSTEM PUBLIC "${kvs_SOURCE_DIR}/src/include" "${OPEN_SRC_INSTALL_PREFIX}/include")
target_link_directories(kvs_master_core PUBLIC "${OPEN_SRC_INSTALL_PREFIX}/lib" "${OPEN_SRC_INSTALL_PREFIX}/lib64")
target_link_libraries(kvs_master_core PUBLIC PkgConfig::GST PkgConfig::LWS Threads::Threads kvsWebrtcClient kvsWebrtcSignalingClient kvspicUtils)

add_executable(${PROJECT_NAME} src/main.cpp)
target_link_libraries(${PROJECT_NAME} PRIVATE kvs_master_core)

set_target_properties(${PROJECT_NAME} PROPERTIES INSTALL_RPATH "$ORIGIN/../lib")
set_target_properties(kvsWebrtcClient kvsWebrtcSignalingClient PROPERTIES INSTALL_RPATH "$ORIGIN")
install(TARGETS ${PROJECT_NAME} kvsWebrtcClient kvsWebrtcSignalingClient
    RUNTIME_DEPENDENCY_SET kvs_runtime
    RUNTIME DESTINATION bin COMPONENT runtime
    LIBRARY DESTINATION lib COMPONENT runtime)
# SDKが別ビルドで用意する共有ライブラリだけを同梱し、OSのライブラリは配布しない。
install(RUNTIME_DEPENDENCY_SET kvs_runtime
    PRE_INCLUDE_REGEXES "^libkvsCommonLws[.]so"
    PRE_EXCLUDE_REGEXES ".*"
    LIBRARY DESTINATION lib COMPONENT runtime)

if(BUILD_TESTING)
    add_executable(${PROJECT_NAME}-tests tests/core.cpp)
    target_link_libraries(${PROJECT_NAME}-tests PRIVATE kvs_master_core)
    add_test(NAME core COMMAND ${PROJECT_NAME}-tests)
    set_tests_properties(core PROPERTIES TIMEOUT 30 FAIL_REGULAR_EXPRESSION "lws-test.example.invalid")
    # パッチを当てた関数を直接試すため、ここだけSDKの内部ヘッダーを使う。
    add_executable(${PROJECT_NAME}-wakeup tests/wakeup.cpp)
    target_include_directories(${PROJECT_NAME}-wakeup SYSTEM PRIVATE "${kvs_SOURCE_DIR}/src/source")
    target_compile_definitions(${PROJECT_NAME}-wakeup PRIVATE KVS_USE_OPENSSL)
    target_link_libraries(${PROJECT_NAME}-wakeup PRIVATE kvs_master_core)
    add_test(NAME signaling-wakeup COMMAND ${PROJECT_NAME}-wakeup)
    set_tests_properties(signaling-wakeup PROPERTIES TIMEOUT 5)
    if(DEFINED ENV{WSL_INTEROP})
        # WSL2ではGStreamerの初回探索時に非対応のAdrenoドライバーを開かない。
        set_tests_properties(core PROPERTIES ENVIRONMENT "VK_LOADER_DRIVERS_DISABLE=freedreno_icd.json")
    endif()
    add_executable(${PROJECT_NAME}-loopback tests/loopback.cpp)
    target_link_libraries(${PROJECT_NAME}-loopback PRIVATE kvs_master_core)
endif()
