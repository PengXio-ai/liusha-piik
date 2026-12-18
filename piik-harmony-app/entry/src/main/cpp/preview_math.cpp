// Pure helpers for the screen preview, in their own translation unit.
//
// They live here rather than in screen_preview.cpp because that file pulls in
// the HarmonyOS capture, buffer and display headers. Those headers only exist
// inside the device SDK, so anything sharing a translation unit with them cannot
// be compiled — and therefore cannot be tested — on the machine that builds the
// HAP. The arithmetic that decides frame sizes and colour values is exactly the
// part that must be verified off-device: a wrong stride silently shears the
// image, and a wrong matrix silently tints it, and neither shows up as a crash.
#include "screen_preview.h"

#include <cstring>

namespace piik {

int32_t EvenFloor(int32_t value) {
    const int32_t even = value - (value % 2);
    return even >= 2 ? even : 2;
}

namespace {

// EvenFloor clamps to 2 because it exists to make a *frame size* legal. An
// offset is not a size: the centred position of content that already fills the
// frame is 0, and clamping it to 2 would push the picture two pixels right and
// down and shave the same amount off the far edge.
int32_t EvenOffset(int32_t value) {
    if (value <= 0) {
        return 0;
    }
    return value - (value % 2);
}

}  // namespace

int32_t DownsampleFactor(int32_t captureWidth, int32_t previewWidth) {
    if (captureWidth <= 0 || previewWidth <= 0) {
        return 0;
    }
    if (previewWidth >= captureWidth) {
        // Asking for at least the panel width means "no downsampling"; clamping
        // to 1 here would be a no-op with extra arithmetic.
        return 0;
    }
    const int32_t factor = captureWidth / previewWidth;
    return factor >= 2 ? factor : 0;
}

size_t FrameByteSize(int32_t planeCount, int32_t stride, int32_t width, int32_t height) {
    if (height <= 0 || width <= 0) {
        return 0;
    }
    if (planeCount <= 1) {
        const int32_t rowStride = stride > 0 ? stride : width * 4;
        if (rowStride <= 0) {
            return 0;
        }
        return static_cast<size_t>(rowStride) * static_cast<size_t>(height);
    }
    // Two-plane NV12: full luma plus one interleaved chroma plane at half
    // height. The stride of the chroma plane is not reported separately by
    // GetConfig, so the luma stride is the best available bound.
    const int32_t rowStride = stride > 0 ? stride : width;
    const size_t luma = static_cast<size_t>(rowStride) * static_cast<size_t>(height);
    const size_t chroma = static_cast<size_t>(rowStride) * static_cast<size_t>((height + 1) / 2);
    return luma + chroma;
}

bool RgbaToI420(const uint8_t* src, int32_t srcStride, int32_t width, int32_t height,
                std::vector<uint8_t>* out) {
    if (src == nullptr || out == nullptr) {
        return false;
    }
    if (width < 2 || height < 2 || (width & 1) != 0 || (height & 1) != 0) {
        return false;
    }
    if (srcStride < width * 4) {
        return false;
    }
    const size_t ySize = static_cast<size_t>(width) * static_cast<size_t>(height);
    const size_t cSize = static_cast<size_t>(width / 2) * static_cast<size_t>(height / 2);
    out->resize(ySize + cSize * 2);
    uint8_t* dstY = out->data();
    uint8_t* dstU = dstY + ySize;
    uint8_t* dstV = dstU + cSize;

    const int32_t halfWidth = width / 2;
    const int32_t halfHeight = height / 2;
    for (int32_t j = 0; j < halfHeight; j++) {
        const uint8_t* r0 = src + static_cast<size_t>(j * 2) * static_cast<size_t>(srcStride);
        const uint8_t* r1 = r0 + srcStride;
        uint8_t* py0 = dstY + static_cast<size_t>(j * 2) * static_cast<size_t>(width);
        uint8_t* py1 = py0 + width;
        uint8_t* pu = dstU + static_cast<size_t>(j) * static_cast<size_t>(halfWidth);
        uint8_t* pv = dstV + static_cast<size_t>(j) * static_cast<size_t>(halfWidth);
        for (int32_t i = 0; i < halfWidth; i++) {
            const uint8_t* a = r0 + static_cast<size_t>(i * 2) * 4;
            const uint8_t* b = a + 4;
            const uint8_t* c = r1 + static_cast<size_t>(i * 2) * 4;
            const uint8_t* d = c + 4;
            const int32_t ra = a[0];
            const int32_t ga = a[1];
            const int32_t ba = a[2];
            const int32_t rb = b[0];
            const int32_t gb = b[1];
            const int32_t bb = b[2];
            const int32_t rc = c[0];
            const int32_t gc = c[1];
            const int32_t bc = c[2];
            const int32_t rd = d[0];
            const int32_t gd = d[1];
            const int32_t bd = d[2];
            // BT.601 limited range, integer coefficients scaled by 256. Limited
            // range (16..235) is what libyuv and WebRTC assume; full range here
            // makes the far end decode a washed-out, low-contrast picture.
            py0[i * 2] = static_cast<uint8_t>(((66 * ra + 129 * ga + 25 * ba + 128) >> 8) + 16);
            py0[i * 2 + 1] = static_cast<uint8_t>(((66 * rb + 129 * gb + 25 * bb + 128) >> 8) + 16);
            py1[i * 2] = static_cast<uint8_t>(((66 * rc + 129 * gc + 25 * bc + 128) >> 8) + 16);
            py1[i * 2 + 1] = static_cast<uint8_t>(((66 * rd + 129 * gd + 25 * bd + 128) >> 8) + 16);
            // 2x2 box average for chroma: sampling one of the four pixels would
            // make fine detail flicker between frames.
            const int32_t mr = (ra + rb + rc + rd) >> 2;
            const int32_t mg = (ga + gb + gc + gd) >> 2;
            const int32_t mb = (ba + bb + bc + bd) >> 2;
            pu[i] = static_cast<uint8_t>(((-38 * mr - 74 * mg + 112 * mb + 128) >> 8) + 128);
            pv[i] = static_cast<uint8_t>(((112 * mr - 94 * mg - 18 * mb + 128) >> 8) + 128);
        }
    }
    return true;
}

EncodeFit FitRegion(int32_t srcWidth, int32_t srcHeight, int32_t dstWidth, int32_t dstHeight) {
    EncodeFit fit;
    if (srcWidth < 2 || srcHeight < 2 || dstWidth < 2 || dstHeight < 2) {
        return fit;
    }
    int32_t width = dstWidth;
    int32_t height = dstHeight;
    // Compare srcWidth/srcHeight against dstWidth/dstHeight without dividing:
    // a wider source than destination is width-limited, otherwise height-limited.
    if (static_cast<int64_t>(srcWidth) * dstHeight >= static_cast<int64_t>(srcHeight) * dstWidth) {
        height = static_cast<int32_t>(static_cast<int64_t>(dstWidth) * srcHeight / srcWidth);
    } else {
        width = static_cast<int32_t>(static_cast<int64_t>(dstHeight) * srcWidth / srcHeight);
    }
    // Chroma is subsampled, so both axes have to stay even or the last column and
    // row of chroma describe a pixel that does not exist.
    width = EvenOffset(width);
    height = EvenOffset(height);
    if (width > dstWidth) {
        width = EvenOffset(dstWidth);
    }
    if (height > dstHeight) {
        height = EvenOffset(dstHeight);
    }
    if (width < 2 || height < 2) {
        // A source so thin that halving it lands below one chroma sample cannot
        // be described by a legal frame; say so instead of returning a fit the
        // converter would refuse one layer later.
        return EncodeFit();
    }
    fit.width = width;
    fit.height = height;
    fit.x = EvenOffset((dstWidth - width) / 2);
    fit.y = EvenOffset((dstHeight - height) / 2);
    return fit;
}

namespace {

// Neutral chroma and limited-range black, so the letterbox border decodes as
// black instead of the green that Y=U=V=0 would produce.
void FillNeutral(std::vector<uint8_t>* out, size_t lumaSize) {
    const size_t chromaSize = lumaSize / 2;
    out->assign(lumaSize + chromaSize, 128);
    std::memset(out->data(), 16, lumaSize);
}

// True when the content is the whole encoded frame, so there is no border.
//
// This is the common case, not the exception: the caller plans the encoder from
// the content size, so the fit is an identity fit and the conversion below
// writes every byte of the output. Clearing the frame first then costs two full
// passes over 2.3 MB — a memset of 128 over the whole buffer and a memset of 16
// over the luma — for bytes that are overwritten microseconds later. At thirty
// frames a second that is 140 MB/s of pure waste on the thread that has to hand
// the picture to the codec in time.
bool CoversFrame(const EncodeFit& fit, int32_t dstWidth, int32_t dstHeight) {
    return fit.x == 0 && fit.y == 0 && fit.width == dstWidth && fit.height == dstHeight;
}

inline uint8_t LumaOf(int32_t r, int32_t g, int32_t b) {
    return static_cast<uint8_t>(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
}

}  // namespace

bool RgbaRegionToNv12(const uint8_t* src, int32_t srcStride, int32_t srcX, int32_t srcY, int32_t srcWidth,
                      int32_t srcHeight, const EncodeFit& fit, int32_t dstWidth, int32_t dstHeight,
                      std::vector<uint8_t>* out) {
    if (src == nullptr || out == nullptr) {
        return false;
    }
    if (srcWidth < 2 || srcHeight < 2 || dstWidth < 2 || dstHeight < 2) {
        return false;
    }
    if ((dstWidth & 1) != 0 || (dstHeight & 1) != 0) {
        return false;
    }
    if (fit.width < 2 || fit.height < 2 || (fit.width & 1) != 0 || (fit.height & 1) != 0) {
        return false;
    }
    if (fit.x < 0 || fit.y < 0 || fit.x + fit.width > dstWidth || fit.y + fit.height > dstHeight) {
        return false;
    }
    // The converter reads up to (srcX + srcWidth) pixels per row.
    if (srcX < 0 || srcY < 0 || srcStride < (srcX + srcWidth) * 4) {
        return false;
    }
    const size_t lumaSize = static_cast<size_t>(dstWidth) * static_cast<size_t>(dstHeight);
    // Sized, not cleared, when the content covers the frame: every byte below is
    // written in that case, and resize() on a vector with enough capacity is an
    // assignment of the size with no work on the bytes.
    if (CoversFrame(fit, dstWidth, dstHeight)) {
        out->resize(lumaSize + lumaSize / 2);
    } else {
        FillNeutral(out, lumaSize);
    }
    uint8_t* dstY = out->data();
    uint8_t* dstUv = dstY + lumaSize;
    const int32_t halfWidth = fit.width / 2;
    const int32_t halfHeight = fit.height / 2;

    if (srcWidth == fit.width && srcHeight == fit.height) {
        // No resampling: one source pixel per output pixel. This is the path a
        // window share takes, and the arithmetic is the BT.601 form the local
        // preview was verified against.
        for (int32_t j = 0; j < halfHeight; j++) {
            const uint8_t* r0 =
                src + static_cast<size_t>(srcY + j * 2) * static_cast<size_t>(srcStride) + static_cast<size_t>(srcX) * 4;
            const uint8_t* r1 = r0 + srcStride;
            uint8_t* py0 = dstY + static_cast<size_t>(fit.y + j * 2) * static_cast<size_t>(dstWidth) + fit.x;
            uint8_t* py1 = py0 + dstWidth;
            uint8_t* puv = dstUv + static_cast<size_t>(fit.y / 2 + j) * static_cast<size_t>(dstWidth) + fit.x;
            for (int32_t i = 0; i < halfWidth; i++, r0 += 8, r1 += 8) {
                const int32_t ra = r0[0];
                const int32_t ga = r0[1];
                const int32_t ba = r0[2];
                const int32_t rb = r0[4];
                const int32_t gb = r0[5];
                const int32_t bb = r0[6];
                const int32_t rc = r1[0];
                const int32_t gc = r1[1];
                const int32_t bc = r1[2];
                const int32_t rd = r1[4];
                const int32_t gd = r1[5];
                const int32_t bd = r1[6];
                py0[i * 2] = LumaOf(ra, ga, ba);
                py0[i * 2 + 1] = LumaOf(rb, gb, bb);
                py1[i * 2] = LumaOf(rc, gc, bc);
                py1[i * 2 + 1] = LumaOf(rd, gd, bd);
                const int32_t mr = (ra + rb + rc + rd) >> 2;
                const int32_t mg = (ga + gb + gc + gd) >> 2;
                const int32_t mb = (ba + bb + bc + bd) >> 2;
                puv[i * 2] = static_cast<uint8_t>(((-38 * mr - 74 * mg + 112 * mb + 128) >> 8) + 128);
                puv[i * 2 + 1] = static_cast<uint8_t>(((112 * mr - 94 * mg - 18 * mb + 128) >> 8) + 128);
            }
        }
        return true;
    }

    // Resampling: every output pixel covers the source pixels its interval maps
    // to. The intervals tile exactly (right edge of one is the left edge of the
    // next), so no source pixel is read twice or skipped.
    for (int32_t j = 0; j < halfHeight; j++) {
        int32_t sy0[2];
        int32_t sy1[2];
        for (int32_t r = 0; r < 2; r++) {
            const int32_t dy = j * 2 + r;
            sy0[r] = srcY + static_cast<int32_t>(static_cast<int64_t>(dy) * srcHeight / fit.height);
            sy1[r] = srcY + static_cast<int32_t>(static_cast<int64_t>(dy + 1) * srcHeight / fit.height);
            if (sy1[r] <= sy0[r]) {
                sy1[r] = sy0[r] + 1;
            }
            if (sy1[r] > srcY + srcHeight) {
                sy1[r] = srcY + srcHeight;
            }
        }
        uint8_t* py0 = dstY + static_cast<size_t>(fit.y + j * 2) * static_cast<size_t>(dstWidth) + fit.x;
        uint8_t* py1 = py0 + dstWidth;
        uint8_t* puv = dstUv + static_cast<size_t>(fit.y / 2 + j) * static_cast<size_t>(dstWidth) + fit.x;
        for (int32_t i = 0; i < halfWidth; i++) {
            int32_t sx0[2];
            int32_t sx1[2];
            for (int32_t c = 0; c < 2; c++) {
                const int32_t dx = i * 2 + c;
                sx0[c] = srcX + static_cast<int32_t>(static_cast<int64_t>(dx) * srcWidth / fit.width);
                sx1[c] = srcX + static_cast<int32_t>(static_cast<int64_t>(dx + 1) * srcWidth / fit.width);
                if (sx1[c] <= sx0[c]) {
                    sx1[c] = sx0[c] + 1;
                }
                if (sx1[c] > srcX + srcWidth) {
                    sx1[c] = srcX + srcWidth;
                }
            }
            int32_t sum[4][3] = {{0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}};
            int32_t total[3] = {0, 0, 0};
            int32_t chromaCount = 0;
            for (int32_t r = 0; r < 2; r++) {
                for (int32_t sy = sy0[r]; sy < sy1[r]; sy++) {
                    const uint8_t* row = src + static_cast<size_t>(sy) * static_cast<size_t>(srcStride);
                    for (int32_t c = 0; c < 2; c++) {
                        int32_t* acc = sum[r * 2 + c];
                        const uint8_t* p = row + static_cast<size_t>(sx0[c]) * 4;
                        for (int32_t sx = sx0[c]; sx < sx1[c]; sx++, p += 4) {
                            acc[0] += p[0];
                            acc[1] += p[1];
                            acc[2] += p[2];
                        }
                    }
                }
            }
            // The chroma pair covers all four cells, so its average is taken
            // over the whole block. Summing each cell into the total as it is
            // finished would count the upper rows once per remaining row — a
            // 2x2 block would weight its first row three times — and the colour
            // would come out washed towards whatever that row happened to be.
            for (int32_t cell = 0; cell < 4; cell++) {
                total[0] += sum[cell][0];
                total[1] += sum[cell][1];
                total[2] += sum[cell][2];
            }
            const int32_t n0 = (sy1[0] - sy0[0]) * (sx1[0] - sx0[0]);
            const int32_t n1 = (sy1[0] - sy0[0]) * (sx1[1] - sx0[1]);
            const int32_t n2 = (sy1[1] - sy0[1]) * (sx1[0] - sx0[0]);
            const int32_t n3 = (sy1[1] - sy0[1]) * (sx1[1] - sx0[1]);
            chromaCount = n0 + n1 + n2 + n3;
            if (chromaCount <= 0) {
                continue;
            }
            const int32_t r0 = (sum[0][0] + n0 / 2) / n0;
            const int32_t g0 = (sum[0][1] + n0 / 2) / n0;
            const int32_t b0 = (sum[0][2] + n0 / 2) / n0;
            const int32_t r1 = (sum[1][0] + n1 / 2) / n1;
            const int32_t g1 = (sum[1][1] + n1 / 2) / n1;
            const int32_t b1 = (sum[1][2] + n1 / 2) / n1;
            const int32_t r2 = (sum[2][0] + n2 / 2) / n2;
            const int32_t g2 = (sum[2][1] + n2 / 2) / n2;
            const int32_t b2 = (sum[2][2] + n2 / 2) / n2;
            const int32_t r3 = (sum[3][0] + n3 / 2) / n3;
            const int32_t g3 = (sum[3][1] + n3 / 2) / n3;
            const int32_t b3 = (sum[3][2] + n3 / 2) / n3;
            py0[i * 2] = LumaOf(r0, g0, b0);
            py0[i * 2 + 1] = LumaOf(r1, g1, b1);
            py1[i * 2] = LumaOf(r2, g2, b2);
            py1[i * 2 + 1] = LumaOf(r3, g3, b3);
            const int32_t mr = (total[0] + chromaCount / 2) / chromaCount;
            const int32_t mg = (total[1] + chromaCount / 2) / chromaCount;
            const int32_t mb = (total[2] + chromaCount / 2) / chromaCount;
            puv[i * 2] = static_cast<uint8_t>(((-38 * mr - 74 * mg + 112 * mb + 128) >> 8) + 128);
            puv[i * 2 + 1] = static_cast<uint8_t>(((112 * mr - 94 * mg - 18 * mb + 128) >> 8) + 128);
        }
    }
    return true;
}

bool Nv12RegionCopy(const uint8_t* y, int32_t yStride, const uint8_t* uv, int32_t uvStride, int32_t srcX,
                    int32_t srcY, int32_t srcWidth, int32_t srcHeight, const EncodeFit& fit, int32_t dstWidth,
                    int32_t dstHeight, bool vuOrder, std::vector<uint8_t>* out) {
    if (y == nullptr || uv == nullptr || out == nullptr) {
        return false;
    }
    if (srcWidth < 2 || srcHeight < 2 || dstWidth < 2 || dstHeight < 2) {
        return false;
    }
    if ((dstWidth & 1) != 0 || (dstHeight & 1) != 0) {
        return false;
    }
    if (fit.width < 2 || fit.height < 2 || (fit.width & 1) != 0 || (fit.height & 1) != 0) {
        return false;
    }
    if (fit.x < 0 || fit.y < 0 || fit.x + fit.width > dstWidth || fit.y + fit.height > dstHeight) {
        return false;
    }
    if (srcX < 0 || srcY < 0 || yStride < srcX + srcWidth || uvStride < srcX + srcWidth) {
        return false;
    }
    const size_t lumaSize = static_cast<size_t>(dstWidth) * static_cast<size_t>(dstHeight);
    // Same reasoning as RgbaRegionToNv12: a full-frame copy writes every byte,
    // so the neutral fill would be wasted work over the whole picture.
    const bool full = CoversFrame(fit, dstWidth, dstHeight);
    if (full) {
        out->resize(lumaSize + lumaSize / 2);
    } else {
        FillNeutral(out, lumaSize);
    }
    uint8_t* dstY = out->data();
    uint8_t* dstUv = dstY + lumaSize;
    for (int32_t row = 0; row < fit.height; row++) {
        const int32_t sourceRow =
            srcY + static_cast<int32_t>(static_cast<int64_t>(row) * srcHeight / fit.height);
        const uint8_t* srcRow = y + static_cast<size_t>(sourceRow) * static_cast<size_t>(yStride);
        uint8_t* dstRow = dstY + static_cast<size_t>(fit.y + row) * static_cast<size_t>(dstWidth) + fit.x;
        for (int32_t col = 0; col < fit.width; col++) {
            const int32_t sourceCol = srcX + static_cast<int32_t>(static_cast<int64_t>(col) * srcWidth / fit.width);
            dstRow[col] = srcRow[sourceCol];
        }
    }
    for (int32_t row = 0; row < fit.height / 2; row++) {
        // The chroma row has to be derived the same way the luma rows were, then
        // divided by two — not by dividing the offset first.
        //
        // `srcY / 2 + row * h / n` is only the same thing when the source is not
        // scaled. With an offset (a window inside the buffer) and a fit that is
        // a different size, the luma row a chroma pair belongs to is
        // srcY + row*2*srcHeight/fitHeight, and its chroma row is that halved:
        // dividing srcY on its own rounds the offset into the wrong row and the
        // pair then walks the plane at the wrong rate, which decodes as
        // horizontal colour bands over a correct-looking luma.
        const int32_t lumaRow0 =
            srcY + static_cast<int32_t>(static_cast<int64_t>(row * 2) * srcHeight / fit.height);
        const int32_t sourceRow = lumaRow0 / 2;
        const uint8_t* srcRow = uv + static_cast<size_t>(sourceRow) * static_cast<size_t>(uvStride);
        uint8_t* dstRow = dstUv + static_cast<size_t>(fit.y / 2 + row) * static_cast<size_t>(dstWidth) + fit.x;
        for (int32_t col = 0; col < fit.width / 2; col++) {
            const int32_t lumaX = srcX + static_cast<int32_t>(static_cast<int64_t>(col) * srcWidth / fit.width);
            const int32_t pairOffset = (lumaX / 2) * 2;
            dstRow[col * 2] = vuOrder ? srcRow[pairOffset + 1] : srcRow[pairOffset];
            dstRow[col * 2 + 1] = vuOrder ? srcRow[pairOffset] : srcRow[pairOffset + 1];
        }
    }
    return true;
}

ContentBox DetectContentBox(const uint8_t* data, int32_t stride, int32_t width, int32_t height,
                           int32_t pixelStep, int32_t sampleOffset, int32_t sampleStride, int32_t margin) {
    ContentBox box;
    if (data == nullptr || width < 4 || height < 4 || pixelStep <= 0 || sampleStride <= 0) {
        return box;
    }
    if (sampleOffset < 0 || sampleOffset >= pixelStep) {
        return box;
    }
    if (stride < width * pixelStep) {
        return box;
    }
    if (margin < 0) {
        margin = 0;
    }
    // The background is whatever the four corners agree on. A window share draws
    // one flat colour around the window, so all four corners are that colour;
    // a whole-screen share has a desktop there instead, the four disagree, and
    // the caller keeps the full frame.
    const int32_t xLast = (width - 1) * pixelStep;
    const int32_t yLast = height - 1;
    const int32_t corners[4] = {
        data[sampleOffset],
        data[xLast + sampleOffset],
        data[static_cast<size_t>(yLast) * static_cast<size_t>(stride) + sampleOffset],
        data[static_cast<size_t>(yLast) * static_cast<size_t>(stride) + xLast + sampleOffset],
    };
    int32_t background = 0;
    for (int32_t i = 0; i < 4; i++) {
        background += corners[i];
    }
    background /= 4;
    // A window share surrounds the window with ONE flat colour, so the corners
    // have to agree almost exactly. A whole-screen share has a desktop there —
    // a wallpaper gradient on this device — and its corners are simply four
    // different colours.
    //
    // This has to be a hard refusal, not a wider tolerance. Scaling the
    // tolerance by how much the corners disagree is what made a whole-screen
    // share of a gradient wallpaper report "the window" as a 812x636 box in the
    // middle of the screen, which then cropped the share instead of leaving it
    // alone. Nothing is gained by cropping when the background is not uniform:
    // the rectangle found that way is an artefact of the gradient, not a window.
    int32_t lowest = corners[0];
    int32_t highest = corners[0];
    for (int32_t i = 1; i < 4; i++) {
        if (corners[i] < lowest) {
            lowest = corners[i];
        }
        if (corners[i] > highest) {
            highest = corners[i];
        }
    }
    // 40 in 8-bit luma: far above encoder noise on a flat colour (a few units),
    // far below the spread of any real wallpaper gradient.
    if (highest - lowest > 40) {
        return box;
    }
    int32_t spread = 0;
    for (int32_t i = 0; i < 4; i++) {
        const int32_t delta = corners[i] > background ? corners[i] - background : background - corners[i];
        if (delta > spread) {
            spread = delta;
        }
    }
    // A small allowance on top, for the corner samples of a flat background that
    // is very slightly shaded by the compositor.
    int32_t tolerance = 12 + spread * 3;
    if (tolerance > 48) {
        tolerance = 48;
    }

    // The whole border has to be that flat colour, not just the four corners.
    //
    // A window share is a window sitting on one flat field: every edge of the
    // frame is that field. A whole-screen share is a desktop, and its edges are
    // content — a wallpaper, a dock, a menu bar. Four corner samples can happen
    // to agree on a gradient wallpaper and then "find a window" that is really
    // just the part of the picture the gradient has not drifted away from yet;
    // that is exactly the box that cropped a full-screen share to 812x636 and
    // put the encoder on a sub-rectangle of the buffer.
    //
    // Sampling the full perimeter costs one row plus one column of reads, which
    // is nothing next to the frame scan below, and it is the difference between
    // "there is a window here" and a guess.
    int32_t borderSamples = 0;
    int32_t borderMatches = 0;
    const auto isBackground = [&](int32_t value) {
        const int32_t delta = value > background ? value - background : background - value;
        return delta <= tolerance;
    };
    for (int32_t x = 0; x < width; x += sampleStride) {
        const int32_t column = x * pixelStep + sampleOffset;
        borderSamples += 2;
        if (isBackground(data[column])) {
            borderMatches++;
        }
        if (isBackground(data[static_cast<size_t>(yLast) * static_cast<size_t>(stride) + column])) {
            borderMatches++;
        }
    }
    for (int32_t y = 0; y < height; y += sampleStride) {
        const size_t row = static_cast<size_t>(y) * static_cast<size_t>(stride);
        borderSamples += 2;
        if (isBackground(data[row + sampleOffset])) {
            borderMatches++;
        }
        if (isBackground(data[row + xLast + sampleOffset])) {
            borderMatches++;
        }
    }
    // Nine in ten, not all of them: the window's own drop shadow darkens the
    // field just outside its edge, and that shadow is legitimately part of the
    // border. A wallpaper never reaches this ratio.
    if (borderSamples <= 0 || static_cast<int64_t>(borderMatches) * 10 < static_cast<int64_t>(borderSamples) * 9) {
        return box;
    }

    int32_t minX = width;
    int32_t minY = height;
    int32_t maxX = -1;
    int32_t maxY = -1;
    for (int32_t y = 0; y < height; y += sampleStride) {
        const uint8_t* row = data + static_cast<size_t>(y) * static_cast<size_t>(stride);
        int32_t rowMinX = width;
        int32_t rowMaxX = -1;
        for (int32_t x = 0; x < width; x += sampleStride) {
            const int32_t value = row[x * pixelStep + sampleOffset];
            const int32_t delta = value > background ? value - background : background - value;
            if (delta <= tolerance) {
                continue;
            }
            if (x < rowMinX) {
                rowMinX = x;
            }
            rowMaxX = x;
        }
        if (rowMaxX < 0) {
            continue;
        }
        if (rowMinX < minX) {
            minX = rowMinX;
        }
        if (rowMaxX > maxX) {
            maxX = rowMaxX;
        }
        if (y < minY) {
            minY = y;
        }
        maxY = y;
    }
    if (maxX < 0 || maxY < 0) {
        // Nothing differs from the corners: a uniform frame, so there is no
        // content rectangle to find and the whole frame is taken.
        return box;
    }
    // Extend by the sampling step (the true edge is within one sample of what
    // was measured) and then by the requested margin.
    minX -= sampleStride;
    minY -= sampleStride;
    maxX += sampleStride;
    maxY += sampleStride;
    minX -= margin;
    minY -= margin;
    maxX += margin;
    maxY += margin;
    if (minX < 0) {
        minX = 0;
    }
    if (minY < 0) {
        minY = 0;
    }
    if (maxX > width - 1) {
        maxX = width - 1;
    }
    if (maxY > height - 1) {
        maxY = height - 1;
    }
    // A box that covers almost everything is the frame, not a window: keeping it
    // would only add the risk of clipping a real edge.
    const int64_t boxArea = static_cast<int64_t>(maxX - minX + 1) * (maxY - minY + 1);
    const int64_t frameArea = static_cast<int64_t>(width) * height;
    if (boxArea * 100 >= frameArea * 96) {
        return box;
    }
    box.x = EvenOffset(minX);
    box.y = EvenOffset(minY);
    box.width = EvenOffset(maxX - minX + 1);
    box.height = EvenOffset(maxY - minY + 1);
    if (box.width < 16 || box.height < 16) {
        // Too small to be a window; almost certainly one bright glyph or a
        // cursor. Reporting it would magnify a few pixels to the whole frame.
        return ContentBox();
    }
    if (box.x + box.width > width) {
        box.width = EvenOffset(width - box.x);
    }
    if (box.y + box.height > height) {
        box.height = EvenOffset(height - box.y);
    }
    box.found = true;
    return box;
}

EncodePlan ChooseEncodePlan(int32_t width, int32_t height, int32_t fps, int32_t requestedBitrate,
                            bool allowScale) {
    EncodePlan plan;
    plan.fps = fps > 0 ? (fps > kMaxEncodeFps ? kMaxEncodeFps : fps) : kMaxEncodeFps;
    if (width < 2 || height < 2) {
        return plan;
    }
    int32_t factor = 1;
    if (allowScale) {
        // Integer steps only: each output pixel is the average of an exact
        // factor x factor block, so no source pixel is read twice and no row is
        // skipped, and the aspect ratio is preserved without a rounding residue.
        while (factor < 8) {
            const int32_t candidateWidth = EvenFloor(width / factor);
            const int32_t candidateHeight = EvenFloor(height / factor);
            if (candidateWidth <= kMaxEncodeWidth && candidateHeight <= kMaxEncodeHeight &&
                static_cast<int64_t>(candidateWidth) * candidateHeight <= kMaxEncodePixels) {
                break;
            }
            factor++;
        }
    }
    plan.width = EvenFloor(width / factor);
    plan.height = EvenFloor(height / factor);
    // 0.12 bits per pixel per frame. The previous figure was 0.09, and it was
    // chosen for a picture that had to be merely recognisable; a shared desktop
    // is not that. Text is the worst case for H.264: every glyph edge is a high
    // frequency residual, the encoder spends its budget on whichever block is
    // largest, and 0.09 turned a terminal window into grey mush while the
    // wallpaper beside it stayed perfect. 0.12 is the point where 1200p text
    // survives the trip on a normal Wi-Fi link.
    const int64_t pixels = static_cast<int64_t>(plan.width) * plan.height;
    // Compared uncapped against the request: the question "can this request pay
    // for these pixels" has to be asked before the ceiling is applied, or a
    // request of exactly half the ceiling looks affordable when it is not.
    const int64_t needed = pixels * plan.fps * 12 / 100;
    int64_t target = needed;
    if (target < kMinEncodeBitrate) {
        target = kMinEncodeBitrate;
    }
    if (target > kMaxEncodeBitrate) {
        target = kMaxEncodeBitrate;
    }
    if (requestedBitrate <= 0) {
        plan.bitrate = static_cast<int32_t>(target);
    } else if (static_cast<int64_t>(requestedBitrate) * 2 < needed) {
        // The request cannot pay for the pixels; raising it is the difference
        // between a blocky picture and a legible one. Never lowered: a caller
        // asking for more than the formula wants is asking on purpose.
        plan.bitrate = static_cast<int32_t>(target);
        plan.bitrateRaised = true;
    } else {
        plan.bitrate = requestedBitrate;
    }
    return plan;
}

}  // namespace piik