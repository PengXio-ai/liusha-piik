#include "audio_capture.h"

#include <ohaudio/native_audiocapturer.h>
#include <ohaudio/native_audiostreambuilder.h>

#include <hilog/log.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "piik_go.h"

namespace piik {
namespace {

constexpr uint32_t kLogDomain = 0xFF11;
constexpr const char* kTag = "PiikAudio";
constexpr int32_t kSampleRate = 48000;
constexpr int32_t kChannels = 2;

struct MicrophoneStream {
    int64_t id = 0;
    OH_AudioCapturer* capturer = nullptr;
    OH_AudioStreamBuilder* builder = nullptr;
    std::atomic<bool> closing{false};
};

std::mutex g_mutex;
std::unordered_map<int64_t, std::shared_ptr<MicrophoneStream>> g_streams;

void LogErr(const char* message, int32_t code) {
    OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kTag, "%{public}s code=%{public}d", message, code);
}

// onRead runs on a platform audio thread. Frames are forwarded immediately and
// the runtime owns every later copy.
OH_AudioData_Callback_Result OnRead(OH_AudioCapturer* capturer, void* userData, void* audioData, int32_t audioDataSize) {
    (void)capturer;
    auto* stream = static_cast<MicrophoneStream*>(userData);
    if (stream == nullptr || stream->closing.load() || audioData == nullptr || audioDataSize <= 0) {
        return AUDIO_DATA_CALLBACK_RESULT_INVALID;
    }
    PiikAudio(stream->id, audioData, audioDataSize);
    return AUDIO_DATA_CALLBACK_RESULT_VALID;
}

void OnInterrupt(OH_AudioCapturer* capturer, void* userData, OH_AudioInterrupt_ForceType type, OH_AudioInterrupt_Hint hint) {
    (void)capturer;
    (void)type;
    (void)hint;
    auto* stream = static_cast<MicrophoneStream*>(userData);
    if (stream != nullptr) {
        OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag, "%{public}s", "microphone interrupted");
    }
}

}  // namespace

int32_t StartMicrophone(int64_t streamId, const std::string& deviceId) {
    // The platform capturer always records the active input device; a future
    // revision maps deviceId through OH_AudioManager routing.
    (void)deviceId;

    auto stream = std::make_shared<MicrophoneStream>();
    stream->id = streamId;

    OH_AudioStreamBuilder* builder = nullptr;
    OH_AudioStream_Result result = OH_AudioStreamBuilder_Create(&builder, AUDIOSTREAM_TYPE_CAPTURER);
    if (result != AUDIO_SUCCESS || builder == nullptr) {
        LogErr("OH_AudioStreamBuilder_Create failed", result);
        PiikCaptureEnded(streamId);
        return -1;
    }
    stream->builder = builder;
    OH_AudioStreamBuilder_SetSamplingRate(builder, kSampleRate);
    OH_AudioStreamBuilder_SetChannelCount(builder, kChannels);
    OH_AudioStreamBuilder_SetChannelLayout(builder, AUDIOSTREAM_CHANNEL_LAYOUT_STEREO);
    OH_AudioStreamBuilder_SetSampleFormat(builder, AUDIOSTREAM_SAMPLE_S16LE);
    OH_AudioStreamBuilder_SetEncodingType(builder, AUDIOSTREAM_ENCODING_TYPE_RAW);
    OH_AudioStreamBuilder_SetCapturerInfo(builder, AUDIOSTREAM_SOURCE_TYPE_MIC);

    OH_AudioCapturer_Callbacks callbacks;
    callbacks.onInterruptEvent = OnInterrupt;
    callbacks.onRead = OnRead;
    callbacks.onStreamEvent = nullptr;
    OH_AudioStreamBuilder_SetCapturerCallback(builder, callbacks, stream.get());

    OH_AudioCapturer* capturer = nullptr;
    result = OH_AudioStreamBuilder_GenerateCapturer(builder, &capturer);
    if (result != AUDIO_SUCCESS || capturer == nullptr) {
        LogErr("GenerateCapturer failed", result);
        OH_AudioStreamBuilder_Destroy(builder);
        PiikCaptureEnded(streamId);
        return -1;
    }
    stream->capturer = capturer;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_streams[streamId] = stream;
    }
    result = OH_AudioCapturer_Start(capturer);
    if (result != AUDIO_SUCCESS) {
        LogErr("OH_AudioCapturer_Start failed", result);
        StopMicrophone(streamId);
        PiikCaptureEnded(streamId);
        return result;
    }
    PiikAudioReady(streamId);
    return 0;
}

void StopMicrophone(int64_t streamId) {
    std::shared_ptr<MicrophoneStream> stream;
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
    if (stream->capturer != nullptr) {
        OH_AudioCapturer_Stop(stream->capturer);
        OH_AudioCapturer_Release(stream->capturer);
        stream->capturer = nullptr;
    }
    if (stream->builder != nullptr) {
        OH_AudioStreamBuilder_Destroy(stream->builder);
        stream->builder = nullptr;
    }
}

void StopAllMicrophones() {
    std::vector<int64_t> ids;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        ids.reserve(g_streams.size());
        for (const auto& entry : g_streams) {
            ids.push_back(entry.first);
        }
    }
    for (int64_t id : ids) {
        StopMicrophone(id);
    }
}

}  // namespace piik
