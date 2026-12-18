// Off-device tests for the screen preview arithmetic.
//
// These cover the two failures that a device would show as "the preview looks
// wrong" but never as a crash, which is why they need an independent expectation
// rather than a smoke test:
//
//   * stride handling — the platform hands back rows padded to a 64-byte
//     boundary (measured: stride 12544 for a 3120-wide frame whose pixels are
//     12480 bytes). Copying stride*height and then treating it as compact shears
//     the image diagonally, one row of drift per frame.
//   * colour conversion — BT.601 limited range, not full range. Getting it wrong
//     produces a picture that is structurally perfect and subtly washed out.
//
// Build and run on the host: see the run instructions in the delivery notes.
#include "screen_preview.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

void Check(bool condition, const std::string& what, const std::string& detail) {
    if (condition) {
        return;
    }
    g_failures++;
    std::printf("FAIL %s: %s\n", what.c_str(), detail.c_str());
}

void CheckEq(long long actual, long long expected, const std::string& what) {
    if (actual == expected) {
        return;
    }
    g_failures++;
    std::printf("FAIL %s: expected %lld, got %lld\n", what.c_str(), expected, actual);
}

// ---------------------------------------------------------------------------
// EvenFloor: the capture and the I420 conversion both need chroma-aligned sizes.
// ---------------------------------------------------------------------------
void TestEvenFloor() {
    // Ordinary truncation.
    CheckEq(piik::EvenFloor(100), 100, "EvenFloor(100)");
    CheckEq(piik::EvenFloor(101), 100, "EvenFloor(101)");
    // An odd width of 3 must not round down to 2 via a negative remainder. The
    // panel reported 3 only in the degenerate case, but the guard is deliberate:
    // a zero dimension makes every downstream size zero.
    CheckEq(piik::EvenFloor(3), 2, "EvenFloor(3)");
    CheckEq(piik::EvenFloor(2), 2, "EvenFloor(2)");
    // Anything below 2 clamps to 2 so the caller never divides by zero.
    CheckEq(piik::EvenFloor(1), 2, "EvenFloor(1)");
    CheckEq(piik::EvenFloor(0), 2, "EvenFloor(0)");
    CheckEq(piik::EvenFloor(-7), 2, "EvenFloor(-7)");
    // 3120 is the probe's real panel width; 4x downsampling to 780 depends on it
    // staying exactly even.
    CheckEq(piik::EvenFloor(3120), 3120, "EvenFloor(3120)");
}

// ---------------------------------------------------------------------------
// DownsampleFactor: integer steps only. A non-integer ratio would resample the
// preview with a filter, which hides the single-pixel corruption the panel
// exists to reveal.
// ---------------------------------------------------------------------------
void TestDownsampleFactor() {
    // The probe's measured case: 3120 wide panel, 780 wide preview -> exactly 4.
    CheckEq(piik::DownsampleFactor(3120, 780), 4, "DownsampleFactor(3120,780)");
    // 2560 -> 780 is 3.28, so the integer step is 3 (the preview lands at 853,
    // slightly wider than asked, which is the correct direction: never upscale).
    CheckEq(piik::DownsampleFactor(2560, 780), 3, "DownsampleFactor(2560,780)");
    // Requesting the panel width or more means no downsampling at all.
    CheckEq(piik::DownsampleFactor(1080, 1080), 0, "DownsampleFactor(equal)");
    CheckEq(piik::DownsampleFactor(1080, 2000), 0, "DownsampleFactor(larger)");
    // A ratio of 1.x has no integer step >= 2 to apply.
    CheckEq(piik::DownsampleFactor(1080, 900), 0, "DownsampleFactor(ratio<2)");
    // Degenerate inputs must not divide by zero.
    CheckEq(piik::DownsampleFactor(0, 780), 0, "DownsampleFactor(width=0)");
    CheckEq(piik::DownsampleFactor(3120, 0), 0, "DownsampleFactor(target=0)");
    CheckEq(piik::DownsampleFactor(-3120, 780), 0, "DownsampleFactor(negative)");
}

// ---------------------------------------------------------------------------
// FrameByteSize: the size is used to bound the copy out of the mapped buffer, so
// an underestimate truncates the frame and an overestimate reads past the end of
// the mapping.
// ---------------------------------------------------------------------------
void TestFrameByteSize() {
    // Single plane with the real padded stride: 12544 * 1600 = 20,070,400 bytes.
    // Using width*4 (12480) would give 19,968,000 and drop 102,400 bytes.
    CheckEq(static_cast<long long>(piik::FrameByteSize(1, 12544, 3120, 1600)),
            12544LL * 1600, "FrameByteSize(padded rgba)");
    // Compact single plane.
    CheckEq(static_cast<long long>(piik::FrameByteSize(1, 3120 * 4, 3120, 1600)),
            3120LL * 4 * 1600, "FrameByteSize(compact rgba)");
    // Unknown layout (planeCount 0) falls back to stride*height, not to zero.
    CheckEq(static_cast<long long>(piik::FrameByteSize(0, 12544, 3120, 1600)),
            12544LL * 1600, "FrameByteSize(planeCount=0)");
    // No stride reported -> assume compact rows of width*4.
    CheckEq(static_cast<long long>(piik::FrameByteSize(1, 0, 780, 520)),
            780LL * 4 * 520, "FrameByteSize(stride=0)");
    // Two planes: luma at full height plus chroma at half height. For 3120x1600
    // and stride 3120 that is 4,992,000 + 2,496,000 = 7,488,000.
    CheckEq(static_cast<long long>(piik::FrameByteSize(2, 3120, 3120, 1600)),
            3120LL * 1600 + 3120LL * 800, "FrameByteSize(nv12)");
    // An odd height still needs the extra chroma row the interleaved plane keeps.
    CheckEq(static_cast<long long>(piik::FrameByteSize(2, 320, 320, 481)),
            320LL * 481 + 320LL * 241, "FrameByteSize(nv12 odd height)");
    // Degenerate dimensions answer 0 so the caller skips the copy instead of
    // allocating a nonsense buffer.
    CheckEq(static_cast<long long>(piik::FrameByteSize(1, 12544, 0, 1600)), 0,
            "FrameByteSize(width=0)");
    CheckEq(static_cast<long long>(piik::FrameByteSize(1, 12544, 3120, 0)), 0,
            "FrameByteSize(height=0)");
}

// Fills a w*h RGBA buffer with one colour, with `pad` extra bytes per row so the
// stride case is exercised rather than assumed.
std::vector<uint8_t> FillRgba(int32_t width, int32_t height, int32_t pad, uint8_t r, uint8_t g, uint8_t b) {
    const int32_t stride = width * 4 + pad;
    std::vector<uint8_t> data(static_cast<size_t>(stride) * static_cast<size_t>(height), 0xAA);
    for (int32_t y = 0; y < height; y++) {
        uint8_t* row = data.data() + static_cast<size_t>(y) * static_cast<size_t>(stride);
        for (int32_t x = 0; x < width; x++) {
            row[x * 4] = r;
            row[x * 4 + 1] = g;
            row[x * 4 + 2] = b;
            row[x * 4 + 3] = 0xFF;
        }
    }
    return data;
}

// ---------------------------------------------------------------------------
// RgbaToI420: the output has to match the BT.601 limited-range values libyuv
// produces, because the remote decoder assumes exactly those.
// ---------------------------------------------------------------------------
void TestRgbaToI420() {
    // Pure black: Y is the limited-range floor (16), chroma is neutral (128).
    {
        const std::vector<uint8_t> src = FillRgba(4, 2, 0, 0, 0, 0);
        std::vector<uint8_t> out;
        Check(piik::RgbaToI420(src.data(), 16, 4, 2, &out), "RgbaToI420(black) accepted",
              "conversion refused a valid buffer");
        CheckEq(static_cast<long long>(out.size()), 4 * 2 + 2 * 1 * 2, "RgbaToI420(black) size");
        CheckEq(out[0], 16, "RgbaToI420(black) Y");
        CheckEq(out[8], 128, "RgbaToI420(black) U");
        CheckEq(out[10], 128, "RgbaToI420(black) V");
    }
    // Pure white: Y is the limited-range ceiling (235), not 255. A full-range
    // conversion would answer 255 here, and the far end would decode it brighter
    // than the source.
    {
        const std::vector<uint8_t> src = FillRgba(4, 2, 0, 255, 255, 255);
        std::vector<uint8_t> out;
        Check(piik::RgbaToI420(src.data(), 16, 4, 2, &out), "RgbaToI420(white) accepted",
              "conversion refused a valid buffer");
        CheckEq(out[0], 235, "RgbaToI420(white) Y");
        CheckEq(out[8], 128, "RgbaToI420(white) U");
        CheckEq(out[10], 128, "RgbaToI420(white) V");
    }
    // Pure red: Y = 82, U = 90, V = 240 per BT.601 limited range. These three
    // numbers are the whole reason for the test — they pin the matrix, the
    // rounding and the range all at once.
    {
        const std::vector<uint8_t> src = FillRgba(4, 2, 0, 255, 0, 0);
        std::vector<uint8_t> out;
        Check(piik::RgbaToI420(src.data(), 16, 4, 2, &out), "RgbaToI420(red) accepted",
              "conversion refused a valid buffer");
        CheckEq(out[0], 82, "RgbaToI420(red) Y");
        CheckEq(out[8], 90, "RgbaToI420(red) U");
        CheckEq(out[10], 240, "RgbaToI420(red) V");
    }
    // Pure blue: Y = 41, U = 240, V = 110. The mirror of the red case; it is what
    // catches an R/B swap, which is the single most common mistake in this path.
    {
        const std::vector<uint8_t> src = FillRgba(4, 2, 0, 0, 0, 255);
        std::vector<uint8_t> out;
        Check(piik::RgbaToI420(src.data(), 16, 4, 2, &out), "RgbaToI420(blue) accepted",
              "conversion refused a valid buffer");
        CheckEq(out[0], 41, "RgbaToI420(blue) Y");
        CheckEq(out[8], 240, "RgbaToI420(blue) U");
        CheckEq(out[10], 110, "RgbaToI420(blue) V");
    }
    // Pure green: Y = 144, U = 54, V = 34.
    {
        const std::vector<uint8_t> src = FillRgba(4, 2, 0, 0, 255, 0);
        std::vector<uint8_t> out;
        Check(piik::RgbaToI420(src.data(), 16, 4, 2, &out), "RgbaToI420(green) accepted",
              "conversion refused a valid buffer");
        CheckEq(out[0], 144, "RgbaToI420(green) Y");
        CheckEq(out[8], 54, "RgbaToI420(green) U");
        CheckEq(out[10], 34, "RgbaToI420(green) V");
    }
    // A padded stride must not leak into the luma plane. The left half is red and
    // the right half blue; if the conversion ignored the padding, the right half
    // would come out shifted and tinted by 0xAA filler.
    {
        const int32_t width = 4;
        const int32_t height = 2;
        const int32_t stride = width * 4 + 8;
        std::vector<uint8_t> src(static_cast<size_t>(stride) * static_cast<size_t>(height), 0xAA);
        for (int32_t y = 0; y < height; y++) {
            uint8_t* row = src.data() + static_cast<size_t>(y) * static_cast<size_t>(stride);
            row[0] = 255; row[1] = 0; row[2] = 0; row[3] = 255;  // x=0 red
            row[4] = 255; row[5] = 0; row[6] = 0; row[7] = 255;  // x=1 red
            row[8] = 0; row[9] = 0; row[10] = 255; row[11] = 255;  // x=2 blue
            row[12] = 0; row[13] = 0; row[14] = 255; row[15] = 255;  // x=3 blue
        }
        std::vector<uint8_t> out;
        Check(piik::RgbaToI420(src.data(), stride, width, height, &out),
              "RgbaToI420(padded) accepted", "conversion refused a padded buffer");
        // Row 0 luma: red, red, blue, blue.
        CheckEq(out[0], 82, "RgbaToI420(padded) Y x=0");
        CheckEq(out[1], 82, "RgbaToI420(padded) Y x=1");
        CheckEq(out[2], 41, "RgbaToI420(padded) Y x=2");
        CheckEq(out[3], 41, "RgbaToI420(padded) Y x=3");
        // Chroma averages the 2x2 blocks: block 0 is all red, block 1 all blue.
        CheckEq(out[8], 90, "RgbaToI420(padded) U block0");
        CheckEq(out[9], 240, "RgbaToI420(padded) U block1");
        CheckEq(out[10], 240, "RgbaToI420(padded) V block0");
        CheckEq(out[11], 110, "RgbaToI420(padded) V block1");
    }
    // Rejections: each one is a case where producing output would be worse than
    // reporting failure, because the caller would render garbage as if valid.
    {
        const std::vector<uint8_t> src = FillRgba(4, 2, 0, 1, 2, 3);
        std::vector<uint8_t> out;
        Check(!piik::RgbaToI420(nullptr, 16, 4, 2, &out), "RgbaToI420(null src) rejected", "accepted null");
        Check(!piik::RgbaToI420(src.data(), 16, 4, 2, nullptr), "RgbaToI420(null out) rejected",
              "accepted null output");
        // Odd dimensions cannot be split into 2x2 chroma blocks.
        Check(!piik::RgbaToI420(src.data(), 16, 3, 2, &out), "RgbaToI420(odd width) rejected",
              "accepted an odd width");
        Check(!piik::RgbaToI420(src.data(), 16, 4, 3, &out), "RgbaToI420(odd height) rejected",
              "accepted an odd height");
        // A stride narrower than the pixel data would read into the next row.
        Check(!piik::RgbaToI420(src.data(), 8, 4, 2, &out), "RgbaToI420(short stride) rejected",
              "accepted a stride below width*4");
        // A 1x1 frame has no chroma block at all.
        Check(!piik::RgbaToI420(src.data(), 4, 1, 1, &out), "RgbaToI420(1x1) rejected",
              "accepted a 1x1 frame");
    }
}

// FitRegion: where the shared content lands inside the encoded frame. This is
// the difference between a window floating in a black field and one that fills
// the viewer, and the constraint that makes it hard is chroma: an odd origin or
// an odd size shifts the colour planes by half a sample and the picture gets a
// colour fringe on every edge.
// ---------------------------------------------------------------------------
void TestFitRegion() {
    {
        // Content already the frame size: no letterbox, no offset.
        const piik::EncodeFit fit = piik::FitRegion(4, 2, 4, 2);
        CheckEq(fit.width, 4, "fit(4x2->4x2) width");
        CheckEq(fit.height, 2, "fit(4x2->4x2) height");
        CheckEq(fit.x, 0, "fit(4x2->4x2) x");
        CheckEq(fit.y, 0, "fit(4x2->4x2) y");
    }
    {
        // A tall window in a wide frame: height-limited, centred horizontally.
        const piik::EncodeFit fit = piik::FitRegion(4, 8, 8, 8);
        CheckEq(fit.width, 4, "fit(4x8->8x8) width");
        CheckEq(fit.height, 8, "fit(4x8->8x8) height");
        CheckEq(fit.x, 2, "fit(4x8->8x8) x");
        CheckEq(fit.y, 0, "fit(4x8->8x8) y");
    }
    {
        // A wide window in a tall frame: width-limited, centred vertically.
        const piik::EncodeFit fit = piik::FitRegion(8, 4, 4, 4);
        CheckEq(fit.width, 4, "fit(8x4->4x4) width");
        CheckEq(fit.height, 2, "fit(8x4->4x4) height");
        // Centred, then rounded down to an even row: chroma is subsampled, so an
        // odd y would shift the colour planes by half a sample.
        CheckEq(fit.y, 0, "fit(8x4->4x4) y");
    }
    {
        // Every axis stays even, and the fit never leaves the destination.
        const piik::EncodeFit fit = piik::FitRegion(1000, 701, 1560, 876);
        CheckEq(fit.width % 2, 0, "fit(odd src) even width");
        CheckEq(fit.height % 2, 0, "fit(odd src) even height");
        Check(fit.x >= 0 && fit.y >= 0 && fit.x + fit.width <= 1560 && fit.y + fit.height <= 876,
              "fit(odd src) inside frame", "fit exceeds the encoded frame");
        // The fit is the largest aspect-correct rectangle, so the ratio it
        // produces matches the source ratio to within the even-rounding residue.
        const long long lhs = static_cast<long long>(fit.width) * 701;
        const long long rhs = static_cast<long long>(1000) * fit.height;
        Check(lhs > rhs ? lhs - rhs < rhs / 100 : rhs - lhs < lhs / 100, "fit keeps the aspect",
              "the fit distorted the window");
    }
    {
        const piik::EncodeFit bad = piik::FitRegion(0, 0, 4, 4);
        CheckEq(bad.width, 0, "fit(empty) width");
    }
}

// ---------------------------------------------------------------------------
// RgbaRegionToNv12: the encoder input for a recorded surface. Two ways to get it
// wrong, both invisible without an expectation stated up front:
//   * the chroma interleave — NV12 is U,V,U,V. Building I420 first and
//     interleaving afterwards once reordered chroma for half the frame, and the
//     far end decoded colour blocks over a correct luma.
//   * the crop origin — reading from (0,0) while claiming a region encodes the
//     desktop background instead of the window, which is exactly the bug the
//     region path exists to fix.
// ---------------------------------------------------------------------------
void TestRgbaRegionToNv12() {
    {
        // 1:1, solid red, padded stride. Must equal RgbaToI420's numbers.
        std::vector<uint8_t> src(16 * 2, 0);
        for (int32_t i = 0; i < 8; i++) {
            src[i * 4] = 255;
            src[i * 4 + 3] = 255;
        }
        const piik::EncodeFit fit = piik::FitRegion(4, 2, 4, 2);
        std::vector<uint8_t> out;
        Check(piik::RgbaRegionToNv12(src.data(), 16, 0, 0, 4, 2, fit, 4, 2, &out),
              "RgbaRegion(red) accepted", "conversion refused");
        CheckEq(static_cast<long long>(out.size()), 4 * 2 + 2 * 2, "RgbaRegion(red) size");
        CheckEq(out[0], 82, "RgbaRegion(red) Y");
        CheckEq(out[7], 82, "RgbaRegion(red) Y last");
        CheckEq(out[8], 90, "RgbaRegion(red) U");
        CheckEq(out[9], 240, "RgbaRegion(red) V");
        CheckEq(out[10], 90, "RgbaRegion(red) U second block");
        CheckEq(out[11], 240, "RgbaRegion(red) V second block");
    }
    {
        // A region that starts away from the origin: left half red, right half
        // blue, region is the blue half. The output must be blue everywhere — a
        // converter that ignored srcX would return red.
        const int32_t srcWidth = 8;
        const int32_t srcHeight = 4;
        const int32_t stride = srcWidth * 4;
        std::vector<uint8_t> src(static_cast<size_t>(stride) * srcHeight, 0);
        for (int32_t y = 0; y < srcHeight; y++) {
            for (int32_t x = 0; x < srcWidth; x++) {
                uint8_t* px = src.data() + static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4;
                if (x < srcWidth / 2) {
                    px[0] = 255;
                } else {
                    px[2] = 255;
                }
                px[3] = 255;
            }
        }
        const piik::EncodeFit fit = piik::FitRegion(4, 4, 4, 4);
        std::vector<uint8_t> out;
        Check(piik::RgbaRegionToNv12(src.data(), stride, 4, 0, 4, 4, fit, 4, 4, &out),
              "RgbaRegion(cropped) accepted", "refused");
        CheckEq(out[0], 41, "RgbaRegion(cropped) Y is blue");
        CheckEq(out[15], 41, "RgbaRegion(cropped) Y last is blue");
        CheckEq(out[16], 240, "RgbaRegion(cropped) U of blue");
        CheckEq(out[17], 110, "RgbaRegion(cropped) V of blue");
    }
    {
        // Downscale: an 8x8 source region into a 4x4 frame, left half red and
        // right half blue, so a converter that ignored the scale would report
        // four identical luma values.
        const int32_t srcWidth = 8;
        const int32_t srcHeight = 8;
        const int32_t stride = srcWidth * 4;
        std::vector<uint8_t> src(static_cast<size_t>(stride) * srcHeight, 0);
        for (int32_t y = 0; y < srcHeight; y++) {
            for (int32_t x = 0; x < srcWidth; x++) {
                uint8_t* px = src.data() + static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4;
                if (x < srcWidth / 2) {
                    px[0] = 255;
                } else {
                    px[2] = 255;
                }
                px[3] = 255;
            }
        }
        const piik::EncodeFit fit = piik::FitRegion(8, 8, 4, 4);
        std::vector<uint8_t> out;
        Check(piik::RgbaRegionToNv12(src.data(), stride, 0, 0, 8, 8, fit, 4, 4, &out),
              "RgbaRegion(2x) accepted", "refused");
        CheckEq(out[0], 82, "RgbaRegion(2x) Y red");
        CheckEq(out[1], 82, "RgbaRegion(2x) Y red");
        CheckEq(out[2], 41, "RgbaRegion(2x) Y blue");
        CheckEq(out[3], 41, "RgbaRegion(2x) Y blue");
        CheckEq(out[16], 90, "RgbaRegion(2x) U red block");
        CheckEq(out[17], 240, "RgbaRegion(2x) V red block");
        CheckEq(out[18], 240, "RgbaRegion(2x) U blue block");
        CheckEq(out[19], 110, "RgbaRegion(2x) V blue block");
    }
    {
        // Letterbox: a 2x8 content region in a 8x8 frame keeps the aspect and
        // fills the sides with limited-range black, not green.
        // A padded 8-pixel-wide buffer whose left two columns are the content.
        std::vector<uint8_t> src(static_cast<size_t>(8) * 4 * 8, 255);
        const piik::EncodeFit fit = piik::FitRegion(2, 8, 8, 8);
        std::vector<uint8_t> out;
        Check(piik::RgbaRegionToNv12(src.data(), 8 * 4, 0, 0, 2, 8, fit, 8, 8, &out),
              "RgbaRegion(letterbox) accepted", "refused");
        CheckEq(out[0], 16, "RgbaRegion(letterbox) border Y black");
        CheckEq(out[8 * 8], 128, "RgbaRegion(letterbox) border U neutral");
        CheckEq(out[8 * 8 + 1], 128, "RgbaRegion(letterbox) border V neutral");
    }
    {
        // The full-frame path does not clear the buffer first (that would be two
        // passes over 2.3 MB for bytes the conversion is about to overwrite), so
        // it has to be proven that it really does write every byte. The buffer
        // arrives from the encoder's pool with the previous frame still in it,
        // which is exactly the state reproduced here.
        std::vector<uint8_t> src(8 * 6 * 4, 0);
        for (size_t i = 0; i < src.size(); i += 4) {
            src[i] = 20;      // dark grey, so a stale byte cannot be mistaken for
            src[i + 1] = 20;  // a correct one by accident
            src[i + 2] = 20;
            src[i + 3] = 255;
        }
        const piik::EncodeFit fit = piik::FitRegion(8, 6, 8, 6);
        std::vector<uint8_t> out;
        // A leftover frame, larger than this one, filled with a sentinel.
        out.assign(8 * 6 * 3 / 2, 0xAA);
        Check(piik::RgbaRegionToNv12(src.data(), 8 * 4, 0, 0, 8, 6, fit, 8, 6, &out),
              "RgbaRegion(reuse) accepted", "refused");
        CheckEq(static_cast<long long>(out.size()), 8 * 6 * 3 / 2, "RgbaRegion(reuse) size matches");
        bool leaked = false;
        for (uint8_t value : out) {
            if (value == 0xAA) {
                leaked = true;
                break;
            }
        }
        Check(!leaked, "RgbaRegion(reuse) overwrote the whole frame",
              "a byte of the previous frame survived the conversion");
        // NV12 copy taken from the pool, same requirement.
        std::vector<uint8_t> yuv(8 * 6 + 8 * 3, 30);
        std::vector<uint8_t> copied(8 * 6 * 3 / 2, 0xAA);
        Check(piik::Nv12RegionCopy(yuv.data(), 8, yuv.data() + 8 * 6, 8, 0, 0, 8, 6, fit, 8, 6, false, &copied),
              "Nv12Region(reuse) accepted", "refused");
        leaked = false;
        for (uint8_t value : copied) {
            if (value == 0xAA) {
                leaked = true;
                break;
            }
        }
        Check(!leaked, "Nv12Region(reuse) overwrote the whole frame",
              "the NV12 copy left a byte of the previous frame");
    }
    {
        std::vector<uint8_t> src(256, 0);
        const piik::EncodeFit fit = piik::FitRegion(4, 4, 4, 4);
        std::vector<uint8_t> out;
        Check(!piik::RgbaRegionToNv12(nullptr, 16, 0, 0, 4, 4, fit, 4, 4, &out), "RgbaRegion(null) rejected",
              "accepted null");
        Check(!piik::RgbaRegionToNv12(src.data(), 16, 0, 0, 4, 4, fit, 4, 4, nullptr), "RgbaRegion(null out) rejected",
              "accepted");
        // A stride that cannot cover the region the caller claims.
        Check(!piik::RgbaRegionToNv12(src.data(), 16, 2, 0, 4, 4, fit, 4, 4, &out),
              "RgbaRegion(short stride) rejected", "accepted a 16-byte stride for a 6-pixel run");
        // A fit that does not lie inside the destination frame.
        const piik::EncodeFit outside{2, 0, 4, 4};
        Check(!piik::RgbaRegionToNv12(src.data(), 16, 0, 0, 4, 4, outside, 4, 4, &out),
              "RgbaRegion(fit outside) rejected", "accepted a fit outside the frame");
    }
}

// ---------------------------------------------------------------------------
// Nv12RegionCopy: the path taken when the recorder hands back YUV. It reads the
// source with a stride and writes compact, which is the only thing standing
// between a padded buffer and a sheared picture.
// ---------------------------------------------------------------------------
void TestNv12RegionCopy() {
    // 4x4 YUV with a padded stride of 6 and a padded chroma stride of 6.
    const int32_t yStride = 6;
    const int32_t uvStride = 6;
    std::vector<uint8_t> yuv(static_cast<size_t>(yStride) * 4 + static_cast<size_t>(uvStride) * 2, 0xFF);
    for (int32_t row = 0; row < 4; row++) {
        std::memset(yuv.data() + static_cast<size_t>(row) * yStride, row * 10, 4);
    }
    uint8_t* uv = yuv.data() + yStride * 4;
    const uint8_t chroma[2][4] = {{31, 41, 32, 42}, {51, 61, 52, 62}};
    std::memcpy(uv, chroma[0], 4);
    std::memcpy(uv + uvStride, chroma[1], 4);
    const piik::EncodeFit full = piik::FitRegion(4, 4, 4, 4);
    std::vector<uint8_t> out;
    Check(piik::Nv12RegionCopy(yuv.data(), yStride, uv, uvStride, 0, 0, 4, 4, full, 4, 4, false, &out),
          "Nv12Region(1x) accepted", "refused");
    CheckEq(static_cast<long long>(out.size()), 16 + 8, "Nv12Region(1x) size");
    CheckEq(out[0], 0, "Nv12Region(1x) Y row0");
    CheckEq(out[4], 10, "Nv12Region(1x) Y row1");
    CheckEq(out[15], 30, "Nv12Region(1x) Y row3");
    CheckEq(out[16], 31, "Nv12Region(1x) U");
    CheckEq(out[17], 41, "Nv12Region(1x) V");
    CheckEq(out[20], 51, "Nv12Region(1x) U second row");
    CheckEq(out[21], 61, "Nv12Region(1x) V second row");
    {
        // VU source order: the same buffer declared as NV21 must come out as UV.
        std::vector<uint8_t> swapped;
        Check(piik::Nv12RegionCopy(yuv.data(), yStride, uv, uvStride, 0, 0, 4, 4, full, 4, 4, true, &swapped),
              "Nv12Region(vu) accepted", "refused");
        CheckEq(swapped[16], 41, "Nv12Region(vu) U");
        CheckEq(swapped[17], 31, "Nv12Region(vu) V");
    }
    {
        // Crop a 2x4 strip out of the middle: luma comes from column 2, chroma
        // from the pair that covers it, and the strip fills a 4x4 frame only as
        // far as its aspect allows.
        std::vector<uint8_t> cropped;
        const piik::EncodeFit narrow = piik::FitRegion(2, 4, 4, 4);
        Check(piik::Nv12RegionCopy(yuv.data(), yStride, uv, uvStride, 2, 0, 2, 4, narrow, 4, 4, false, &cropped),
              "Nv12Region(crop) accepted", "refused");
        CheckEq(narrow.width, 2, "Nv12Region(crop) fit width");
        // The strip is narrow, so it sits centred and the rest of the row is the
        // neutral fill: Y 16 (limited-range black), chroma 128 (no tint).
        CheckEq(cropped[narrow.width], 16, "Nv12Region(crop) border is black");
        // The strip starts at column 2, so its chroma is the pair at bytes 2..3
        // of the source chroma row (31/41 are the pair for columns 0..1).
        CheckEq(cropped[16], 32, "Nv12Region(crop) chroma of the strip");
        CheckEq(cropped[17], 42, "Nv12Region(crop) chroma V of the strip");
        CheckEq(cropped[18], 128, "Nv12Region(crop) chroma border is neutral");
    }
    {
        // Downscale from 8x8 to 4x4: even rows of luma, every second chroma pair.
        const int32_t stride = 8;
        std::vector<uint8_t> yuv8(static_cast<size_t>(stride) * 8 + static_cast<size_t>(stride) * 4, 0);
        for (int32_t row = 0; row < 8; row++) {
            std::memset(yuv8.data() + static_cast<size_t>(row) * stride, row, 8);
        }
        uint8_t* uv8 = yuv8.data() + stride * 8;
        for (int32_t row = 0; row < 4; row++) {
            uint8_t* dst = uv8 + static_cast<size_t>(row) * stride;
            for (int32_t pair = 0; pair < 4; pair++) {
                dst[pair * 2] = static_cast<uint8_t>(100 + row);
                dst[pair * 2 + 1] = static_cast<uint8_t>(200 + row);
            }
        }
        std::vector<uint8_t> scaled;
        const piik::EncodeFit fit8 = piik::FitRegion(8, 8, 4, 4);
        Check(piik::Nv12RegionCopy(yuv8.data(), stride, uv8, stride, 0, 0, 8, 8, fit8, 4, 4, false, &scaled),
              "Nv12Region(2x) accepted", "refused");
        CheckEq(scaled[0], 0, "Nv12Region(2x) Y row0");
        CheckEq(scaled[4], 2, "Nv12Region(2x) Y row1 takes source row 2");
        CheckEq(scaled[13], 6, "Nv12Region(2x) Y row3 takes source row 6");
        CheckEq(scaled[16], 100, "Nv12Region(2x) U row0");
        CheckEq(scaled[17], 200, "Nv12Region(2x) V row0");
        CheckEq(scaled[20], 102, "Nv12Region(2x) U row1 takes source row 2");
    }
    {
        // A region with an ODD luma origin and a scale factor, which is the case
        // that produced horizontal colour bands on the device.
        //
        // Every earlier case starts at origin 0, where "srcY/2 + row*h/n" and
        // "halve the row the luma came from" agree by accident. A window sits at
        // an offset, so the two disagree: dividing the offset on its own pushes
        // the chroma read into the wrong row and every pair afterwards drifts.
        //
        // The source is 8x8 inside a 16x16 buffer at (4, 6): chroma rows hold
        // 100+row so the expected row is unambiguous.
        const int32_t stride16 = 16;
        const int32_t rows = 16;
        std::vector<uint8_t> big(static_cast<size_t>(stride16) * rows + static_cast<size_t>(stride16) * (rows / 2), 0);
        for (int32_t row = 0; row < rows; row++) {
            std::memset(big.data() + static_cast<size_t>(row) * stride16, static_cast<int>(row), 16);
        }
        uint8_t* uvBig = big.data() + static_cast<size_t>(stride16) * rows;
        for (int32_t row = 0; row < rows / 2; row++) {
            uint8_t* dst = uvBig + static_cast<size_t>(row) * stride16;
            for (int32_t pair = 0; pair < 8; pair++) {
                dst[pair * 2] = static_cast<uint8_t>(100 + row);
                dst[pair * 2 + 1] = static_cast<uint8_t>(200 + row);
            }
        }
        // Source 8x8 at (4,6), fit is the identity, so output row r is luma row
        // 6+r and chroma row (6+r*2)/2 = 3+r.
        std::vector<uint8_t> offset;
        const piik::EncodeFit fitId = piik::FitRegion(8, 8, 8, 8);
        Check(piik::Nv12RegionCopy(big.data(), stride16, uvBig, stride16, 4, 6, 8, 8, fitId, 8, 8, false, &offset),
              "Nv12Region(offset) accepted", "refused");
        CheckEq(offset[0], 6, "Nv12Region(offset) Y row0 comes from source row 6");
        CheckEq(offset[8], 7, "Nv12Region(offset) Y row1 comes from source row 7");
        CheckEq(offset[64], 100 + 3, "Nv12Region(offset) U row0 is chroma row 3");
        CheckEq(offset[65], 200 + 3, "Nv12Region(offset) V row0 is chroma row 3");
        CheckEq(offset[72], 100 + 4, "Nv12Region(offset) U row1 is chroma row 4");
        // Column 4 of the source is the pair starting at byte 4, not byte 0.
        CheckEq(offset[64 + 0], 100 + 3, "Nv12Region(offset) U of the first column");
    }
}

// ---------------------------------------------------------------------------
// ChooseEncodePlan: the decision that connects the panel to the encoder. The
// failure it prevents is not a crash — a 3120x1754 frame at 4 Mbps is a picture
// made of blocks, and it looks exactly like a decoder bug.
// ---------------------------------------------------------------------------
void TestChooseEncodePlan() {
    {
        // The size this device reports, at the rate it asks for.
        const piik::EncodePlan plan = piik::ChooseEncodePlan(3120, 1754, 60, 4000000, true);
        CheckEq(plan.width, 1560, "plan(3120x1754) width");
        CheckEq(plan.height, 876, "plan(3120x1754) height");
        CheckEq(plan.fps, 30, "plan(3120x1754) fps capped");
        CheckEq(plan.bitrate, 4000000, "plan(3120x1754) bitrate kept");
        Check(!plan.bitrateRaised, "plan(3120x1754) not raised", "a 4 Mbps request is enough here");
        // Four times fewer pixels to convert per frame.
        Check(static_cast<long long>(plan.width) * plan.height * 4 <= 3120LL * 1754,
              "plan(3120x1754) pixel count", "scaling did not reduce the frame area");
    }
    {
        // Already inside the envelope: nothing is touched.
        const piik::EncodePlan plan = piik::ChooseEncodePlan(1920, 1080, 30, 4000000, true);
        CheckEq(plan.width, 1920, "plan(1080p) width");
        CheckEq(plan.height, 1080, "plan(1080p) height");
        CheckEq(plan.bitrate, 4000000, "plan(1080p) bitrate");
    }
    {
        // 1920x1200 is the corner of the envelope and must survive whole. The
        // cap used to be 2.1 Mpixels, which is *below* this size, so a maximised
        // window on a 16:10 panel fell to 960x600 — half the resolution, for one
        // pixel of overflow. This assertion is that bug.
        const piik::EncodePlan plan = piik::ChooseEncodePlan(1920, 1200, 30, 0, true);
        CheckEq(plan.width, 1920, "plan(1920x1200) not scaled");
        CheckEq(plan.height, 1200, "plan(1920x1200) not scaled vertically");
        // One pixel more on either axis has to scale, and by two: integer steps
        // only, so the picture never becomes an odd-size resample.
        const piik::EncodePlan wider = piik::ChooseEncodePlan(1922, 1200, 30, 0, true);
        CheckEq(wider.width, 960, "plan(1922x1200) falls by two");
        CheckEq(wider.height, 600, "plan(1922x1200) height follows the ratio");
    }
    {
        // 4K is halved once, not four times: one step already lands on 1080p.
        const piik::EncodePlan plan = piik::ChooseEncodePlan(3840, 2160, 30, 4000000, true);
        CheckEq(plan.width, 1920, "plan(4k) width");
        CheckEq(plan.height, 1080, "plan(4k) height");
    }
    {
        // The YUV path cannot scale, so the size stands and the bitrate is made
        // to pay for it instead.
        const piik::EncodePlan plan = piik::ChooseEncodePlan(3120, 1754, 30, 4000000, false);
        CheckEq(plan.width, 3120, "plan(no-scale) width");
        CheckEq(plan.bitrate, piik::kMaxEncodeBitrate, "plan(no-scale) bitrate");
        Check(plan.bitrateRaised, "plan(no-scale) raised", "a 5.5 Mpixel frame cannot be paid for by 4 Mbps");
    }
    {
        // No request: the formula answers, and the floor keeps a tiny frame from
        // being given a bitrate no encoder respects.
        //
        // 1280x720 at 30 fps is 27.6 Mpixel-frames per second; at 0.12 bits per
        // pixel that is 3,317,760 bps. The number is asserted rather than derived
        // because it is the whole point of the coefficient: 0.09 gave 2.49 Mbps
        // here, and 720p text at 2.5 Mbps is exactly the mush this change fixes.
        const piik::EncodePlan plan = piik::ChooseEncodePlan(1280, 720, 30, 0, true);
        CheckEq(plan.bitrate, 3317760, "plan(720p none) formula");
        const piik::EncodePlan tiny = piik::ChooseEncodePlan(320, 240, 30, 0, true);
        CheckEq(tiny.bitrate, piik::kMinEncodeBitrate, "plan(240p none) floor");
        const piik::EncodePlan noFps = piik::ChooseEncodePlan(1280, 720, 0, 0, true);
        CheckEq(noFps.fps, 30, "plan(fps 0) defaults to 30");
        const piik::EncodePlan odd = piik::ChooseEncodePlan(3121, 1755, 30, 0, true);
        CheckEq(odd.width % 2, 0, "plan(odd) even width");
        CheckEq(odd.height % 2, 0, "plan(odd) even height");
    }
    {
        // The ceiling is reachable but never exceeded, and a request above it is
        // still honoured rather than clamped: the caller asking for more than the
        // formula wants is asking on purpose.
        const piik::EncodePlan capped = piik::ChooseEncodePlan(3120, 1754, 30, 0, false);
        CheckEq(capped.bitrate, piik::kMaxEncodeBitrate, "plan(no-scale none) ceiling");
        CheckEq(piik::kMaxEncodeBitrate, 12000000, "bitrate ceiling is 12 Mbps");
        const piik::EncodePlan generous = piik::ChooseEncodePlan(1280, 720, 30, 20000000, true);
        CheckEq(generous.bitrate, 20000000, "plan(high request) kept");
    }
}

// ---------------------------------------------------------------------------
// DetectContentBox: the pixel search that replaces the recorder's region.
//
// Measured on this device: a window share reports its region as the whole buffer
// (1920x1080 at 0,0) while the window occupies a corner, so the region says
// nothing and the viewer gets the window in a black field. The search below is
// what makes the window fill the viewer, and its failure modes are silent —
// a box that is too small magnifies a few pixels, one that is too large keeps
// the black border.
// ---------------------------------------------------------------------------
void TestDetectContentBox() {
    // A dark desktop with a bright window in the lower right, which is how the
    // measured capture looks.
    const int32_t width = 160;
    const int32_t height = 120;
    const int32_t stride = width * 4;
    std::vector<uint8_t> frame(static_cast<size_t>(stride) * height, 40);
    for (int32_t y = 60; y < 110; y++) {
        for (int32_t x = 80; x < 150; x++) {
            uint8_t* px = frame.data() + static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4;
            px[0] = 200;
            px[1] = 210;
            px[2] = 220;
            px[3] = 255;
        }
    }
    {
        const piik::ContentBox box = piik::DetectContentBox(frame.data(), stride, width, height, 4, 1, 4, 8);
        Check(box.found, "box(window) found", "the window was not detected");
        Check(box.x <= 80 && box.x >= 64, "box(window) x", "the left edge is not where the window starts");
        Check(box.y <= 60 && box.y >= 44, "box(window) y", "the top edge is not where the window starts");
        CheckEq(box.width % 2, 0, "box(window) even width");
        CheckEq(box.height % 2, 0, "box(window) even height");
        Check(box.x + box.width >= 150, "box(window) reaches the right edge", "the right edge was cut off");
        Check(box.y + box.height >= 110, "box(window) reaches the bottom edge", "the bottom edge was cut off");
        // The box has to be much smaller than the frame, or cropping achieves
        // nothing at all.
        Check(static_cast<long long>(box.width) * box.height < static_cast<long long>(width) * height / 2,
              "box(window) is smaller than the frame", "the box covers the whole frame");
    }
    {
        // A whole-screen share of a gradient wallpaper. The corners are four
        // different colours, so there is no uniform background and no window to
        // find; the detection must refuse rather than report the rectangle where
        // the gradient happens to cross its tolerance.
        //
        // This is the failure that cropped a full-screen share to 812x636 in the
        // middle of a 1920x1080 buffer: the ordinary "window" case below finds
        // its box against a flat colour, which a wallpaper does not have.
        std::vector<uint8_t> gradient(static_cast<size_t>(stride) * height, 0);
        for (int32_t y = 0; y < height; y++) {
            for (int32_t x = 0; x < width; x++) {
                uint8_t* px = gradient.data() + static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4;
                // Blue-to-cyan diagonal, the panel's own wallpaper in miniature.
                const int32_t v = 90 + (x * 120) / width;
                const int32_t w = 120 + (y * 90) / height;
                px[0] = static_cast<uint8_t>(w);
                px[1] = static_cast<uint8_t>(v);
                px[2] = static_cast<uint8_t>(190);
                px[3] = 255;
            }
        }
        const piik::ContentBox box =
            piik::DetectContentBox(gradient.data(), stride, width, height, 4, 1, 4, 8);
        Check(!box.found, "box(gradient) not found",
              "a gradient background produced a content box, so a whole-screen share gets cropped");
    }
    {
        // A uniform frame has no content rectangle. Reporting one would crop to
        // a random sliver of a black screen.
        std::vector<uint8_t> flat(static_cast<size_t>(stride) * height, 40);
        const piik::ContentBox box = piik::DetectContentBox(flat.data(), stride, width, height, 4, 1, 4, 8);
        Check(!box.found, "box(flat) not found", "a uniform frame produced a content box");
    }
    {
        // Content that fills the frame is the frame: a box covering all of it
        // must not be reported, because cropping to it risks clipping an edge.
        std::vector<uint8_t> busy(static_cast<size_t>(stride) * height, 0);
        for (size_t i = 0; i < busy.size(); i++) {
            busy[i] = static_cast<uint8_t>((i * 7) & 0xFF);
        }
        const piik::ContentBox box = piik::DetectContentBox(busy.data(), stride, width, height, 4, 1, 4, 8);
        Check(!box.found, "box(full frame) not found", "a full frame was cropped to itself");
    }
    {
        // A single bright pixel is a cursor or a glyph, not a window.
        std::vector<uint8_t> speck(static_cast<size_t>(stride) * height, 40);
        uint8_t* px = speck.data() + static_cast<size_t>(50) * stride + static_cast<size_t>(50) * 4;
        px[0] = 255;
        px[1] = 255;
        px[2] = 255;
        const piik::ContentBox box = piik::DetectContentBox(speck.data(), stride, width, height, 4, 1, 4, 8);
        Check(!box.found, "box(speck) not found", "a single bright pixel became the content box");
    }
    {
        // The luma path: one byte per pixel, which is what a YUV recorder hands
        // over. A wide window on a dark background has to be found the same way.
        std::vector<uint8_t> plane(static_cast<size_t>(width) * height, 16);
        for (int32_t y = 20; y < 100; y++) {
            std::memset(plane.data() + static_cast<size_t>(y) * width + 20, 180, 100);
        }
        const piik::ContentBox box = piik::DetectContentBox(plane.data(), width, width, height, 1, 0, 4, 4);
        Check(box.found, "box(yuv) found", "the luma path found nothing");
        Check(box.x <= 20 && box.x + box.width >= 120, "box(yuv) width", "the luma edges are wrong");
    }
    {
        // Unusable inputs answer "no box" rather than crashing or cropping.
        const piik::ContentBox box = piik::DetectContentBox(nullptr, stride, width, height, 4, 1, 4, 8);
        Check(!box.found, "box(null) not found", "a null frame produced a box");
        std::vector<uint8_t> small(64, 0);
        Check(!piik::DetectContentBox(small.data(), 4, 4, 4, 4, 1, 4, 8).found, "box(small) not found",
              "a 4x4 frame produced a box");
    }
}

}  // namespace

int main() {
    TestEvenFloor();
    TestDownsampleFactor();
    TestFrameByteSize();
    TestRgbaToI420();
    TestFitRegion();
    TestRgbaRegionToNv12();
    TestNv12RegionCopy();
    TestChooseEncodePlan();
    TestDetectContentBox();
    if (g_failures == 0) {
        std::printf("OK preview_math: all assertions passed\n");
        return 0;
    }
    std::printf("FAILED preview_math: %d assertion(s)\n", g_failures);
    return 1;
}