#ifndef PIIK_VIDEO_ENCODER_H
#define PIIK_VIDEO_ENCODER_H

#include <cstdint>

#include "screen_preview.h"

namespace piik {

// The platform screen recorder on this device refuses `OH_ENCODED_STREAM`:
//
//   ScreenCaptureServer: not supported dataType:1
//   ScreenCaptureImpl: SetDataType failed
//   NativeScreenCapture: screenCapture init failed!
//
// recorded from the device on 2026-11-17 and matching `CheckDataType()` in
// multimedia_player_framework, which returns MSERR_UNSUPPORT for
// `DataType::ENCODED_STREAM` outright. So the recorder can only be asked for
// raw buffers here, and the H.264 the bridge expects has to be produced on this
// side. This module is that encoder: RGBA in, Annex-B access units out.
//
// It is deliberately a thin wrapper with no knowledge of the bridge: the
// capture code owns the stream, the picker hold and the key-frame gate, and
// receives units through EncoderSink exactly like it used to receive them from
// the platform's encoded-stream callback.
struct EncoderSink {
    void* ctx = nullptr;
    // SPS/PPS, delivered as their own buffer (AVCODEC_BUFFER_FLAGS_CODEC_DATA
    // equivalent). The caller caches them and prepends them to the next unit.
    void (*onConfig)(void* ctx, const uint8_t* data, int32_t size) = nullptr;
    // One access unit. `keyFrame` is true for an IDR.
    void (*onUnit)(void* ctx, const uint8_t* data, int32_t size, int64_t ptsUs, bool keyFrame) = nullptr;
};

// EncoderStart brings up the AVC encoder for the size the plan asks for.
// `captureWidth`/`captureHeight` are the recorder's size and only appear in the
// log: they are what the plan was fitted to. Returns 0 on success, otherwise the
// platform code of the step that refused, with EncoderStage() naming it
// ("create", "configure", "start").
int32_t EncoderStart(const EncodePlan& plan, int32_t captureWidth, int32_t captureHeight, EncoderSink sink);

// EncoderStop tears the encoder down and waits for the output callback to
// return, so a unit cannot be delivered into a stream that is being retired.
void EncoderStop();

bool EncoderRunning();

// FrameRegion is the part of a capture buffer that actually holds content.
//
// A window share hands back a panel-sized buffer with the window drawn at its
// desktop position and black around it, so the region is what has to be encoded:
// cropping to it is what makes the window fill the viewer instead of floating in
// a black field, and what stops the bitrate being spent on black.
struct FrameRegion {
    int32_t x = 0;
    int32_t y = 0;
    int32_t width = 0;
    int32_t height = 0;
};

// EncoderPushRgba converts one RGBA_8888 frame (stride in bytes, padding
// allowed) to NV12 at the planned size and hands it to the encoder. `region` is
// placed into the frame preserving its aspect; an empty region means "the whole
// buffer". Returns 0 when accepted and a negative code when the frame was
// refused; a refused frame is normal under load (the encoder keeps at most two).
int32_t EncoderPushRgba(const uint8_t* rgba, int32_t strideBytes, const FrameRegion& region, int64_t ptsUs);

// EncoderPushNv12 is the same path for a recorder that hands back YUV directly,
// so a two-plane buffer is not converted to RGBA only to be converted back.
// `vuOrder` says whether the chroma plane is VU (NV21) rather than UV, which is
// the one difference that shows up as a colour-negative picture instead of a
// broken one.
int32_t EncoderPushNv12(const uint8_t* y, int32_t yStride, const uint8_t* uv, int32_t uvStride,
                        const FrameRegion& region, bool vuOrder, int64_t ptsUs);

// EncoderStage is the diagnostic line the status strip publishes, so a failure
// names the step instead of surfacing as "no video".
const char* EncoderStage();

// EncoderFrames counts the frames actually accepted by the encoder, which tells
// a "capture produced nothing" from a "encoder refused everything" report.
int64_t EncoderFrames();

// EncoderOutputs counts the access units the encoder has produced. Frames >
// outputs with a "running" stage is the signature of an input callback that is
// no longer asking for buffers, which is a stalled pipeline rather than an
// encoder that refuses the picture.
int64_t EncoderOutputs();

// EncoderOutputBytes is the total payload the encoder has produced since it
// started, in bytes. It is the only honest numerator for a throughput reading:
// the input side counts pictures offered, while this counts what rate control
// actually let onto the wire. Reset when the encoder restarts, so a size change
// does not look like a burst.
int64_t EncoderOutputBytes();

// EncoderKeyFrames counts the IDR units. A stream that never sets the sync flag
// keeps every subscriber on the parameter sets sent once at start, which is the
// difference between "the share plays" and "the decoders never initialise".
int64_t EncoderKeyFrames();

// EncoderWidth and EncoderHeight report the size the encoder is currently
// producing. The screenshot diagnostics use them to tell "encoded at the panel's
// size" from "encoded at the content's size" without parsing a log line.
int32_t EncoderWidth();
int32_t EncoderHeight();

// EncoderFrameIntervalUs is the frame period the encoder was planned for, in
// microseconds (1000000 / fps), or 33333 before the first start.
//
// The capture pump paces itself with this. The recorder hands frames over at the
// panel's refresh rate — 60 Hz, or 120 on the tablets that have one — while the
// encoder is planned for at most 30 fps and its input queue holds a single
// frame. Without a pace, every frame in excess of the plan is converted in full
// (a 21 MB RGBA read plus a 2.3 MB NV12 write at 1440p) and then dropped unread
// when the next one arrives, which is half of the pump's work and half of its
// memory bandwidth spent on pictures nobody sees.
int64_t EncoderFrameIntervalUs();

// EncoderProfileLevelId is the profile-level-id read out of the SPS the encoder
// actually produced ("420034"), or "" until the first parameter set arrives. The
// bridge is told this value instead of a guess: announcing a level the stream
// does not satisfy is a lie the receiving decoder cannot work around.
const char* EncoderProfileLevelId();

// ---------------------------------------------------------------------------
// Live control from the room
// ---------------------------------------------------------------------------
//
// The room states two hints on every frame: the bitrate the link can currently
// pay for, and which layer needs an independent picture. They were logged and
// dropped while the recorder was the only thing that could produce video — the
// platform screen recorder has no retune API at all. That reasoning stopped
// being true when this module took over encoding: an OH_VideoEncoder accepts
// both `OH_MD_KEY_BITRATE` and `OH_MD_KEY_REQUEST_I_FRAME` through
// SetParameter while it runs, so the hints are now the difference between a
// stream that follows the link and one that keeps pushing into it.
//
// Both return true when the encoder took the request. A false is not an error:
// the encoder may be mid-restart, and the room repeats the hint on the next
// frame, so a dropped hint costs one frame interval, not the share.

// EncoderRequestKeyFrame asks for an IDR on the next frame.
//
// This is what turns a lost packet — or a viewer that has just joined — into a
// single frame of artefact instead of a freeze until the next scheduled key
// frame. Without it a subscriber waits up to the full GOP of one second before
// it can decode anything at all.
bool EncoderRequestKeyFrame();

// EncoderApplyBitrate records the rate-control target the room asked for, in
// bits per second (`bitsPerSecond`, not kbps as the room's hint is).
//
// The retune itself happens on the next frame, not here. A plan states one
// bitrate per layer, low layer first, and this side encodes the top layer: acting
// on each hint as it arrives would drop to the low layer's rate and climb back on
// every frame, which is a sawtooth of exactly the artefacts the hint exists to
// remove. Recording instead of applying collapses a whole plan into its last
// value, and a static screen — no frames, no queue — is never retuned at all.
bool EncoderApplyBitrate(int64_t bitsPerSecond);

// EncoderKeyRequests / EncoderKeyFramesGranted / EncoderBitrateApplied are the
// counters behind the log line, so a session can be read back afterwards:
// "the room asked 40 times and 12 IDRs came out" and "the target rate followed
// the link" are both answers a log needs to give without a debugger.
int64_t EncoderKeyRequests();
int64_t EncoderKeyFramesGranted();
int64_t EncoderBitrateApplied();

}  // namespace piik

#endif  // PIIK_VIDEO_ENCODER_H
