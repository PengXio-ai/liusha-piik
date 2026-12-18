// Local screen preview: the same OH_AVScreenCapture session as screen_capture.cpp
// but in OH_ORIGINAL_STREAM mode, so the raw pixels can be turned into a
// PixelMap on the page.
//
// Why this exists next to the encoded path: the sharing path hands H.264 access
// units to the Go runtime and the picture is only ever visible on a remote
// viewer. When sharing looks broken on the device there is no way to tell
// "the platform captured nothing" from "the encoder produced nothing" from "the
// peer failed to decode", because all three look like a black rectangle on
// someone else's screen. The preview closes that gap: it proves the platform is
// really handing over pixels, and it does so without leaving the device.
//
// The two modes cannot run at once. OH_AVScreenCapture is one session per
// process on this platform: a second Create+Init while the encoded recorder is
// live is accepted but produces no buffers, which reads as "capture is broken"
// when it is only "already in use". Preview therefore refuses to start while a
// sharing stream is live, and the page reports which side owns the session.
#ifndef PIIK_SCREEN_PREVIEW_H
#define PIIK_SCREEN_PREVIEW_H

#include <cstdint>
#include <string>
#include <vector>

namespace piik {

struct PreviewFrame {
    std::vector<uint8_t> rgba;  // compact RGBA_8888, stride == width * 4
    int32_t width = 0;
    int32_t height = 0;
};

// Starts the preview against the default display. frameWidth is the requested
// capture width (0 = panel width) and previewWidth the downsampled output width
// (0 = no downsampling beyond the integer fit). Returns 0 on success; on failure
// LastPreviewError() carries the failing step.
int32_t StartPreview(int32_t frameWidth, int32_t previewWidth);

void StopPreview();

// CopyPreview copies the most recent downsampled frame. Returns 0 when a frame
// is available, 1 before the first frame, -1 when the preview is not running.
int32_t CopyPreview(PreviewFrame* frame);

// PreviewStats is the one-line health string the page renders. It always
// answers, even when the preview never started, so "never started" and "started
// but silent" are distinguishable on screen.
std::string PreviewStats();

// LastPreviewError is the one-line cause of the most recent failure, or empty.
std::string LastPreviewError();

bool PreviewRunning();

// VideoStreamsActive reports whether the sharing path currently owns the screen
// capture session. Preview must not start while this is true.
bool VideoStreamsActive();

// ---------------------------------------------------------------------------
// Pure helpers, exposed so they can be tested off-device.
// ---------------------------------------------------------------------------

// EvenFloor drops an odd row so the encoder and the I420 conversion both see
// chroma-aligned sizes.
int32_t EvenFloor(int32_t value);

// DownsampleFactor is the integer step that turns captureWidth into at most
// previewWidth. Returns 0 when no downsampling should happen.
int32_t DownsampleFactor(int32_t captureWidth, int32_t previewWidth);

// FrameByteSize is the byte length of one plane set, given the plane layout.
// planeCount == 0 means "unknown layout" and falls back to stride * height.
size_t FrameByteSize(int32_t planeCount, int32_t stride, int32_t width, int32_t height);

// RgbaToI420 converts a compact or padded RGBA_8888 buffer to compact I420
// using BT.601 limited range. Returns false when the input is unusable.
bool RgbaToI420(const uint8_t* src, int32_t srcStride, int32_t width, int32_t height,
                std::vector<uint8_t>* out);

// EncodeFit is where the captured content sits inside the encoded frame.
//
// A window share does not fill the capture surface. The recorder hands over a
// panel-sized RGBA buffer with the picked window drawn at its own desktop
// position and black everywhere else — measured on this device: a 1920x1080
// surface whose content occupied roughly the lower right third. Encoding that
// surface as-is spends most of its bitrate describing black, and the viewer
// shows a small window floating in a black field. The fit is the content
// rectangle, scaled to preserve its aspect and centred in the encoded frame.
struct EncodeFit {
    int32_t x = 0;
    int32_t y = 0;
    int32_t width = 0;
    int32_t height = 0;
};

// FitRegion maps a content rectangle into an encoded frame: largest aspect-
// preserving rectangle, even-aligned so chroma stays paired, centred. A content
// rectangle of zero size means "the whole frame" and is returned unchanged.
EncodeFit FitRegion(int32_t srcWidth, int32_t srcHeight, int32_t dstWidth, int32_t dstHeight);

// RgbaRegionToNv12 converts the region [srcX,srcX+srcWidth) x [srcY,srcY+srcHeight)
// of a padded RGBA_8888 buffer into a compact NV12 frame of dstWidth x dstHeight,
// placing it at `fit` and filling the rest with limited-range black. When the
// region already matches the fit it is a straight per-pixel conversion; otherwise
// each output pixel is the average of the source pixels it covers, which handles
// crop, downscale and letterbox in one pass.
//
// Returns false when the input is unusable, which includes a stride too short
// for the pixels this call will read and a fit that does not lie inside the
// destination frame.
bool RgbaRegionToNv12(const uint8_t* src, int32_t srcStride, int32_t srcX, int32_t srcY, int32_t srcWidth,
                      int32_t srcHeight, const EncodeFit& fit, int32_t dstWidth, int32_t dstHeight,
                      std::vector<uint8_t>* out);

// Nv12RegionCopy is the same for a recorder that hands back raw YUV: crops to the
// region and places it at the fit using nearest neighbour, which is the only
// resampling that costs nothing on the frame pump. `vuOrder` says whether the
// chroma plane is VU (NV21) rather than UV.
bool Nv12RegionCopy(const uint8_t* y, int32_t yStride, const uint8_t* uv, int32_t uvStride, int32_t srcX,
                    int32_t srcY, int32_t srcWidth, int32_t srcHeight, const EncodeFit& fit, int32_t dstWidth,
                    int32_t dstHeight, bool vuOrder, std::vector<uint8_t>* out);

// ContentBox is the rectangle of a captured frame that differs from its
// background, found by looking at the pixels.
//
// The recorder's own region cannot be relied on for a window share: measured on
// this device it reports the whole buffer (1920x1080 at 0,0) even when the
// picked window occupies a corner of it, so cropping to it changes nothing and
// the viewer keeps seeing a window floating in black. Everything a window share
// draws outside the window is the same flat colour, which is what makes a pixel
// search both cheap and reliable here.
struct ContentBox {
    int32_t x = 0;
    int32_t y = 0;
    int32_t width = 0;
    int32_t height = 0;
    // False when the frame is uniform, or the difference covers so much of it
    // that "the content" and "the frame" are the same rectangle.
    bool found = false;
};

// DetectContentBox finds that rectangle in a plane of 8-bit samples.
//
// `stride` is the row pitch in bytes, `pixelStep` the distance between samples
// in a row (4 for packed RGBA, 1 for a luma plane) and `sampleOffset` the byte
// within a pixel to read (1 for green, which is the best single-channel proxy
// for luma). `sampleStride` subsamples the search grid: 4 reads one pixel in
// sixteen, which is enough to place a window edge to within a few pixels.
//
// The background is taken from the four corners rather than assumed black, so a
// share of a dark window on a bright desktop is found the same way as the
// reverse. A margin of `margin` pixels is added around the box and the result is
// even-aligned, because the chroma planes are subsampled.
ContentBox DetectContentBox(const uint8_t* data, int32_t stride, int32_t width, int32_t height,
                           int32_t pixelStep, int32_t sampleOffset, int32_t sampleStride, int32_t margin);

// EncodePlan is what the encoder is actually told to produce. The recorder hands
// over the whole panel — 3120x1754 on this device — which is more than both the
// software colour conversion and the negotiated bitrate can describe: 4 Mbps
// across 5.5 megapixels is 0.024 bits per pixel per frame, and the far end
// decodes that as a field of blocks. The plan caps the pixel count, the frame
// rate, and lifts a bitrate that cannot pay for the pixels it was given.
struct EncodePlan {
    int32_t width = 0;
    int32_t height = 0;
    int32_t fps = 30;
    int32_t bitrate = 0;
    // Bitrate was raised above the request because the request could not pay
    // for the frame area. Reported so the adjustment is never silent.
    bool bitrateRaised = false;
};

// Largest frame the encoder is given, in pixels and per axis.
//
// The pixel cap is exactly 1920x1200 on purpose: it is the largest rectangle
// that still fits both per-axis limits, so a maximised window on a 16:10 panel
// is encoded at its own size instead of being halved by one pixel of overflow.
// The old cap (2.1 Mpixels) sat just below 1920x1200, and a full-height window
// therefore dropped to 960x600 — text that was perfectly sharp in the window
// arrived at the far end visibly softer than it needed to be.
constexpr int32_t kMaxEncodePixels = 1920 * 1200;
constexpr int32_t kMaxEncodeWidth = 1920;
constexpr int32_t kMaxEncodeHeight = 1200;
// A share of a static desktop does not benefit from more than this, and every
// extra frame at 2.3 Mpixels costs a full colour conversion on the share side.
constexpr int32_t kMaxEncodeFps = 30;
// Ceiling for the formula above. Past this the link, not the picture, is the
// limit. 12 Mbps is what a 1200p desktop of dense text needs to stay legible
// while scrolling: at 8 Mbps the same screen turned commas into periods and
// thin stems into grey mush on the far end, because H.264 spends its budget on
// the largest residual and a text field is all fine detail.
constexpr int32_t kMaxEncodeBitrate = 12000000;
constexpr int32_t kMinEncodeBitrate = 1500000;

// ChooseEncodePlan fits a size into the envelope above. When allowScale is false
// the size is left alone, but the frame rate is still capped and the bitrate is
// still made honest.
EncodePlan ChooseEncodePlan(int32_t width, int32_t height, int32_t fps, int32_t requestedBitrate,
                            bool allowScale);

}  // namespace piik

#endif  // PIIK_SCREEN_PREVIEW_H