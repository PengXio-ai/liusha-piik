#include "screen_capture.h"

#include <multimedia/player_framework/native_avbuffer.h>
#include <multimedia/player_framework/native_avscreen_capture.h>
#include <multimedia/player_framework/native_avscreen_capture_base.h>
// The frame pump reads raw capture buffers, so it needs the plane layout and the
// map/unmap pair, exactly like the local preview does.
#include <native_buffer/native_buffer.h>
#include <window_manager/oh_display_info.h>
#include <window_manager/oh_display_manager.h>

#include <hilog/log.h>

#include <chrono>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "capture_plan.h"
#include "json_field.h"
#include "piik_go.h"
// This device refuses OH_ENCODED_STREAM, so the H.264 the bridge expects is
// produced here instead of by the recorder service.
#include "video_encoder.h"
// PreviewRunning/StopPreview: a share takes the single capture session away from
// the preview, so this half needs the other half's controls.
#include "screen_preview.h"

namespace piik {
namespace {

constexpr uint32_t kLogDomain = 0xFF10;
constexpr const char* kTag = "PiikCapture";

// The bridge validates the announced profile-level-id and every receiving
// decoder configures itself from it, so this cannot be a constant. "42e01f" is
// constrained baseline level 3.1 — 720p30 — and this device shares 3120x1754 at
// 60 fps, which needs level 5.2. Announcing 3.1 for that stream is the kind of
// lie a decoder cannot work around. The level is now derived from the size and
// rate actually asked for, in the same constrained-baseline spelling mediaedge
// advertises ("42e034"), so the two agree.
const char* ProfileLevelIdFor(int32_t width, int32_t height, int32_t fps) {
    static thread_local char value[8] = "42e034";
    struct Level {
        uint8_t idc;
        int64_t maxFrameMacroblocks;
        int64_t maxMacroblocksPerSecond;
    };
    static constexpr Level levels[] = {
        {0x1f, 3600, 108000},     // 3.1
        {0x20, 5120, 216000},     // 3.2
        {0x28, 8192, 245760},     // 4.0
        {0x2a, 8704, 522240},     // 4.2
        {0x32, 22080, 589824},    // 5.0
        {0x33, 36864, 983040},    // 5.1
        {0x34, 36864, 2073600},   // 5.2
        {0x3c, 139264, 4177920},  // 6.0
        {0x3d, 139264, 8355840},  // 6.1
    };
    const int64_t macroblocksWide = (static_cast<int64_t>(width) + 15) / 16;
    const int64_t macroblocksHigh = (static_cast<int64_t>(height) + 15) / 16;
    const int64_t frame = macroblocksWide * macroblocksHigh;
    const int64_t perSecond = frame * (fps > 0 ? fps : 30);
    uint8_t chosen = levels[0].idc;
    for (const Level& level : levels) {
        chosen = level.idc;
        if (frame <= level.maxFrameMacroblocks && perSecond <= level.maxMacroblocksPerSecond) {
            break;
        }
    }
    (void)snprintf(value, sizeof(value), "42e0%02x", chosen);
    return value;
}

// Bounds mirror nativecapture.ValidVideoSize: even dimensions within the shared
// capture ceiling. Anything else is refused before the platform is asked.
constexpr int32_t kMaxDimension = 8192;

// Long enough for a person to read the chooser and pick a window, short enough
// that a dismissed or unresponsive chooser cannot leave viewers on a black
// frame. Beyond this the pre-choice picture is published rather than nothing.
//
// Lowered from 20s: PresentPicker answers 0 once the request is forwarded to
// the system UI, which is not the same thing as the chooser being on screen.
// When the system showed nothing, the request still held every frame for the
// full 20 seconds, so a share that was merely waiting looked like a dead stream.
// Eight seconds covers picking a window; anything longer is indistinguishable
// from a failure and is better spent publishing the screen.
constexpr int64_t kPickerHoldMs = 8000;

// How long the capture waits for a key frame after it starts forwarding again.
// The encoder sends one at start-up and usually after a source switch; this is
// only the ceiling for a source that does not.
constexpr int64_t kKeyFrameWaitMs = 2000;

// How many times PresentPicker may be re-asked after a refusal. PresentPicker
// is documented to need capture running, and the STARTED state that sets
// captureLive arrives before the recorder service is ready to show a chooser,
// so the first request is routinely refused with INVALID_STATE and succeeds a
// few hundred milliseconds later. This ceiling bounds the retries; the page's
// own counter only spaces them out.
constexpr int32_t kPickerPresentAttempts = 12;

// How long a platform-reported rectangle has to hold still before the encoder
// is rebuilt for its size. Dragging a window reports a new rectangle every few
// frames; rebuilding the encoder that often replaces the picture with a run of
// parameter sets, which is what a stalled share looks like. 400 ms is longer
// than a drag step and shorter than a human pause.
constexpr int64_t kRectSettleMs = 400;

// How often the pixel scan may run when the platform has not reported a
// rectangle. Each run reads one pixel in every four across the whole buffer, so
// it is a visible hitch; it exists only to recover a window the platform went
// quiet about.
constexpr int64_t kScanIntervalMs = 6000;

// Retry interval bounds for a recorder that is answering "no frame" instead of
// blocking. The minimum keeps the first frame after a gap prompt; the maximum
// caps the idle cost at ~31 attempts a second, each of which the platform also
// logs twice.
constexpr int32_t kIdlePollMinMs = 4;
constexpr int32_t kIdlePollMaxMs = 32;

// Shortest window a throughput reading is allowed to use.
//
// The page asks once a second, but the diagnostics page and the settings card
// can both ask within the same tick, and a caller that arrives 30 ms after the
// previous one would divide a handful of bytes by 30 ms and report a burst that
// never happened. Below this the previous reading is repeated instead.
constexpr int64_t kRateWindowMinMs = 300;

// How long after STARTED the page waits before presenting a chooser of its own.
// With the strategy armed the platform shows one while the capture starts, and
// the answer arrives before STARTED. Reaching STARTED with the intent still set
// therefore means the platform did not show one, and only then is a manual
// request useful. Firing immediately is what made it worse: each repeat request
// replaced the chooser the platform had just put on screen.
constexpr int64_t kPickerAutoGraceMs = 2500;

// How long a presented chooser is waited for before the share stops claiming one
// is coming. The device this was measured on launches the system picker page
// (`com.huawei.hmos.screenrecorder/SelectWindowAbility`) and that page fails to
// build — its log says "GetSessionSnapshot: Read SessionSnapshot is null" for
// every window and then "PcPickerSelectPage --> fullScreenPixelMap is
// undefined" — so PresentPicker answers 0 while no chooser ever becomes
// visible. Without this deadline the strip stayed on "awaiting choice" for the
// rest of the share, which reads exactly like the app is stuck.
//
// 30s, not 12s: the chooser does appear on this device (confirmed on screen), it
// simply takes a person a while to read the list and pick. The deadline only
// governs the *status*, never the capture, so a slow choice must not be cut off
// — the selection callback is what ends the wait.
constexpr int64_t kPickerAnswerMs = 30000;

void LogInfo(const char* message) {
    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag, "%{public}s", message);
}

void LogErr(const char* message, int32_t code) {
    OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kTag, "%{public}s code=%{public}d", message, code);
}

// ---------------------------------------------------------------------------
// Failure reporting.
//
// On-device diagnosis is the expensive part of this port: the HAP has to be
// reinstalled for every attempt, so a generic "capture failed" toast is
// expensive. Every failing step records a one-line cause here, hilog carries it
// and the ArkTS page renders it, which turns a blind retry into a readable
// number.
//
// The line is the FR-003 triple: the stage (which includes the audio candidate,
// "init/no-audio"), the platform code, and the configuration that was in force.
// A stage and a code without the configuration still leave the reader guessing,
// so the third term is not optional.
// ---------------------------------------------------------------------------
std::mutex g_diagMutex;
std::string g_lastFailure;
// Every candidate attempt of the current start, in order, with the effective one
// marked. Kept per attempt instead of overwritten: the last failure alone cannot
// say which configuration actually took effect (FR-006).
std::vector<AttemptRecord> g_attemptLog;
// The configuration of the attempt in progress, quoted by RecordFailure.
ConfigSummary g_configSummary;
// Which display the frame size was derived from (D3).
DisplayPlan g_displayPlan;
// Guards nothing on the capture thread: the callback path only touches atomics
// and the per-stream fields, so a diagnostic read can never make the encoder
// wait.

// "Started but produced nothing" and "never started" look identical on screen,
// so the platform half also tracks which of the two it is.
std::mutex g_statsMutex;
std::string g_stage = "idle";
// The three frame counters are atomic and read without the lock.
//
// NoteFrame() runs once per encoded access unit — thirty times a second — and it
// used to take g_statsMutex, the same mutex CaptureStats() takes when the page
// polls it. That made a diagnostic read on the UI thread able to make the
// encoder's output callback wait: a one-frame stall that shows up as jitter, and
// the exact opposite of what the comment on this block used to promise. Relaxed
// atomics are enough here: the counters only ever need to be individually
// correct, never consistent with each other.
std::atomic<int64_t> g_frames{0};
std::atomic<int64_t> g_startedAtMs{0};
std::atomic<int64_t> g_firstFrameMs{0};
// The content rectangle the pump is currently encoding. Written by the pump
// once per frame and read by CaptureRateStats from the page thread, so it has to
// be atomic: the alternative is a lock on the frame path, which is the one place
// this module cannot afford one.
std::atomic<int32_t> g_contentW{0};
std::atomic<int32_t> g_contentH{0};
int64_t g_attempts = 0;
// What the user picked in the system picker: "screen", "window", "app" or
// "unknown". Reported through CaptureStats so an on-device run can tell
// "the picker never appeared" apart from "the user picked the whole screen".
std::string g_selection = "none";
// How the strategy step ended: "ok", "unsupported", "invalid-state" or "failed:N".
// Kept apart from g_lastFailure because a strategy miss is not a capture failure
// when the fallback (whole-screen recording) still starts fine.
std::string g_strategy = "none";

// Frame drops, one counter per reason (FR-005). Counted once per access unit on
// the capture thread, so they are plain atomics: a wrong "no data" conclusion is
// what these exist to prevent, and making the encoder wait for a mutex to read
// them would be its own defect.
std::atomic<int64_t> g_dropBeforeAnnounce{0};
std::atomic<int64_t> g_dropWaitingKeyFrame{0};
std::atomic<int64_t> g_dropPickerHold{0};
std::atomic<int64_t> g_dropBufferOverflow{0};
std::atomic<int64_t> g_forwardedAfterTimeout{0};

// The authorisation outcome of the current start (FR-011). A cancellation and a
// failure are different conclusions, so they are stored separately.
std::atomic<int32_t> g_consentState{static_cast<int32_t>(ConsentState::Unknown)};

int64_t NowMs() {
    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<int64_t>(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
}

ConsentState CurrentConsent() {
    return static_cast<ConsentState>(g_consentState.load());
}

void SetConsent(ConsentState state) {
    g_consentState.store(static_cast<int32_t>(state));
}

void SetConfigSummary(const ConfigSummary& summary) {
    std::lock_guard<std::mutex> lock(g_diagMutex);
    g_configSummary = summary;
}

void SetDisplayPlan(const DisplayPlan& plan) {
    std::lock_guard<std::mutex> lock(g_diagMutex);
    g_displayPlan = plan;
}

// Records one candidate attempt. Only an accepted attempt is marked effective;
// the page shows the whole ladder so a fallback does not look like a first try.
void AddAttempt(const char* name, const char* stage, AttemptOutcome outcome, int32_t code) {
    AttemptRecord record;
    record.name = name != nullptr ? name : "unknown";
    record.stage = stage != nullptr ? stage : "unknown";
    record.outcome = outcome;
    record.code = code;
    record.effective = outcome == AttemptOutcome::Accepted;
    std::lock_guard<std::mutex> lock(g_diagMutex);
    g_attemptLog.push_back(record);
}

void ResetDiagnostics() {
    g_dropBeforeAnnounce.store(0);
    g_dropWaitingKeyFrame.store(0);
    g_dropPickerHold.store(0);
    g_dropBufferOverflow.store(0);
    g_forwardedAfterTimeout.store(0);
    g_consentState.store(static_cast<int32_t>(ConsentState::Unknown));
    std::lock_guard<std::mutex> lock(g_diagMutex);
    g_attemptLog.clear();
    g_configSummary = ConfigSummary();
    g_displayPlan = DisplayPlan();
}

void RecordFailure(const char* step, const char* attempt, int32_t code) {
    DiagnosticTriple triple;
    triple.stage = step;
    if (attempt != nullptr && *attempt != '\0') {
        triple.stage += "/";
        triple.stage += attempt;
    }
    triple.code = code;
    triple.codeKnown = true;
    {
        std::lock_guard<std::mutex> lock(g_diagMutex);
        triple.config = FormatConfigSummary(g_configSummary);
        g_lastFailure = FormatTriple(triple);
    }
    OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kTag, "%{public}s failed: %{public}s code=%{public}d",
                 step, attempt != nullptr ? attempt : "", code);
}

void ClearFailure() {
    std::lock_guard<std::mutex> lock(g_diagMutex);
    g_lastFailure.clear();
}

void SetStage(const char* stage) {
    std::lock_guard<std::mutex> lock(g_statsMutex);
    g_stage = stage;
}

void SetSelection(const char* selection) {
    std::lock_guard<std::mutex> lock(g_statsMutex);
    g_selection = selection;
}

// Strategy outcomes are diagnostic only. They must not reach g_lastFailure,
// otherwise the page shows an error for a capture that started successfully.
//
// The numeric code is appended for the failure outcomes. Without it the strip
// reads "popup-refused" and there is no way to tell an unsupported platform
// (ERR_UNSUPPORT, 9) from an illegal argument (ERR_INVALID_VAL, 3) — the two
// have completely different remedies, and guessing between them on a device
// costs a full rebuild and reinstall each time.
void SetStrategy(const char* outcome, int32_t code = 0) {
    char buffer[64];
    if (code == 0) {
        std::snprintf(buffer, sizeof(buffer), "%s", outcome);
    } else {
        std::snprintf(buffer, sizeof(buffer), "%s(%d)", outcome, code);
    }
    std::lock_guard<std::mutex> lock(g_statsMutex);
    g_strategy = buffer;
}

// Same, for the picker arming path, which has three steps that can each refuse
// independently: the popup flag, the picker mode and the strategy mount. A
// single "ok" could not tell which one refused, and the three have different
// remedies (platform capability, SDK constant, calling moment).
void SetStrategyCodes(const char* outcome, int32_t popup, int32_t mode, int32_t applied) {
    char buffer[72];
    std::snprintf(buffer, sizeof(buffer), "%s(%d:%d:%d)", outcome, popup, mode, applied);
    std::lock_guard<std::mutex> lock(g_statsMutex);
    g_strategy = buffer;
}

void NoteFrame() {
    // Lock-free: see the declaration of g_frames. Two threads can both observe
    // the zero and write the first-frame time; they are the codec's output
    // callback and the announce replay, they run within a few milliseconds of
    // each other, and either value answers the question being asked ("how long
    // until the first picture").
    if (g_frames.load(std::memory_order_relaxed) == 0) {
        const int64_t startedAt = g_startedAtMs.load(std::memory_order_relaxed);
        g_firstFrameMs.store(startedAt > 0 ? NowMs() - startedAt : 0, std::memory_order_relaxed);
    }
    g_frames.fetch_add(1, std::memory_order_relaxed);
}

// One access unit retained while the bridge does not know this stream's format
// yet. The bytes are copied because the platform reuses the AVBuffer as soon as
// the data callback returns.
struct BufferedUnit {
    std::vector<char> data;
    int64_t pts = 0;
    int64_t timestamp = 0;
    bool keyFrame = false;
};

struct VideoStream {
    int64_t id = 0;
    OH_AVScreenCapture* capture = nullptr;
    // Guards `capture` against the release that runs on the thread RetireStream
    // spawns: PresentPicker uses the live pointer from the UI thread, and a
    // recorder must not be released while that call is in flight.
    std::mutex captureMutex;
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
    // True when this stream wants the system source chooser, and false once the
    // chooser has been requested. wantPicker drives "ask for it"; chosen is the
    // separate answer flag the selection callback clears.
    std::atomic<bool> wantPicker{false};
    std::atomic<bool> chooserOpen{false};
    // Set by the STARTED state callback. PresentPicker is documented to work
    // only once capture is running, and asking earlier is refused, so the page
    // must not see wantPicker until this is true.
    std::atomic<bool> captureLive{false};
    // When capture became live. The page waits this long before asking for a
    // chooser of its own: with the strategy armed the platform shows one during
    // start, and a second request fired immediately after STARTED lands while
    // that first chooser is still on screen — every repeat tears it down and
    // re-opens it, which looks exactly like "the picker never appears". The
    // grace period gives the platform's own chooser time to be answered; only a
    // share that reaches STARTED with no chooser gets a manual request.
    std::atomic<int64_t> liveSinceMs{0};
    // Frames are held back while the chooser is up. The platform starts
    // recording the whole home screen first and asks afterwards, so without
    // this the viewers see the entire screen during the seconds the user
    // spends choosing. The deadline is the safety net: a chooser that never
    // answers must not leave the stream permanently black.
    std::atomic<int64_t> holdUntilMs{0};
    std::atomic<int32_t> presentAttempts{0};
    // Set once PiikVideoReady has told the bridge which codec and size this
    // stream produces. StartScreenCapture starts pushing access units before
    // StartVideo gets that far, and a frame handed over in between reaches a
    // bridge that has no format for this id yet: it retires the whole stream,
    // which the page reports as "App 未能采集所选来源". Those units are retained
    // (see pending below) rather than dropped: the IDR the encoder emits at
    // start-up lands in exactly this window.
    std::atomic<bool> announced{false};
    // The first access unit the bridge sees must be a key frame: everything
    // before it was dropped, so a P frame would reference pictures the decoder
    // never received and the viewers would stay black until the next key frame.
    std::atomic<bool> sawKeyFrame{false};
    // True once the format was announced and the retained units were replayed.
    // The transition happens under forwardMutex and on whichever thread notices
    // the announcement first: the start thread when the screen is static and no
    // further unit arrives, the callback thread otherwise.
    std::atomic<bool> replayed{false};
    // Serialises forwarding between the start thread (which replays the retained
    // units the moment the format is announced) and the data callback thread.
    // Uncontended in steady state, and the only lock the frame path takes.
    std::mutex forwardMutex;
    // True after the first unit reached the bridge. Used to decide whether the
    // cached parameter sets still belong in front of this unit.
    bool forwardedOnce = false;
    // Access units produced before PiikVideoReady told the bridge the format.
    // The encoder emits its IDR immediately after start-up, which is exactly
    // this window: dropping it is what left a static screen with nothing to
    // decode from. Bounded by both a frame and a byte ceiling (D4), and always
    // restarted from the newest key frame so the replay begins with a complete
    // reference chain.
    std::mutex pendingMutex;
    std::deque<BufferedUnit> pending;
    // Switching the recorded surface after a choice usually starts a new GOP,
    // but the encoder is not obliged to and OH_AVScreenCapture exposes no way to
    // ask for one, so the wait for a key frame is bounded. Past the deadline a
    // predicted frame is forwarded anyway: a decoder that cannot use it yet
    // still recovers at the next key frame, whereas dropping everything would
    // leave the share black for as long as that takes.
    std::atomic<int64_t> keyWaitUntilMs{0};
    // What the bridge was promised, kept for the encoder: the recorder is asked
    // for a size, but the encoder has to be told the same one explicitly.
    int32_t fps = 30;
    int32_t bitrate = 4000000;
    // The frame pump pulls raw buffers from the recorder and feeds the encoder.
    // It is a thread of its own because AcquireVideoBuffer blocks, and because
    // the encoder output callback must never run on the thread that is waiting
    // for the next frame.
    std::atomic<bool> pumpStop{false};
    std::atomic<bool> pumpStarted{false};
    std::thread pumpThread;
    // The rectangle the platform itself reports for the shared content, pushed
    // through OH_AVScreenCapture_SetCaptureContentChangedCallback (API 20).
    //
    // This is the answer to "can the window be obtained directly instead of
    // guessed from the pixels": yes. The recorder knows which window it is
    // recording — it is the component that painted the flat field around it —
    // so it reports the window's rectangle and updates it whenever the window
    // moves or resizes. Reading it costs nothing per frame, while the pixel
    // scan it replaces touches every fourth pixel of the whole buffer.
    //
    // Guarded by its own mutex rather than the stream-wide one: the callback
    // runs on the platform thread and the pump reads it 60 times a second.
    std::mutex rectMutex;
    FrameRegion platformRect;
    // Set by the callback, consumed by the pump. `seq` is bumped on every
    // update so the pump can tell "unchanged" from "changed back to the same
    // numbers", which is what makes a window dragged away and back re-encode.
    std::atomic<bool> hasPlatformRect{false};
    std::atomic<int64_t> platformRectSeq{0};
    // When the rectangle last changed. The encoder restart is deferred a little
    // so a drag does not rebuild it on every reported pixel of movement.
    std::atomic<int64_t> platformRectAtMs{0};
    // Set when the platform reports the content as hidden (minimised, moved to
    // another space). The pump keeps running so the stream can resume, but the
    // frames are not encoded while it is set.
    std::atomic<bool> contentHidden{false};
    // The display the share is on, needed by SetCaptureArea.
    uint64_t displayId = 0;
    // Set when a new platform rectangle should be pushed to the recorder as the
    // capture area. Applied from the pump thread rather than from the callback:
    // SetCaptureArea talks to the recorder service, and blocking a platform
    // callback thread on that is how a deadlock starts.
    std::atomic<bool> wantArea{false};
    // The area the recorder currently holds, so a repeated request is a no-op.
    FrameRegion areaApplied;
    bool hasAreaApplied = false;
    // The area that has been sent but whose effect has not been seen yet.
    //
    // SetCaptureArea returns long before the buffers change size, and treating a
    // return of OK as "the next frame is the window" is wrong for the handful of
    // frames in between: the crop would then cut the *old*, full-screen buffer
    // down to a rectangle described in the *new* coordinates. The pump promotes
    // a request to `areaApplied` only once it sees a buffer of that size.
    FrameRegion areaRequested;
    bool hasAreaRequested = false;
    // False once SetCaptureArea was refused. The crop path still works, so the
    // request is not retried every frame.
    bool areaRefused = false;
};

std::mutex g_mutex;
std::unordered_map<int64_t, std::shared_ptr<VideoStream>> g_streams;
// Records whose recorder is already gone. Every platform callback reaches its
// stream through the raw `userData` pointer, and OH_AVScreenCapture does not
// promise that its callbacks have returned when Release does, so freeing the
// record at that point is a use-after-free on the next callback. Keeping it
// allocated costs a few hundred bytes and makes `closing` readable, which is
// what makes those late callbacks return immediately.
std::vector<std::shared_ptr<VideoStream>> g_retired;

void RetireStream(const std::shared_ptr<VideoStream>& stream) {
    stream->closing.store(true);
    {
        // A retired record outlives its callbacks, so it must not keep a
        // multi-megabyte pre-announcement buffer alive for the rest of the
        // process.
        std::lock_guard<std::mutex> lock(stream->pendingMutex);
        stream->pending.clear();
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    g_retired.push_back(stream);
}

// Resolves the record a callback was handed. Records live in either g_streams or
// g_retired and are never freed before the process ends, so `raw` stays readable;
// the lookup tells a live stream apart from one that was already stopped.
std::shared_ptr<VideoStream> PinStream(VideoStream* raw) {
    if (raw == nullptr) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto found = g_streams.find(raw->id);
    if (found == g_streams.end() || found->second.get() != raw) {
        return nullptr;
    }
    return found->second;
}

// Stops and releases a recorder whose session ended inside a platform callback
// (EOS, error, stopped by the system). The platform must not be stopped from its
// own callback thread, so the release is handed to a short-lived thread. The
// stream is re-checked against the map there: a newer stream that reuses the id
// must never be released by an older stream's callback.
void RetireAfterCallback(const std::shared_ptr<VideoStream>& stream) {
    try {
        std::thread([stream]() {
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                auto found = g_streams.find(stream->id);
                if (found == g_streams.end() || found->second != stream) {
                    return;
                }
                g_streams.erase(found);
            }
            stream->closing.store(true);
            {
                std::lock_guard<std::mutex> guard(stream->captureMutex);
                if (stream->capture != nullptr) {
                    OH_AVScreenCapture_StopScreenCapture(stream->capture);
                    OH_AVScreenCapture_Release(stream->capture);
                    stream->capture = nullptr;
                }
            }
            RetireStream(stream);
            LogInfo("screen capture released after a platform callback");
        }).detach();
    } catch (...) {
        // A recorder that cannot be released here stays alive until the process
        // ends; the session itself has already stopped, so this is not fatal.
        LogErr("could not schedule the capture release", 0);
    }
}

bool ValidSize(int32_t width, int32_t height) {
    return width >= 2 && height >= 2 && width <= kMaxDimension && height <= kMaxDimension &&
           width % 2 == 0 && height % 2 == 0;
}

// The default display, queried once. Both the panel size and the display id
// written into the capture configuration come from this single answer, which is
// what keeps the two sources of truth from drifting apart (D3): the old code
// measured the default display and then hard-coded display 0 into the request,
// which is only equivalent on a single-display device.
struct DisplayProbe {
    bool known = false;
    uint64_t id = 0;
    int32_t width = 0;
    int32_t height = 0;
};

DisplayProbe QueryDefaultDisplay() {
    DisplayProbe probe;
    uint64_t displayId = 0;
    if (OH_NativeDisplayManager_GetDefaultDisplayId(&displayId) != DISPLAY_MANAGER_OK) {
        return probe;
    }
    NativeDisplayManager_DisplayInfo* info = nullptr;
    if (OH_NativeDisplayManager_CreateDisplayById(static_cast<uint32_t>(displayId), &info) != DISPLAY_MANAGER_OK ||
        info == nullptr) {
        return probe;
    }
    probe.width = info->width;
    probe.height = info->height;
    OH_NativeDisplayManager_DestroyDisplay(info);
    if (probe.width <= 0 || probe.height <= 0) {
        probe.width = 0;
        probe.height = 0;
        return probe;
    }
    probe.id = displayId;
    probe.known = true;
    return probe;
}

void OnError(OH_AVScreenCapture* capture, int32_t errorCode, void* userData) {
    (void)capture;
    auto* stream = static_cast<VideoStream*>(userData);
    LogErr("screen capture error", errorCode);
    if (stream == nullptr || stream->closing.load()) {
        return;
    }
    if (errorCode == kOperateNotPermitCode) {
        // The platform withdrew the session for want of authorisation. That is
        // reported as a consent outcome, not only as a runtime failure.
        SetConsent(ConsentState::Denied);
    }
    SetStage("failed");
    RecordFailure("runtime", "error-callback", errorCode);
    // Every error path retires the stream: the bridge then reports a capture
    // failure instead of showing a frozen frame. The recorder is released as
    // well, because the next share cannot get buffers while a dead session is
    // still owning the platform recorder.
    PiikCaptureEnded(stream->id);
    if (auto held = PinStream(stream)) {
        RetireAfterCallback(held);
    }
}

// The system picker reports its outcome here. This runs on the platform's
// callback thread, so it only records state; resizing is left to the encoder,
// which is configured for the panel and letterboxes a smaller window.
void OnUserSelected(OH_AVScreenCapture* capture, OH_AVScreenCapture_UserSelectionInfo* selection, void* userData) {
    // The chooser has answered (or been dismissed): either way nothing is
    // pending any more, and a stale flag would keep the page asking for a
    // chooser that is no longer open.
    if (auto* stream = static_cast<VideoStream*>(userData); stream != nullptr) {
        stream->chooserOpen.store(false);
        // The chooser that was just answered may have been the platform's own
        // start-up one, in which case no PresentPicker call ever consumed the
        // intent. Clearing it here is what stops the page from presenting a
        // second chooser a few seconds later — the repeat pop-up. A selection is
        // by definition an answer, so nothing is left to request.
        stream->wantPicker.store(false);
        // The choice has been made, so whatever the encoder produces from now on
        // is what the user asked to share.
        stream->holdUntilMs.store(0);
        // Every picture so far was dropped, so the frames that follow are a
        // fresh prediction chain: wait for the next key frame instead of
        // decoding one that references nothing the viewers have.
        //
        // Asking for one is new, and it is the whole difference between "the
        // picture comes back" and "the picture comes back in a second". This
        // used to say no API could force a key frame — true when the platform
        // recorder produced the stream, false since this module took over
        // encoding: OH_VideoEncoder accepts OH_MD_KEY_REQUEST_I_FRAME through
        // SetParameter while it runs. Without the request the only IDR available
        // is the next GOP boundary, up to a full second away, and `sawKeyFrame`
        // holds every unit until it arrives — which is exactly the "switch
        // window and it freezes" report. The bound below stays as the fallback
        // for an encoder that refuses (it rate-limits requests to the GOP
        // interval, so a request right after a natural IDR is declined).
        stream->sawKeyFrame.store(false);
        stream->keyWaitUntilMs.store(NowMs() + kKeyFrameWaitMs);
        EncoderRequestKeyFrame();
    }
    // Disarming the strategy here is not attempted: the recorder refuses
    // SetCaptureStrategy once capture is running (it answered
    // MSERR_INVALID_STATE, logged as `picker popup disarm=8`), and it is not
    // needed — switching source while running goes through
    // OnReceiveUserPrivacyAuthority with CAP_RUNNING set, which rebuilds the
    // virtual screen without asking for authorisation again.
    (void)capture;
    int32_t type = -1;
    if (selection != nullptr && OH_AVScreenCapture_GetCaptureTypeSelected(selection, &type) == AV_SCREEN_CAPTURE_ERR_OK) {
        switch (type) {
            case 0:
                SetSelection("screen");
                break;
            case 1:
                SetSelection("window");
                break;
            case 2:
                SetSelection("app");
                break;
            default:
                SetSelection("unknown");
                break;
        }
    } else {
        SetSelection("unknown");
    }
    uint64_t displayId = 0;
    if (selection != nullptr && OH_AVScreenCapture_GetDisplayIdSelected(selection, &displayId) == AV_SCREEN_CAPTURE_ERR_OK) {
        OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag, "picker selected type=%{public}d display=%{public}llu", type,
                     static_cast<unsigned long long>(displayId));
        // Kept on the stream: SetCaptureArea needs the same display id to place
        // the window rectangle, and this callback is the only place the
        // platform reports which display was chosen.
        if (auto* stream = static_cast<VideoStream*>(userData); stream != nullptr && displayId != 0) {
            stream->displayId = displayId;
        }
    } else {
        OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag, "picker selected type=%{public}d", type);
    }
}

void OnStateChange(OH_AVScreenCapture* capture, OH_AVScreenCaptureStateCode stateCode, void* userData) {
    auto* stream = static_cast<VideoStream*>(userData);
    if (stream == nullptr || stream->closing.load()) {
        return;
    }
    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag, "state change %{public}d", static_cast<int32_t>(stateCode));
    switch (stateCode) {
        case OH_SCREEN_CAPTURE_STATE_STARTED: {
            if (capture == nullptr) {
                break;
            }
            // Both are optional and only cosmetic; a failure here must not kill a
            // running capture.
            const int32_t cursor = OH_AVScreenCapture_ShowCursor(capture, true);
            const int32_t rotation = OH_AVScreenCapture_SetCanvasRotation(capture, true);
            OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag, "cursor=%{public}d rotation=%{public}d", cursor,
                         rotation);
            ClearFailure();
            // Capture is only guaranteed live from here on, which is also the
            // only moment PresentPicker is allowed to be called.
            SetConsent(ConsentState::Granted);
            stream->captureLive.store(true);
            stream->liveSinceMs.store(NowMs());
            // The strategy asks the platform to show its chooser, but on this device it
            // reported success while arming nothing, which is why the share button
            // went straight to a whole-screen preview. Presenting it here is not an
            // option either: this callback runs on a recorder thread, and a chooser
            // requested from that thread is silently dropped. So the intent is only
            // published, and the page presents it from the UI thread — after the
            // grace period in PickerPending, so it cannot fight a chooser the
            // platform is already showing.
            //
            // The arming result in strat= is deliberately left untouched: it is the
            // only record of whether the platform accepted the strategy, and this
            // used to overwrite it with "awaiting-ui", which is why the strip could
            // never show why the chooser was missing.
            if (stream->wantPicker.load()) {
                SetSelection("pending");
            }
            break;
        }
        case OH_SCREEN_CAPTURE_STATE_CANCELED:
            // The user dismissed the consent dialog. That is a terminal outcome
            // of its own, not a capture failure: it is deliberately kept out of
            // g_lastFailure (FR-011), because that field is what the page shows
            // as "the capture failed". The stage records "declined" so the
            // status strip can use its own wording, and the candidate ladder is
            // not retried — a retry would re-open the same dialog once per
            // remaining candidate (D7).
            SetConsent(ConsentState::Canceled);
            SetStage("declined");
            PiikCaptureCanceled(stream->id);
            if (auto held = PinStream(stream)) {
                RetireAfterCallback(held);
            }
            break;
        case OH_SCREEN_CAPTURE_STATE_STOPPED_BY_USER:
        case OH_SCREEN_CAPTURE_STATE_STOPPED_BY_CALL:
        case OH_SCREEN_CAPTURE_STATE_STOPPED_BY_USER_SWITCHES:
        case OH_SCREEN_CAPTURE_STATE_INTERRUPTED_BY_OTHER:
            PiikCaptureEnded(stream->id);
            if (auto held = PinStream(stream)) {
                RetireAfterCallback(held);
            }
            break;
        default:
            break;
    }
}

// Hands one access unit to the bridge. The caller holds stream->forwardMutex:
// forwarding can happen from the data-callback thread (steady state) and from the
// start thread (replaying the retained units right after the announcement), and
// the timestamp bookkeeping below is shared state.
void ForwardUnitLocked(VideoStream* stream, const char* payload, int32_t size, int64_t pts, int64_t timestamp,
                       bool keyFrame) {
    const int64_t resolved = pts > 0 ? pts : timestamp;
    if (stream->originPts < 0) {
        stream->originPts = resolved;
    }
    int64_t relative = resolved - stream->originPts;
    if (relative < 0) {
        relative = 0;
    }
    // Strictly increasing, always. The bridge validates this and ends the whole
    // share when it is violated — "encoded video timestamp is not monotonic",
    // logged as event=share-ended failed=true, 300 ms after the first picture.
    // Two ways to get a repeat: the recorder can hand back two buffers with the
    // same timestamp after a source switch, and the encoder repeats the previous
    // pts when it re-sends a frame to keep its input index alive. Both are
    // harmless to the picture and fatal to the session, so the clock is
    // normalised here, at the single place every unit passes through.
    if (stream->lastPts >= 0 && relative <= stream->lastPts) {
        relative = stream->lastPts + (stream->nominalDuration > 0 ? stream->nominalDuration : 33333);
    }
    int64_t duration = stream->lastPts >= 0 ? relative - stream->lastPts : stream->nominalDuration;
    if (duration <= 0) {
        duration = stream->nominalDuration;
    }
    stream->lastPts = relative;

    // Parameter sets are attached to a key frame, and to the very first unit
    // forwarded (which may be a predicted frame once the bounded wait expired).
    // They are cleared only after a key frame actually carried them: the cache
    // used to be re-prepended to every later unit until the next IDR, which makes
    // each of those units look like a recovery point to the decoder.
    // Parameter sets ride with every key frame, and with the very first unit
    // forwarded. This used to clear the cache after the first key frame, on the
    // theory that repeating them made later units look like recovery points.
    // That is backwards: the SDP this stream is advertised with carries no
    // sprop-parameter-sets, so a decoder is configured from what arrives in
    // band. Every subscriber that joined after the opening IDR — which is every
    // subscriber, since the chooser holds the opening IDR behind it — then had
    // an IDR it could not parse. That is "cannot play media" on the shared
    // device and "no media route" on everyone else, from one missing prefix.
    const bool attach = !stream->codecConfig.empty() && keyFrame;
    const char* data = payload;
    int32_t length = size;
    if (attach) {
        stream->scratch.clear();
        stream->scratch.append(stream->codecConfig);
        stream->scratch.append(payload, static_cast<size_t>(size));
        data = stream->scratch.data();
        length = static_cast<int32_t>(stream->scratch.size());
    }
    stream->forwardedOnce = true;
    NoteFrame();
    PiikVideo(stream->id, const_cast<char*>(data), length, relative, duration, keyFrame ? 1 : 0);
}

// Retains one unit for the window in which the bridge does not know the format
// yet. Started from the newest key frame, so whatever is replayed has a complete
// reference chain, and bounded in both frames and bytes (D4).
void RetainBeforeAnnounce(VideoStream* stream, const char* payload, int32_t size, int64_t pts, int64_t timestamp,
                          bool keyFrame) {
    int32_t evicted = 0;
    {
        std::lock_guard<std::mutex> lock(stream->pendingMutex);
        if (keyFrame) {
            // Everything before the newest key frame is unreachable from it, so
            // keeping it would only push the decodable unit out of the budget.
            stream->pending.clear();
        }
        BufferedUnit unit;
        unit.data.assign(payload, payload + size);
        unit.pts = pts;
        unit.timestamp = timestamp;
        unit.keyFrame = keyFrame;
        stream->pending.push_back(std::move(unit));

        std::vector<int64_t> sizes;
        sizes.reserve(stream->pending.size());
        for (const BufferedUnit& held : stream->pending) {
            sizes.push_back(static_cast<int64_t>(held.data.size()));
        }
        evicted = KeyBufferEvictions(sizes, kKeyBufferFrames, kKeyBufferBytes);
        for (int32_t index = 0; index < evicted; index++) {
            stream->pending.pop_front();
        }
    }
    g_dropBeforeAnnounce.fetch_add(1);
    if (evicted > 0) {
        // Reported separately: a full buffer means the announcement took longer
        // than the retained window, which is a different fault from "the encoder
        // produced nothing".
        g_dropBufferOverflow.fetch_add(evicted);
    }
}

// Replays the retained units once the format was announced. The first unit the
// bridge sees is then a key frame followed by its own prediction chain, which is
// what makes a static screen produce a decodable picture at all.
//
// The caller holds forwardMutex.
void DrainPendingLocked(VideoStream* stream) {
    std::deque<BufferedUnit> units;
    {
        std::lock_guard<std::mutex> lock(stream->pendingMutex);
        if (stream->pending.empty()) {
            return;
        }
        units.swap(stream->pending);
    }
    if (!units.front().keyFrame) {
        // Nothing decodable was retained; the bounded key-frame wait takes over.
        return;
    }
    for (BufferedUnit& unit : units) {
        if (unit.keyFrame) {
            stream->sawKeyFrame.store(true);
        }
        ForwardUnitLocked(stream, unit.data.data(), static_cast<int32_t>(unit.data.size()), unit.pts,
                          unit.timestamp, unit.keyFrame);
    }
}

// Performs the replay exactly once, on whichever thread notices the announced
// format first. Without the start thread doing this, a static screen would never
// replay: the encoder stops producing units, so no callback would arrive to
// trigger it, and the retained key frame would sit in the buffer forever.
void MaybeReplay(VideoStream* stream) {
    std::lock_guard<std::mutex> lock(stream->forwardMutex);
    if (!stream->announced.load() || stream->replayed.load()) {
        return;
    }
    stream->replayed.store(true);
    DrainPendingLocked(stream);
}

// ---------------------------------------------------------------------------
// Access-unit publishing
//
// Two producers funnel through here: the recorder's own data callback (kept even
// though this device refuses OH_ENCODED_STREAM, because the contract is not
// device-specific) and the local H.264 encoder's output callback. The gating —
// picker hold, announce window, key-frame wait — belongs to the stream, not to
// whoever produced the unit, so it lives in one place.
// ---------------------------------------------------------------------------
void PublishAccessUnit(VideoStream* stream, const char* payload, int32_t size, int64_t pts, int64_t timestamp,
                       bool keyFrame) {
    if (stream == nullptr || payload == nullptr || size <= 0 || stream->closing.load()) {
        return;
    }
    // While the chooser is up the recorder still describes the whole home
    // screen: it records first and asks afterwards. Dropping those pictures
    // keeps the pre-choice view off the wire. The deadline is the safety net so
    // a chooser that never answers cannot leave viewers black.
    const int64_t holdUntil = stream->holdUntilMs.load();
    const bool holding = holdUntil > 0 && NowMs() < holdUntil;
    // The format was announced: replay whatever was retained before that, so the
    // bridge's first unit is the key frame produced at start-up (D4).
    if (stream->announced.load() && !stream->replayed.load()) {
        MaybeReplay(stream);
    }
    const int64_t deadline = stream->keyWaitUntilMs.load();
    FrameGate gate;
    gate.holdingForPicker = holding;
    gate.announced = stream->announced.load();
    gate.sawKeyFrame = stream->sawKeyFrame.load();
    gate.keyWindowExpired = deadline > 0 && NowMs() >= deadline;
    const FrameAction action = DecideFrameAction(gate, keyFrame);
    switch (action) {
        case FrameAction::DropPickerHold:
            g_dropPickerHold.fetch_add(1);
            return;
        case FrameAction::BufferBeforeAnnounce:
            RetainBeforeAnnounce(stream, payload, size, pts, timestamp, keyFrame);
            return;
        case FrameAction::DropWaitingKeyFrame:
            g_dropWaitingKeyFrame.fetch_add(1);
            return;
        case FrameAction::ForwardAfterTimeout:
            stream->sawKeyFrame.store(true);
            g_forwardedAfterTimeout.fetch_add(1);
            break;
        case FrameAction::Forward:
        default:
            if (keyFrame) {
                stream->sawKeyFrame.store(true);
            }
            break;
    }
    std::lock_guard<std::mutex> lock(stream->forwardMutex);
    if (keyFrame) {
        // One line per stream: what the encoder's own SPS says, next to what was
        // announced. A mismatch here is the difference between a decoder that
        // initialises and one that gives up.
        static std::atomic<int32_t> logged{0};
        if (logged.fetch_add(1) < 1) {
            char line[96];
            (void)snprintf(line, sizeof(line), "first idr sps=%s keys=%lld", EncoderProfileLevelId(),
                           static_cast<long long>(EncoderKeyFrames()));
            LogInfo(line);
        }
    }
    ForwardUnitLocked(stream, payload, size, pts, timestamp, keyFrame);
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
    // The picker hold is applied afterwards on purpose: SPS/PPS are not
    // pictures, and dropping them would leave the first frame after the choice
    // without the sets its decoder needs.
    if ((attr.flags & AVCODEC_BUFFER_FLAGS_CODEC_DATA) != 0) {
        stream->codecConfig.assign(payload, static_cast<size_t>(attr.size));
        return;
    }
    if ((attr.flags & AVCODEC_BUFFER_FLAGS_EOS) != 0) {
        // The source ended: report it and release the recorder, otherwise the
        // platform session keeps the screen-recording indicator alive and the
        // next share cannot start a recorder of its own.
        PiikCaptureEnded(stream->id);
        if (auto held = PinStream(stream)) {
            RetireAfterCallback(held);
        }
        return;
    }
    PublishAccessUnit(stream, payload, attr.size, attr.pts, timestamp,
                      (attr.flags & AVCODEC_BUFFER_FLAGS_SYNC_FRAME) != 0);
}

// ---------------------------------------------------------------------------
// Local encoder plumbing
//
// The recorder hands back raw RGBA on this device, so the H.264 the bridge
// expects is produced here. The encoder's output is fed into the same publishing
// path the recorder's encoded-stream callback used to feed, which keeps every
// existing guarantee (parameter-set caching, announce window, picker hold) in
// force without duplicating it.
// ---------------------------------------------------------------------------
void OnEncodedConfig(void* ctx, const uint8_t* data, int32_t size) {
    auto* stream = static_cast<VideoStream*>(ctx);
    if (stream == nullptr || data == nullptr || size <= 0 || stream->closing.load()) {
        return;
    }
    stream->codecConfig.assign(reinterpret_cast<const char*>(data), static_cast<size_t>(size));
}

void OnEncodedUnit(void* ctx, const uint8_t* data, int32_t size, int64_t ptsUs, bool keyFrame) {
    auto* stream = static_cast<VideoStream*>(ctx);
    if (stream == nullptr || data == nullptr || size <= 0) {
        return;
    }
    PublishAccessUnit(stream, reinterpret_cast<const char*>(data), size, ptsUs, ptsUs, keyFrame);
}

// The rectangle of the capture buffer that holds the shared content.
//
// AcquireVideoBuffer reports it, and it is the difference between a window that
// fills the viewer and a window floating in black: a surface share reports the
// whole buffer, a window share reports the window. The rectangle is even-aligned
// because chroma is subsampled — an odd origin shifts the whole picture by half a
// chroma sample, which decodes as a colour fringe on every edge.
FrameRegion ContentRegion(const OH_Rect& region, int32_t width, int32_t height) {
    const bool usable = region.width >= 16 && region.height >= 16 && region.x >= 0 && region.y >= 0 &&
                        region.x + region.width <= width && region.y + region.height <= height;
    if (!usable) {
        return FrameRegion{0, 0, width, height};
    }
    FrameRegion out;
    out.x = region.x - (region.x % 2);
    out.y = region.y - (region.y % 2);
    out.width = EvenFloor(region.width);
    out.height = EvenFloor(region.height);
    if (out.x + out.width > width) {
        out.width = EvenFloor(width - out.x);
    }
    if (out.y + out.height > height) {
        out.height = EvenFloor(height - out.y);
    }
    return out;
}

// EncoderSizeChanged decides whether a new content size is worth tearing the
// encoder down for.
//
// Dragging a window changes the reported rectangle by a pixel or two per frame,
// and restarting the encoder that often would leave the viewer with a stream of
// parameter sets and no picture. Only a real resize (more than 2%, or more than
// 32 pixels) is acted on, and the comparison is against the size the encoder was
// started with rather than the previous frame's.
bool EncoderSizeChanged(int32_t currentWidth, int32_t currentHeight, int32_t newWidth, int32_t newHeight) {
    if (currentWidth <= 0 || currentHeight <= 0) {
        return true;
    }
    const int32_t dw = newWidth > currentWidth ? newWidth - currentWidth : currentWidth - newWidth;
    const int32_t dh = newHeight > currentHeight ? newHeight - currentHeight : currentHeight - newHeight;
    return dw > (currentWidth / 50 + 32) || dh > (currentHeight / 50 + 32);
}

// Defined further down, next to the content-changed callback that is its only
// other caller. Declared here because the pump runs first in file order.
bool ApplyCaptureArea(VideoStream* stream, const FrameRegion& rect);

// Pulls raw frames out of the recorder and feeds the encoder. Runs on its own
// thread: AcquireVideoBuffer blocks until a frame is ready, and the encoder's
// output callback must not be able to run on the thread that is waiting for the
// next frame (it would deadlock the two against each other under load).
void PumpFrames(std::shared_ptr<VideoStream> stream) {
    int32_t encWidth = 0;
    int32_t encHeight = 0;
    // The plane layout is logged once per pump: it is the same for every buffer
    // of a session, and a per-frame line would cost more than the conversion.
    bool layoutLogged = false;
    int64_t pulled = 0;
    int64_t refused = 0;
    int64_t pushedOk = 0;
    int64_t noEncoder = 0;
    int64_t lastReport = NowMs();
    int64_t lastBlocked = 0;
    // When the pixel scan last ran. Only consulted when the platform is not
    // reporting a rectangle; see kScanIntervalMs.
    int64_t lastScanMs = 0;
    // The last buffer and content rectangle seen, so the periodic line can
    // report them without a per-frame log. The once-per-pump layout line is
    // rotated out of hilog within seconds, and these are the numbers that
    // answer "why is the viewer showing a window in a black field".
    int32_t lastBufferWidth = 0;
    int32_t lastBufferHeight = 0;
    FrameRegion lastContent;
    // Detecting the content rectangle reads the frame, so it runs on a schedule
    // rather than per frame: a window moves rarely, and the encoder is only
    // restarted when the size really changed.
    int32_t contentDetectLeft = 1;
    bool contentLogged = false;
    // The rectangle the last detection found, kept between detections.
    //
    // Detection reads the pixels, which is far too expensive to do per frame at
    // 30fps. The result therefore has to be remembered: recomputing `content`
    // from the recorder's rectangle on every frame means the one frame that was
    // detected is encoded at the window's size and the next thirty are encoded
    // at the buffer's, which restarts the encoder twice a second and shows up as
    // the picture flashing between two sizes.
    FrameRegion detectedContent;
    bool hasDetectedContent = false;
    // Pacing state for the encoder feed. See the pace check below.
    int64_t lastPacedTs = -1;
    int64_t pacedOut = 0;
    // Retry interval while the recorder has nothing to give. Starts at the
    // fast value so the first frame after a quiet spell is not late, and
    // doubles up to kIdlePollMaxMs while the waits keep failing.
    int32_t idlePollMs = kIdlePollMinMs;
    while (!stream->pumpStop.load() && !stream->closing.load()) {
        OH_AVScreenCapture* capture = nullptr;
        {
            std::lock_guard<std::mutex> guard(stream->captureMutex);
            capture = stream->capture;
        }
        if (capture == nullptr) {
            break;
        }
        int32_t fence = -1;
        int64_t ts = 0;
        OH_Rect region;
        std::memset(&region, 0, sizeof(region));
        OH_NativeBuffer* buffer = OH_AVScreenCapture_AcquireVideoBuffer(capture, &fence, &ts, &region);
        if (buffer == nullptr) {
            // The recorder blocks in this call until a frame exists, and with the
            // chooser still up there may be none for a long time. Reporting the
            // wait is what separates "the pump is stuck before the first frame"
            // from "the encoder is refusing everything" — both showed up as
            // frames=0 on the strip.
            const int64_t now = NowMs();
            if (now - lastBlocked >= 5000) {
                lastBlocked = now;
                OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag, "pump waiting for a frame pulled=%{public}lld",
                             static_cast<long long>(pulled));
            }
            // No frame ready. Back off instead of retrying at a fixed 4 ms.
            //
            // The recorder does not always block in the call above: while the
            // chooser is up, and for a while after a source switch, it answers
            // "no" immediately. A fixed 4 ms retry then drives 250 round trips a
            // second, and this platform logs two error lines for every one of
            // them — measured at roughly 500 hilog writes per second on the
            // device, from a capture that is producing nothing. Doubling the
            // interval caps that at ~31 attempts a second and costs at most
            // kIdlePollMaxMs of first-frame latency, because the interval resets
            // as soon as a frame does arrive.
            const int32_t waitMs = idlePollMs;
            if (idlePollMs < kIdlePollMaxMs) {
                idlePollMs *= 2;
                if (idlePollMs > kIdlePollMaxMs) {
                    idlePollMs = kIdlePollMaxMs;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(waitMs));
            continue;
        }
        // Frames are arriving again, so the next gap is worth polling fast.
        idlePollMs = kIdlePollMinMs;
        OH_NativeBuffer_Config config;
        std::memset(&config, 0, sizeof(config));
        OH_NativeBuffer_GetConfig(buffer, &config);
        OH_NativeBuffer_Planes planes;
        std::memset(&planes, 0, sizeof(planes));
        void* address = nullptr;
        bool mapped = OH_NativeBuffer_MapPlanes(buffer, &address, &planes) == 0 && address != nullptr;
        if (!mapped) {
            if (OH_NativeBuffer_Map(buffer, &address) != 0 || address == nullptr) {
                OH_AVScreenCapture_ReleaseVideoBuffer(capture);
                std::this_thread::sleep_for(std::chrono::milliseconds(4));
                continue;
            }
            planes.planeCount = 0;
        }
        const int32_t width = config.width;
        const int32_t height = config.height;
        // What the recorder actually handed over, once per pump: the pixel
        // format, the stride and the plane offsets are the three numbers that
        // turn a correct conversion into a field of blocks, and none of them is
        // visible from any counter on the status strip.
        if (!layoutLogged) {
            layoutLogged = true;
            OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag,
                         "frame layout format=%{public}d stride=%{public}d planes=%{public}u size=%{public}dx%{public}d "
                         "p0=off:%{public}llu,row:%{public}u p1=off:%{public}llu,row:%{public}u",
                         config.format, config.stride, planes.planeCount, width, height,
                         static_cast<unsigned long long>(planes.planes[0].offset),
                         static_cast<unsigned>(planes.planes[0].rowStride),
                         static_cast<unsigned long long>(planes.planes[1].offset),
                         static_cast<unsigned>(planes.planes[1].rowStride));
        }
        if (width >= 2 && height >= 2) {
            const uint8_t* raw = static_cast<const uint8_t*>(address);
            // MapPlanes addresses the buffer, not the picture: every plane offset
            // is relative to this pointer and ignoring it shifts the whole frame
            // by the offset amount.
            const size_t baseOffset = planes.planeCount >= 1 ? static_cast<size_t>(planes.planes[0].offset) : 0;
            const uint8_t* plane0 = raw + baseOffset;
            const int32_t format = config.format;
            const bool semiPlanar = format == NATIVEBUFFER_PIXEL_FMT_YCBCR_420_SP ||
                                    format == NATIVEBUFFER_PIXEL_FMT_YCRCB_420_SP;
            // The part of the buffer that is really the shared content.
            //
            // The recorder's own rectangle is tried first because it is free, but
            // on this device it answers the whole buffer for a window share, so it
            // is only trusted when it is actually smaller than the buffer.
            // Otherwise the content is found by looking at the pixels: a window
            // share paints one flat colour around the window, and that rectangle
            // is what has to be encoded for the window to fill the viewer instead
            // of floating in a black field.
            FrameRegion content = ContentRegion(region, width, height);
            const bool regionIsWhole =
                content.x == 0 && content.y == 0 && content.width >= width && content.height >= height;
            // Was an area sent whose effect has now shown up in the buffer size?
            //
            // The promotion is what makes area mode trustworthy: SetCaptureArea
            // returns OK before the frames change, so the promise is only
            // believed once a buffer actually arrives at the requested size.
            if (stream->hasAreaRequested) {
                const int32_t dw = width > stream->areaRequested.width ? width - stream->areaRequested.width
                                                                      : stream->areaRequested.width - width;
                const int32_t dh = height > stream->areaRequested.height ? height - stream->areaRequested.height
                                                                         : stream->areaRequested.height - height;
                if (dw <= 2 && dh <= 2) {
                    stream->areaApplied = stream->areaRequested;
                    stream->hasAreaApplied = true;
                    stream->hasAreaRequested = false;
                    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag,
                                 "capture area live at %{public}dx%{public}d", width, height);
                }
            }
            // Is the recorder already delivering nothing but the window?
            //
            // After the area takes effect the buffers themselves are the window,
            // so the whole buffer *is* the picture and the reported rectangle is
            // no longer something to cut to. This is confirmed from the buffer
            // size rather than from the fact that the call returned OK: a
            // recorder that accepts the area and keeps sending the full screen
            // would otherwise leave the window floating in black again, with the
            // crop that used to handle it switched off.
            bool areaMode = false;
            if (stream->hasAreaApplied) {
                const int32_t dw = width > stream->areaApplied.width ? width - stream->areaApplied.width
                                                                    : stream->areaApplied.width - width;
                const int32_t dh = height > stream->areaApplied.height ? height - stream->areaApplied.height
                                                                       : stream->areaApplied.height - height;
                areaMode = dw <= 2 && dh <= 2;
                if (!areaMode) {
                    // The buffers no longer match the area that was applied, so
                    // the recorder has dropped back to full-screen: a rotation, a
                    // resolution change, or a share target switch. The old area is
                    // meaningless now, and keeping it would fail the bounds check
                    // below on every frame (the reported rectangle is in screen
                    // coordinates, the buffer is smaller) — which is exactly how a
                    // window that moves after the device rotates stops being
                    // captured at all. Falling back to the crop path and re-arming
                    // the request is what recovers.
                    stream->hasAreaApplied = false;
                    stream->wantArea.store(true);
                    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag,
                                 "capture area dropped by the recorder; back to cropping at %{public}dx%{public}d",
                                 width, height);
                }
            }
            // Direct answer first: the platform pushed the shared window's
            // rectangle through OnContentChanged. This is exact and free, so it
            // outranks both the recorder's own rectangle (which reports the whole
            // buffer for a window share on this device) and the pixel scan.
            bool havePlatform = false;
            FrameRegion platformRect;
            {
                std::lock_guard<std::mutex> guard(stream->rectMutex);
                if (stream->hasPlatformRect.load()) {
                    platformRect = stream->platformRect;
                    havePlatform = true;
                }
            }
            // A rectangle reported for a buffer of another size is stale; the
            // recorder answers a new geometry when the share target changes.
            //
            // Skipped in area mode on purpose: there the buffer is the window
            // while the reported rectangle stays in screen coordinates, so every
            // window that is not at the origin would look like an overflow and be
            // discarded — and discarding it is what stops a moved window from
            // ever being handed to the recorder again.
            if (havePlatform && !areaMode && (platformRect.x + platformRect.width > width ||
                                              platformRect.y + platformRect.height > height)) {
                havePlatform = false;
            }
            // Hand a new rectangle to the recorder, so that from the next buffer
            // on the frames arrive already cropped. Driven here rather than from
            // the callback for two reasons: SetCaptureArea talks to the recorder
            // service and must not block a platform callback thread, and the
            // apply is deferred past the settle window so a drag produces one
            // update instead of dozens.
            //
            // A rectangle of the buffer's own size is not sent: that is what the
            // recorder already produces, and asking for it would only bump the
            // pending request and keep the promotion above from ever settling.
            const bool sameAsArea = stream->hasAreaApplied && stream->areaApplied.x == platformRect.x &&
                                    stream->areaApplied.y == platformRect.y &&
                                    stream->areaApplied.width == platformRect.width &&
                                    stream->areaApplied.height == platformRect.height;
            if (havePlatform && !sameAsArea && stream->wantArea.load() &&
                NowMs() - stream->platformRectAtMs.load() >= kRectSettleMs) {
                stream->wantArea.store(false);
                if (ApplyCaptureArea(stream.get(), platformRect)) {
                    stream->areaRequested = platformRect;
                    stream->hasAreaRequested = true;
                }
            }
            if (areaMode) {
                // The recorder cropped for us: no cut, no scan, no copy of the
                // rest of the screen. This is the cheap path the whole
                // SetCaptureArea plumbing exists to reach.
                content = FrameRegion{0, 0, width, height};
                contentDetectLeft = 0;
                if (!contentLogged) {
                    contentLogged = true;
                    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag,
                                 "content is the capture area %{public}dx%{public}d (no crop)", width, height);
                }
            } else if (havePlatform) {
                content = platformRect;
                // The scan is armed but not needed: keep it in reserve for the
                // case where the platform goes quiet while the rectangle clearly
                // stops matching the picture.
                contentDetectLeft = 0;
                if (!contentLogged) {
                    contentLogged = true;
                    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag,
                                 "content from platform %{public}dx%{public}d@%{public}d,%{public}d of "
                                 "%{public}dx%{public}d",
                                 platformRect.width, platformRect.height, platformRect.x, platformRect.y,
                                 width, height);
                }
            } else if (regionIsWhole && contentDetectLeft > 0) {
                contentDetectLeft--;
                const int32_t sampleOffset = semiPlanar ? 0 : 1;
                const int32_t rowStride = planes.planes[0].rowStride > 0
                                              ? static_cast<int32_t>(planes.planes[0].rowStride)
                                              : (config.stride > 0 ? config.stride : width * 4);
                const int32_t pixelStep = semiPlanar ? 1 : 4;
                const ContentBox box =
                    DetectContentBox(plane0, rowStride, width, height, pixelStep, sampleOffset, 4, 8);
                if (box.found) {
                    detectedContent = FrameRegion{box.x, box.y, box.width, box.height};
                    hasDetectedContent = true;
                    if (!contentLogged) {
                        contentLogged = true;
                        OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag,
                                     "content detected %{public}dx%{public}d@%{public}d,%{public}d of "
                                     "%{public}dx%{public}d",
                                     box.width, box.height, box.x, box.y, width, height);
                    }
                } else {
                    // A uniform frame means the window filled the screen. The
                    // remembered rectangle is kept rather than discarded: the
                    // scan samples every fourth pixel, and a frame that happens
                    // to be mid-animation — a video playing inside the window,
                    // a scroll — can defeat it. Clearing here is what made the
                    // picture flash between "window" and "whole screen" every
                    // time the scan ran, with an encoder restart each way.
                    //
                    // A rectangle that is genuinely gone is caught by the
                    // platform's CONTENT_UNAVAILABLE event, by the bounds check
                    // below, and by the age limit.
                }
            }
            // The remembered rectangle is what every frame between detections is
            // cut to. It is only valid for a buffer of the same size and layout:
            // the recorder answers a new geometry when the share target changes,
            // and a stale rectangle would read past the end of the new buffer.
            if (hasDetectedContent &&
                (detectedContent.x + detectedContent.width > width ||
                 detectedContent.y + detectedContent.height > height)) {
                hasDetectedContent = false;
            }
            if (areaMode) {
                // The buffer is already the window. A remembered rectangle from
                // before the area was applied describes the *old* buffer and
                // would cut a window-sized frame down to a corner of itself.
                hasDetectedContent = false;
            } else if (havePlatform) {
                // The platform's own rectangle already won; a guess must not
                // replace it.
            } else if (!regionIsWhole) {
                // The recorder named a real rectangle, which outranks a guess
                // made from the pixels.
                hasDetectedContent = false;
            } else if (hasDetectedContent) {
                content = detectedContent;
            }
            lastBufferWidth = width;
            lastBufferHeight = height;
            lastContent = content;
            // Published for the rate reading. Relaxed is enough: each value is
            // independently meaningful, and a frame that lands between the two
            // stores would only make one reading report a one-pixel mix.
            g_contentW.store(content.width, std::memory_order_relaxed);
            g_contentH.store(content.height, std::memory_order_relaxed);
            // The recorded surface changes size when the user picks a window, so
            // the encoder is restarted for the new size instead of being fed a
            // mismatched buffer that it would reject.
            //
            // While the platform is reporting a moving window, its rectangle
            // changes every few frames. Restarting the encoder that often leaves
            // the viewer with a stream of parameter sets and no picture — the
            // "drag the window and it stutters" report. The restart is therefore
            // held back until the rectangle has been stable for a moment, while
            // the crop itself follows the rectangle immediately: cropping to a
            // slightly newer rectangle than the encoder was built for is safe
            // (it is converted at the planned size), whereas rebuilding the
            // encoder per frame is what stalls.
            bool settling = false;
            if (havePlatform) {
                const int64_t sinceChange = NowMs() - stream->platformRectAtMs.load();
                settling = sinceChange >= 0 && sinceChange < kRectSettleMs;
            }
            if (!settling && EncoderSizeChanged(encWidth, encHeight, content.width, content.height)) {
                if (EncoderRunning()) {
                    EncoderStop();
                }
                EncoderSink sink;
                sink.ctx = stream.get();
                sink.onConfig = OnEncodedConfig;
                sink.onUnit = OnEncodedUnit;
                // Planned from the content, not from the buffer: a 700x400 window
                // on a 3120x1754 panel needs neither 1560x876 of encoder input
                // nor the bitrate that would buy, and encoding it at its own size
                // is what makes the picture sharp instead of merely present.
                const EncodePlan plan = ChooseEncodePlan(content.width, content.height, stream->fps,
                                                        stream->bitrate, true);
                const int32_t rc = EncoderStart(plan, width, height, sink);
                OH_LOG_Print(LOG_APP, rc == 0 ? LOG_INFO : LOG_ERROR, kLogDomain, kTag,
                             "encoder %{public}dx%{public}d rc=%{public}d stage=%{public}s content=%{public}dx%{public}d",
                             plan.width, plan.height, rc, EncoderStage(), content.width, content.height);
                if (rc == 0) {
                    encWidth = content.width;
                    encHeight = content.height;
                }
            }
            if (EncoderRunning() && !stream->contentHidden.load()) {
                // Pace the feed to the encoder's planned frame rate, and do it
                // *before* the conversion.
                //
                // The recorder delivers on the panel's refresh: 60 Hz, 120 on
                // the tablets that have one. The encoder is planned for at most
                // 30 fps and its input queue holds one frame, so every frame in
                // excess of the plan used to be converted in full — a 21 MB RGBA
                // read plus a 2.3 MB NV12 write — and then dropped unread the
                // moment the next one arrived. That is half the pump's CPU and
                // half its memory bandwidth spent on pictures nobody sees, on
                // the same core that has to keep the encoder fed: it shows up as
                // a hot device and as jitter in the frames that *are* sent.
                //
                // A skipped frame costs an unmap and a release, which have to
                // happen anyway.
                //
                // Four fifths of the interval, not all of it. At an exact 2:1
                // ratio a full-interval test compares 33.333 ms against
                // 33.333 ms, and whether the second frame of each pair survives
                // then depends on sub-millisecond jitter — the rate oscillates
                // between 20 and 30 fps. The slack makes the pattern
                // deterministic while still holding a 120 Hz source to the plan.
                // A recorder that reports no timestamp (ts stuck at 0) fails the
                // `ts > lastPacedTs` test and is fed at full rate, which is the
                // old behaviour rather than a stalled stream.
                const int64_t frameIntervalNs = EncoderFrameIntervalUs() * 1000;
                const bool tooSoon = lastPacedTs >= 0 && ts > lastPacedTs &&
                                     (ts - lastPacedTs) < frameIntervalNs / 5 * 4;
                if (tooSoon) {
                    ++pacedOut;
                } else {
                    lastPacedTs = ts;
                    // The recorder reports nanoseconds; the bridge and the
                    // stream's own duration arithmetic are in microseconds.
                    const int64_t ptsUs = ts / 1000;
                    int32_t pushed = 0;
                    const bool planarYuv = format == NATIVEBUFFER_PIXEL_FMT_YCBCR_420_P ||
                                           format == NATIVEBUFFER_PIXEL_FMT_YCRCB_420_P;
                    if (planarYuv) {
                        // Three separate planes. Nothing on this device produces
                        // one (the recorder is asked for SURFACE_RGBA), and
                        // reading the U plane as if it were interleaved UV would
                        // put noise on the wire, so the frame is refused and
                        // named instead.
                        pushed = -1;
                        OH_LOG_Print(LOG_APP, LOG_WARN, kLogDomain, kTag,
                                     "planar yuv not converted format=%{public}d", format);
                    } else if (semiPlanar && planes.planeCount >= 2) {
                        const uint8_t* uvPlane = raw + static_cast<size_t>(planes.planes[1].offset);
                        const int32_t yStride = planes.planes[0].rowStride > 0
                                                    ? static_cast<int32_t>(planes.planes[0].rowStride)
                                                    : (config.stride > 0 ? config.stride : width);
                        const int32_t uvStride = planes.planes[1].rowStride > 0
                                                     ? static_cast<int32_t>(planes.planes[1].rowStride)
                                                     : yStride;
                        pushed = EncoderPushNv12(plane0, yStride, uvPlane, uvStride, content,
                                                 format == NATIVEBUFFER_PIXEL_FMT_YCRCB_420_SP, ptsUs);
                    } else if (semiPlanar) {
                        // One contiguous NV12 plane: the chroma rows follow the
                        // luma rows at the same stride. Mapping without plane
                        // info lands here, and treating it as RGBA would read Y
                        // as red.
                        const int32_t yStride = config.stride > 0 ? config.stride : width;
                        pushed = EncoderPushNv12(plane0, yStride,
                                                 plane0 + static_cast<size_t>(yStride) * height, yStride,
                                                 content, format == NATIVEBUFFER_PIXEL_FMT_YCRCB_420_SP,
                                                 ptsUs);
                    } else {
                        const int32_t strideBytes = config.stride > 0 ? config.stride : width * 4;
                        pushed = EncoderPushRgba(plane0, strideBytes, content, ptsUs);
                    }
                    if (pushed != 0) {
                        ++refused;
                    } else {
                        ++pushedOk;
                    }
                }
            } else {
                ++noEncoder;
            }
            ++pulled;
            // Periodic, not per frame: the pump runs at 60fps and a per-frame log
            // would both flood hilog and cost more than the encode. Four numbers
            // are enough to tell "no frames reached the encoder" from "the
            // encoder accepted them but produced nothing", which the status strip
            // cannot distinguish because it only counts published units.
            const int64_t now = NowMs();
            if (now - lastReport >= 2000) {
                lastReport = now;
                // The pixel scan is a fallback now, not the main path. When the
                // platform reports the rectangle there is nothing to search for;
                // when it does not, the search is re-armed at a fraction of the
                // old rate, because each run reads every fourth pixel of the
                // whole buffer and doing it every two seconds was a visible
                // periodic stutter. Six seconds still recovers a window the
                // platform went quiet about.
                if (havePlatform) {
                    contentDetectLeft = 0;
                } else if (contentDetectLeft <= 0 && now - lastScanMs >= kScanIntervalMs) {
                    contentDetectLeft = 1;
                    lastScanMs = now;
                }
                OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag,
                             "pump pulled=%{public}lld pushed=%{public}lld refused=%{public}lld noenc=%{public}lld "
                             "paced=%{public}lld enc=%{public}lld out=%{public}lld stage=%{public}s "
                             "buffer=%{public}dx%{public}d content=%{public}dx%{public}d@%{public}d,%{public}d "
                             "src=%{public}s encode=%{public}dx%{public}d@%{public}lldus "
                             "keys=%{public}lld/%{public}lld rate=%{public}lld",
                             static_cast<long long>(pulled), static_cast<long long>(pushedOk),
                             static_cast<long long>(refused), static_cast<long long>(noEncoder),
                             static_cast<long long>(pacedOut), static_cast<long long>(EncoderFrames()),
                             static_cast<long long>(EncoderOutputs()), EncoderStage(), lastBufferWidth,
                             lastBufferHeight, lastContent.width, lastContent.height, lastContent.x,
                             lastContent.y, havePlatform ? "platform" : (hasDetectedContent ? "pixels" : "none"),
                             EncoderWidth(), EncoderHeight(),
                             static_cast<long long>(EncoderFrameIntervalUs()),
                             static_cast<long long>(EncoderKeyFramesGranted()),
                             static_cast<long long>(EncoderKeyRequests()),
                             static_cast<long long>(EncoderBitrateApplied()));
            }
        }
        OH_NativeBuffer_Unmap(buffer);
        OH_AVScreenCapture_ReleaseVideoBuffer(capture);
    }
    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag,
                 "pump exit pulled=%{public}lld refused=%{public}lld encoded=%{public}lld stage=%{public}s",
                 static_cast<long long>(pulled), static_cast<long long>(refused),
                 static_cast<long long>(EncoderFrames()), EncoderStage());
}

void StopPump(VideoStream* stream) {
    if (stream == nullptr) {
        return;
    }
    stream->pumpStop.store(true);
    if (!stream->pumpThread.joinable()) {
        EncoderStop();
        return;
    }
    if (stream->pumpThread.get_id() == std::this_thread::get_id()) {
        // Never join self: the pump can end here through a recorder callback.
        stream->pumpThread.detach();
    } else {
        stream->pumpThread.join();
    }
    EncoderStop();
}

void StartPump(const std::shared_ptr<VideoStream>& stream) {
    if (stream == nullptr) {
        return;
    }
    if (stream->pumpStarted.exchange(true)) {
        return;
    }
    stream->pumpStop.store(false);
    stream->pumpThread = std::thread(PumpFrames, stream);
}

// ---------------------------------------------------------------------------
// Audio configuration attempts.
//
// The video path needs no audio at all: commentary is captured by
// audio_capture.cpp and system audio is not advertised. A platform recorder that
// is not asked for audio still has to be given *some* configuration, and the
// encoded-stream mode is the strictest one, so the configuration is narrowed to
// "legal enumerations with the microphone explicitly off" and only widened when
// the platform refuses.
//
// The order lives in capture_plan.cpp (D2) and is not repeated here. It used to
// start from {OH_SOURCE_INVALID, OH_SOURCE_INVALID} on the claim that invalid
// enumerations mean "do not capture this source". The SDK header only documents
// that value as "Invalid audio source", and the on-device probe in this
// repository found the opposite: Init validates the audio block and needs legal
// enumerations, which is why the probe writes OH_MIC + OH_ALL_PLAYBACK while
// capturing no audio. Starting from the unproven configuration meant up to three
// create/init/release rounds before reaching the proven one, with every refusal
// overwriting the single diagnostic line.
// ---------------------------------------------------------------------------
OH_AudioCaptureSourceType ToPlatformSource(AudioSource source) {
    switch (source) {
        case AudioSource::Mic:
            return OH_MIC;
        case AudioSource::AllPlayback:
            return OH_ALL_PLAYBACK;
        case AudioSource::Invalid:
        default:
            return OH_SOURCE_INVALID;
    }
}

// The pure unit stores the platform code as a plain int; this keeps the two from
// drifting if the SDK ever renumbers its error enum.
static_assert(static_cast<int32_t>(AV_SCREEN_CAPTURE_ERR_OPERATE_NOT_PERMIT) == kOperateNotPermitCode,
              "kOperateNotPermitCode no longer matches the platform error enum");

// The recorder decides whether a chooser may appear from the capture mode as
// well as from the strategy: OH_CAPTURE_SPECIFIED_SCREEN marks the session as
// having a selectable source, OH_CAPTURE_HOME_SCREEN marks it as "this screen,
// nothing to choose". The second flag is exactly why a share could start with
// no chooser at all even when the picker strategy reported success — with the
// home-screen mode the service treats the source as already settled.
//
// So the mode follows the intent: asking for a chooser means the source is
// selectable, and the default screen is passed as the preselection. With the
// picker disabled nothing changes — the home-screen mode is kept, because that
// is the configuration the plain whole-screen share was verified with.
// Always the home screen, even when a chooser is wanted.
//
// SPECIFIED_SCREEN reads like "let the user specify the source", but on this
// device it means "capture nothing until a source is specified": every
// AcquireVideoBuffer answered null for as long as the chooser was unanswered
// (`pump waiting for a frame pulled=0`), so a dismissed or slow chooser left the
// share with no picture at all. The chooser itself does not depend on this mode
// — it is opened by the pick-up strategy (OH_AVScreenCapture_StrategyForPickerPopUp),
// which is evaluated before the capture mode — while HOME_SCREEN always has a
// source to hand back, so frames flow the moment STARTED arrives and simply
// switch to the picked window once the user chooses.
OH_CaptureMode CaptureModeFor(bool allowPicker) {
    (void)allowPicker;
    return OH_CAPTURE_HOME_SCREEN;
}

void FillConfig(OH_AVScreenCaptureConfig* config, const AudioCandidate& attempt, uint64_t displayId,
                int32_t width, int32_t height, int32_t framerate, int32_t bitrate, bool allowPicker) {
    std::memset(config, 0, sizeof(*config));
    config->captureMode = CaptureModeFor(allowPicker);
    // Raw buffers, not an encoded stream. This device refuses
    // `OH_ENCODED_STREAM` outright — the recorder service logs
    // "not supported dataType:1" and Init answers code=2, which surfaced as
    // "App 未能采集所选来源" the moment a share started. The
    // refusal is unconditional in `CheckDataType()` (it returns MSERR_UNSUPPORT
    // for ENCODED_STREAM regardless of the capture mode), so the H.264 the
    // bridge needs is produced on this side by video_encoder.cpp instead.
    //
    // ORIGINAL_STREAM also forces videoSource to SURFACE_RGBA: SURFACE_YUV is
    // refused by Init with INVALID_VAL in this mode, which the local preview
    // already established on this device.
    config->dataType = OH_ORIGINAL_STREAM;
    config->audioInfo.micCapInfo.audioSampleRate = 48000;
    config->audioInfo.micCapInfo.audioChannels = 2;
    config->audioInfo.micCapInfo.audioSource = ToPlatformSource(attempt.mic);
    config->audioInfo.innerCapInfo.audioSampleRate = 48000;
    config->audioInfo.innerCapInfo.audioChannels = 2;
    config->audioInfo.innerCapInfo.audioSource = ToPlatformSource(attempt.inner);
    config->audioInfo.audioEncInfo.audioBitrate = 128000;
    config->audioInfo.audioEncInfo.audioCodecformat = OH_AAC_LC;
    // The display the frame size was derived from, not a hard-coded 0: on a
    // 2in1 with an external screen the default display is not necessarily 0,
    // and measuring one display while capturing another is a configuration that
    // cannot be right (D3).
    config->videoInfo.videoCapInfo.displayId = displayId;
    config->videoInfo.videoCapInfo.missionIDs = nullptr;
    config->videoInfo.videoCapInfo.missionIDsLen = 0;
    config->videoInfo.videoCapInfo.videoFrameWidth = width;
    config->videoInfo.videoCapInfo.videoFrameHeight = height;
    config->videoInfo.videoCapInfo.videoSource = OH_VIDEO_SOURCE_SURFACE_RGBA;
    config->videoInfo.videoEncInfo.videoCodec = OH_H264;
    config->videoInfo.videoEncInfo.videoBitrate = bitrate > 0 ? bitrate : 4000000;
    config->videoInfo.videoEncInfo.videoFrameRate = framerate > 0 ? framerate : 30;
}

// Registers the callback that reports what the user picked. Documented as
// "must be invoked before screen capture starts", and independent of Init, so
// it is registered on every path — including the ones that end up without a
// chooser. When it was missing the chooser could appear and this side would
// still be blind to the answer, which reads as "picking a window does nothing".
bool ArmSelectionCallback(OH_AVScreenCapture* capture, VideoStream* stream) {
    if (OH_AVScreenCapture_SetSelectionCallback(capture, OnUserSelected, stream) != AV_SCREEN_CAPTURE_ERR_OK) {
        OH_LOG_Print(LOG_APP, LOG_WARN, kLogDomain, kTag, "SetSelectionCallback failed");
        return false;
    }
    return true;
}

// Receives the shared window's rectangle straight from the recorder.
//
// The alternative — the pixel scan in the pump — has to be run on a timer
// because it reads the frame, and it can only *infer* the window from the flat
// colour the compositor painted around it. The recorder knows the answer, so
// this callback is both exact and free.
//
// Called on a platform thread, before and during capture. Nothing here may
// block: the rectangle is copied under a short lock and the pump is left to act
// on it.
void OnContentChanged(OH_AVScreenCapture* capture, OH_AVScreenCaptureContentChangedEvent event, OH_Rect* area,
                      void* userData) {
    auto* stream = static_cast<VideoStream*>(userData);
    if (stream == nullptr || stream->closing.load()) {
        return;
    }
    // API 20 reports visibility separately from geometry: a minimised window
    // keeps its last rectangle, and encoding those frames would show a stale
    // picture instead of the "content is gone" state.
    if (event == OH_SCREEN_CAPTURE_CONTENT_HIDE) {
        stream->contentHidden.store(true);
        OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag, "content hidden");
        return;
    }
    stream->contentHidden.store(false);
    if (event == OH_SCREEN_CAPTURE_CONTENT_UNAVAILABLE) {
        // The window was closed. Forget the rectangle so the next selection
        // starts from the platform's own report instead of a dead geometry.
        stream->hasPlatformRect.store(false);
        OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag, "content unavailable");
        return;
    }
    if (area == nullptr || area->width < 16 || area->height < 16) {
        // A whole-screen share reports the screen, which is not a crop worth
        // applying; a zero rectangle is a "no answer" and must not overwrite a
        // good one.
        return;
    }
    // Chroma is subsampled, so both the origin and the size have to be even or
    // the picture shifts by half a chroma sample and every edge gets a colour
    // fringe.
    FrameRegion rect;
    rect.x = area->x - (area->x % 2);
    rect.y = area->y - (area->y % 2);
    rect.width = area->width % 2 == 0 ? area->width : area->width - 1;
    rect.height = area->height % 2 == 0 ? area->height : area->height - 1;
    if (rect.width < 16 || rect.height < 16) {
        return;
    }
    {
        std::lock_guard<std::mutex> guard(stream->rectMutex);
        const bool same = stream->hasPlatformRect.load() && stream->platformRect.x == rect.x &&
                          stream->platformRect.y == rect.y && stream->platformRect.width == rect.width &&
                          stream->platformRect.height == rect.height;
        if (same) {
            return;
        }
        stream->platformRect = rect;
    }
    stream->platformRectAtMs.store(NowMs());
    stream->hasPlatformRect.store(true);
    stream->platformRectSeq.fetch_add(1);
    // Ask the pump to hand this rectangle to the recorder as the capture area.
    stream->wantArea.store(true);
    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag, "content rect %{public}dx%{public}d@%{public}d,%{public}d",
                 rect.width, rect.height, rect.x, rect.y);
}

// Tells the recorder to capture only the window, so the frames arrive already
// cropped.
//
// This is the real answer to "can the window be obtained directly instead of
// cut out afterwards": SetCaptureArea (API 20) makes the recorder produce a
// buffer of just that rectangle, so every downstream stage — conversion,
// encoder, network — works on the window and nothing else. The alternative,
// cropping in the pump, still pays for a full-screen buffer map and a copy of
// the whole frame before throwing most of it away.
//
// Returns true when the recorder accepted the area. A refusal is not fatal: the
// pump's crop path produces the same picture from a full-size buffer, just at a
// higher cost, so the caller keeps it as a fallback.
bool ApplyCaptureArea(VideoStream* stream, const FrameRegion& rect) {
    if (stream == nullptr || stream->displayId == 0 || stream->areaRefused) {
        return false;
    }
    OH_AVScreenCapture* capture = nullptr;
    {
        std::lock_guard<std::mutex> guard(stream->captureMutex);
        capture = stream->capture;
    }
    if (capture == nullptr) {
        return false;
    }
    OH_Rect area;
    std::memset(&area, 0, sizeof(area));
    area.x = rect.x;
    area.y = rect.y;
    area.width = rect.width;
    area.height = rect.height;
    const OH_AVSCREEN_CAPTURE_ErrCode rc = OH_AVScreenCapture_SetCaptureArea(capture, stream->displayId, &area);
    if (rc != AV_SCREEN_CAPTURE_ERR_OK) {
        stream->areaRefused = true;
        OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag, "SetCaptureArea refused rc=%{public}d; cropping instead",
                     static_cast<int32_t>(rc));
        return false;
    }
    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag, "capture area set to %{public}dx%{public}d@%{public}d,%{public}d",
                 rect.width, rect.height, rect.x, rect.y);
    return true;
}

// Registered before capture starts, on every path. A recorder that does not
// support the callback (older platform build) simply never calls it, and the
// pump falls back to reading the rectangle AcquireVideoBuffer reports.
bool ArmContentCallback(OH_AVScreenCapture* capture, VideoStream* stream) {
    const OH_AVSCREEN_CAPTURE_ErrCode rc =
        OH_AVScreenCapture_SetCaptureContentChangedCallback(capture, OnContentChanged, stream);
    if (rc != AV_SCREEN_CAPTURE_ERR_OK) {
        OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag, "SetCaptureContentChangedCallback=%{public}d", rc);
        return false;
    }
    return true;
}

// Arms the strategy that makes the platform ask *which* surface to share.
// Without it OH_AVScreenCapture silently records the whole home screen, which is
// what the user saw: the share button went straight to a full-screen preview
// and the system chooser never appeared.
//
// Only one moment is used: after Init, before Start. That is where both the
// basic guide and the window guide put SetCaptureStrategy, and the recorder
// service refuses strategy changes once capture has started. Earlier releases
// also applied it *before* Init and then preferred whichever of the two calls
// reported success. That branch is what kept this broken while reporting
// success: the pre-Init call lands on a session that does not exist yet, Init
// then builds the capture from the config it is handed, and the second call's
// outcome was masked by the first — so the strip said "ok" while the platform
// had recorded with the whole-screen default.
//
// The three return codes are kept in the strip (armed(popup:mode:apply)) so the
// refusal can be attributed to a step instead of guessed at.
//
//   1  armed
//   0  refused or unsupported — whole-screen fallback
//  -1  retryable (INVALID_STATE)
int32_t ArmPickerStrategy(OH_AVScreenCapture* capture, bool allowPicker) {
    if (!allowPicker) {
        SetStrategy("off");
        return 0;
    }
    OH_AVScreenCapture_CaptureStrategy* strategy = OH_AVScreenCapture_CreateCaptureStrategy();
    if (strategy == nullptr) {
        SetStrategy("create-failed");
        return 0;
    }
    // Left ENABLED, which is what makes the platform show its chooser once, at
    // start-up, from StartAuthWindow -> StartPicker. It cannot be disabled to
    // suppress repeat pop-ups: ScreenCaptureServer::PresentPicker begins with
    // `if (!IsPickerPopUp()) return MSERR_INVALID_OPERATION_PRESENT;`, so a
    // DISABLE strategy also kills the on-demand "switch source" chooser. The
    // repeat the user saw comes from this client asking for a second chooser
    // after the platform's own had already been answered — see wantPicker in
    // the start path and OnUserSelected.
    const int32_t popup = static_cast<int32_t>(OH_AVScreenCapture_StrategyForPickerPopUp(strategy, true));
    if (popup != AV_SCREEN_CAPTURE_ERR_OK) {
        // The picker exists from API 20 on 2in1/PC and API 23 on phone/tablet.
        OH_AVScreenCapture_ReleaseCaptureStrategy(strategy);
        SetStrategy(popup == AV_SCREEN_CAPTURE_ERR_UNSUPPORT ? "unsupported" : "popup-refused", popup);
        return 0;
    }
    // Screens and windows together: sharing one window is the common case and
    // must be reachable without a second tap. A refusal here does not stop the
    // arming — the platform keeps its default mode (screen and window).
    const int32_t mode = static_cast<int32_t>(
        OH_AVScreenCapture_SetPickerMode(capture, OH_CAPTURE_PICKER_MODE_SCREEN_AND_WINDOW));
    const int32_t applied = static_cast<int32_t>(OH_AVScreenCapture_SetCaptureStrategy(capture, strategy));
    OH_AVScreenCapture_ReleaseCaptureStrategy(strategy);
    if (applied == AV_SCREEN_CAPTURE_ERR_INVALID_STATE) {
        SetStrategyCodes("wrong-moment", popup, mode, applied);
        return -1;
    }
    if (applied != AV_SCREEN_CAPTURE_ERR_OK) {
        OH_LOG_Print(LOG_APP, LOG_WARN, kLogDomain, kTag, "SetCaptureStrategy=%{public}d", applied);
        SetStrategyCodes("apply-refused", popup, mode, applied);
        return 0;
    }
    SetStrategyCodes("armed", popup, mode, applied);
    return 1;
}

// Tries every audio configuration until the platform starts capture. Returns the
// live instance, or nullptr with the failing step recorded.
//
// A consent refusal ends the ladder here instead of continuing to the next
// candidate (D7): the platform raises its authorisation dialog per start, so
// falling through would ask the user once per remaining candidate, which is the
// "it keeps asking for permission and then reports a failure" report.
OH_AVScreenCapture* StartPlatformCapture(VideoStream* stream, const VideoRequest& request, const DisplayPlan& plan,
                                         bool allowPicker) {
    int32_t lastCode = 0;
    for (const AudioCandidate& attempt : AudioCandidates()) {
        {
            std::lock_guard<std::mutex> lock(g_statsMutex);
            ++g_attempts;
        }
        // What this attempt is configured with, in the form the status strip
        // shows. Recorded before the platform is asked, so every failure path can
        // quote the configuration that was actually in force (FR-003).
        ConfigSummary summary;
        summary.audio = attempt.name;
        summary.microphoneEnabled = attempt.microphoneEnabled;
        summary.displayId = plan.displayId;
        summary.frameWidth = plan.frameWidth;
        summary.frameHeight = plan.frameHeight;
        summary.framerate = request.framerate > 0 ? request.framerate : 30;
        summary.bitrate = request.bitrate > 0 ? request.bitrate : 4000000;
        SetConfigSummary(summary);

        OH_AVScreenCapture* capture = OH_AVScreenCapture_Create();
        if (capture == nullptr) {
            RecordFailure("create", attempt.name, 0);
            AddAttempt(attempt.name, "create", AttemptOutcome::Refused, 0);
            return nullptr;
        }
        OH_AVScreenCapture_SetErrorCallback(capture, OnError, stream);
        OH_AVScreenCapture_SetStateCallback(capture, OnStateChange, stream);
        OH_AVScreenCaptureConfig config;
        FillConfig(&config, attempt, plan.displayId, plan.frameWidth, plan.frameHeight, request.framerate,
                   request.bitrate, allowPicker);
        // Push and pull are exclusive in the recorder service. Registering the
        // data callback makes every OH_AVScreenCapture_AcquireVideoBuffer return
        // null with "not permit for has set DataCallback", which silently left
        // the local encoder without a single input frame: the share reported
        // "started" while the bridge only ever saw whole-screen RGBA buffers it
        // rejects for size (4 MB ceiling). This build pulls raw frames in
        // PumpFrames, so the callback is mounted only for an encoded stream,
        // where pulling raw buffers is impossible by definition.
        if (config.dataType == OH_ENCODED_STREAM) {
            OH_AVScreenCapture_SetDataCallback(capture, OnBufferAvailable, stream);
        }
        // Registered before Init because the platform documents it as "must be
        // invoked before capture starts" and there is no benefit in postponing
        // it. The picker strategy, by contrast, is mounted only after Init:
        // see ArmPickerStrategy for why the earlier double-mount was wrong.
        if (!ArmSelectionCallback(capture, stream)) {
            SetStrategy("no-callback");
        }
        // Registered here for the same reason as the selection callback: it must
        // exist before capture starts. Unlike the strategy it survives Init, but
        // a silent miss would cost the whole direct-window path and fall back to
        // the pixel scan, so the outcome is logged.
        ArmContentCallback(capture, stream);

        // The platform enables the microphone by default; this stream never wants
        // it, and asking for it would also require a runtime permission grant.
        const int32_t micResult = OH_AVScreenCapture_SetMicrophoneEnabled(capture, attempt.microphoneEnabled);
        if (micResult != 0) {
            OH_LOG_Print(LOG_APP, LOG_WARN, kLogDomain, kTag, "SetMicrophoneEnabled(%{public}s,%{public}d)=%{public}d",
                         attempt.name, attempt.microphoneEnabled ? 1 : 0, micResult);
        }

        const int32_t initResult = static_cast<int32_t>(OH_AVScreenCapture_Init(capture, config));
        if (initResult != AV_SCREEN_CAPTURE_ERR_OK) {
            lastCode = initResult;
            const AttemptOutcome outcome = ClassifyAttemptFailure("init", initResult);
            AddAttempt(attempt.name, "init", outcome, initResult);
            RecordFailure("init", attempt.name, initResult);
            OH_AVScreenCapture_Release(capture);
            if (ShouldTryNextCandidate(outcome)) {
                continue;
            }
            return nullptr;
        }
        // Registered a second time because the callback is held by the session,
        // and Init is what builds the session. Registering once before it was
        // enough in practice, but nothing documents that the pre-Init call
        // survives, and a missing callback is silent: the chooser appears, the
        // user picks a window, and this side keeps streaming the home screen.
        const bool callbackAfterInit = ArmSelectionCallback(capture, stream);
        // The one moment the recorder service honours a strategy change: the
        // session exists (Init ran) and capture has not started. A refusal here
        // is reported as-is; there is no fallback mount to hide it.
        const int32_t armed = ArmPickerStrategy(capture, allowPicker);
        if (!callbackAfterInit) {
            // Ranked above the arming result: a mounted chooser whose answer is
            // never delivered is worse than no chooser at all.
            SetStrategy("no-callback");
        }
        const bool picker = armed == 1;
        if (picker) {
            SetSelection("pending");
        } else {
            SetSelection("not-armed");
        }
        // No standing request. With pickerPopUp armed, the platform raises its
        // chooser by itself while starting (StartAuthWindow -> StartPicker), so
        // publishing an intent here only makes the page ask for a *second*
        // chooser once capture goes live. That second window is the "I confirmed
        // it and it popped up again, several times, confirming does nothing"
        // report: device log showed `picker selected type=0` at start, then
        // `picker presented rc=0` 3.1s later, then a second selection. The intent
        // is therefore only raised by an explicit request (PresentPicker).
        stream->wantPicker.store(false);
        const int32_t startResult = static_cast<int32_t>(OH_AVScreenCapture_StartScreenCapture(capture));
        if (startResult != AV_SCREEN_CAPTURE_ERR_OK) {
            lastCode = startResult;
            const AttemptOutcome outcome = ClassifyAttemptFailure("start", startResult);
            AddAttempt(attempt.name, "start", outcome, startResult);
            OH_AVScreenCapture_Release(capture);
            if (outcome == AttemptOutcome::ConsentDeclined) {
                // Not a capture failure, and not retried: the user closed the
                // consent dialog, or the platform refused the session for want
                // of authorisation. Writing it into g_lastFailure is what made a
                // cancellation read as a broken capture (FR-011).
                SetConsent(ConsentState::Denied);
                SetStage("declined");
                OH_LOG_Print(LOG_APP, LOG_WARN, kLogDomain, kTag, "start declined audio=%{public}s code=%{public}d",
                             attempt.name, startResult);
                return nullptr;
            }
            RecordFailure("start", attempt.name, startResult);
            if (ShouldTryNextCandidate(outcome)) {
                continue;
            }
            return nullptr;
        }
        AddAttempt(attempt.name, "start", AttemptOutcome::Accepted, 0);
        OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag,
                     "screen capture started audio=%{public}s display=%{public}llu frame=%{public}dx%{public}d "
                     "picker=%{public}d",
                     attempt.name, static_cast<unsigned long long>(plan.displayId), plan.frameWidth, plan.frameHeight,
                     picker ? 1 : 0);
        return capture;
    }
    if (lastCode == 0) {
        // Every candidate was refused without a code (only possible when the
        // platform answers nothing at all); the per-candidate entries above are
        // already in the attempt log.
        RecordFailure("start", "all-attempts", 0);
    }
    return nullptr;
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
    // nativecapture.OutputProfile tags the frame rate "fps". Reading only
    // "framerate" left the request at its 30 fps default, so every profile the
    // bridge asked for was silently replaced by 30 and "duration" described a
    // cadence the encoder was not producing.
    if (JsonInt(configuration, "fps", &value)) {
        request.framerate = static_cast<int32_t>(value);
    } else if (JsonInt(configuration, "framerate", &value)) {
        request.framerate = static_cast<int32_t>(value);
    }
    if (JsonInt(configuration, "bitrate", &value)) {
        request.bitrate = static_cast<int32_t>(value);
    }
    // Defaults to true, so a bridge that does not send the field still gets the
    // chooser instead of a silent whole-screen grab.
    JsonBool(configuration, "picker", &request.picker);
    JsonString(configuration, "codec", &request.codec);
    return request;
}

std::string LastCaptureError() {
    std::lock_guard<std::mutex> lock(g_diagMutex);
    return g_lastFailure;
}

bool AnyVideoStreamActive() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return !g_streams.empty();
}

std::string CaptureStats() {
    std::lock_guard<std::mutex> lock(g_statsMutex);
    char buffer[220];
    if (g_stage != "started") {
        std::snprintf(buffer, sizeof(buffer), "%s attempts=%lld pick=%s strat=%s", g_stage.c_str(),
                      static_cast<long long>(g_attempts), g_selection.c_str(), g_strategy.c_str());
    } else {
        std::snprintf(buffer, sizeof(buffer), "started frames=%lld first=%lldms attempts=%lld pick=%s strat=%s",
                      static_cast<long long>(g_frames), static_cast<long long>(g_firstFrameMs),
                      static_cast<long long>(g_attempts), g_selection.c_str(), g_strategy.c_str());
    }
    return buffer;
}

// Live throughput reading for the status strip. See CaptureRate in the header
// for why the differencing happens here rather than on the page.
CaptureRate CaptureRateStats() {
    CaptureRate rate;
    const int64_t bytes = EncoderOutputBytes();
    const int64_t outputs = EncoderOutputs();
    const int64_t now = NowMs();
    const int64_t startedAt = g_startedAtMs.load(std::memory_order_relaxed);
    rate.active = EncoderRunning() && startedAt > 0;
    rate.bytes = bytes;
    rate.elapsedMs = startedAt > 0 && now > startedAt ? now - startedAt : 0;
    rate.srcW = g_contentW.load(std::memory_order_relaxed);
    rate.srcH = g_contentH.load(std::memory_order_relaxed);
    rate.encW = EncoderWidth();
    rate.encH = EncoderHeight();
    rate.dropped = g_dropPickerHold.load(std::memory_order_relaxed) +
                   g_dropWaitingKeyFrame.load(std::memory_order_relaxed);

    // One previous sample, shared by every caller. Two readers are possible (the
    // settings card and the diagnostics page can both be open), and they ask
    // from the same UI thread, so a mutex here costs nothing on the frame path
    // and makes the window unambiguous when both read it in the same second.
    static std::mutex sampleMutex;
    static int64_t sampleAtMs = 0;
    static int64_t sampleBytes = 0;
    static int64_t sampleOutputs = 0;
    std::lock_guard<std::mutex> guard(sampleMutex);
    const int64_t windowMs = now - sampleAtMs;
    // A restart resets both counters, and so does a size change (the encoder is
    // rebuilt). Treating a decrease as "new session" keeps the first reading
    // after a restart from reporting a huge negative rate.
    const bool reset = sampleAtMs == 0 || bytes < sampleBytes || outputs < sampleOutputs;
    if (!reset && windowMs >= kRateWindowMinMs) {
        // bytes * 8 / ms is exactly kbit/s: bits / (ms / 1000) / 1000.
        rate.kbps = static_cast<int32_t>(std::max<int64_t>(0, (bytes - sampleBytes) * 8 / windowMs));
        rate.fps = static_cast<double>(outputs - sampleOutputs) * 1000.0 / static_cast<double>(windowMs);
    }
    sampleAtMs = now;
    sampleBytes = bytes;
    sampleOutputs = outputs;
    return rate;
}

bool PickerPending() {    // Only "wants presenting" counts. chooserOpen is deliberately excluded: once
    // the chooser is up there is nothing left to request, and reporting it as
    // pending would make the page re-present it on every poll.
    //
    // Not pending during the grace period either. A chooser the platform shows
    // while starting is answered before STARTED, so an intent that survives to
    // STARTED means no chooser was shown — but asking within milliseconds of
    // STARTED races the chooser that is still animating in, and every repeat
    // dismissed it. Waiting is what lets the platform's own chooser finish.
    VideoStream* expired = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const int64_t now = NowMs();
        for (const auto& entry : g_streams) {
            VideoStream* stream = entry.second.get();
            if (stream == nullptr || !stream->wantPicker.load() || !stream->captureLive.load()) {
                continue;
            }
            const int64_t liveSince = stream->liveSinceMs.load();
            if (liveSince == 0 || now - liveSince < kPickerAutoGraceMs) {
                continue;
            }
            if (now - liveSince > kPickerAnswerMs) {
                // Accepted but never answered: stop presenting and stop
                // reporting, but leave the capture alone. The share itself is
                // fine — the whole screen is being recorded - and tearing it
                // down here would turn an unusable chooser into a broken share.
                stream->wantPicker.store(false);
                expired = stream;
                continue;
            }
            return true;
        }
    }
    // Written outside g_mutex: the stats mutex is the inner one everywhere else,
    // and inverting that order here would be a deadlock waiting to happen.
    if (expired != nullptr) {
        SetSelection("no-answer");
    }
    return false;
}

int32_t PresentPicker() {
    std::shared_ptr<VideoStream> stream;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        // Prefer the stream that asked for a chooser, but do not require it: the
        // page also offers an explicit "show the chooser" action, and a stream
        // whose automatic request was already consumed still owns a live
        // session that can present one. Without this fallback that button had
        // nothing to act on and silently returned 0.
        for (const auto& entry : g_streams) {
            if (entry.second != nullptr && entry.second->capture != nullptr &&
                entry.second->captureLive.load() && entry.second->wantPicker.load()) {
                stream = entry.second;
                break;
            }
        }
        if (stream == nullptr) {
            for (const auto& entry : g_streams) {
                if (entry.second != nullptr && entry.second->capture != nullptr &&
                    entry.second->captureLive.load()) {
                    stream = entry.second;
                    break;
                }
            }
        }
    }
    if (stream == nullptr) {
        SetSelection("no-session");
        return kPickerNoSession;
    }
    // Held to the end of the function: a stream retired from a platform callback
    // releases the recorder on another thread, and this call must not land on a
    // released session.
    std::lock_guard<std::mutex> captureGuard(stream->captureMutex);
    if (stream->capture == nullptr) {
        // Nothing is live. This used to return 0 so callers could treat it as a
        // no-op, but 0 is also AV_SCREEN_CAPTURE_ERR_OK: the page read it as
        // "the chooser was shown" and cleared its retry budget, so a share that
        // had already been retired looked like a successful picker request and
        // no further attempt was ever made. A distinct negative code keeps the
        // two apart without colliding with any platform error.
        SetSelection("no-session");
        return kPickerNoSession;
    }
    if (ShouldResetPickerBudget(stream->presentAttempts.load(), kPickerPresentAttempts)) {
        // A manual retry re-opens the budget: the ceiling exists to stop the
        // automatic path spinning, not to refuse a deliberate tap. The previous
        // form only reset when wantPicker was *false*, which the automatic path
        // had already set to true — so once the ceiling was reached the panel's
        // "system picker" button called a function that could only ever answer
        // GiveUp, i.e. it stayed dead for the rest of the session.
        stream->presentAttempts.store(0);
    }
    stream->wantPicker.store(true);
    stream->chooserOpen.store(true);
    // Hold frames only while a chooser is genuinely on screen, and only for a
    // bounded window so a dismissed chooser cannot black out the share.
    stream->holdUntilMs.store(NowMs() + kPickerHoldMs);
    // Re-apply the mode here, immediately before the request. The header states
    // that a mode change "takes effect when PresentPicker is called next time",
    // and the only other call site runs before Init, where the session does not
    // exist yet and the call is refused. That left the mode never applied at
    // all: the comment at the earlier site claimed this one existed.
    const int32_t pickerMode = static_cast<int32_t>(
        OH_AVScreenCapture_SetPickerMode(stream->capture, OH_CAPTURE_PICKER_MODE_SCREEN_AND_WINDOW));
    if (pickerMode != AV_SCREEN_CAPTURE_ERR_OK) {
        OH_LOG_Print(LOG_APP, LOG_WARN, kLogDomain, kTag, "SetPickerMode(before present)=%{public}d",
                     pickerMode);
    }
    const int32_t attempt = stream->presentAttempts.fetch_add(1) + 1;
    const int32_t presented = static_cast<int32_t>(OH_AVScreenCapture_PresentPicker(stream->capture));
    const PickerRetry decision = DecidePickerRetry(presented, attempt, kPickerPresentAttempts);
    if (presented != AV_SCREEN_CAPTURE_ERR_OK) {
        OH_LOG_Print(LOG_APP, LOG_WARN, kLogDomain, kTag, "PresentPicker=%{public}d attempt=%{public}d",
                     presented, attempt);
        stream->chooserOpen.store(false);
        stream->holdUntilMs.store(0);
    }
    switch (decision) {
        case PickerRetry::Accepted:
            // Only an accepted request consumes the intent: a second tap must
            // not stack two choosers.
            stream->wantPicker.store(false);
            SetStrategy("presented");
            SetSelection("awaiting-choice");
            return 0;
        case PickerRetry::Retry:
            // Deliberately leave wantPicker set. Clearing it here is what made
            // "tap the picker, nothing happens" permanent: PickerPending would
            // then answer false, the page would reset its counter, and no
            // further request would ever be made.
            SetStrategy("present-retry");
            SetSelection("pending");
            return presented;
        case PickerRetry::GiveUp:
        default:
            stream->wantPicker.store(false);
            SetStrategy("present-failed");
            SetSelection("no-chooser");
            return presented;
    }
}

int32_t StartVideo(int64_t streamId, const std::string& configuration) {
    // A repeated id — a retried share, or a source switch that reuses the bridge
    // stream — must not replace the live entry: the previous recorder would keep
    // running with no handle left to stop it (system recording indicator on,
    // permanently), and its callbacks would keep using a record that the map no
    // longer owns.
    StopVideo(streamId);
    const VideoRequest request = ParseVideoRequest(configuration);
    ClearFailure();
    // Every diagnostic belongs to one start: the attempt ladder, the drop
    // counters, the consent outcome and the display decision are reset here so a
    // stale value from the previous share cannot be read as this one's.
    ResetDiagnostics();
    {
        std::lock_guard<std::mutex> lock(g_statsMutex);
        g_stage = "starting";
        g_frames = 0;
        g_startedAtMs = 0;
        g_firstFrameMs = 0;
        g_attempts = 0;
        g_strategy = "none";
        g_selection = "none";
    }
    // Provisional configuration summary: a request that never reaches the
    // platform still has to produce a complete triple, so this is filled in
    // before any validation runs and refined once the display is resolved.
    {
        ConfigSummary provisional;
        provisional.audio = "unassigned";
        provisional.frameWidth = request.width;
        provisional.frameHeight = request.height;
        provisional.framerate = request.framerate > 0 ? request.framerate : 30;
        provisional.bitrate = request.bitrate > 0 ? request.bitrate : 4000000;
        SetConfigSummary(provisional);
    }
    if (!ValidSize(request.width, request.height)) {
        RecordFailure("request", "invalid-size", request.width);
        SetStage("failed");
        PiikCaptureEnded(streamId);
        return -1;
    }
    if (!request.codec.empty() && request.codec != "h264" && request.codec != "auto") {
        // Only the platform AVC encoder is wired up; VP8 would need a software
        // encoder that the HarmonyOS build does not ship.
        RecordFailure("request", "unsupported-codec", 0);
        SetStage("failed");
        PiikCaptureEnded(streamId);
        return -1;
    }

    // The display id and the frame size come from one query of the default
    // display, so the recorder captures the display whose panel the size was
    // fitted to (D3).
    const DisplayProbe probe = QueryDefaultDisplay();
    const DisplayPlan plan = ResolveDisplayPlan(probe.known, probe.id, probe.width, probe.height, request.width,
                                                request.height);
    SetDisplayPlan(plan);
    const int32_t width = plan.frameWidth;
    const int32_t height = plan.frameHeight;
    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag, "%{public}s", FormatDisplayInfo(plan).c_str());
    {
        ConfigSummary pending;
        pending.audio = "unassigned";
        pending.displayId = plan.displayId;
        pending.frameWidth = plan.frameWidth;
        pending.frameHeight = plan.frameHeight;
        pending.framerate = request.framerate > 0 ? request.framerate : 30;
        pending.bitrate = request.bitrate > 0 ? request.bitrate : 4000000;
        SetConfigSummary(pending);
    }
    SetSelection("none");

    // The local preview owns its own OH_AVScreenCapture session, and this
    // platform allows one useful session at a time: a second Create+Init while
    // the first is live is accepted but produces no buffers. Yield the session
    // to the share instead of silently competing for it — without this, sharing
    // while the preview panel was open produced no encoder output, which reads
    // as "the picker never appeared" because nothing downstream ever ran.
    // screen_preview.cpp is the other side of this handshake; it refuses to
    // start while a stream is live.
    if (PreviewRunning()) {
        OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag, "preview stopping to free the capture session");
        StopPreview();
    }

    auto stream = std::make_shared<VideoStream>();
    stream->id = streamId;
    stream->width = width;
    stream->height = height;
    // The display the picker's answer will confirm. Seeded with the default
    // display so SetCaptureArea works for a whole-screen share too — the
    // selection callback overwrites it when the user picks another screen.
    uint64_t primaryDisplay = 0;
    if (OH_NativeDisplayManager_GetDefaultDisplayId(&primaryDisplay) == DISPLAY_MANAGER_OK) {
        stream->displayId = primaryDisplay;
    }
    stream->fps = request.framerate > 0 ? request.framerate : 30;
    stream->bitrate = request.bitrate > 0 ? request.bitrate : 4000000;
    // The frame the encoder will actually produce, decided here rather than in
    // the pump: the bridge has to be told this size before the first picture
    // exists, and broadcasting the panel size while encoding a scaled frame is
    // what makes a receiver configure for one resolution and receive another.
    const EncodePlan encodePlan = ChooseEncodePlan(width, height, stream->fps, stream->bitrate, true);
    stream->nominalDuration = encodePlan.fps > 0 ? 1000000 / encodePlan.fps : 33333;

    OH_AVScreenCapture* capture = StartPlatformCapture(stream.get(), request, plan, request.picker);
    if (capture == nullptr) {
        // A consent outcome is already recorded as its own terminal state; it
        // must not be overwritten with "failed" (FR-011).
        if (!ConsentIsTerminal(CurrentConsent())) {
            SetStage("failed");
        }
        // The callbacks of the attempts above still hold this record, so a failed
        // start must retire it rather than let it be freed here.
        RetireStream(stream);
        PiikCaptureEnded(streamId);
        return -1;
    }
    {
        std::lock_guard<std::mutex> lock(g_statsMutex);
        g_stage = "started";
        g_startedAtMs = NowMs();
    }
    stream->capture = capture;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_streams[streamId] = stream;
    }
    // The recorder is live from here, so the pump can start pulling. Starting it
    // earlier would race the session pointer; starting it in the STARTED state
    // callback would need the capture pointer that the callback only receives as
    // an argument, and that pointer is not yet stored at that moment.
    StartPump(stream);
    LogInfo("screen capture started");
    const char* profileLevelId = ProfileLevelIdFor(encodePlan.width, encodePlan.height, encodePlan.fps);
    char announce[144];
    // The announced size is a starting guess; the pump re-plans against the
    // content rectangle the recorder reports and sends new parameter sets when
    // they differ. Announcing the plan is still right here: the bridge needs a
    // size to publish before the first frame exists.
    (void)snprintf(announce, sizeof(announce),
                   "announce %dx%d@%d profile=%s capture=%dx%d bitrate=%d", encodePlan.width,
                   encodePlan.height, encodePlan.fps, profileLevelId, width, height, encodePlan.bitrate);
    LogInfo(announce);
    if (PiikVideoReady(streamId, "h264", encodePlan.width, encodePlan.height, profileLevelId) != 1) {
        // The bridge refused the announced output, so nothing may still be
        // recording. The stream also has to be retired through PiikCaptureEnded:
        // screen_capture.h promises that a start which fails ends that way, and
        // the bridge's refusal path leaves its own stream open — without the
        // notification the share never becomes visible and never reports why.
        RecordFailure("bridge", "video-ready-refused", 0);
        SetStage("failed");
        StopVideo(streamId);
        PiikCaptureEnded(streamId);
        return -1;
    }
    // Only now may access units reach the bridge.
    stream->announced.store(true);
    // The first forwarded unit should be a key frame; bound the wait so a
    // source that opens on a predicted frame still reaches the viewers.
    stream->keyWaitUntilMs.store(NowMs() + kKeyFrameWaitMs);
    // Replay immediately instead of waiting for the next data callback: on a
    // static screen the encoder may never produce another unit, and the key frame
    // retained while the format was being announced is the only decodable picture
    // that exists (D4).
    MaybeReplay(stream.get());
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
    // Stop the pump first: it holds the capture pointer under captureMutex and
    // would otherwise keep pulling frames from a session that is being released.
    // Stopping it also stops the encoder, whose output callback writes into this
    // stream.
    StopPump(stream.get());
    {
        std::lock_guard<std::mutex> guard(stream->captureMutex);
        if (stream->capture != nullptr) {
            OH_AVScreenCapture_StopScreenCapture(stream->capture);
            OH_AVScreenCapture_Release(stream->capture);
            stream->capture = nullptr;
        }
    }
    // Release is not synchronised with the recorder's callback thread, so the
    // record outlives it instead of being freed here.
    RetireStream(stream);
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

// ---------------------------------------------------------------------------
// Diagnostic snapshots (D5). Pull-only: the page already polls once a second, so
// these answer from state instead of pushing an event, and the event numbering
// (kinds 1-14) stays untouched.
//
// Nothing here takes a lock the capture thread needs: the drop counters are
// atomics, and the structures behind g_diagMutex are written only while a start
// is in progress.
// ---------------------------------------------------------------------------
std::string CaptureAttemptLog() {
    std::lock_guard<std::mutex> lock(g_diagMutex);
    return ClampDiagnostic(FormatAttemptLog(g_attemptLog));
}

std::string CaptureDropStats() {
    DropTally tally;
    tally.beforeAnnounce = g_dropBeforeAnnounce.load();
    tally.waitingKeyFrame = g_dropWaitingKeyFrame.load();
    tally.pickerHold = g_dropPickerHold.load();
    tally.bufferOverflow = g_dropBufferOverflow.load();
    tally.forwardedAfterTimeout = g_forwardedAfterTimeout.load();
    std::string stage;
    {
        // The counters are atomic and need no lock; g_stage is a std::string and
        // still does.
        std::lock_guard<std::mutex> lock(g_statsMutex);
        tally.totalFrames = g_frames.load(std::memory_order_relaxed);
        tally.firstFrameMs = tally.totalFrames > 0 ? g_firstFrameMs.load(std::memory_order_relaxed) : -1;
        stage = g_stage;
    }
    const SessionState state = ClassifySession(stage, tally.totalFrames, g_consentState.load());
    return ClampDiagnostic(FormatDropStats(state, tally));
}

std::string CaptureDisplayInfo() {
    std::lock_guard<std::mutex> lock(g_diagMutex);
    return ClampDiagnostic(FormatDisplayInfo(g_displayPlan));
}

std::string CaptureConsentOutcome() {
    return ClampDiagnostic(FormatConsentOutcome(CurrentConsent()));
}

}  // namespace piik
