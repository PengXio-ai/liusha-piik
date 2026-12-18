#include "audio_capture.h"

#include <accesstoken/ability_access_control.h>
#include <ohaudio/native_audiocapturer.h>
#include <ohaudio/native_audiostreambuilder.h>

#include <hilog/log.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "capture_plan.h"
#include "piik_go.h"

namespace piik {
namespace {

constexpr uint32_t kLogDomain = 0xFF11;
constexpr const char* kTag = "PiikAudio";
constexpr int32_t kSampleRate = 48000;
constexpr int32_t kChannels = 2;
// One 20 ms callback frame, which is exactly what the shared audio path carries.
//
// Without this the capturer chooses its own buffer size and hands over 120 ms at
// a time. The Go side then re-cuts that into 20 ms frames out of a single burst,
// so the mixer has six frames to get through before it can emit the sound of the
// moment the burst described — a fixed 100 ms of audio latency that no amount of
// scheduling tuning downstream can remove. Asking for the frame size the
// pipeline actually uses means each callback is one frame, the burst never
// exists, and the only remaining lag is the FIFO, whose depth is bounded.
constexpr int32_t kFrameSamples = kSampleRate / 50;

struct MicrophoneStream {
    int64_t id = 0;
    OH_AudioCapturer* capturer = nullptr;
    OH_AudioStreamBuilder* builder = nullptr;
    std::atomic<bool> closing{false};
};

// Stage record of the most recent microphone start (FR-007).
//
// "No sound" has three different causes - permission never granted, the platform
// refused to start (with a code), and started but no callback ever arrived - and
// they used to be indistinguishable on screen. The record is atomic because the
// read callback updates it from the platform audio thread while the page polls.
constexpr const char* kMicrophonePermission = "ohos.permission.MICROPHONE";

std::atomic<int32_t> g_micStage{static_cast<int32_t>(MicStage::Idle)};
std::atomic<bool> g_micPermission{false};
std::atomic<int32_t> g_micCode{0};
std::atomic<bool> g_micCallbacksSeen{false};
std::atomic<int64_t> g_micCallbackCount{0};

// OH_AT_CheckSelfPermission answers "is it granted right now", including a grant
// that arrived after the page asked, so the native side never has to guess from
// a start failure whether the permission was the reason.
bool MicrophonePermissionGranted() {
    return OH_AT_CheckSelfPermission(kMicrophonePermission);
}

std::mutex g_mutex;
std::unordered_map<int64_t, std::shared_ptr<MicrophoneStream>> g_streams;
// Same reason as the screen path: the read callback holds the raw record
// pointer and must not observe it freed once the capturer is released.
std::vector<std::shared_ptr<MicrophoneStream>> g_retired;

void LogErr(const char* message, int32_t code) {
    OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kTag, "%{public}s code=%{public}d", message, code);
}

// onRead runs on a platform audio thread. Frames are forwarded immediately and
// the runtime owns every later copy.
void OnRead(OH_AudioCapturer* capturer, void* userData, void* audioData, int32_t audioDataSize) {
    (void)capturer;
    auto* stream = static_cast<MicrophoneStream*>(userData);
    if (stream == nullptr || stream->closing.load() || audioData == nullptr || audioDataSize <= 0) {
        return;
    }
    // Proof that the capturer is alive: this is what separates "started but
    // silent" from "refused to start", which look identical without it.
    g_micCallbacksSeen.store(true);
    g_micCallbackCount.fetch_add(1);
    PiikAudio(stream->id, audioData, audioDataSize);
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

    // A repeated id has to replace the previous capturer through the normal stop
    // path: overwriting the map entry would leak the running capturer and its
    // builder, and its read callback would point at a record nothing owns.
    StopMicrophone(streamId);

    // Fresh stage record per start: the three microphone conclusions have to
    // describe this attempt, not a previous one.
    g_micCode.store(0);
    g_micCallbacksSeen.store(false);
    g_micCallbackCount.store(0);
    g_micPermission.store(MicrophonePermissionGranted());
    g_micStage.store(static_cast<int32_t>(MicStage::Builder));

    auto stream = std::make_shared<MicrophoneStream>();
    stream->id = streamId;

    OH_AudioStreamBuilder* builder = nullptr;
    OH_AudioStream_Result result = OH_AudioStreamBuilder_Create(&builder, AUDIOSTREAM_TYPE_CAPTURER);
    if (result != AUDIOSTREAM_SUCCESS || builder == nullptr) {
        LogErr("OH_AudioStreamBuilder_Create failed", result);
        g_micCode.store(static_cast<int32_t>(result));
        PiikCaptureEnded(streamId);
        return -1;
    }
    stream->builder = builder;
    OH_AudioStreamBuilder_SetSamplingRate(builder, kSampleRate);
    OH_AudioStreamBuilder_SetChannelCount(builder, kChannels);
    OH_AudioStreamBuilder_SetSampleFormat(builder, AUDIOSTREAM_SAMPLE_S16LE);
    OH_AudioStreamBuilder_SetEncodingType(builder, AUDIOSTREAM_ENCODING_TYPE_RAW);
    OH_AudioStreamBuilder_SetCapturerInfo(builder, AUDIOSTREAM_SOURCE_TYPE_MIC);

    // Explicit frame size and a low-latency scene. Both are requests, not
    // guarantees — the platform may answer with its own granularity — so neither
    // result is treated as fatal. See kFrameSamples for why the size matters.
    OH_AudioStreamBuilder_SetFrameSizeInCallback(builder, kFrameSamples);
    OH_AudioStreamBuilder_SetLatencyMode(builder, AUDIOSTREAM_LATENCY_MODE_FAST);

    OH_AudioStreamBuilder_SetCapturerReadDataCallback(builder, OnRead, stream.get());
    OH_AudioStreamBuilder_SetCapturerInterruptCallback(builder, OnInterrupt, stream.get());

    OH_AudioCapturer* capturer = nullptr;
    result = OH_AudioStreamBuilder_GenerateCapturer(builder, &capturer);
    if (result != AUDIOSTREAM_SUCCESS || capturer == nullptr) {
        LogErr("GenerateCapturer failed", result);
        g_micCode.store(static_cast<int32_t>(result));
        OH_AudioStreamBuilder_Destroy(builder);
        PiikCaptureEnded(streamId);
        return -1;
    }
    g_micStage.store(static_cast<int32_t>(MicStage::Generated));
    stream->capturer = capturer;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_streams[streamId] = stream;
    }
    result = OH_AudioCapturer_Start(capturer);
    if (result != AUDIOSTREAM_SUCCESS) {
        LogErr("OH_AudioCapturer_Start failed", result);
        g_micCode.store(static_cast<int32_t>(result));
        StopMicrophone(streamId);
        PiikCaptureEnded(streamId);
        return result;
    }
    g_micStage.store(static_cast<int32_t>(MicStage::Started));
    // Re-read the permission once the capturer runs: a grant can arrive between
    // the check above and this point, and a granted permission reported as
    // missing would send the user to a settings page that changes nothing.
    g_micPermission.store(MicrophonePermissionGranted());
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
    {
        // The read callback may still be returning; keep the record readable so
        // its `closing` flag stays valid until the platform thread is done.
        std::lock_guard<std::mutex> lock(g_mutex);
        g_retired.push_back(stream);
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

std::string MicDiagnostics() {
    MicSnapshot snapshot;
    snapshot.stage = static_cast<MicStage>(g_micStage.load());
    snapshot.permissionGranted = g_micPermission.load();
    snapshot.code = g_micCode.load();
    snapshot.callbacksSeen = g_micCallbacksSeen.load();
    snapshot.callbacks = g_micCallbackCount.load();
    return ClampDiagnostic(FormatMicDiagnostics(snapshot));
}

}  // namespace piik
