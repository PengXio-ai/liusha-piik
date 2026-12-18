// Decisions of the capture start-up path, in a translation unit that does not
// include a single device header.
//
// Everything here used to live inside the OH_AVScreenCapture callbacks. Those
// decisions fail *silently*: the code compiles, the device runs, and the only
// symptom is a wrong conclusion on screen ("started but no data" reported as
// "start failed", a cancelled consent reported as an error). Such a defect
// cannot be caught by a build and cannot be read off a device log, so the
// decision itself is factored out and asserted in entry/src/test.
//
// The unit is also the single source of truth for two things the platform code
// must not duplicate: the order the audio candidates are tried in (D2) and the
// display the frame size is derived from (D3).
#ifndef PIIK_CAPTURE_PLAN_H
#define PIIK_CAPTURE_PLAN_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace piik {

// ---------------------------------------------------------------------------
// Audio source candidates (D2)
// ---------------------------------------------------------------------------

// Values mirror OH_AudioCaptureSourceType exactly, so the platform code can
// convert without a lookup table that could drift. `Invalid` is the platform's
// "Invalid audio source": its header says nothing about using it to mean "do
// not capture this source", and the on-device probe found that Init validates
// the audio block and refuses configurations that are not legal enumerations.
enum class AudioSource : int32_t {
    Invalid = -1,
    Mic = 1,
    AllPlayback = 2,
};

struct AudioCandidate {
    const char* name;
    AudioSource mic;
    AudioSource inner;
    // Explicitly disabling the microphone is part of the proven configuration:
    // the platform enables it by default, and this stream never wants it.
    bool microphoneEnabled;
};

// Ordered best-first. The probe-proven pair (legal enumerations, microphone
// explicitly off) is first; the invalid-enumeration pair is the last-resort
// fallback. Keeping the fallback at all is deliberate: FR-002 wants the start to
// converge over several candidates rather than assume one.
const std::vector<AudioCandidate>& AudioCandidates();

// How one candidate attempt ended.
enum class AttemptOutcome : int32_t {
    Accepted = 0,
    // The platform refused this configuration; the next candidate is worth
    // trying.
    Refused = 1,
    // The user cancelled the consent dialog, or the platform refused the
    // session for want of authorisation. Terminal: retrying another audio
    // configuration re-opens the same dialog (D7).
    ConsentDeclined = 2,
};

// AV_SCREEN_CAPTURE_ERR_OPERATE_NOT_PERMIT, duplicated here because this unit
// must not include the device SDK. screen_capture.cpp static_asserts that the
// two stay equal.
constexpr int32_t kOperateNotPermitCode = 2;

// Classifies a failed start step. Only the *start* step turns
// OPERATE_NOT_PERMIT into a consent outcome: at Init the same code means the
// configuration was refused, and short-circuiting there would skip the
// fallbacks for a config problem that has nothing to do with the user.
AttemptOutcome ClassifyAttemptFailure(const std::string& stage, int32_t code);

// False for Accepted and for ConsentDeclined. This is the short-circuit of D7:
// the loop stops instead of asking for consent once per candidate.
bool ShouldTryNextCandidate(AttemptOutcome outcome);

const char* AttemptOutcomeName(AttemptOutcome outcome);

// ---------------------------------------------------------------------------
// Attempt log and the diagnostic triple (FR-002 / FR-003 / FR-006)
// ---------------------------------------------------------------------------

// One candidate attempt. Kept per attempt rather than overwritten: the last
// failure alone cannot say which configuration actually took effect.
struct AttemptRecord {
    std::string name;
    std::string stage;
    AttemptOutcome outcome = AttemptOutcome::Refused;
    int32_t code = 0;
    bool effective = false;
};

// The configuration in force for one attempt, in the form the status strip
// shows. FR-003's third term is this: a stage and a code without knowing what
// was configured still leaves the reader guessing.
struct ConfigSummary {
    std::string audio;
    bool microphoneEnabled = false;
    uint64_t displayId = 0;
    int32_t frameWidth = 0;
    int32_t frameHeight = 0;
    int32_t framerate = 0;
    int32_t bitrate = 0;
};

std::string FormatConfigSummary(const ConfigSummary& summary);

// stage + code + config. "Complete" is a hard requirement (FR-003): a triple
// with a missing term is treated as an incomplete report, not as a shorter one.
struct DiagnosticTriple {
    std::string stage;
    int32_t code = 0;
    bool codeKnown = false;
    std::string config;
};

bool TripleComplete(const DiagnosticTriple& triple);
std::string FormatTriple(const DiagnosticTriple& triple);

std::string FormatAttemptLog(const std::vector<AttemptRecord>& attempts);

// ---------------------------------------------------------------------------
// Display and frame size (D3)
// ---------------------------------------------------------------------------

// The display the panel size was read from and the display written into the
// capture configuration are the same one, by construction.
struct DisplayPlan {
    uint64_t displayId = 0;
    int32_t panelWidth = 0;
    int32_t panelHeight = 0;
    int32_t frameWidth = 0;
    int32_t frameHeight = 0;
    // False when the default display could not be queried: the plan then falls
    // back to the historic display 0 and the requested size, and says so.
    bool panelKnown = false;
};

// Resolves the display id together with the frame size derived from it. The
// previous code queried the panel of the default display but hard-coded display
// 0 into the capture configuration, which is only equivalent on a single-display
// device.
DisplayPlan ResolveDisplayPlan(bool defaultDisplayKnown, uint64_t defaultDisplayId, int32_t panelWidth,
                               int32_t panelHeight, int32_t requestedWidth, int32_t requestedHeight);

// "display=0 panel=2560x1600 frame=1280x720 source=panel"
// "display=0 panel=unavailable frame=2560x1600 source=request"
std::string FormatDisplayInfo(const DisplayPlan& plan);

// ---------------------------------------------------------------------------
// Frame gating and drop accounting (D4 / FR-005)
// ---------------------------------------------------------------------------

enum class FrameAction : int32_t {
    // The source chooser is up: the platform is describing the whole home
    // screen, which must not be published.
    DropPickerHold = 0,
    // The bridge does not know this stream's format yet. The unit is retained
    // in the bounded key-frame buffer instead of being lost: the IDR the
    // encoder emits at start-up arrives exactly in this window.
    BufferBeforeAnnounce = 1,
    // Waiting for the first key frame, inside the bounded window.
    DropWaitingKeyFrame = 2,
    Forward = 3,
    // The bounded wait expired with no key frame: a predicted frame is
    // forwarded so the share is not black until the next IDR.
    ForwardAfterTimeout = 4,
};

struct FrameGate {
    bool holdingForPicker = false;
    bool announced = false;
    bool sawKeyFrame = false;
    bool keyWindowExpired = false;
};

FrameAction DecideFrameAction(const FrameGate& gate, bool keyFrame);

struct DropTally {
    int64_t beforeAnnounce = 0;
    int64_t waitingKeyFrame = 0;
    int64_t pickerHold = 0;
    int64_t bufferOverflow = 0;
    int64_t forwardedAfterTimeout = 0;
    // Existing statistics, carried here so one read answers the whole question.
    int64_t totalFrames = 0;
    // -1 until the first unit is forwarded.
    int64_t firstFrameMs = -1;
};

void AddDrop(DropTally* tally, FrameAction action);

// Per-class total, so a unit evicted from the retention window appears in both
// beforeAnnounce (it entered the window) and bufferOverflow (it was lost there).
// The number is a count of classified events, not of distinct frames; the
// individual counters are the precise ones.
int64_t TotalDrops(const DropTally& tally);

// Ceilings of the pre-announcement buffer: about a second of pictures, or a
// byte budget, whichever comes first. Both are needed: frame count alone lets a
// 4K key frame grow without bound, byte count alone lets a long idle run of
// tiny predicted frames pin thousands of entries.
constexpr int64_t kKeyBufferFrames = 30;
constexpr int64_t kKeyBufferBytes = 3 * 1024 * 1024;

// How many of the oldest retained units have to be released to satisfy both
// ceilings. The newest unit is never evicted, so a single unit larger than the
// whole budget still makes progress instead of spinning.
int32_t KeyBufferEvictions(const std::vector<int64_t>& unitBytes, int64_t frameLimit, int64_t byteLimit);

enum class SessionState : int32_t {
    Idle = 0,
    Starting = 1,
    // The session was never established.
    Failed = 2,
    // The session is established and has delivered nothing. This is the state
    // that used to be reported as a failure.
    StartedSilent = 3,
    Streaming = 4,
    // Consent was cancelled or refused: a terminal outcome, not a failure.
    Declined = 5,
};

// `stage` is the native stage string ("idle", "starting", "started", "failed",
// "declined"). A terminal consent state wins over the stage, because the stream
// record may still say "started" when the user closes the dialog.
SessionState ClassifySession(const std::string& stage, int64_t frames, int32_t consent);
const char* SessionStateName(SessionState state);

// "state=started-silent frames=0 first=pending beforeAnnounce=12
//  waitingKeyFrame=7 pickerHold=0 overflow=0 fwdTimeout=0 dropEvents=19"
std::string FormatDropStats(SessionState state, const DropTally& tally);

// ---------------------------------------------------------------------------
// Consent (D7 / FR-011)
// ---------------------------------------------------------------------------

enum class ConsentState : int32_t {
    Unknown = 0,
    Granted = 1,
    // The user dismissed the consent dialog. Not an error.
    Canceled = 2,
    // The platform refused the session for want of authorisation.
    Denied = 3,
};

const char* ConsentName(ConsentState state);
// True for Canceled and Denied: both end the attempt and must not be written
// into "the last capture failure".
bool ConsentIsTerminal(ConsentState state);
// "consent=granted terminal=no reason=none"
std::string FormatConsentOutcome(ConsentState state);

// ---------------------------------------------------------------------------
// Microphone (FR-007)
// ---------------------------------------------------------------------------

enum class MicStage : int32_t {
    Idle = 0,
    Builder = 1,
    Generated = 2,
    Started = 3,
};

enum class MicDiagnosis : int32_t {
    Idle = 0,
    // The permission is not granted; starting again will not help until it is.
    PermissionMissing = 1,
    // The platform refused to start the capturer, with a code.
    Refused = 2,
    // Started, no callback has arrived: distinct from Refused.
    StartedSilent = 3,
    Running = 4,
};

struct MicSnapshot {
    MicStage stage = MicStage::Idle;
    bool permissionGranted = false;
    int32_t code = 0;
    bool callbacksSeen = false;
    int64_t callbacks = 0;
};

MicDiagnosis ClassifyMicrophone(const MicSnapshot& snapshot);
const char* MicDiagnosisName(MicDiagnosis diagnosis);
// "mic=started-silent stage=started code=0 permission=granted callbacks=0"
std::string FormatMicDiagnostics(const MicSnapshot& snapshot);

// ---------------------------------------------------------------------------
// String hygiene
// ---------------------------------------------------------------------------

// One line, bounded. The status strip is a single line and the complete text is
// what the log panel carries; an unbounded diagnostic would be truncated
// mid-field by the UI and hide the end of the triple.
constexpr size_t kDiagnosticMaxChars = 320;

// Truncates to at most maxChars bytes including the trailing "...", without
// splitting a UTF-8 sequence (the native string is handed to ArkTS as UTF-8).
std::string ClampDiagnostic(const std::string& text, size_t maxChars = kDiagnosticMaxChars);

}  // namespace piik

#endif  // PIIK_CAPTURE_PLAN_H