// Screen capture half of the HarmonyOS client: one OH_AVScreenCapture instance
// per bridge stream, configured for the system H.264 encoder.
//
// The bridge asks for a codec and a size; this module starts the platform
// recorder, publishes the actual output through PiikVideoReady and then forwards
// every access unit to the Go runtime. Timestamps are rebased per stream because
// the platform clock is absolute while the bridge expects a timeline starting at
// the first submitted frame.
#ifndef PIIK_SCREEN_CAPTURE_H
#define PIIK_SCREEN_CAPTURE_H

#include <cstdint>
#include <string>

namespace piik {

struct VideoRequest {
    int32_t width = 0;
    int32_t height = 0;
    int32_t framerate = 30;
    int32_t bitrate = 0;
    // Ask the platform to show its own source chooser (screen / window / app)
    // instead of silently recording the whole home screen.
    bool picker = true;
    std::string codec;
};

// ParseVideoRequest reads the configuration object that bridge.capture.Video
// sends through bridge.Platform.StartVideo.
VideoRequest ParseVideoRequest(const std::string& configuration);

// StartVideo starts capture for streamId. Returns 0 on success; on failure the
// stream is already retired through PiikCaptureEnded so the bridge can report a
// capture error instead of hanging.
int32_t StartVideo(int64_t streamId, const std::string& configuration);

void StopVideo(int64_t streamId);
void StopAllVideo();

// LastCaptureError is the one-line cause of the most recent capture failure, or
// empty when the last start succeeded or the user cancelled the consent dialog.
// The line is the FR-003 triple — "stage=init/no-audio code=2
// cfg=audio=no-audio,mic=off display=0 1280x720@30 br=4000000" — so a failure
// always says where it stopped, what the platform answered and what was
// configured at the time. The page shows it so an on-device retry does not need a
// log reader.
std::string LastCaptureError();

// CaptureStats describes what the platform half actually reached: "started
// frames=N first=Nms" or "failed attempts=N". "Started but silent" and "never
// started" look the same in the UI, so the difference has to be observable.
std::string CaptureStats();

// ---------------------------------------------------------------------------
// Diagnostic snapshots for the page.
//
// These are appended exports rather than new event kinds: the bridge event
// numbering is a cross-language contract (kinds 1-14, append only), while these
// are "read the current state now" questions, which the page's existing
// one-second poll already asks. Each returns a single line, already bounded in
// length. Reads never block the capture thread.
// ---------------------------------------------------------------------------

// Every audio candidate attempt of the current start, in order, with the
// effective one marked: "attempts=2 eff=inner-only | 1:mic-and-inner/init=refused(2)
// 2:inner-only/start=accepted(0)*". Ends with "stopped=consent" when the ladder
// stopped because the user cancelled or the platform refused authorisation.
std::string CaptureAttemptLog();

// Frame-drop accounting: "state=started-silent frames=0 first=pending
// beforeAnnounce=12 waitingKeyFrame=7 pickerHold=0 overflow=0 fwdTimeout=0
// dropEvents=19". The state term is what keeps "established but nothing arrived"
// apart from "never established".
std::string CaptureDropStats();

// The display the frame size was derived from, and the size written into the
// capture configuration: "display=0 panel=2560x1600 frame=1280x720 source=panel".
std::string CaptureDisplayInfo();

// The authorisation outcome: "consent=canceled terminal=yes reason=user-canceled".
std::string CaptureConsentOutcome();

// CaptureRate is the live throughput reading the status strip shows.
//
// It is a snapshot of differences, not of counters: the page asks once a second
// and the arithmetic happens here, on values that are cheap to read, because a
// page-side subtraction over a shared counter cannot tell a stalled encoder from
// a slow one. `kbps` is kilobits per second measured over the window since the
// previous call (0 until there is a window), `fps` likewise. `bytes` and
// `elapsedMs` are cumulative for the session, so the page can show "sent so far"
// without keeping its own clock across a restart.
//
// `srcW`/`srcH` are the content rectangle being encoded (a shared window is
// smaller than the panel), `encW`/`encH` the size the encoder was planned for,
// and `dropped` the frames discarded before the encoder ever saw them. All three
// are what turns "the number looks low" into a diagnosis.
struct CaptureRate {
    bool active = false;
    int32_t kbps = 0;
    double fps = 0.0;
    int64_t bytes = 0;
    int64_t elapsedMs = 0;
    int32_t srcW = 0;
    int32_t srcH = 0;
    int32_t encW = 0;
    int32_t encH = 0;
    int64_t dropped = 0;
};

// CaptureRateStats samples the encoder's counters. Cheap enough to call at 1 Hz:
// it reads four atomics and two integers, and takes no lock that the pump holds.
CaptureRate CaptureRateStats();

// PickerPending reports whether a running capture is still waiting for the user
// to choose a source in the system picker. It is true between the moment the
// platform reports the capture as live and the moment the chooser answers.
bool PickerPending();

// PickerNoSession is PresentPicker's "there is no live capture to present a
// chooser for". It is deliberately negative: 0 is AV_SCREEN_CAPTURE_ERR_OK, and
// returning 0 here made the page read a retired share as a chooser that had
// been shown, so it stopped retrying and the picker never appeared again.
constexpr int32_t kPickerNoSession = -1;

// PresentPicker asks the platform to show its source chooser for the running
// capture. It must be called from the UI thread: presenting the chooser from a
// recorder callback thread shows nothing and reports no error, which is exactly
// the "tapping the picker does nothing" symptom. Returns 0 when the request was
// accepted, kPickerNoSession when nothing live can present one, otherwise the
// platform error code.
int32_t PresentPicker();

// ---------------------------------------------------------------------------
// Picker retry policy, in its own translation unit so it can be tested without
// the device SDK.
//
// This is the decision that made the chooser look permanently broken: the
// original code consumed the "a chooser is wanted" flag *before* asking the
// platform and never restored it on refusal, so the page's retry loop saw
// "nothing pending", reset its own counter, and gave up after a single attempt
// even though the first refusal is a normal STARTED-race that clears on its own
// a moment later.
// ---------------------------------------------------------------------------

enum class PickerRetry {
    // The platform accepted the request; stop asking.
    Accepted,
    // Refused and worth asking again; the intent must stay set.
    Retry,
    // Refused in a way that will not clear; stop asking and report it.
    GiveUp,
};

// NextPickerRetry decides what to do after a presentation attempt. `code` is the
// platform result (0 = OK), `attempt` counts attempts including this one.
PickerRetry DecidePickerRetry(int32_t code, int32_t attempt, int32_t ceiling);

// ShouldResetPickerBudget reports whether the presentation budget has to be
// re-opened before a new request. The ceiling exists to stop the automatic
// retry loop from spinning; it must not be able to refuse a deliberate tap.
// Kept as a function because the first version got it wrong in a way no device
// could report: it reset only when nothing was pending, which the automatic path
// had already made false, so after the ceiling the manual button answered
// GiveUp forever.
bool ShouldResetPickerBudget(int32_t attempt, int32_t ceiling);

// AnyVideoStreamActive reports whether a sharing stream currently owns the
// screen capture session.
//
// OH_AVScreenCapture is effectively single-session per process: a second
// Create+Init while one recorder is live is accepted but produces no buffers.
// The local preview needs to know this before it tries, otherwise the page shows
// "capture produced nothing" when the real answer is "already in use".
bool AnyVideoStreamActive();

}  // namespace piik

#endif  // PIIK_SCREEN_CAPTURE_H
