// Commentary microphone capture for the HarmonyOS client.
//
// The bridge's microphone stream expects fixed 20 ms stereo PCM at 48 kHz, which
// is exactly what OH_AudioCapturer produces in raw mode. The Go runtime re-cuts
// whatever buffer sizes arrive into that frame size, so this module only has to
// forward bytes.
#ifndef PIIK_AUDIO_CAPTURE_H
#define PIIK_AUDIO_CAPTURE_H

#include <cstdint>
#include <string>

namespace piik {

// StartMicrophone starts the MIC capturer for streamId and publishes
// PiikAudioReady. Returns 0 on success; on failure the stream is already retired
// through PiikCaptureEnded.
int32_t StartMicrophone(int64_t streamId, const std::string& deviceId);

void StopMicrophone(int64_t streamId);
void StopAllMicrophones();

// MicDiagnostics is the one-line stage record of the most recent start
// (FR-007): "mic=started-silent stage=started code=0 permission=granted
// callbacks=0". The three causes of "no sound" - permission not granted, the
// platform refused to start (with a code), and started with no callback - are
// distinguishable from it. A read is lock-free: the record is atomic because the
// capture callback updates it from the platform audio thread.
std::string MicDiagnostics();

}  // namespace piik

#endif  // PIIK_AUDIO_CAPTURE_H
