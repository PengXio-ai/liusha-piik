// Off-device tests for the screen-share picker retry policy.
//
// The failure this covers never crashes and never logs an error: the system
// chooser simply does not appear, and the only symptom is "tapping share does
// nothing". That is why the decision has to be exercised here rather than
// discovered again on a device.
//
// Both defects that were fixed are encoded below as explicit expectations:
//
//   * A refusal that clears on its own must keep the request alive. The old
//     code cleared the flag before asking and never restored it, so the page's
//     retry loop saw "nothing pending" and stopped after one attempt.
//   * A refusal that cannot clear must stop immediately. Retrying it only
//     stacks refused calls and leaves the user staring at a stalled share.
#include "screen_capture.h"

#include <cstdio>
#include <string>

using piik::DecidePickerRetry;
using piik::PickerRetry;
using piik::ShouldResetPickerBudget;

namespace {

int g_failures = 0;

void Check(bool condition, const std::string& what, const std::string& detail) {
    if (condition) {
        return;
    }
    g_failures++;
    std::printf("FAIL %s: %s\n", what.c_str(), detail.c_str());
}

void CheckRetry(const std::string& what, PickerRetry actual, PickerRetry want) {
    const char* names[] = {"Accepted", "Retry", "GiveUp"};
    const int a = static_cast<int>(actual);
    const int w = static_cast<int>(want);
    Check(a == w, what, std::string("want ") + names[w] + ", got " + names[a]);
}

// Platform codes, from native_avscreen_capture_errors.h.
constexpr int32_t kOk = 0;
constexpr int32_t kOperateNotPermit = 2;
constexpr int32_t kInvalidVal = 3;
constexpr int32_t kInvalidState = 8;
constexpr int32_t kUnsupport = 9;

constexpr int32_t kCeiling = 12;

// The request was accepted: nothing left to ask for.
void TestAcceptStopsAsking() {
    CheckRetry("ok on first attempt", DecidePickerRetry(kOk, 1, kCeiling), PickerRetry::Accepted);
    // Acceptance after several refusals must also stop, not fall through to a
    // retry because the count is high.
    CheckRetry("ok on the last allowed attempt", DecidePickerRetry(kOk, kCeiling, kCeiling),
               PickerRetry::Accepted);
}

// The whole point of the fix: INVALID_STATE is the STARTED race and clears on
// its own, so the intent must survive it.
void TestInvalidStateKeepsRetrying() {
    CheckRetry("invalid state, first attempt", DecidePickerRetry(kInvalidState, 1, kCeiling),
               PickerRetry::Retry);
    CheckRetry("invalid state, mid-way", DecidePickerRetry(kInvalidState, 7, kCeiling),
               PickerRetry::Retry);
    // The retry budget must be usable for more than one attempt; a ceiling that
    // only permits the first attempt reintroduces the original bug.
    CheckRetry("invalid state, one before the ceiling", DecidePickerRetry(kInvalidState, kCeiling - 1, kCeiling),
               PickerRetry::Retry);
}

// Past the ceiling the loop has to stop, otherwise a device that never accepts a
// chooser spins every 200 ms for the life of the share.
void TestCeilingStopsTheLoop() {
    CheckRetry("invalid state at the ceiling", DecidePickerRetry(kInvalidState, kCeiling, kCeiling),
               PickerRetry::GiveUp);
    CheckRetry("invalid state past the ceiling", DecidePickerRetry(kInvalidState, kCeiling + 5, kCeiling),
               PickerRetry::GiveUp);
}

// Codes that will not clear by waiting must not be retried at all.
void TestPermanentRefusalsGiveUpImmediately() {
    CheckRetry("operate not permit", DecidePickerRetry(kOperateNotPermit, 1, kCeiling),
               PickerRetry::GiveUp);
    CheckRetry("invalid val", DecidePickerRetry(kInvalidVal, 1, kCeiling), PickerRetry::GiveUp);
    // UNSUPPORT is the "this device has no chooser" answer, which is a
    // legitimate outcome rather than a transient failure.
    CheckRetry("unsupported", DecidePickerRetry(kUnsupport, 1, kCeiling), PickerRetry::GiveUp);
}

// No live session is reported as a negative local code, not 0. 0 is
// AV_SCREEN_CAPTURE_ERR_OK, so encoding "nothing to present" as 0 made the page
// read a retired share as a successfully shown chooser and clear its retry
// budget — the picker then never appeared again for that session.
void TestNoSessionIsTerminal() {
    CheckRetry("no live session", DecidePickerRetry(piik::kPickerNoSession, 1, kCeiling),
               PickerRetry::GiveUp);
    CheckRetry("no live session, far past the ceiling",
               DecidePickerRetry(piik::kPickerNoSession, kCeiling + 9, kCeiling), PickerRetry::GiveUp);
    // The code must not collide with OK. If someone "simplifies" kPickerNoSession
    // back to 0 the no-session case silently becomes Accepted, which is the exact
    // regression this whole test exists for.
    Check(piik::kPickerNoSession != kOk, "kPickerNoSession differs from OK",
          "no-session is OK: a missing session would read as a shown chooser");
    // Guard the boundary: only exactly 0 means accepted.
    CheckRetry("zero is still accepted", DecidePickerRetry(0, 1, kCeiling), PickerRetry::Accepted);
}

// A zero ceiling would otherwise make the first attempt both "the last one" and
// "still worth retrying"; the decision must be terminal.
void TestDegenerateCeiling() {
    CheckRetry("zero ceiling", DecidePickerRetry(kInvalidState, 1, 0), PickerRetry::GiveUp);
    CheckRetry("negative ceiling", DecidePickerRetry(kInvalidState, 1, -3), PickerRetry::GiveUp);
}

// Replays the exact sequence the device produces and asserts the request stays
// alive across the refusals. This is the regression that mattered: with the old
// logic the second iteration already had nothing to ask for.
void TestRequestSurvivesTheStartedRace() {
    // STARTED fires, the page asks too early three times, then the service is
    // ready and accepts.
    const int32_t codes[] = {kInvalidState, kInvalidState, kInvalidState, kOk};
    bool alive = true;
    for (int32_t index = 0; index < 4; index++) {
        const PickerRetry decision = DecidePickerRetry(codes[index], index + 1, kCeiling);
        if (decision == PickerRetry::Accepted) {
            break;
        }
        // A retry must preserve the intent; giving up must clear it.
        alive = decision == PickerRetry::Retry;
        if (!alive) {
            break;
        }
    }
    Check(alive, "request still pending after the STARTED race",
          "the intent was consumed by a refusal, so the page stops asking");
}

// The manual "system picker" action must still work after the automatic loop
// has burned the whole budget. Device reports could not show this: the button
// simply did nothing, and no return code reached the page because the request
// was refused locally before the platform was asked.
void TestBudgetReopensForAManualTap() {
    Check(ShouldResetPickerBudget(kCeiling, kCeiling), "budget resets at the ceiling",
          "a request at the ceiling would be refused before the platform is asked");
    Check(ShouldResetPickerBudget(kCeiling + 7, kCeiling), "budget resets past the ceiling",
          "the loop can overshoot, and a manual tap must still reopen the budget");
    // Below the ceiling there is nothing to restore; resetting there would let
    // the automatic loop run without bound.
    Check(!ShouldResetPickerBudget(0, kCeiling), "fresh budget is kept",
          "resetting a fresh budget hides a spinning loop");
    Check(!ShouldResetPickerBudget(kCeiling - 1, kCeiling), "budget below the ceiling is kept",
          "the last allowed attempt must not be turned into a reset");
}

}  // namespace

int main() {
    TestAcceptStopsAsking();
    TestInvalidStateKeepsRetrying();
    TestCeilingStopsTheLoop();
    TestPermanentRefusalsGiveUpImmediately();
    TestDegenerateCeiling();
    TestNoSessionIsTerminal();
    TestRequestSurvivesTheStartedRace();
    TestBudgetReopensForAManualTap();

    if (g_failures == 0) {
        std::printf("picker policy: all checks passed\n");
        return 0;
    }
    std::printf("picker policy: %d check(s) failed\n", g_failures);
    return 1;
}