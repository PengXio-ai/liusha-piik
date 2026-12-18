// Picker retry policy.
//
// Lives on its own so it can be compiled and tested without the HarmonyOS
// capture headers, which only exist inside the device SDK. The bug this encodes
// is invisible on a device — the chooser simply never appears and nothing is
// logged as an error — so the decision has to be checked off-device.
#include "screen_capture.h"

namespace piik {
namespace {

// AV_SCREEN_CAPTURE_ERR_OK from native_avscreen_capture_errors.h. Repeated here
// rather than included so this file stays free of the SDK headers; the header
// documents it as 0 and the constant has been 0 since the API was introduced.
constexpr int32_t kCaptureOk = 0;

// AV_SCREEN_CAPTURE_ERR_INVALID_STATE. This is the refusal the STARTED race
// produces: the state callback that marks the capture live fires before the
// recorder service accepts a chooser. It clears on its own, so it is the one
// code that must keep the request alive.
constexpr int32_t kCaptureInvalidState = 8;

}  // namespace

PickerRetry DecidePickerRetry(int32_t code, int32_t attempt, int32_t ceiling) {
    if (code == kCaptureOk) {
        return PickerRetry::Accepted;
    }
    if (code < 0) {
        // Local "there is no live session to present a chooser for". Retrying
        // cannot help: the session is gone, not slow. Kept apart from the
        // platform codes below because those are all non-negative.
        return PickerRetry::GiveUp;
    }
    if (code != kCaptureInvalidState) {
        // INVALID_VAL, OPERATE_NOT_PERMIT, UNSUPPORT and friends do not clear by
        // waiting. Retrying them only stacks refused calls.
        return PickerRetry::GiveUp;
    }
    if (attempt >= ceiling) {
        return PickerRetry::GiveUp;
    }
    return PickerRetry::Retry;
}

bool ShouldResetPickerBudget(int32_t attempt, int32_t ceiling) {
    // At the ceiling the next request would be refused by DecidePickerRetry
    // before the platform is even asked, so the budget has to be restored first.
    // A negative ceiling is treated the same way: it can never allow an attempt.
    if (ceiling <= 0) {
        return true;
    }
    return attempt >= ceiling;
}

}  // namespace piik