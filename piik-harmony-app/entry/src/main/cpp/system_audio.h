// System (playback) audio capture for the HarmonyOS client.
//
// This is the sound the shared window makes. It is a separate OH_AudioCapturer
// from the commentary microphone: one is the share's own audio track, the other
// is what the host says over it, and the platform switches them independently.
//
// API 26 introduced playback capture on OH_AudioCapturer, which is what this
// module uses. The AVScreenCapture inner-recording path cannot be used alongside
// the video pull loop: AcquireAudioBuffer is refused once a data callback is
// installed, and the encoder depends on pulling video buffers.
#ifndef PIIK_SYSTEM_AUDIO_H
#define PIIK_SYSTEM_AUDIO_H

#include <cstdint>
#include <string>

namespace piik {

// StartSystemAudio requests playback capture for streamId and publishes
// PiikAudioReady once the user authorises it. Returns 0 when the request was
// submitted; the authorisation answer arrives later through the platform
// callback, and only that decides whether the stream carries audio. A stream
// that is refused or fails is retired through PiikCaptureEnded.
int32_t StartSystemAudio(int64_t streamId);

void StopSystemAudio(int64_t streamId);
void StopAllSystemAudio();

// SystemAudioDiagnostics is the one-line stage record of the most recent start:
// "system-audio=running state=0 callbacks=412 bytes=632832". "Requested but the
// user said no" and "running but silent" are different failures and this is what
// tells them apart.
std::string SystemAudioDiagnostics();

}  // namespace piik

#endif  // PIIK_SYSTEM_AUDIO_H