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

#include <memory>
#include <string>
#include <vector>

#include "audio_capture.h"
#include "json_field.h"
#include "piik_go.h"
#include "screen_capture.h"

// libpiikcore.so exports (mobile/harmonycore/bridge_cgo.go).
extern "C" {
void PiikSetEmit(void* fn);
int32_t PiikStart(const char* config);
int32_t PiikClose();
int32_t PiikState();
int32_t PiikTrustedURL(const char* raw);
int32_t PiikDeliverMicrophones(int64_t token, const char* payload);
int32_t PiikAudioFrameBytes();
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
};

napi_threadsafe_function g_threadsafe = nullptr;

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
    if (g_threadsafe == nullptr) {
        return;
    }
    auto* message = new EmitMessage();
    message->kind = kind;
    message->payload = payload != nullptr ? payload : "{}";
    if (napi_call_threadsafe_function(g_threadsafe, message, napi_tsfn_nonblocking) != napi_ok) {
        delete message;
    }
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
        case kEventStartAudio:
            // System audio capture is not advertised as a capability: encoded
            // mode delivers AAC, while the shared audio path needs PCM. Retiring
            // the stream makes the bridge report the feature as unavailable
            // instead of hanging.
            PiikCaptureEnded(id);
            return;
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
            // OH_AVScreenCapture exposes no live bitrate or key-frame request, so
            // these hints are recorded and ignored; the encoder keeps the rate it
            // was started with. See docs/harmony/POC.md.
            OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag, "%{public}s %{public}s layer=%{public}d value=%{public}d",
                         "control hint ignored", command.c_str(), static_cast<int32_t>(layer),
                         static_cast<int32_t>(value));
            return;
        }
        case kEventStop:
            piik::StopVideo(id);
            piik::StopMicrophone(id);
            return;
        default:
            return;
    }
}

void GoEmit(int32_t kind, const char* payload) {
    switch (kind) {
        case kEventStartVideo:
        case kEventPreparationDone:
        case kEventStartAudio:
        case kEventStartMicrophone:
        case kEventControl:
        case kEventStop: {
            std::string json = payload != nullptr ? payload : "{}";
            HandleCaptureEvent(kind, json);
            return;
        }
        default:
            ForwardToJs(kind, payload);
            return;
    }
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
    if (g_threadsafe != nullptr) {
        napi_release_threadsafe_function(g_threadsafe, napi_tsfn_release);
        g_threadsafe = nullptr;
    }
    napi_value name = nullptr;
    napi_create_string_utf8(env, "PiikEvent", NAPI_AUTO_LENGTH, &name);
    napi_status status = napi_create_threadsafe_function(env, argv[0], nullptr, name, 0, 1, nullptr, nullptr, nullptr,
                                                         CallJs, &g_threadsafe);
    if (status != napi_ok) {
        g_threadsafe = nullptr;
        LogErr("napi_create_threadsafe_function failed", status);
        return nullptr;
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
    piik::StopAllVideo();
    piik::StopAllMicrophones();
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

napi_value Init(napi_env env, napi_value exports) {
    napi_property_descriptor descriptors[] = {
        {"subscribe", nullptr, Subscribe, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"start", nullptr, Start, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"close", nullptr, Close, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"state", nullptr, State, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"trustedUrl", nullptr, TrustedUrl, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"microphonesResult", nullptr, MicrophonesResult, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"audioFrameBytes", nullptr, AudioFrameBytes, nullptr, nullptr, nullptr, napi_default, nullptr},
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
