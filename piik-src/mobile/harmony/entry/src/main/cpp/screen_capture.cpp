#include "screen_capture.h"

#include <multimedia/player_framework/native_avbuffer.h>
#include <multimedia/player_framework/native_avscreen_capture.h>
#include <multimedia/player_framework/native_avscreen_capture_base.h>

#include <hilog/log.h>

#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "json_field.h"
#include "piik_go.h"

namespace piik {
namespace {

constexpr uint32_t kLogDomain = 0xFF10;
constexpr const char* kTag = "PiikCapture";
constexpr const char* kProfileLevelId = "42e01f";  // constrained baseline, level 3.1

// Bounds mirror nativecapture.ValidVideoSize: even dimensions within the shared
// capture ceiling. Anything else is refused before the platform is asked.
constexpr int32_t kMaxDimension = 8192;

void LogInfo(const char* message) {
    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag, "%{public}s", message);
}

void LogErr(const char* message, int32_t code) {
    OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kTag, "%{public}s code=%{public}d", message, code);
}

struct VideoStream {
    int64_t id = 0;
    OH_AVScreenCapture* capture = nullptr;
    int32_t width = 0;
    int32_t height = 0;
    int64_t nominalDuration = 33333;
    int64_t originPts = -1;
    int64_t lastPts = -1;
    // SPS/PPS delivered out of band by the encoder, prepended to the next access
    // unit so every recovery frame carries its parameter sets.
    std::string codecConfig;
    // Reused per stream so the data callback does not allocate per frame.
    std::string scratch;
    std::atomic<bool> closing{false};
};

std::mutex g_mutex;
std::unordered_map<int64_t, std::shared_ptr<VideoStream>> g_streams;

bool ValidSize(int32_t width, int32_t height) {
    return width >= 2 && height >= 2 && width <= kMaxDimension && height <= kMaxDimension &&
           width % 2 == 0 && height % 2 == 0;
}

void OnError(OH_AVScreenCapture* capture, int32_t errorCode, void* userData) {
    (void)capture;
    auto* stream = static_cast<VideoStream*>(userData);
    LogErr("screen capture error", errorCode);
    if (stream == nullptr || stream->closing.load()) {
        return;
    }
    // Every error path retires the stream: the bridge then reports a capture
    // failure instead of showing a frozen frame.
    PiikCaptureEnded(stream->id);
}

void OnStateChange(OH_AVScreenCapture* capture, OH_AVScreenCaptureStateCode stateCode, void* userData) {
    (void)capture;
    auto* stream = static_cast<VideoStream*>(userData);
    if (stream == nullptr || stream->closing.load()) {
        return;
    }
    switch (stateCode) {
        case OH_SCREEN_CAPTURE_STATE_CANCELED:
            // The user dismissed the consent dialog: not an error.
            PiikCaptureCanceled(stream->id);
            break;
        case OH_SCREEN_CAPTURE_STATE_STOPPED_BY_USER:
        case OH_SCREEN_CAPTURE_STATE_STOPPED_BY_CALL:
        case OH_SCREEN_CAPTURE_STATE_STOPPED_BY_USER_SWITCHES:
        case OH_SCREEN_CAPTURE_STATE_INTERRUPTED_BY_OTHER:
            PiikCaptureEnded(stream->id);
            break;
        default:
            break;
    }
}

void OnBufferAvailable(OH_AVScreenCapture* capture, OH_AVBuffer* buffer, OH_AVScreenCaptureBufferType bufferType,
                       int64_t timestamp, void* userData) {
    (void)capture;
    if (bufferType != OH_SCREEN_CAPTURE_BUFFERTYPE_VIDEO || buffer == nullptr) {
        return;
    }
    auto* stream = static_cast<VideoStream*>(userData);
    if (stream == nullptr || stream->closing.load()) {
        return;
    }
    OH_AVCodecBufferAttr attr;
    std::memset(&attr, 0, sizeof(attr));
    if (OH_AVBuffer_GetBufferAttr(buffer, &attr) != 0) {
        return;
    }
    const int32_t capacity = OH_AVBuffer_GetCapacity(buffer);
    if (attr.size <= 0 || attr.offset < 0 || attr.offset + attr.size > capacity) {
        return;
    }
    uint8_t* address = OH_AVBuffer_GetAddr(buffer);
    if (address == nullptr) {
        return;
    }
    const char* payload = reinterpret_cast<const char*>(address + attr.offset);

    // Parameter sets arrive on their own buffer; hold them for the next frame.
    if ((attr.flags & AVCODEC_BUFFER_FLAGS_CODEC_DATA) != 0) {
        stream->codecConfig.assign(payload, static_cast<size_t>(attr.size));
        return;
    }
    if ((attr.flags & AVCODEC_BUFFER_FLAGS_EOS) != 0) {
        PiikCaptureEnded(stream->id);
        return;
    }

    const int64_t pts = attr.pts > 0 ? attr.pts : timestamp;
    if (stream->originPts < 0) {
        stream->originPts = pts;
    }
    int64_t relative = pts - stream->originPts;
    if (relative < 0) {
        relative = 0;
    }
    int64_t duration = stream->lastPts >= 0 ? relative - stream->lastPts : stream->nominalDuration;
    if (duration <= 0) {
        duration = stream->nominalDuration;
    }
    stream->lastPts = relative;

    const bool keyFrame = (attr.flags & AVCODEC_BUFFER_FLAGS_SYNC_FRAME) != 0;
    const char* data = payload;
    int32_t length = attr.size;
    if (!stream->codecConfig.empty()) {
        stream->scratch.clear();
        stream->scratch.append(stream->codecConfig);
        stream->scratch.append(payload, static_cast<size_t>(attr.size));
        data = stream->scratch.data();
        length = static_cast<int32_t>(stream->scratch.size());
        if (keyFrame) {
            stream->codecConfig.clear();
        }
    }
    PiikVideo(stream->id, const_cast<char*>(data), length, relative, duration, keyFrame ? 1 : 0);
}

}  // namespace

VideoRequest ParseVideoRequest(const std::string& configuration) {
    VideoRequest request;
    int64_t value = 0;
    if (JsonInt(configuration, "width", &value)) {
        request.width = static_cast<int32_t>(value);
    }
    if (JsonInt(configuration, "height", &value)) {
        request.height = static_cast<int32_t>(value);
    }
    if (JsonInt(configuration, "framerate", &value)) {
        request.framerate = static_cast<int32_t>(value);
    }
    if (JsonInt(configuration, "bitrate", &value)) {
        request.bitrate = static_cast<int32_t>(value);
    }
    JsonString(configuration, "codec", &request.codec);
    return request;
}

int32_t StartVideo(int64_t streamId, const std::string& configuration) {
    const VideoRequest request = ParseVideoRequest(configuration);
    if (!ValidSize(request.width, request.height)) {
        LogErr("requested capture size is outside the shared contract", request.width);
        PiikCaptureEnded(streamId);
        return -1;
    }
    if (!request.codec.empty() && request.codec != "h264" && request.codec != "auto") {
        // Only the platform AVC encoder is wired up; VP8 would need a software
        // encoder that the HarmonyOS build does not ship.
        LogErr("requested codec is unavailable", 0);
        PiikCaptureEnded(streamId);
        return -1;
    }

    auto stream = std::make_shared<VideoStream>();
    stream->id = streamId;
    stream->width = request.width;
    stream->height = request.height;
    stream->nominalDuration = request.framerate > 0 ? 1000000 / request.framerate : 33333;

    OH_AVScreenCapture* capture = OH_AVScreenCapture_Create();
    if (capture == nullptr) {
        LogErr("OH_AVScreenCapture_Create failed", 0);
        PiikCaptureEnded(streamId);
        return -1;
    }
    stream->capture = capture;
    OH_AVScreenCapture_SetErrorCallback(capture, OnError, stream.get());
    OH_AVScreenCapture_SetStateCallback(capture, OnStateChange, stream.get());
    OH_AVScreenCapture_SetDataCallback(capture, OnBufferAvailable, stream.get());

    OH_AVScreenCaptureConfig config;
    std::memset(&config, 0, sizeof(config));
    config.captureMode = OH_CAPTURE_HOME_SCREEN;
    // Encoded mode gives the shared path Annex-B H.264 straight from the system
    // encoder. Audio therefore arrives as AAC and is ignored here: the commentary
    // microphone is captured separately as PCM in audio_capture.cpp, and system
    // audio is not advertised as a capability yet.
    config.dataType = OH_ENCODED_STREAM;
    config.audioInfo.micCapInfo.audioSampleRate = 48000;
    config.audioInfo.micCapInfo.audioChannels = 2;
    config.audioInfo.micCapInfo.audioSource = OH_MIC;
    config.audioInfo.innerCapInfo.audioSampleRate = 48000;
    config.audioInfo.innerCapInfo.audioChannels = 2;
    config.audioInfo.innerCapInfo.audioSource = OH_ALL_PLAYBACK;
    config.audioInfo.audioEncInfo.audioBitrate = 128000;
    config.audioInfo.audioEncInfo.audioCodecformat = OH_AAC_LC;
    config.videoInfo.videoCapInfo.displayId = 0;
    config.videoInfo.videoCapInfo.missionIDs = nullptr;
    config.videoInfo.videoCapInfo.missionIDsLen = 0;
    config.videoInfo.videoCapInfo.videoFrameWidth = request.width;
    config.videoInfo.videoCapInfo.videoFrameHeight = request.height;
    config.videoInfo.videoCapInfo.videoSource = OH_VIDEO_SOURCE_SURFACE_ES;
    config.videoInfo.videoEncInfo.videoCodec = OH_H264;
    config.videoInfo.videoEncInfo.videoBitrate = request.bitrate > 0 ? request.bitrate : 4000000;
    config.videoInfo.videoEncInfo.videoFrameRate = request.framerate > 0 ? request.framerate : 30;

    OH_AVSCREEN_CAPTURE_ErrCode result = OH_AVScreenCapture_Init(capture, config);
    if (result != AV_SCREEN_CAPTURE_ERR_OK) {
        LogErr("OH_AVScreenCapture_Init failed", result);
        OH_AVScreenCapture_Release(capture);
        PiikCaptureEnded(streamId);
        return result;
    }
    result = OH_AVScreenCapture_StartScreenCapture(capture);
    if (result != AV_SCREEN_CAPTURE_ERR_OK) {
        LogErr("OH_AVScreenCapture_StartScreenCapture failed", result);
        OH_AVScreenCapture_Release(capture);
        PiikCaptureEnded(streamId);
        return result;
    }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_streams[streamId] = stream;
    }
    LogInfo("screen capture started");
    if (PiikVideoReady(streamId, "h264", request.width, request.height, kProfileLevelId) != 1) {
        // The bridge refused the announced output; leave nothing running.
        StopVideo(streamId);
        return -1;
    }
    return 0;
}

void StopVideo(int64_t streamId) {
    std::shared_ptr<VideoStream> stream;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto found = g_streams.find(streamId);
        if (found == g_streams.end()) {
            return;
        }
        stream = found->second;
        g_streams.erase(found);
    }
    stream->closing.store(true);
    if (stream->capture != nullptr) {
        OH_AVScreenCapture_StopScreenCapture(stream->capture);
        OH_AVScreenCapture_Release(stream->capture);
        stream->capture = nullptr;
    }
    LogInfo("screen capture stopped");
}

void StopAllVideo() {
    std::vector<int64_t> ids;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        ids.reserve(g_streams.size());
        for (const auto& entry : g_streams) {
            ids.push_back(entry.first);
        }
    }
    for (int64_t id : ids) {
        StopVideo(id);
    }
}

}  // namespace piik
