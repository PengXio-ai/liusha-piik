// NAPI module for the HarmonyOS Piik client.
//
// Three responsibilities:
//   1. Load libpiikcore.so (the Go runtime) and install its emit trampoline.
//   2. Own the platform half of bridge.Platform: start/stop OH_AVScreenCapture and
//      the microphone capturer when the runtime asks for them.
//   3. Forward lifecycle events (ready, failed, microphones request, stop reasons)
//      to the ArkTS page over a thread-safe function.
//
// Capture control stays in native code instead of round-tripping through JS: the
// Go runtime emits an event on its own goroutine, and this module acts on it
// directly, so a busy JS thread cannot delay a capture start.
#include <napi/native_api.h>
#include <hilog/log.h>

#include <chrono>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string.h>
#include <vector>

#include "audio_capture.h"
#include "json_field.h"
#include "piik_go.h"
#include "screen_capture.h"
#include "screen_preview.h"
#include "system_audio.h"
#include "video_encoder.h"

// libpiikcore.so exports (mobile/harmonycore/bridge_cgo.go).
extern "C" {
void PiikSetEmit(void* fn);
int32_t PiikStart(const char* config);
int32_t PiikClose();
int32_t PiikState();
int32_t PiikTrustedURL(const char* raw);
int32_t PiikDeliverMicrophones(int64_t token, const char* payload);
int32_t PiikAudioFrameBytes();
char* PiikLogFile();
// PiikLogSize answers "how big is client.log" explicitly. Asking through
// PiikLogTail(nullptr, 0) used to be the size probe, but the Go side reads a
// zero budget as "copy nothing" and answered 0, so the panel reported an empty
// log forever.
int64_t PiikLogSize();
int32_t PiikLogTail(void* buffer, int32_t maxBytes);
char* PiikSite();
int32_t PiikSelfCheck();
}

namespace {

constexpr uint32_t kLogDomain = 0xFF12;
constexpr const char* kTag = "PiikHost";

// Event kinds are the ABI of mobile/harmonycore/events.go. Append only.
enum EventKind : int32_t {
    kEventStartVideo = 1,
    kEventPreparationDone = 2,
    kEventStartAudio = 3,
    kEventStartMicrophone = 4,
    kEventRequestMicrophones = 5,
    kEventControl = 6,
    kEventStop = 7,
    kEventSiteAccessChanged = 8,
    kEventRuntimeStopped = 9,
    kEventReady = 10,
    kEventFailed = 11,
    kEventClosed = 12,
    kEventLog = 13,
    kEventSelfCheck = 14,
};

napi_threadsafe_function g_threadsafe = nullptr;
// Guards the handle above. The Go runtime emits from its own goroutine while the
// ArkTS side can re-subscribe (a recreated page calls subscribe again), so
// "look at the handle, then call it" has to be atomic against release: a tsfn
// freed between those two steps is used after free.
std::mutex g_emitMutex;

struct EmitMessage {
    int32_t kind = 0;
    std::string payload;
};

void LogErr(const char* message, int32_t code) {
    OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kTag, "%{public}s code=%{public}d", message, code);
}

bool ReadString(napi_env env, napi_value value, std::string* out) {
    napi_valuetype type = napi_undefined;
    if (napi_typeof(env, value, &type) != napi_ok || type != napi_string) {
        return false;
    }
    size_t length = 0;
    if (napi_get_value_string_utf8(env, value, nullptr, 0, &length) != napi_ok) {
        return false;
    }
    std::vector<char> buffer(length + 1, 0);
    size_t written = 0;
    if (napi_get_value_string_utf8(env, value, buffer.data(), buffer.size(), &written) != napi_ok) {
        return false;
    }
    out->assign(buffer.data(), written);
    return true;
}

void CallJs(napi_env env, napi_value callback, void* context, void* data) {
    (void)context;
    std::unique_ptr<EmitMessage> message(static_cast<EmitMessage*>(data));
    if (message == nullptr || env == nullptr || callback == nullptr) {
        return;
    }
    napi_value undefined = nullptr;
    napi_get_undefined(env, &undefined);
    napi_value arguments[2] = {nullptr, nullptr};
    napi_create_int32(env, message->kind, &arguments[0]);
    napi_create_string_utf8(env, message->payload.c_str(), message->payload.size(), &arguments[1]);
    napi_value result = nullptr;
    napi_call_function(env, undefined, callback, 2, arguments, &result);
}

void ForwardToJs(int32_t kind, const char* payload) {
    auto* message = new EmitMessage();
    message->kind = kind;
    message->payload = payload != nullptr ? payload : "{}";
    std::lock_guard<std::mutex> lock(g_emitMutex);
    if (g_threadsafe == nullptr ||
        napi_call_threadsafe_function(g_threadsafe, message, napi_tsfn_nonblocking) != napi_ok) {
        delete message;
    }
}

// LogControlHint records one room control hint together with what was done about
// it.
//
// The room restates the bitrate and the active state on every tick — twice per
// encoded frame, about 120 lines a second — which pushed every other record out
// of the hilog buffer. A hint is printed when it changes, a steady value is
// restated every 30 s with the count it replaced, and key-frame requests (rare,
// and the only hint that asks for real work) are always printed.
//
// The outcome is part of the line because "the room asked for 3 Mbps" and "the
// encoder went to 3 Mbps" are different facts, and the gap between them is
// where a latency investigation starts.
void LogControlHint(const std::string& command, int32_t layer, int64_t value, const char* outcome) {
    struct State {
        int64_t value = 0;
        bool known = false;
        int64_t suppressed = 0;
        std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
    };
    static std::mutex mutex;
    static std::map<std::string, State> states;
    // A hint that was *acted on* is rare and always worth a line. One that was
    // dropped is not: the room repeats a key-frame request every 600 ms for as
    // long as the stream cannot satisfy it, so an un-suppressed "suppressed"
    // line is 1.6 lines a second for as long as a stuck start lasts — which is
    // how the rest of the log disappears.
    const std::string result(outcome);
    const bool repeatable = command == "bitrate" || command == "active" ||
                            result.find("suppressed") != std::string::npos ||
                            result.find("dropped") != std::string::npos;
    std::lock_guard<std::mutex> lock(mutex);
    // Keyed by outcome as well: "granted" and "suppressed" are different states,
    // and sharing one slot made the first granted line look like a repeat.
    State& state = states[command + "/" + result];
    const auto now = std::chrono::steady_clock::now();
    const bool changed = !state.known || state.value != value;
    const bool stale = now - state.last >= std::chrono::seconds(30);
    if (!repeatable || changed || stale) {
        OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag,
                     "control %{public}s %{public}s layer=%{public}d value=%{public}d repeats=%{public}d",
                     command.c_str(), outcome, layer, static_cast<int32_t>(value),
                     static_cast<int32_t>(state.suppressed));
        state.last = now;
        state.suppressed = 0;
    } else {
        state.suppressed++;
    }
    state.value = value;
    state.known = true;
}

// HandleCaptureEvent performs the platform work for one runtime request. Events
// that carry no platform work (preparation done, control hints) are logged only.
void HandleCaptureEvent(int32_t kind, const std::string& json) {
    int64_t id = 0;
    piik::JsonInt(json, "id", &id);
    switch (kind) {
        case kEventStartVideo: {
            std::string configuration;
            piik::JsonString(json, "configuration", &configuration);
            const int32_t result = piik::StartVideo(id, configuration);
            if (result != 0) {
                LogErr("start video failed", result);
            }
            return;
        }
        case kEventPreparationDone:
            return;
        case kEventStartAudio: {
            // The shared window's own sound. Playback capture (API 26) carries
            // it as raw PCM on the same 48 kHz stereo path as the microphone,
            // so the bridge sees ordinary audio and no AAC anywhere. The start
            // is asynchronous: the platform raises its consent dialog and only
            // the callback says whether the user allowed it, so this call
            // returning success is not the same as audio flowing.
            const int32_t result = piik::StartSystemAudio(id);
            if (result != 0) {
                LogErr("start system audio failed", result);
            }
            return;
        }
        case kEventStartMicrophone: {
            std::string device;
            piik::JsonString(json, "deviceId", &device);
            const int32_t result = piik::StartMicrophone(id, device);
            if (result != 0) {
                LogErr("start microphone failed", result);
            }
            return;
        }
        case kEventControl: {
            std::string command;
            int64_t layer = 0;
            int64_t value = 0;
            piik::JsonString(json, "command", &command);
            piik::JsonInt(json, "layer", &layer);
            piik::JsonInt(json, "value", &value);
            // Two hints drive real work now that this side owns the encoder.
            // See video_encoder.h: the recorder has no retune API, an
            // OH_VideoEncoder does.
            if (command == "keyframe") {
                // One IDR answers every layer: this side encodes a single
                // stream and the room cuts the lower layer from it, so there is
                // nothing layer-specific to ask for.
                const bool ok = piik::EncoderRequestKeyFrame();
                LogControlHint(command, static_cast<int32_t>(layer), 0, ok ? "granted" : "suppressed");
                return;
            }
            if (command == "bitrate") {
                // The hint is whole kbps, per the codec rate APIs; the encoder
                // takes bits per second. This only records it: the retune
                // happens on the next frame, where a whole plan — low layer
                // first — has been seen and its last value is the top layer's
                // budget. "bitrate retuned" in the encoder log is the line that
                // says a retune actually happened.
                const bool ok = piik::EncoderApplyBitrate(value * 1000);
                LogControlHint(command, static_cast<int32_t>(layer), value, ok ? "accepted" : "dropped");
                return;
            }
            // "active" and anything added later stay diagnostics: switching a
            // layer off is the room's job, and this side has one stream.
            LogControlHint(command, static_cast<int32_t>(layer), value, "ignored");
            return;
        }
        case kEventStop:
            piik::StopVideo(id);
            piik::StopMicrophone(id);
            piik::StopSystemAudio(id);
            return;
        default:
            return;
    }
}

void GoEmit(int32_t kind, const char* payload);

// PrintLogRecord mirrors one runtime record into hilog. The same record is also
// in client.log; this copy is the live view during a capture test, where
// waiting for a file pull is not practical. Attribute values arrive already
// redacted by the Go side.
void PrintLogRecord(const std::string& json);

void GoEmit(int32_t kind, const char* payload) {
    switch (kind) {
        // Screen capture start/stop is handed to ArkTS and executed on the UI
        // thread. The platform raises its consent UI against the ability, and a
        // call from this Go goroutine produced neither a dialog nor frames: it
        // just hung until the client timed out. Microphone and control hints
        // stay here because OHAudio needs no ability context.
        case kEventStartVideo:
        case kEventStop:
            ForwardToJs(kind, payload);
            return;
        case kEventPreparationDone:
        case kEventStartAudio:
        case kEventStartMicrophone:
        case kEventControl: {
            std::string json = payload != nullptr ? payload : "{}";
            HandleCaptureEvent(kind, json);
            return;
        }
        // Log records stay native: hilog is their destination, and waking the
        // ArkTS thread for every record would put log volume on the same queue
        // that carries capture events.
        case kEventLog:
            PrintLogRecord(payload != nullptr ? payload : "{}");
            return;
        default:
            ForwardToJs(kind, payload);
            return;
    }
}

// PrintLogRecord mirrors one runtime record into hilog. See the forward
// declaration above GoEmit for why this exists alongside client.log.
void PrintLogRecord(const std::string& json) {
    std::string level;
    std::string when;
    piik::JsonString(json, "level", &level);
    piik::JsonString(json, "time", &when);
    const LogLevel priority = level == "error" ? LOG_ERROR
                             : level == "warn" ? LOG_WARN
                             : level == "debug" ? LOG_DEBUG
                             : LOG_INFO;
    // Every record is printed whole. The terse form that kept only the message
    // is what made a session that stopped itself log a bare "warn piik-client",
    // and what hid which diagnostic event a debug record carried: two records
    // both read "debug piik-client" while meaning opposite things
    // (media-connection-state connected vs failed). Volume is bounded by the
    // Go side, which drops per-frame debug records before they reach here.
    OH_LOG_Print(LOG_APP, priority, kLogDomain, kTag, "%{public}s %{public}s %{public}s", when.c_str(),
                 level.c_str(), json.c_str());
}

napi_value Subscribe(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value argv[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    napi_valuetype type = napi_undefined;
    if (argc < 1 || napi_typeof(env, argv[0], &type) != napi_ok || type != napi_function) {
        napi_throw_type_error(env, nullptr, "subscribe requires a function");
        return nullptr;
    }
    {
        std::lock_guard<std::mutex> lock(g_emitMutex);
        if (g_threadsafe != nullptr) {
            napi_release_threadsafe_function(g_threadsafe, napi_tsfn_release);
            g_threadsafe = nullptr;
        }
    }
    napi_value name = nullptr;
    napi_create_string_utf8(env, "PiikEvent", NAPI_AUTO_LENGTH, &name);
    napi_threadsafe_function created = nullptr;
    napi_status status = napi_create_threadsafe_function(env, argv[0], nullptr, name, 0, 1, nullptr, nullptr, nullptr,
                                                         CallJs, &created);
    if (status != napi_ok) {
        LogErr("napi_create_threadsafe_function failed", status);
        return nullptr;
    }
    {
        std::lock_guard<std::mutex> lock(g_emitMutex);
        g_threadsafe = created;
    }
    PiikSetEmit(reinterpret_cast<void*>(GoEmit));
    return nullptr;
}

napi_value Start(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value argv[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    std::string configuration;
    if (argc < 1 || !ReadString(env, argv[0], &configuration)) {
        napi_throw_type_error(env, nullptr, "start requires a JSON configuration string");
        return nullptr;
    }
    napi_value result = nullptr;
    napi_create_int32(env, PiikStart(configuration.c_str()), &result);
    return result;
}

napi_value Close(napi_env env, napi_callback_info info) {
    (void)info;
    // The preview owns a second recorder and its own worker thread. Stopping only
    // the sharing streams left that session (and the system recording indicator)
    // alive for the rest of the process, and every later previewStart was then
    // refused by a session nothing had released.
    piik::StopPreview();
    piik::StopAllVideo();
    piik::StopAllMicrophones();
    piik::StopAllSystemAudio();
    napi_value result = nullptr;
    napi_create_int32(env, PiikClose(), &result);
    return result;
}

napi_value State(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value result = nullptr;
    napi_create_int32(env, PiikState(), &result);
    return result;
}

napi_value TrustedUrl(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value argv[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    std::string url;
    napi_value result = nullptr;
    if (argc < 1 || !ReadString(env, argv[0], &url)) {
        napi_get_boolean(env, false, &result);
        return result;
    }
    napi_get_boolean(env, PiikTrustedURL(url.c_str()) == 1, &result);
    return result;
}

napi_value MicrophonesResult(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value argv[2] = {nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    int64_t token = 0;
    std::string payload;
    if (argc < 2 || napi_get_value_int64(env, argv[0], &token) != napi_ok || !ReadString(env, argv[1], &payload)) {
        napi_throw_type_error(env, nullptr, "microphonesResult requires (token, json)");
        return nullptr;
    }
    napi_value result = nullptr;
    napi_create_int32(env, PiikDeliverMicrophones(token, payload.c_str()), &result);
    return result;
}

napi_value AudioFrameBytes(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value result = nullptr;
    napi_create_int32(env, PiikAudioFrameBytes(), &result);
    return result;
}

// LastCaptureError surfaces the native capture failure cause to the page. The
// HAP has to be reinstalled to retry anything, so the page has to be able to
// show the reason without a log reader.
napi_value LastCaptureError(napi_env env, napi_callback_info info) {
    (void)info;
    const std::string reason = piik::LastCaptureError();
    napi_value result = nullptr;
    napi_create_string_utf8(env, reason.c_str(), reason.size(), &result);
    return result;
}

// CaptureStats reports what the platform half has actually seen: the state the
// last start reached and how many access units arrived. "started with 0 frames"
// and "never started" are the two failures that look identical in the UI.
napi_value CaptureStats(napi_env env, napi_callback_info info) {
    (void)info;
    const std::string stats = piik::CaptureStats();
    napi_value result = nullptr;
    napi_create_string_utf8(env, stats.c_str(), stats.size(), &result);
    return result;
}

// CaptureRateSnapshot is the live throughput reading: what the encoder actually
// produced, in one object.
//
// A JSON string rather than an object because that is what the neighbouring
// diagnostics exports already return, and because building a napi object here
// would put a second copy of the field list (and its types) in two languages.
//
// fps is sent as tenths and divided on the page: `%f` would honour the process
// locale, and a comma decimal separator is not JSON.
napi_value CaptureRateSnapshot(napi_env env, napi_callback_info info) {
    (void)info;
    const piik::CaptureRate rate = piik::CaptureRateStats();
    const int32_t fpsX10 = static_cast<int32_t>(rate.fps * 10.0 + 0.5);
    char buffer[288];
    std::snprintf(buffer, sizeof(buffer),
                  "{\"active\":%s,\"kbps\":%d,\"fpsX10\":%d,\"bytes\":%lld,\"elapsedMs\":%lld,"
                  "\"srcW\":%d,\"srcH\":%d,\"encW\":%d,\"encH\":%d,\"dropped\":%lld}",
                  rate.active ? "true" : "false", rate.kbps, fpsX10,
                  static_cast<long long>(rate.bytes), static_cast<long long>(rate.elapsedMs),
                  rate.srcW, rate.srcH, rate.encW, rate.encH,
                  static_cast<long long>(rate.dropped));
    napi_value result = nullptr;
    napi_create_string_utf8(env, buffer, NAPI_AUTO_LENGTH, &result);
    return result;
}

// PresentPicker runs on the ArkTS thread for the same reason as StartVideo: the
// chooser is UI owned by the ability, and requesting it from a recorder callback
// thread silently does nothing.
napi_value PresentPicker(napi_env env, napi_callback_info info) {
    (void)info;
    const int32_t outcome = piik::PresentPicker();
    napi_value result = nullptr;
    napi_create_int32(env, outcome, &result);
    return result;
}

napi_value PickerPending(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value result = nullptr;
    napi_get_boolean(env, piik::PickerPending(), &result);
    return result;
}

// ---------------------------------------------------------------------------
// Capture diagnostics. Appended exports, not new event kinds: the event numbering
// (kinds 1-14) is a cross-language ABI, while these are "read the state now"
// questions that the page's existing one-second poll already asks.
//
// Names and order match types/libpiikhost/index.d.ts exactly; a descriptor
// missing here is a function the page cannot call, and the mismatch is invisible
// until runtime.
// ---------------------------------------------------------------------------
napi_value CaptureAttemptLog(napi_env env, napi_callback_info info) {
    (void)info;
    const std::string value = piik::CaptureAttemptLog();
    napi_value result = nullptr;
    napi_create_string_utf8(env, value.c_str(), value.size(), &result);
    return result;
}

napi_value CaptureDropStats(napi_env env, napi_callback_info info) {
    (void)info;
    const std::string value = piik::CaptureDropStats();
    napi_value result = nullptr;
    napi_create_string_utf8(env, value.c_str(), value.size(), &result);
    return result;
}

napi_value CaptureDisplayInfo(napi_env env, napi_callback_info info) {
    (void)info;
    const std::string value = piik::CaptureDisplayInfo();
    napi_value result = nullptr;
    napi_create_string_utf8(env, value.c_str(), value.size(), &result);
    return result;
}

napi_value ConsentOutcome(napi_env env, napi_callback_info info) {
    (void)info;
    const std::string value = piik::CaptureConsentOutcome();
    napi_value result = nullptr;
    napi_create_string_utf8(env, value.c_str(), value.size(), &result);
    return result;
}

napi_value MicDiagnostics(napi_env env, napi_callback_info info) {
    (void)info;
    const std::string value = piik::MicDiagnostics();
    napi_value result = nullptr;
    napi_create_string_utf8(env, value.c_str(), value.size(), &result);
    return result;
}

// SystemAudioDiagnostics reports whether the share's own sound is running, was
// refused, or never asked for. "Requested and denied" is indistinguishable from
// "started but silent" on the status strip without it.
napi_value SystemAudioState(napi_env env, napi_callback_info info) {
    (void)info;
    const std::string value = piik::SystemAudioDiagnostics();
    napi_value result = nullptr;
    napi_create_string_utf8(env, value.c_str(), value.size(), &result);
    return result;
}

// LogFile names client.log for the on-screen log panel, which is how a failure
// gets diagnosed without a host machine: the path is what `hdc file recv` needs.
napi_value LogFile(napi_env env, napi_callback_info info) {
    (void)info;
    char* path = PiikLogFile();
    napi_value result = nullptr;
    napi_create_string_utf8(env, path != nullptr ? path : "", NAPI_AUTO_LENGTH, &result);
    free(path);
    return result;
}

// LogTail copies the end of client.log into an ArkTS string. The Go side owns
// the buffer decision so the page never deals with raw pointers.
napi_value LogTail(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value argv[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    int32_t maxBytes = 0;
    napi_value result = nullptr;
    if (argc < 1 || napi_get_value_int32(env, argv[0], &maxBytes) != napi_ok || maxBytes <= 0) {
        napi_create_string_utf8(env, "", 0, &result);
        return result;
    }
    // The size comes from its own export. Deriving it from a zero-length tail
    // read is what made this return "" for a log that existed.
    const int64_t size = PiikLogSize();
    if (size <= 0) {
        napi_create_string_utf8(env, "", 0, &result);
        return result;
    }
    const int64_t wanted64 = size < static_cast<int64_t>(maxBytes) ? size : maxBytes;
    const int32_t wanted = static_cast<int32_t>(wanted64);
    std::vector<char> buffer(static_cast<size_t>(wanted) + 1, 0);
    const int32_t written = PiikLogTail(buffer.data(), wanted);
    if (written <= 0) {
        napi_create_string_utf8(env, "", 0, &result);
        return result;
    }
    napi_create_string_utf8(env, buffer.data(), static_cast<size_t>(written), &result);
    return result;
}

// LogSize reports client.log's length so the panel can tell "not created yet"
// from "created and empty" without reading the whole file.
napi_value LogSize(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value result = nullptr;
    napi_create_int64(env, static_cast<int64_t>(PiikLogSize()), &result);
    return result;
}

// Site reports the connected site so the page can decide whether an invitation
// link belongs in ArkWeb or the system browser.
napi_value Site(napi_env env, napi_callback_info info) {
    (void)info;
    char* value = PiikSite();
    napi_value result = nullptr;
    napi_create_string_utf8(env, value != nullptr ? value : "", NAPI_AUTO_LENGTH, &result);
    free(value);
    return result;
}

// SelfCheck starts the functional probe set. Its report arrives as an event, so
// the ArkTS thread is never blocked by a probe that waits for a handshake only
// that thread can answer.
napi_value SelfCheck(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value result = nullptr;
    napi_create_int32(env, PiikSelfCheck(), &result);
    return result;
}

// StartVideo runs on the ArkTS thread (see GoEmit): the platform's consent UI is
// bound to the ability, so it must not be called from the Go runtime's goroutine.
napi_value StartVideo(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value argv[2] = {nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    int64_t id = 0;
    std::string configuration;
    if (argc < 2 || napi_get_value_int64(env, argv[0], &id) != napi_ok || !ReadString(env, argv[1], &configuration)) {
        napi_throw_type_error(env, nullptr, "startVideo requires (id, configuration)");
        return nullptr;
    }
    napi_value result = nullptr;
    napi_create_int32(env, piik::StartVideo(id, configuration), &result);
    return result;
}

// StopStream retires the screen, the microphone and the system audio of one
// bridge generation.
napi_value StopStream(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value argv[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    int64_t id = 0;
    if (argc < 1 || napi_get_value_int64(env, argv[0], &id) != napi_ok) {
        napi_throw_type_error(env, nullptr, "stopStream requires an id");
        return nullptr;
    }
    piik::StopVideo(id);
    piik::StopMicrophone(id);
    piik::StopSystemAudio(id);
    return nullptr;
}

// PreviewStart opens a second OH_AVScreenCapture session, this one in
// OH_ORIGINAL_STREAM mode, and starts downsampling the raw frames into a shared
// buffer. It is the only way to prove on-device that the platform is handing
// over pixels: the sharing path ships H.264 to a remote peer, so a capture that
// never produced anything looks exactly like an encoder fault from the page.
//
// Returns 0 started, -2 refused because a sharing stream already owns the
// session, -1 failed (LastPreviewError names the step).
napi_value PreviewStart(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value argv[2] = {nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    int32_t frameWidth = 0;
    int32_t previewWidth = 0;
    if (argc >= 1) {
        napi_get_value_int32(env, argv[0], &frameWidth);
    }
    if (argc >= 2) {
        napi_get_value_int32(env, argv[1], &previewWidth);
    }
    napi_value result = nullptr;
    napi_create_int32(env, piik::StartPreview(frameWidth, previewWidth), &result);
    return result;
}

// PreviewStop joins the worker before releasing the recorder: a released
// recorder whose callback thread still runs fault-injects a crash.
napi_value PreviewStop(napi_env env, napi_callback_info info) {
    (void)info;
    piik::StopPreview();
    napi_value result = nullptr;
    napi_get_undefined(env, &result);
    return result;
}

// PreviewFrame hands over the newest downsampled RGBA frame.
//
// The buffer is copied into a fresh ArrayBuffer on every call instead of being
// exposed from the shared vector: ArkTS reads it asynchronously while the worker
// keeps writing, so aliasing the same storage would tear frames. 780x520 RGBA is
// 1.6MB, and the copy is one memcpy, which is cheap next to createPixelMap.
//
// Returns null when there is nothing to show yet (not started, or no frame
// arrived), so the page can keep the previous image instead of flashing black.
napi_value PreviewFrame(napi_env env, napi_callback_info info) {
    (void)info;
    piik::PreviewFrame frame;
    const int32_t status = piik::CopyPreview(&frame);
    napi_value result = nullptr;
    if (status != 0 || frame.rgba.empty() || frame.width <= 0 || frame.height <= 0) {
        napi_get_null(env, &result);
        return result;
    }
    void* data = nullptr;
    napi_value buffer = nullptr;
    if (napi_create_arraybuffer(env, frame.rgba.size(), &data, &buffer) != napi_ok || data == nullptr) {
        napi_get_null(env, &result);
        return result;
    }
    memcpy(data, frame.rgba.data(), frame.rgba.size());
    napi_create_object(env, &result);
    napi_value width = nullptr;
    napi_value height = nullptr;
    napi_value bytes = nullptr;
    napi_create_int32(env, frame.width, &width);
    napi_create_int32(env, frame.height, &height);
    napi_create_int64(env, static_cast<int64_t>(frame.rgba.size()), &bytes);
    napi_set_named_property(env, result, "width", width);
    napi_set_named_property(env, result, "height", height);
    napi_set_named_property(env, result, "bytes", bytes);
    napi_set_named_property(env, result, "data", buffer);
    return result;
}

// PreviewStats is the one-line health string: stage, sizes, frame count, live
// rate, first-frame latency, grab misses, and the detected plane layout. "Never
// started" and "started with zero frames" are the two failures that look the
// same on a black panel, so both are spelled out.
napi_value PreviewStats(napi_env env, napi_callback_info info) {
    (void)info;
    const std::string stats = piik::PreviewStats();
    napi_value result = nullptr;
    napi_create_string_utf8(env, stats.c_str(), stats.size(), &result);
    return result;
}

napi_value PreviewError(napi_env env, napi_callback_info info) {
    (void)info;
    const std::string reason = piik::LastPreviewError();
    napi_value result = nullptr;
    napi_create_string_utf8(env, reason.c_str(), reason.size(), &result);
    return result;
}

// PreviewBlocked answers "would starting the preview fail only because sharing
// already owns the capture session". The page greys the button out instead of
// letting the user press it and get a misleading error.
napi_value PreviewBlocked(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value result = nullptr;
    napi_get_boolean(env, piik::VideoStreamsActive(), &result);
    return result;
}

napi_value PreviewRunningNapi(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value result = nullptr;
    napi_get_boolean(env, piik::PreviewRunning(), &result);
    return result;
}

napi_value Init(napi_env env, napi_value exports) {
    napi_property_descriptor descriptors[] = {
        {"subscribe", nullptr, Subscribe, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"start", nullptr, Start, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"close", nullptr, Close, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"state", nullptr, State, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"trustedUrl", nullptr, TrustedUrl, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"microphonesResult", nullptr, MicrophonesResult, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"audioFrameBytes", nullptr, AudioFrameBytes, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"lastCaptureError", nullptr, LastCaptureError, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"captureStats", nullptr, CaptureStats, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"startVideo", nullptr, StartVideo, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"stopStream", nullptr, StopStream, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"presentPicker", nullptr, PresentPicker, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"pickerPending", nullptr, PickerPending, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"logFile", nullptr, LogFile, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"logSize", nullptr, LogSize, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"logTail", nullptr, LogTail, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"site", nullptr, Site, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"selfCheck", nullptr, SelfCheck, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"previewStart", nullptr, PreviewStart, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"previewStop", nullptr, PreviewStop, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"previewFrame", nullptr, PreviewFrame, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"previewStats", nullptr, PreviewStats, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"previewError", nullptr, PreviewError, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"previewBlocked", nullptr, PreviewBlocked, nullptr, nullptr, nullptr, napi_default, nullptr},
        // Lets the page notice that a share took the single capture session
        // away from the preview, instead of rendering a frozen last frame.
        {"previewRunning", nullptr, PreviewRunningNapi, nullptr, nullptr, nullptr, napi_default, nullptr},
        // Capture diagnostics, appended in the same order as index.d.ts.
        {"captureAttemptLog", nullptr, CaptureAttemptLog, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"captureDropStats", nullptr, CaptureDropStats, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"captureDisplayInfo", nullptr, CaptureDisplayInfo, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"consentOutcome", nullptr, ConsentOutcome, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"micDiagnostics", nullptr, MicDiagnostics, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"systemAudioState", nullptr, SystemAudioState, nullptr, nullptr, nullptr, napi_default, nullptr},
        // Live throughput, appended for the status strip. A pull, not an event:
        // a per-frame push at 30 Hz would wake the UI thread 30 times a second
        // through a thread-safe function whose queue holds one item.
        {"captureRate", nullptr, CaptureRateSnapshot, nullptr, nullptr, nullptr, napi_default, nullptr},
    };
    const size_t count = sizeof(descriptors) / sizeof(descriptors[0]);
    if (napi_define_properties(env, exports, count, descriptors) != napi_ok) {
        LogErr("napi_define_properties failed", 0);
    }
    return exports;
}

}  // namespace

extern "C" __attribute__((constructor)) void RegisterPiikModule(void) {
    // Static storage duration: the module struct must outlive registration.
    static napi_module module;
    module.nm_version = 1;
    module.nm_register_func = Init;
    module.nm_modname = "piikhost";
    module.nm_priv = nullptr;
    napi_module_register(&module);
}
