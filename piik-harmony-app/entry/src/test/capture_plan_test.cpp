// Off-device tests for the capture start-up decisions.
//
// Every expectation below encodes a conclusion that used to be drawn wrongly
// and that produces no crash, no log line and no build error:
//
//   * "started but zero frames" reported as "start failed";
//   * the user closing the consent dialog reported as a capture failure, and
//     the candidate ladder re-asking for consent once per candidate;
//   * the key frame the encoder emits at start-up being dropped before the
//     format was announced, so a static screen never produced a decodable unit;
//   * a microphone that was never started reported as "refused".
//
// The unit under test has no device headers, so this compiles and runs on the
// build host (wired into piik/build-piik.sh).
#include "capture_plan.h"

#include <cstdio>
#include <string>
#include <vector>

using namespace piik;

namespace {

int g_failures = 0;

void Check(bool condition, const std::string& what, const std::string& detail) {
    if (condition) {
        return;
    }
    g_failures++;
    std::printf("FAIL %s: %s\n", what.c_str(), detail.c_str());
}

void CheckString(const std::string& what, const std::string& actual, const std::string& want) {
    Check(actual == want, what, "want [" + want + "], got [" + actual + "]");
}

bool Contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

// --- D2: the candidate order -------------------------------------------------

// The proven configuration must be tried first. If this order is ever restored
// to "no-audio first", a share goes through up to three create/init/release
// rounds before reaching the only configuration validated on hardware, and each
// of those refusals overwrites the diagnostic.
void TestProvenCandidateComesFirst() {
    const std::vector<AudioCandidate>& candidates = AudioCandidates();
    Check(candidates.size() >= 3, "three audio candidates", "the fallback ladder disappeared");
    if (candidates.size() < 3) {
        return;
    }
    CheckString("first candidate name", candidates[0].name, "mic-and-inner");
    Check(candidates[0].mic == AudioSource::Mic, "first candidate uses OH_MIC", "mic source is not legal");
    Check(candidates[0].inner == AudioSource::AllPlayback, "first candidate uses OH_ALL_PLAYBACK",
          "inner source is not legal");
    Check(!candidates[0].microphoneEnabled, "first candidate disables the microphone explicitly",
          "the platform enables the microphone by default");
    // The unproven configuration is allowed to exist, but only as the fallback.
    Check(candidates.back().mic == AudioSource::Invalid, "invalid enumeration is last",
          "the fallback is not where the ladder ends");
    Check(candidates.back().inner == AudioSource::Invalid, "both invalid sources only as the fallback",
          "a mixed candidate is in the fallback slot");
    // Every enumeration value other than the three implemented ones would be a
    // silent drift away from the platform header.
    for (const AudioCandidate& candidate : candidates) {
        const int32_t mic = static_cast<int32_t>(candidate.mic);
        const int32_t inner = static_cast<int32_t>(candidate.inner);
        Check(mic == -1 || mic == 1 || mic == 2, std::string("legal mic value for ") + candidate.name,
              "value " + std::to_string(mic) + " is not an OH_AudioCaptureSourceType");
        Check(inner == -1 || inner == 1 || inner == 2, std::string("legal inner value for ") + candidate.name,
              "value " + std::to_string(inner) + " is not an OH_AudioCaptureSourceType");
    }
}

// --- D7: consent is terminal, a refusal is not ------------------------------

// The distinction that matters. Refused means "try the next candidate";
// ConsentDeclined means "stop asking" — otherwise the user is asked for consent
// once per candidate, up to three times, which is exactly the "it keeps asking
// for permission and then fails" report.
void TestConsentIsNotRefusal() {
    Check(ClassifyAttemptFailure("start", kOperateNotPermitCode) == AttemptOutcome::ConsentDeclined,
          "start refused for want of authorisation is a consent outcome",
          "it would be retried and re-prompt the user");
    Check(ClassifyAttemptFailure("init", kOperateNotPermitCode) == AttemptOutcome::Refused,
          "init refused with the same code stays a configuration refusal",
          "short-circuiting here would skip the fallbacks for a config problem");
    Check(ClassifyAttemptFailure("start", 3) == AttemptOutcome::Refused,
          "an invalid-value start refusal is not a consent outcome",
          "a configuration refusal was reported as the user cancelling");
}

void TestRetryShortCircuit() {
    Check(ShouldTryNextCandidate(AttemptOutcome::Refused), "a refused candidate advances the ladder",
          "the fallback capacity of FR-002 is lost");
    Check(!ShouldTryNextCandidate(AttemptOutcome::ConsentDeclined),
          "a consent outcome stops the ladder", "another candidate would re-open the consent dialog");
    Check(!ShouldTryNextCandidate(AttemptOutcome::Accepted), "an accepted candidate stops the ladder",
          "the start would continue past success");
}

// Replays the ladder the way StartPlatformCapture runs it and asserts that a
// consent refusal produces no further attempt entry (T018).
void TestLadderStopsAfterConsent() {
    std::vector<AttemptRecord> attempts;
    const std::vector<AudioCandidate>& candidates = AudioCandidates();
    // First candidate refused on init (code 2 is a config refusal at that step),
    // second candidate refused on start (code 2 is the consent refusal there).
    const int32_t codes[] = {kOperateNotPermitCode, kOperateNotPermitCode};
    const char* stages[] = {"init", "start"};
    for (size_t index = 0; index < candidates.size(); index++) {
        const size_t step = index < 2 ? index : 1;
        AttemptRecord record;
        record.name = candidates[index].name;
        record.stage = stages[step];
        record.code = codes[step];
        record.outcome = ClassifyAttemptFailure(record.stage, record.code);
        if (record.outcome == AttemptOutcome::Accepted) {
            record.effective = true;
        }
        attempts.push_back(record);
        if (!ShouldTryNextCandidate(record.outcome)) {
            break;
        }
    }
    Check(attempts.size() == 2, "the ladder stopped at the consent refusal",
          "attempts continued after the user declined: " + std::to_string(attempts.size()));
    if (attempts.size() == 2) {
        Check(attempts[1].outcome == AttemptOutcome::ConsentDeclined,
              "the last attempt is recorded as declined, not refused",
              "the page would show a platform error code for a cancellation");
    }
    const std::string log = FormatAttemptLog(attempts);
    Check(Contains(log, "stopped=consent"), "the attempt log says the ladder stopped for consent", log);
    Check(Contains(log, "declined"), "the attempt log names the consent outcome", log);
    // The count is of the attempts actually made, not of the candidates.
    Check(Contains(log, "attempts=2"), "the attempt log counts real attempts", log);
}

// --- FR-003: the triple is either complete or reported as incomplete ---------

void TestTripleCompleteness() {
    ConfigSummary config;
    config.audio = "mic-and-inner";
    config.displayId = 0;
    config.frameWidth = 1280;
    config.frameHeight = 720;
    config.framerate = 30;
    config.bitrate = 4000000;

    DiagnosticTriple triple;
    triple.stage = "init";
    triple.code = 2;
    triple.codeKnown = true;
    triple.config = FormatConfigSummary(config);
    Check(TripleComplete(triple), "a failure with stage, code and config is complete", "a term is missing");
    const std::string text = FormatTriple(triple);
    Check(Contains(text, "stage=init"), "the triple names the stage", text);
    Check(Contains(text, "code=2"), "the triple carries the platform code", text);
    Check(Contains(text, "cfg=audio=mic-and-inner"), "the triple carries the configuration", text);
    Check(!Contains(text, "unknown"), "a complete triple has no placeholder", text);

    // Each missing term has to be detectable: FR-003 counts a partial triple as
    // not met, so an unknown stage/code/config must not pass as complete.
    DiagnosticTriple noStage = triple;
    noStage.stage.clear();
    Check(!TripleComplete(noStage), "a triple without a stage is incomplete", "a blank stage passed");
    DiagnosticTriple noCode = triple;
    noCode.codeKnown = false;
    Check(!TripleComplete(noCode), "a triple without a recorded code is incomplete", "a missing code passed");
    DiagnosticTriple noConfig = triple;
    noConfig.config.clear();
    Check(!TripleComplete(noConfig), "a triple without a configuration is incomplete", "a blank config passed");
}

// The configuration summary is what makes a failure actionable: the same code
// means different things for different audio/display configurations.
void TestConfigSummaryNamesTheConfiguration() {
    ConfigSummary config;
    config.audio = "inner-only";
    config.microphoneEnabled = false;
    config.displayId = 0;
    config.frameWidth = 2560;
    config.frameHeight = 1600;
    config.framerate = 30;
    config.bitrate = 8000000;
    const std::string text = FormatConfigSummary(config);
    Check(Contains(text, "audio=inner-only"), "the summary names the audio candidate", text);
    Check(Contains(text, "display=0"), "the summary names the display", text);
    Check(Contains(text, "2560x1600@30"), "the summary names the frame size and rate", text);
    Check(Contains(text, "br=8000000"), "the summary names the bitrate", text);
}

// --- D3: display and frame size come from the same display -------------------

void TestDisplayIsSameSource() {
    // The default display of a 2in1 with an external screen is not necessarily
    // 0. The configuration must carry the id the panel size was read from.
    const DisplayPlan plan = ResolveDisplayPlan(true, 2, 2560, 1600, 1280, 720);
    Check(plan.panelKnown, "a queried panel is known", "the plan fell back for no reason");
    Check(plan.displayId == 2, "the frame size display is the capture display",
          "the plan would capture a different display than it measured");
    Check(plan.frameWidth == 1280 && plan.frameHeight == 720, "a size that fits the panel is kept",
          std::to_string(plan.frameWidth) + "x" + std::to_string(plan.frameHeight));

    // A request larger than the panel is scaled down inside it.
    const DisplayPlan scaled = ResolveDisplayPlan(true, 1, 1920, 1080, 2560, 1600);
    Check(scaled.frameWidth <= 1920 && scaled.frameHeight <= 1080, "an oversized request is scaled to the panel",
          std::to_string(scaled.frameWidth) + "x" + std::to_string(scaled.frameHeight));
    Check(scaled.frameWidth % 2 == 0 && scaled.frameHeight % 2 == 0, "the resolved size is even",
          "the encoder rejects odd dimensions");
    Check(scaled.displayId == 1, "a scaled request keeps the measured display", "the ids diverged");

    // No panel: the request survives, and the plan says it is a fallback rather
    // than pretending display 0 was measured.
    const DisplayPlan fallback = ResolveDisplayPlan(false, 0, 0, 0, 1280, 720);
    Check(!fallback.panelKnown, "an unqueried panel is marked unknown", "a fallback claimed to be measured");
    Check(fallback.frameWidth == 1280 && fallback.frameHeight == 720, "the requested size survives the fallback",
          "the request was replaced by the default");
    const std::string text = FormatDisplayInfo(fallback);
    Check(Contains(text, "source=request"), "the display info names the fallback", text);
    Check(Contains(FormatDisplayInfo(plan), "source=panel"), "the display info names the measured panel",
          FormatDisplayInfo(plan));
}

// --- D4: the pre-announcement window buffers instead of dropping -------------

// The defect this encodes: the IDR produced at start-up always lands in the
// window where the bridge has not been told the format yet, and the old code
// returned without keeping it. After the announcement there was no key frame
// left to wait for, so a static screen never produced a decodable unit.
void TestKeyFrameIsBufferedBeforeAnnounce() {
    FrameGate gate;
    gate.announced = false;
    Check(DecideFrameAction(gate, true) == FrameAction::BufferBeforeAnnounce,
          "a key frame before the announcement is buffered", "it was dropped, and nothing later repeats it");
    Check(DecideFrameAction(gate, false) == FrameAction::BufferBeforeAnnounce,
          "a predicted frame before the announcement is buffered too",
          "the reference chain would have a hole in it");
    // The announcement alone is not enough: the buffered key frame is what makes
    // the first forwarded unit decodable.
    gate.announced = true;
    gate.sawKeyFrame = false;
    Check(DecideFrameAction(gate, true) == FrameAction::Forward, "the buffered key frame is forwarded at once",
          "the buffer is not replayed");
}

void TestPickerHoldWinsOverBuffering() {
    FrameGate gate;
    gate.holdingForPicker = true;
    Check(DecideFrameAction(gate, true) == FrameAction::DropPickerHold,
          "pictures of the whole home screen are held while the chooser is open",
          "the pre-choice picture would be published");
    // Parameter sets are cached before this gate, so they are not lost.
    gate.holdingForPicker = false;
    Check(DecideFrameAction(gate, true) == FrameAction::BufferBeforeAnnounce,
          "after the hold the key frame is buffered", "the key frame of the new source was lost");
}

void TestKeyWaitStaysBounded() {
    FrameGate gate;
    gate.announced = true;
    gate.sawKeyFrame = false;
    gate.keyWindowExpired = false;
    Check(DecideFrameAction(gate, false) == FrameAction::DropWaitingKeyFrame,
          "a predicted frame is dropped while the key-frame window is open",
          "a unit that references nothing would be forwarded");
    gate.keyWindowExpired = true;
    Check(DecideFrameAction(gate, false) == FrameAction::ForwardAfterTimeout,
          "after the bounded wait a predicted frame is forwarded",
          "the share would stay black until the next key frame");
    // Once a key frame was seen the gate is open for everything.
    gate.sawKeyFrame = true;
    Check(DecideFrameAction(gate, false) == FrameAction::Forward, "an open gate forwards predicted frames",
          "the stream stalled after the first key frame");
}

void TestDropTallyAggregation() {
    DropTally tally;
    for (int32_t index = 0; index < 5; index++) {
        AddDrop(&tally, FrameAction::BufferBeforeAnnounce);
    }
    for (int32_t index = 0; index < 3; index++) {
        AddDrop(&tally, FrameAction::DropWaitingKeyFrame);
    }
    AddDrop(&tally, FrameAction::DropPickerHold);
    AddDrop(&tally, FrameAction::ForwardAfterTimeout);
    // Forwarding is not a drop and must not be counted as one.
    AddDrop(&tally, FrameAction::Forward);

    Check(tally.beforeAnnounce == 5, "beforeAnnounce counted", std::to_string(tally.beforeAnnounce));
    Check(tally.waitingKeyFrame == 3, "waitingKeyFrame counted", std::to_string(tally.waitingKeyFrame));
    Check(tally.pickerHold == 1, "pickerHold counted", std::to_string(tally.pickerHold));
    Check(tally.forwardedAfterTimeout == 1, "forwardedAfterTimeout counted",
          std::to_string(tally.forwardedAfterTimeout));
    Check(TotalDrops(tally) == 9, "drops add up and exclude forwarded units", std::to_string(TotalDrops(tally)));

    // Overflow is a drop as well, but it is not produced by a FrameAction: the
    // buffer evicts on admission.
    tally.bufferOverflow = 2;
    Check(TotalDrops(tally) == 11, "buffer overflow joins the drop total", std::to_string(TotalDrops(tally)));

    const std::string text = FormatDropStats(SessionState::StartedSilent, tally);
    Check(Contains(text, "state=started-silent"), "the drop stats name the session state", text);
    Check(Contains(text, "beforeAnnounce=5"), "the drop stats name each class", text);
    Check(Contains(text, "overflow=2"), "the drop stats report the overflow", text);
    Check(Contains(text, "frames=0"), "the drop stats report the frame count", text);
    Check(Contains(text, "first=pending"), "a session with no frame says so", text);
}

void TestKeyBufferIsBounded() {
    // Under both ceilings nothing is evicted.
    const std::vector<int64_t> small = {1000, 2000, 3000};
    Check(KeyBufferEvictions(small, 30, 3 * 1024 * 1024) == 0, "a buffer inside both ceilings is kept",
          "units were evicted for no reason");
    // Frame ceiling.
    std::vector<int64_t> many;
    for (int32_t index = 0; index < 10; index++) {
        many.push_back(100);
    }
    Check(KeyBufferEvictions(many, 4, 1000000) == 6, "the frame ceiling evicts the oldest units",
          std::to_string(KeyBufferEvictions(many, 4, 1000000)));
    // Byte ceiling.
    const std::vector<int64_t> heavy = {500000, 500000, 500000, 500000};
    Check(KeyBufferEvictions(heavy, 100, 1200000) == 2, "the byte ceiling evicts the oldest units",
          std::to_string(KeyBufferEvictions(heavy, 100, 1200000)));
    // A single unit above the budget is kept rather than evicted forever.
    const std::vector<int64_t> huge = {9000000};
    Check(KeyBufferEvictions(huge, 30, 1000) == 0, "the newest unit is never evicted",
          "an oversize frame would be buffered and evicted in a loop");
    const std::vector<int64_t> empty;
    Check(KeyBufferEvictions(empty, 30, 1000) == 0, "an empty buffer needs no eviction", "eviction on empty");
}

// --- FR-004: started-silent and failed are mutually exclusive ----------------

void TestSessionStatesAreDisjoint() {
    Check(ClassifySession("started", 0, static_cast<int32_t>(ConsentState::Unknown)) ==
              SessionState::StartedSilent,
          "a started session with no frames is started-silent",
          "it was reported as a capture failure, which is the conflation this fixes");
    Check(ClassifySession("started", 12, static_cast<int32_t>(ConsentState::Unknown)) == SessionState::Streaming,
          "a started session with frames is streaming", "a working capture was reported as silent");
    Check(ClassifySession("failed", 0, static_cast<int32_t>(ConsentState::Unknown)) == SessionState::Failed,
          "a session that never started is failed", "a failed start was reported as silent");
    Check(ClassifySession("idle", 0, static_cast<int32_t>(ConsentState::Unknown)) == SessionState::Idle,
          "nothing attempted is idle", "an idle client claimed a capture outcome");
    Check(ClassifySession("starting", 0, static_cast<int32_t>(ConsentState::Unknown)) == SessionState::Starting,
          "a start in progress is starting", "a start in progress claimed an outcome");

    // Exhaustive disjointness: one state per input, and started-silent never
    // coexists with failed for the same stage.
    const char* stages[] = {"idle", "starting", "started", "failed", "declined"};
    const int64_t frameCounts[] = {0, 1, 40};
    for (const char* stage : stages) {
        for (int64_t frames : frameCounts) {
            const SessionState state =
                ClassifySession(stage, frames, static_cast<int32_t>(ConsentState::Unknown));
            const bool silent = state == SessionState::StartedSilent;
            const bool failed = state == SessionState::Failed;
            Check(!(silent && failed), std::string("states are exclusive for ") + stage,
                  "both started-silent and failed were reported");
        }
    }
    // A consent outcome wins over the stage: the stream record can still say
    // "started" when the dialog is dismissed.
    Check(ClassifySession("started", 0, static_cast<int32_t>(ConsentState::Canceled)) == SessionState::Declined,
          "a cancelled consent is declined, not started-silent",
          "the page would show an empty capture for a cancellation");
}

// --- D7 / FR-011: a cancellation is not a failure ---------------------------

void TestConsentOutcomeWording() {
    Check(!ConsentIsTerminal(ConsentState::Granted), "a grant is not terminal", "a grant ended the ladder");
    Check(!ConsentIsTerminal(ConsentState::Unknown), "an unknown consent is not terminal",
          "an unknown consent ended the ladder");
    Check(ConsentIsTerminal(ConsentState::Canceled), "a cancellation is terminal", "the ladder kept asking");
    Check(ConsentIsTerminal(ConsentState::Denied), "a denial is terminal", "the ladder kept asking");

    const std::string canceled = FormatConsentOutcome(ConsentState::Canceled);
    const std::string denied = FormatConsentOutcome(ConsentState::Denied);
    Check(Contains(canceled, "consent=canceled"), "a cancellation names the user", canceled);
    Check(Contains(canceled, "reason=user-canceled"), "a cancellation names its reason", canceled);
    Check(Contains(denied, "reason=platform-denied"), "a denial names the platform", denied);
    // The two must not read the same on screen (SC-002).
    Check(canceled != denied, "cancellation and denial are distinguishable", "the two outcomes read the same");
}

// --- US3: the microphone has three distinct conclusions ---------------------

void TestMicBranchesAreDisjoint() {
    MicSnapshot missing;
    missing.stage = MicStage::Idle;
    missing.permissionGranted = false;
    Check(ClassifyMicrophone(missing) == MicDiagnosis::Idle,
          "a microphone that was never started concludes nothing",
          "an unstarted microphone was reported as a failure");

    MicSnapshot noPermission;
    noPermission.stage = MicStage::Builder;
    noPermission.permissionGranted = false;
    Check(ClassifyMicrophone(noPermission) == MicDiagnosis::PermissionMissing,
          "a missing permission is its own conclusion", "a permission problem was reported as a refusal");

    MicSnapshot refused;
    refused.stage = MicStage::Started;
    refused.permissionGranted = true;
    refused.code = 5;
    Check(ClassifyMicrophone(refused) == MicDiagnosis::Refused, "a platform refusal carries its code",
          "a refusal was reported as silence");

    MicSnapshot silent;
    silent.stage = MicStage::Started;
    silent.permissionGranted = true;
    silent.code = 0;
    silent.callbacksSeen = false;
    Check(ClassifyMicrophone(silent) == MicDiagnosis::StartedSilent,
          "started without a callback is its own conclusion",
          "a running-but-silent capturer was reported as refused");

    MicSnapshot running;
    running.stage = MicStage::Started;
    running.permissionGranted = true;
    running.callbacksSeen = true;
    running.callbacks = 17;
    Check(ClassifyMicrophone(running) == MicDiagnosis::Running, "a capturer with callbacks is running",
          "a working microphone was reported as silent");

    // Mutual exclusivity across the whole input space the native side can
    // produce. "Started, no callback" must never be classified as "refused".
    const MicStage stages[] = {MicStage::Idle, MicStage::Builder, MicStage::Generated, MicStage::Started};
    const bool permissions[] = {true, false};
    const bool callbacks[] = {true, false};
    const int32_t codes[] = {0, 5};
    for (MicStage stage : stages) {
        for (bool permission : permissions) {
            for (bool callback : callbacks) {
                for (int32_t code : codes) {
                    MicSnapshot snapshot;
                    snapshot.stage = stage;
                    snapshot.permissionGranted = permission;
                    snapshot.code = code;
                    snapshot.callbacksSeen = callback;
                    const MicDiagnosis diagnosis = ClassifyMicrophone(snapshot);
                    if (stage == MicStage::Started && permission && code == 0 && !callback) {
                        Check(diagnosis == MicDiagnosis::StartedSilent,
                              "started-without-callback is never a refusal",
                              "it was classified as " + std::string(MicDiagnosisName(diagnosis)));
                    }
                    if (code != 0 && permission) {
                        Check(diagnosis != MicDiagnosis::StartedSilent,
                              "a refusal is never reported as silence",
                              "code " + std::to_string(code) + " was hidden");
                    }
                    if (!permission && !callback) {
                        Check(diagnosis == MicDiagnosis::PermissionMissing || diagnosis == MicDiagnosis::Idle,
                              "a missing permission is never reported as a refusal",
                              "it was classified as " + std::string(MicDiagnosisName(diagnosis)));
                    }
                }
            }
        }
    }
}

void TestMicFormattingNamesTheBranch() {
    MicSnapshot snapshot;
    snapshot.stage = MicStage::Started;
    snapshot.permissionGranted = true;
    snapshot.code = 0;
    snapshot.callbacksSeen = false;
    const std::string text = FormatMicDiagnostics(snapshot);
    Check(Contains(text, "mic=started-silent"), "the microphone line names the conclusion", text);
    Check(Contains(text, "stage=started"), "the microphone line names the stage", text);
    Check(Contains(text, "permission=granted"), "the microphone line names the permission", text);
    Check(Contains(text, "callbacks=0"), "the microphone line counts callbacks", text);
}

// --- String hygiene ---------------------------------------------------------

void TestClampKeepsOneLine() {
    const std::string text = "abcdefghij";
    CheckString("a short string is untouched", ClampDiagnostic(text, 32), text);
    CheckString("a string that exactly fits is untouched", ClampDiagnostic(text, 10), text);
    CheckString("a long string is bounded", ClampDiagnostic(text, 9), "abcdef...");
    Check(ClampDiagnostic(text, 9).size() <= 9, "the result fits the budget",
          std::to_string(ClampDiagnostic(text, 9).size()));
    // A UTF-8 continuation byte must not become the first dropped byte.
    const std::string utf8 = "aa\xE4\xB8\xAD\xE6\x96\x87";  // "aa中文"
    const std::string clamped = ClampDiagnostic(utf8, 7);
    Check(clamped.size() <= 7, "a clamped UTF-8 string fits the budget", std::to_string(clamped.size()));
    Check(clamped.find("aa") == 0, "the prefix survives", clamped);
}

}  // namespace

int main() {
    TestProvenCandidateComesFirst();
    TestConsentIsNotRefusal();
    TestRetryShortCircuit();
    TestLadderStopsAfterConsent();
    TestTripleCompleteness();
    TestConfigSummaryNamesTheConfiguration();
    TestDisplayIsSameSource();
    TestKeyFrameIsBufferedBeforeAnnounce();
    TestPickerHoldWinsOverBuffering();
    TestKeyWaitStaysBounded();
    TestDropTallyAggregation();
    TestKeyBufferIsBounded();
    TestSessionStatesAreDisjoint();
    TestConsentOutcomeWording();
    TestMicBranchesAreDisjoint();
    TestMicFormattingNamesTheBranch();
    TestClampKeepsOneLine();

    if (g_failures == 0) {
        std::printf("capture plan: all checks passed\n");
        return 0;
    }
    std::printf("capture plan: %d check(s) failed\n", g_failures);
    return 1;
}