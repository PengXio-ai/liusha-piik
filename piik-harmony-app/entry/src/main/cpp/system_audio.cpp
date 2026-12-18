// System (playback) audio capture for the HarmonyOS client.
//
// This is the sound the shared window makes: media the computer is playing.
// It is a separate OH_AudioCapturer from the commentary microphone because the
// two are different streams to the bridge (one is the share's own audio, the
// other is what the host says over it), and because the platform switches them
// on independently.
//
// Why not AVScreenCapture's inner-recording path: with OH_ORIGINAL_STREAM the
// recorder only hands out audio through AcquireAudioBuffer, and that call is
// refused outright once SetDataCallback is installed — which the video pull path
// must not use. Reading inner audio from the same recorder would mean giving up
// the pull path that the encoder depends on. API 26 added playback capture to
// OH_AudioCapturer itself, which is the source that carries the same audio
// without touching the recorder.
//
// The start is asynchronous and gated on a system consent dialog: the API
// returns success for "request submitted", and only the callback says whether
// the user actually allowed it. Treating the submit result as success is what
// makes system audio look "started but silent" forever.
#include "system_audio.h"

#include <ohaudio/native_audiocapturer.h>
#include <ohaudio/native_audiostreambuilder.h>

#include <hilog/log.h>

#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "piik_go.h"

namespace piik {
namespace {

constexpr uint32_t kLogDomain = 0xFF12;
constexpr const char* kTag = "PiikSystemAudio";
constexpr int32_t kSampleRate = 48000;
constexpr int32_t kChannels = 2;
// One 20 ms callback frame. This is the system-sound track, so it is the one
// that has to line up with the picture: a 120 ms buffer here means the sound of
// a window lags the window by 120 ms no matter how the rest of the path is
// tuned, and that is precisely the fault this constant removes.
constexpr int32_t kFrameSamples = kSampleRate / 50;

// Media only, and never our own output.
//
// MODE_MEDIA keeps the capture to music, speech and unknown streams, which is
// what a shared video or a call actually is; without it the default mode also
// picks up notification dings, which are not part of the shared window.
//
// MODE_EXCLUDING_SELF matters because this process can play audio of its own
// (the room's other participants come back through it). Capturing that would
// echo every remote voice straight back into the room.
constexpr uint32_t kPlaybackCaptureMode =
    AUDIOSTREAM_PLAYBACKCAPTURE_MODE_MEDIA | AUDIOSTREAM_PLAYBACKCAPTURE_MODE_EXCLUDING_SELF;

struct SystemStream {
    int64_t id = 0;
    OH_AudioCapturer* capturer = nullptr;
    std::atomic<bool> closing{false};
    // Request identity for the async start: a late callback from a stopped
    // attempt must not resurrect or release the current one.
    std::atomic<int64_t> request{0};
};

// The start outcome, kept for the status line. -1 means "no request yet", and
// the values above it are OH_AudioStream_PlaybackCaptureStartState.
std::atomic<int32_t> g_startState{-1};
std::atomic<int64_t> g_readBytes{0};
std::atomic<int64_t> g_callbacks{0};

std::mutex g_mutex;
std::unordered_map<int64_t, std::shared_ptr<SystemStream>> g_streams;
// Same reason as the microphone path: a read callback may be inside the platform
// when the capturer is released, so the record outlives the release.
std::vector<std::shared_ptr<SystemStream>> g_retired;

void LogErr(const char* message, int32_t code) {
    OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kTag, "%{public}s code=%{public}d", message, code);
}

// onRead runs on a platform audio thread. Frames are forwarded immediately; the
// Go runtime re-cuts them into the fixed 20 ms the bridge expects.
void OnRead(OH_AudioCapturer* capturer, void* userData, void* audioData, int32_t audioDataSize) {
    (void)capturer;
    auto* stream = static_cast<SystemStream*>(userData);
    if (stream == nullptr || stream->closing.load() || audioData == nullptr || audioDataSize <= 0) {
        return;
    }
    g_callbacks.fetch_add(1);
    g_readBytes.fetch_add(audioDataSize);
    PiikAudio(stream->id, audioData, audioDataSize);
}

// The consent answer. Anything other than SUCCESS is terminal for this attempt:
// the guide is explicit that the submit result is not the authorisation result.
void OnStartState(OH_AudioCapturer* capturer, void* userData, OH_AudioStream_PlaybackCaptureStartState state) {
    (void)capturer;
    auto* stream = static_cast<SystemStream*>(userData);
    const int32_t value = static_cast<int32_t>(state);
    g_startState.store(value);
    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag, "playback capture start state=%{public}d", value);
    if (stream == nullptr) {
        return;
    }
    if (state == AUDIOSTREAM_PLAYBACKCAPTURE_START_STATE_SUCCESS) {
        PiikAudioReady(stream->id);
        return;
    }
    // Not authorised or failed: retire the stream so the bridge reports the
    // feature as unavailable instead of waiting for audio that will never come.
    PiikCaptureEnded(stream->id);
}

void ReleaseStream(const std::shared_ptr<SystemStream>& stream) {
    stream->closing.store(true);
    if (stream->capturer != nullptr) {
        // A capture that never got authorised was not started, and stopping it
        // would report an error that means nothing.
        if (g_startState.load() == AUDIOSTREAM_PLAYBACKCAPTURE_START_STATE_SUCCESS) {
            OH_AudioCapturer_Stop(stream->capturer);
        }
        OH_AudioCapturer_Release(stream->capturer);
        stream->capturer = nullptr;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    g_retired.push_back(stream);
}

}  // namespace

int32_t StartSystemAudio(int64_t streamId) {
    // A repeated id replaces the previous capturer through the normal stop path;
    // overwriting the map entry would leak the running one.
    StopSystemAudio(streamId);

    g_startState.store(-1);
    g_callbacks.store(0);
    g_readBytes.store(0);

    auto stream = std::make_shared<SystemStream>();
    stream->id = streamId;

    OH_AudioStreamBuilder* builder = nullptr;
    OH_AudioStream_Result result = OH_AudioStreamBuilder_Create(&builder, AUDIOSTREAM_TYPE_CAPTURER);
    if (result != AUDIOSTREAM_SUCCESS || builder == nullptr) {
        LogErr("OH_AudioStreamBuilder_Create failed", result);
        PiikCaptureEnded(streamId);
        return -1;
    }
    OH_AudioStreamBuilder_SetSamplingRate(builder, kSampleRate);
    OH_AudioStreamBuilder_SetChannelCount(builder, kChannels);
    OH_AudioStreamBuilder_SetSampleFormat(builder, AUDIOSTREAM_SAMPLE_S16LE);
    OH_AudioStreamBuilder_SetEncodingType(builder, AUDIOSTREAM_ENCODING_TYPE_RAW);
    // Requested before the playback-capture mode, because the platform validates
    // the frame size against the stream scene it already knows. Neither call is
    // fatal when refused: the capturer then keeps its own granularity and the Go
    // side re-cuts what it gets.
    OH_AudioStreamBuilder_SetFrameSizeInCallback(builder, kFrameSamples);
    OH_AudioStreamBuilder_SetLatencyMode(builder, AUDIOSTREAM_LATENCY_MODE_FAST);
    OH_AudioStreamBuilder_SetCapturerReadDataCallback(builder, OnRead, stream.get());
    // Playback capture replaces the source type: once this is set, the
    // CapturerInfo is ignored and must not be set as well.
    const OH_AudioStream_Result modeResult = OH_AudioStreamBuilder_SetPlaybackCaptureMode(builder, kPlaybackCaptureMode);
    if (modeResult != AUDIOSTREAM_SUCCESS) {
        // Without playback capture this builder would record the microphone,
        // which would put the host's own voice on the share's audio track and
        // double it on the commentary track.
        LogErr("SetPlaybackCaptureMode failed", modeResult);
        OH_AudioStreamBuilder_Destroy(builder);
        PiikCaptureEnded(streamId);
        return modeResult;
    }

    OH_AudioCapturer* capturer = nullptr;
    result = OH_AudioStreamBuilder_GenerateCapturer(builder, &capturer);
    // The builder is done once the capturer exists, whatever the result.
    OH_AudioStreamBuilder_Destroy(builder);
    if (result != AUDIOSTREAM_SUCCESS || capturer == nullptr) {
        LogErr("GenerateCapturer failed", result);
        PiikCaptureEnded(streamId);
        return -1;
    }
    stream->capturer = capturer;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_streams[streamId] = stream;
    }

    // requestPlaybackCaptureStart, not Start: a playback capturer refuses the
    // plain start, and the authorisation result only arrives in the callback.
    const int64_t request = stream->request.fetch_add(1) + 1;
    result = OH_AudioCapturer_RequestPlaybackCaptureStart(capturer, OnStartState, stream.get());
    if (result != AUDIOSTREAM_SUCCESS) {
        LogErr("RequestPlaybackCaptureStart failed", result);
        StopSystemAudio(streamId);
        PiikCaptureEnded(streamId);
        return result;
    }
    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag, "playback capture requested id=%{public}lld req=%{public}lld",
                 static_cast<long long>(streamId), static_cast<long long>(request));
    // Success here means "the request was submitted and the consent dialog is
    // about to appear"; OnStartState reports what the user chose.
    return 0;
}

void StopSystemAudio(int64_t streamId) {
    std::shared_ptr<SystemStream> stream;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto found = g_streams.find(streamId);
        if (found == g_streams.end()) {
            return;
        }
        stream = found->second;
        g_streams.erase(found);
    }
    stream->request.fetch_add(1);
    ReleaseStream(stream);
}

void StopAllSystemAudio() {
    std::vector<int64_t> ids;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        ids.reserve(g_streams.size());
        for (const auto& entry : g_streams) {
            ids.push_back(entry.first);
        }
    }
    for (int64_t id : ids) {
        StopSystemAudio(id);
    }
}

std::string SystemAudioDiagnostics() {
    const int32_t state = g_startState.load();
    const char* label = "idle";
    switch (state) {
        case AUDIOSTREAM_PLAYBACKCAPTURE_START_STATE_SUCCESS:
            label = "running";
            break;
        case AUDIOSTREAM_PLAYBACKCAPTURE_START_STATE_FAILED:
            label = "failed";
            break;
        case AUDIOSTREAM_PLAYBACKCAPTURE_START_STATE_NOT_AUTHORIZED:
            label = "denied";
            break;
        case -1:
        default:
            label = "idle";
            break;
    }
    char buffer[160];
    std::snprintf(buffer, sizeof(buffer), "system-audio=%s state=%d callbacks=%lld bytes=%lld", label, state,
                  static_cast<long long>(g_callbacks.load()), static_cast<long long>(g_readBytes.load()));
    return buffer;
}

}  // namespace piik