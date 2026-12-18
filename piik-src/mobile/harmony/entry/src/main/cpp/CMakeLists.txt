# Piik HarmonyOS native module.
#
# libpiikhost.so is the NAPI module ArkTS imports. It owns the platform half of
# the client: OH_AVScreenCapture for the screen, OH_AudioCapturer for the
# commentary microphone, and the event plumbing that drives libpiikcore.so.
#
# libpiikcore.so is the Go client runtime (mobile/harmonycore, built with
# -buildmode=c-shared). scripts/build-harmony.mjs copies it into
# entry/libs/arm64-v8a next to the other native libraries, where the HAP loader
# resolves it as a normal DT_NEEDED dependency.
cmake_minimum_required(VERSION 3.5.0)
project(piikhost)

set(CMAKE_CXX_STANDARD 17)

if(NOT DEFINED OHOS_ARCH)
    set(OHOS_ARCH arm64-v8a)
endif()

add_library(piikcore SHARED IMPORTED)
set_target_properties(piikcore PROPERTIES
    IMPORTED_LOCATION ${CMAKE_CURRENT_SOURCE_DIR}/../../../libs/${OHOS_ARCH}/libpiikcore.so)

add_library(piikhost SHARED
    napi_init.cpp
    json_field.cpp
    screen_capture.cpp
    audio_capture.cpp)

target_include_directories(piikhost PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(piikhost PUBLIC
    piikcore
    libace_napi.z.so
    libhilog_ndk.z.so
    libnative_avscreen_capture.so
    libnative_window.so
    libohaudio.so)
