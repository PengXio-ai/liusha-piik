#include "capture_plan.h"

#include <algorithm>
#include <cstdio>

namespace piik {
namespace {

// Even and at least 2: the encoder rejects odd dimensions. Mirrors the rule in
// preview_math.cpp without pulling that unit in, so this one stays standalone.
int32_t EvenDimension(int32_t value) {
    if (value <= 2) {
        return 2;
    }
    const int32_t even = value - (value % 2);
    return even >= 2 ? even : 2;
}

}  // namespace

const std::vector<AudioCandidate>& AudioCandidates() {
    // Order is the decision (D2), not an implementation detail:
    //  1. Legal enumerations with the microphone explicitly off — what the
    //     on-device probe proved works.
    //  2. Legal inner source only, microphone left invalid.
    //  3. Both sources invalid — kept as the last-resort fallback for a platform
    //     that refuses audio altogether.
    static const std::vector<AudioCandidate> kCandidates = {
        {"mic-and-inner", AudioSource::Mic, AudioSource::AllPlayback, false},
        {"inner-only", AudioSource::Invalid, AudioSource::AllPlayback, false},
        {"no-audio", AudioSource::Invalid, AudioSource::Invalid, false},
    };
    return kCandidates;
}

AttemptOutcome ClassifyAttemptFailure(const std::string& stage, int32_t code) {
    // OPERATE_NOT_PERMIT while starting is the platform's way of saying "this
    // operation is not allowed", which on this path is the consent refusal. At
    // init the same code reports a refused configuration, so the fallbacks must
    // still run there.
    if (stage == "start" && code == kOperateNotPermitCode) {
        return AttemptOutcome::ConsentDeclined;
    }
    return AttemptOutcome::Refused;
}

bool ShouldTryNextCandidate(AttemptOutcome outcome) {
    return outcome == AttemptOutcome::Refused;
}

const char* AttemptOutcomeName(AttemptOutcome outcome) {
    switch (outcome) {
        case AttemptOutcome::Accepted:
            return "accepted";
        case AttemptOutcome::ConsentDeclined:
            return "declined";
        case AttemptOutcome::Refused:
        default:
            return "refused";
    }
}

std::string FormatConfigSummary(const ConfigSummary& summary) {
    char buffer[160];
    std::snprintf(buffer, sizeof(buffer), "audio=%s,mic=%s display=%llu %dx%d@%d br=%d",
                  summary.audio.empty() ? "unknown" : summary.audio.c_str(),
                  summary.microphoneEnabled ? "on" : "off", static_cast<unsigned long long>(summary.displayId),
                  summary.frameWidth, summary.frameHeight, summary.framerate, summary.bitrate);
    return buffer;
}

bool TripleComplete(const DiagnosticTriple& triple) {
    return !triple.stage.empty() && triple.codeKnown && !triple.config.empty();
}

std::string FormatTriple(const DiagnosticTriple& triple) {
    char head[96];
    std::snprintf(head, sizeof(head), "stage=%s code=%s%d cfg=",
                  triple.stage.empty() ? "unknown" : triple.stage.c_str(),
                  triple.codeKnown ? "" : "?", triple.code);
    std::string out = head;
    out += triple.config.empty() ? "unknown" : triple.config;
    return out;
}

std::string FormatAttemptLog(const std::vector<AttemptRecord>& attempts) {
    if (attempts.empty()) {
        return "attempts=0 eff=none";
    }
    std::string out = "attempts=" + std::to_string(attempts.size());
    out += " eff=";
    std::string effective;
    for (const AttemptRecord& attempt : attempts) {
        if (attempt.effective) {
            effective = attempt.name;
            break;
        }
    }
    out += effective.empty() ? "none" : effective;
    out += " |";
    int32_t index = 0;
    bool declined = false;
    for (const AttemptRecord& attempt : attempts) {
        ++index;
        char step[96];
        std::snprintf(step, sizeof(step), " %d:%s/%s=%s(%d)", index, attempt.name.c_str(),
                      attempt.stage.empty() ? "?" : attempt.stage.c_str(),
                      AttemptOutcomeName(attempt.outcome), attempt.code);
        out += step;
        if (attempt.effective) {
            out += "*";
        }
        if (attempt.outcome == AttemptOutcome::ConsentDeclined) {
            declined = true;
        }
    }
    // Says explicitly that the ladder stopped rather than ran out of
    // candidates: the two look identical otherwise.
    if (declined) {
        out += " stopped=consent";
    }
    return out;
}

DisplayPlan ResolveDisplayPlan(bool defaultDisplayKnown, uint64_t defaultDisplayId, int32_t panelWidth,
                               int32_t panelHeight, int32_t requestedWidth, int32_t requestedHeight) {
    DisplayPlan plan;
    plan.panelKnown = defaultDisplayKnown && panelWidth > 0 && panelHeight > 0;
    if (!plan.panelKnown) {
        // No panel to fit into: keep the requested size and the historic
        // display 0, but record that this is a fallback rather than a decision.
        plan.frameWidth = EvenDimension(requestedWidth);
        plan.frameHeight = EvenDimension(requestedHeight);
        return plan;
    }
    plan.displayId = defaultDisplayId;
    plan.panelWidth = panelWidth;
    plan.panelHeight = panelHeight;
    int32_t width = requestedWidth;
    int32_t height = requestedHeight;
    if (width <= 0 || height <= 0) {
        width = panelWidth;
        height = panelHeight;
    }
    if (width > panelWidth || height > panelHeight) {
        const double scale = std::min(static_cast<double>(panelWidth) / width,
                                      static_cast<double>(panelHeight) / height);
        width = static_cast<int32_t>(width * scale);
        height = static_cast<int32_t>(height * scale);
    }
    width = std::min(EvenDimension(width), EvenDimension(panelWidth));
    height = std::min(EvenDimension(height), EvenDimension(panelHeight));
    plan.frameWidth = width;
    plan.frameHeight = height;
    return plan;
}

std::string FormatDisplayInfo(const DisplayPlan& plan) {
    char buffer[160];
    if (plan.panelKnown) {
        std::snprintf(buffer, sizeof(buffer), "display=%llu panel=%dx%d frame=%dx%d source=panel",
                      static_cast<unsigned long long>(plan.displayId), plan.panelWidth, plan.panelHeight,
                      plan.frameWidth, plan.frameHeight);
    } else {
        std::snprintf(buffer, sizeof(buffer), "display=%llu panel=unavailable frame=%dx%d source=request",
                      static_cast<unsigned long long>(plan.displayId), plan.frameWidth, plan.frameHeight);
    }
    return buffer;
}

FrameAction DecideFrameAction(const FrameGate& gate, bool keyFrame) {
    // Order matters and is the whole point of the fix: the source chooser hold
    // wins (those pictures are the wrong surface), then the pre-announcement
    // window buffers instead of dropping, and only then does the key-frame wait
    // apply.
    if (gate.holdingForPicker) {
        return FrameAction::DropPickerHold;
    }
    if (!gate.announced) {
        return FrameAction::BufferBeforeAnnounce;
    }
    if (gate.sawKeyFrame || keyFrame) {
        return FrameAction::Forward;
    }
    if (gate.keyWindowExpired) {
        return FrameAction::ForwardAfterTimeout;
    }
    return FrameAction::DropWaitingKeyFrame;
}

void AddDrop(DropTally* tally, FrameAction action) {
    if (tally == nullptr) {
        return;
    }
    switch (action) {
        case FrameAction::DropPickerHold:
            ++tally->pickerHold;
            break;
        case FrameAction::BufferBeforeAnnounce:
            ++tally->beforeAnnounce;
            break;
        case FrameAction::DropWaitingKeyFrame:
            ++tally->waitingKeyFrame;
            break;
        case FrameAction::ForwardAfterTimeout:
            ++tally->forwardedAfterTimeout;
            break;
        case FrameAction::Forward:
        default:
            break;
    }
}

int64_t TotalDrops(const DropTally& tally) {
    return tally.beforeAnnounce + tally.waitingKeyFrame + tally.pickerHold + tally.bufferOverflow;
}

int32_t KeyBufferEvictions(const std::vector<int64_t>& unitBytes, int64_t frameLimit, int64_t byteLimit) {
    if (unitBytes.empty()) {
        return 0;
    }
    int64_t frames = static_cast<int64_t>(unitBytes.size());
    int64_t bytes = 0;
    for (int64_t size : unitBytes) {
        bytes += size;
    }
    int32_t evicted = 0;
    size_t index = 0;
    // The newest unit is always kept. Without that rule a single unit larger
    // than the byte budget would be evicted immediately and the caller would
    // buffer, evict, buffer, ... forever on the same frame.
    while ((frames > frameLimit || bytes > byteLimit) && frames > 1) {
        bytes -= unitBytes[index];
        ++index;
        --frames;
        ++evicted;
    }
    return evicted;
}

SessionState ClassifySession(const std::string& stage, int64_t frames, int32_t consent) {
    const ConsentState consentState = static_cast<ConsentState>(consent);
    if (ConsentIsTerminal(consentState)) {
        return SessionState::Declined;
    }
    if (stage == "failed") {
        return SessionState::Failed;
    }
    if (stage == "declined") {
        return SessionState::Declined;
    }
    if (stage == "idle") {
        return SessionState::Idle;
    }
    if (stage == "starting") {
        return SessionState::Starting;
    }
    if (stage == "started") {
        // A started session with zero frames is its own outcome (FR-004). It
        // must never be folded into Failed: that is the conflation that made
        // every previous regression look like "capture failed".
        return frames > 0 ? SessionState::Streaming : SessionState::StartedSilent;
    }
    return SessionState::Idle;
}

const char* SessionStateName(SessionState state) {
    switch (state) {
        case SessionState::Idle:
            return "idle";
        case SessionState::Starting:
            return "starting";
        case SessionState::Failed:
            return "failed";
        case SessionState::StartedSilent:
            return "started-silent";
        case SessionState::Declined:
            return "declined";
        case SessionState::Streaming:
        default:
            return "streaming";
    }
}

std::string FormatDropStats(SessionState state, const DropTally& tally) {
    const std::string first =
        tally.firstFrameMs < 0 ? std::string("pending") : std::to_string(tally.firstFrameMs) + "ms";
    char buffer[260];
    std::snprintf(buffer, sizeof(buffer),
                  "state=%s frames=%lld first=%s beforeAnnounce=%lld waitingKeyFrame=%lld pickerHold=%lld "
                  "overflow=%lld fwdTimeout=%lld dropEvents=%lld",
                  SessionStateName(state), static_cast<long long>(tally.totalFrames), first.c_str(),
                  static_cast<long long>(tally.beforeAnnounce), static_cast<long long>(tally.waitingKeyFrame),
                  static_cast<long long>(tally.pickerHold), static_cast<long long>(tally.bufferOverflow),
                  static_cast<long long>(tally.forwardedAfterTimeout), static_cast<long long>(TotalDrops(tally)));
    return buffer;
}

const char* ConsentName(ConsentState state) {
    switch (state) {
        case ConsentState::Granted:
            return "granted";
        case ConsentState::Canceled:
            return "canceled";
        case ConsentState::Denied:
            return "denied";
        case ConsentState::Unknown:
        default:
            return "unknown";
    }
}

bool ConsentIsTerminal(ConsentState state) {
    return state == ConsentState::Canceled || state == ConsentState::Denied;
}

std::string FormatConsentOutcome(ConsentState state) {
    char buffer[96];
    std::snprintf(buffer, sizeof(buffer), "consent=%s terminal=%s reason=%s", ConsentName(state),
                  ConsentIsTerminal(state) ? "yes" : "no",
                  state == ConsentState::Canceled ? "user-canceled"
                  : state == ConsentState::Denied ? "platform-denied"
                                                  : "none");
    return buffer;
}

MicDiagnosis ClassifyMicrophone(const MicSnapshot& snapshot) {
    if (snapshot.stage == MicStage::Idle) {
        // Nothing was attempted, so nothing can be concluded. Reporting
        // "refused" here is what makes a microphone that was never asked for
        // look like a failure.
        return MicDiagnosis::Idle;
    }
    // Callbacks win over the permission flag: a grant can arrive between the
    // check and the start, and audio actually arriving is proof it works.
    if (snapshot.stage == MicStage::Started && snapshot.callbacksSeen) {
        return MicDiagnosis::Running;
    }
    if (!snapshot.permissionGranted) {
        return MicDiagnosis::PermissionMissing;
    }
    if (snapshot.code != 0) {
        return MicDiagnosis::Refused;
    }
    if (snapshot.stage == MicStage::Started) {
        return MicDiagnosis::StartedSilent;
    }
    return MicDiagnosis::Idle;
}

const char* MicDiagnosisName(MicDiagnosis diagnosis) {
    switch (diagnosis) {
        case MicDiagnosis::PermissionMissing:
            return "permission-missing";
        case MicDiagnosis::Refused:
            return "refused";
        case MicDiagnosis::StartedSilent:
            return "started-silent";
        case MicDiagnosis::Running:
            return "running";
        case MicDiagnosis::Idle:
        default:
            return "idle";
    }
}

std::string FormatMicDiagnostics(const MicSnapshot& snapshot) {
    const char* stage = "idle";
    switch (snapshot.stage) {
        case MicStage::Builder:
            stage = "builder";
            break;
        case MicStage::Generated:
            stage = "generated";
            break;
        case MicStage::Started:
            stage = "started";
            break;
        case MicStage::Idle:
        default:
            break;
    }
    char buffer[176];
    std::snprintf(buffer, sizeof(buffer), "mic=%s stage=%s code=%d permission=%s callbacks=%lld",
                  MicDiagnosisName(ClassifyMicrophone(snapshot)), stage, snapshot.code,
                  snapshot.permissionGranted ? "granted" : "denied",
                  static_cast<long long>(snapshot.callbacks));
    return buffer;
}

std::string ClampDiagnostic(const std::string& text, size_t maxChars) {
    if (maxChars < 4 || text.size() <= maxChars) {
        return text;
    }
    size_t cut = maxChars - 3;
    // Do not cut in the middle of a UTF-8 sequence: the result is handed to
    // ArkTS as a UTF-8 string, and a broken sequence would either be replaced or
    // rejected by the JS engine.
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) {
        --cut;
    }
    return text.substr(0, cut) + "...";
}

}  // namespace piik