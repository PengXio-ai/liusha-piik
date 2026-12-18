// Declarations of the functions libpiikcore.so exports (mobile/harmonycore).
// Keep this file in sync with the //export directives in bridge_cgo.go: the
// signatures are the ABI between the Go runtime and this native module.
#ifndef PIIK_GO_H
#define PIIK_GO_H

#include <cstdint>

extern "C" {
// Publishes the encoder's actual output. Returns 1 when the bridge admitted the
// codec, dimensions and profile.
int32_t PiikVideoReady(int64_t id, const char* codec, int64_t width, int64_t height, const char* profile);

// Forwards one complete Annex-B access unit. Returns 1 when it was forwarded.
int32_t PiikVideo(int64_t id, void* data, int32_t length, int64_t ptsMicros, int64_t durationMicros, int32_t key);

// Advances the capture clock without submitting a frame.
void PiikVideoInput(int64_t id, int64_t ptsMicros);

// Forwards raw PCM; returns how many fixed frames it completed.
int32_t PiikAudio(int64_t id, void* data, int32_t length);

// Marks the audio stream's format as settled.
void PiikAudioReady(int64_t id);

// Reports that the user dismissed the consent dialog.
void PiikCaptureCanceled(int64_t id);

// Reports that capture ended, so the bridge retires the stream.
void PiikCaptureEnded(int64_t id);
}

#endif  // PIIK_GO_H
