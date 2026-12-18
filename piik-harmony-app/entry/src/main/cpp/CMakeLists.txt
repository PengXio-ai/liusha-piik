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

# IMPORTED_SONAME is not optional: without it the linker has no name to record
# and writes the *build host* path into DT_NEEDED, so the HAP loader tries to
# open /storage/Users/... on the device and the module never loads.
# build-core.sh stamps the same name into the library with patchelf.
add_library(piikcore SHARED IMPORTED)
set_target_properties(piikcore PROPERTIES
    IMPORTED_LOCATION ${CMAKE_CURRENT_SOURCE_DIR}/../../../libs/${OHOS_ARCH}/libpiikcore.so
    IMPORTED_SONAME libpiikcore.so)

add_library(piikhost SHARED
    napi_init.cpp
    json_field.cpp
    screen_capture.cpp
    screen_preview.cpp
    # The frame arithmetic and colour conversion are in their own unit so they
    # can be compiled and tested on the build host, without the device SDK.
    preview_math.cpp
    # Same reason: the picker retry decision is a state machine that used to
    # consume its own request on refusal, which is invisible on a device.
    picker_policy.cpp
    # Same reason again: the capture start-up decisions (candidate order, display
    # selection, frame gating, the diagnostic strings) are what turn a defect into
    # a wrong conclusion on screen rather than a crash, so they are off-device
    # testable.
    capture_plan.cpp
    # This device refuses OH_ENCODED_STREAM, so the shared H.264 is encoded here
    # instead of by the recorder service.
    video_encoder.cpp
    audio_capture.cpp
    # Playback capture (API 26): the sound the shared window makes. A separate
    # OH_AudioCapturer because the recorder's inner-audio path cannot be read
    # alongside the video pull loop.
    system_audio.cpp)

target_include_directories(piikhost PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(piikhost PUBLIC
    piikcore
    libace_napi.z.so
    libhilog_ndk.z.so
    libnative_avscreen_capture.so
    libnative_display_manager.so
    libnative_window.so
    libnative_media_core.so
    # OH_VideoEncoder: the AVC encoder that replaces the recorder's encoded
    # stream on devices that reject OH_ENCODED_STREAM.
    libnative_media_venc.so
    libnative_media_codecbase.so
    # OH_NativeBuffer_MapPlanes: the local preview reads raw capture buffers,
    # and the plane layout is the only reliable way to tell RGBA from NV12.
    libnative_buffer.so
    libohaudio.so
    # OH_AT_CheckSelfPermission: the microphone stage record reports whether the
    # runtime permission is actually granted instead of guessing it from a start
    # failure.
    libability_access_control.so)

# Optimise the native module even though hvigor builds it as "debug".
#
# hvigor passes buildMode=debug, which makes CMAKE_BUILD_TYPE=Debug, and the
# OHOS toolchain appends "-O0 -g -fno-limit-debug-info" to
# CMAKE_CXX_FLAGS_DEBUG (sdk/.../native/build/cmake/ohos.toolchain.cmake). So
# every frame-conversion loop in this module has been compiling without
# optimisation. That matters here more than in most modules: RgbaRegionToNv12
# reads a full 1920x1200 RGBA frame 30 times a second (about 2.3M pixels per
# frame) with a hand-unrolled 2x2 block loop, and -O0 spills every one of its
# temporaries to the stack. The conversion alone was able to consume the whole
# 33ms frame budget, which is what "it stutters" looks like from the outside.
#
# Target-level options are written after the per-configuration flags on the
# compiler command line, and clang honours the last -O, so this one wins.
# build-piik.sh asserts that ordering against the generated build.ninja, because
# a change of behaviour here is silent: the build still succeeds and the code is
# simply slow again.
#
# -ffast-math is deliberately absent. Every hot loop in this module is integer
# arithmetic (preview_math.cpp has no float at all), so it would buy nothing
# while weakening IEEE semantics in the one place that does use floating point.
target_compile_options(piikhost PRIVATE -O2)
