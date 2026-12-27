cmake_minimum_required(VERSION 3.24)
project(doorbell VERSION 0.1.0 LANGUAGES C CXX)

include(CTest)
include(FetchContent)
find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
pkg_check_modules(GST REQUIRED IMPORTED_TARGET gstreamer-app-1.0>=1.20 gstreamer-video-1.0>=1.20)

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

add_library(doorbell_core STATIC src/config.cpp src/media.cpp src/session.cpp src/signaling.cpp)
target_compile_features(doorbell_core PUBLIC cxx_std_20)
set_target_properties(doorbell_core PROPERTIES CXX_EXTENSIONS OFF)
target_compile_options(doorbell_core PRIVATE -Wall -Wextra -Wpedantic)
target_include_directories(doorbell_core PUBLIC src)
target_include_directories(doorbell_core SYSTEM PUBLIC "${kvs_SOURCE_DIR}/src/include" "${OPEN_SRC_INSTALL_PREFIX}/include")
target_link_directories(doorbell_core PUBLIC "${OPEN_SRC_INSTALL_PREFIX}/lib" "${OPEN_SRC_INSTALL_PREFIX}/lib64")
target_link_libraries(doorbell_core PUBLIC PkgConfig::GST Threads::Threads kvsWebrtcClient kvsWebrtcSignalingClient kvspicUtils)

add_executable(doorbell src/main.cpp)
target_link_libraries(doorbell PRIVATE doorbell_core)
if(BUILD_TESTING)
    add_executable(doorbell-tests tests/core.cpp)
    target_link_libraries(doorbell-tests PRIVATE doorbell_core)
    add_test(NAME core COMMAND doorbell-tests)
    set_tests_properties(core PROPERTIES TIMEOUT 30)
    if(DEFINED ENV{WSL_INTEROP})
        # WSL2ではGStreamerの初回探索時に非対応のAdrenoドライバーを開かない。
        set_tests_properties(core PROPERTIES ENVIRONMENT "VK_LOADER_DRIVERS_DISABLE=freedreno_icd.json")
    endif()
    add_executable(doorbell-loopback tests/loopback.cpp)
    target_link_libraries(doorbell-loopback PRIVATE doorbell_core)
endif()
