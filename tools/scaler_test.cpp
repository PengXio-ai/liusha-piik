/*
 * 缩放内核宿主机单测（L0-2 / L0-3）
 *
 * 为什么值得单独跑：装机是本项目最贵的资源，而「缩放算得对不对」完全可以在 PC 上判定。
 * 判据（v2 §10.1）：
 *   L0-2  1920×1280 → Y 2,457,600 / U=V 614,400 / 合计 3,686,400，行宽无 padding
 *   L0-3  与参考实现逐像素 max diff ≤ 2
 *
 * 用法：
 *   clang++ -O2 -std=c++17 tools/scaler_test.cpp \
 *       piik-harmony/entry/src/main/cpp/piik_scaler.cpp -o /tmp/scaler_test && /tmp/scaler_test
 */
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../piik-harmony/entry/src/main/cpp/piik_scaler.h"

namespace {

int g_fail = 0;

void Check(bool ok, const std::string &what, const std::string &detail)
{
    printf("%s  %-46s %s\n", ok ? "PASS" : "FAIL", what.c_str(), detail.c_str());
    if (!ok) {
        g_fail++;
    }
}

// 合成测试图：低频渐变 + 高频条纹 + 硬边框。
// 只测纯色会让缩放错误「自动通过」——纯色下任何算法结果都一样。
void MakePattern(std::vector<uint8_t> &rgba, int32_t w, int32_t h)
{
    rgba.assign(static_cast<size_t>(w) * h * 4, 0);
    for (int32_t y = 0; y < h; y++) {
        for (int32_t x = 0; x < w; x++) {
            uint8_t *p = rgba.data() + (static_cast<size_t>(y) * w + x) * 4;
            const int32_t grad = (x * 255) / (w > 1 ? w - 1 : 1);
            const int32_t stripe = ((x / 3 + y / 3) & 1) ? 40 : 0;
            p[0] = static_cast<uint8_t>((grad + stripe) & 0xFF);
            p[1] = static_cast<uint8_t>(((y * 255) / (h > 1 ? h - 1 : 1) + stripe) & 0xFF);
            p[2] = static_cast<uint8_t>(((x ^ y) & 0x3F) * 4);
            p[3] = 255;
        }
    }
    // 画一个高对比边框，专门抓「末行/末列没覆盖」这类边界错误
    for (int32_t x = 0; x < w; x++) {
        for (int32_t yy : {0, h - 1}) {
            uint8_t *p = rgba.data() + (static_cast<size_t>(yy) * w + x) * 4;
            p[0] = p[1] = p[2] = 255;
        }
    }
}

struct DiffStat {
    int32_t maxDiff = 0;
    double mse = 0;
    double psnr = 0;
    size_t n = 0;
};

DiffStat Compare(const std::vector<uint8_t> &a, const std::vector<uint8_t> &b)
{
    DiffStat st;
    const size_t n = a.size() < b.size() ? a.size() : b.size();
    double se = 0;
    for (size_t i = 0; i < n; i++) {
        const int32_t d = static_cast<int32_t>(a[i]) - static_cast<int32_t>(b[i]);
        const int32_t ad = (d < 0) ? -d : d;
        if (ad > st.maxDiff) {
            st.maxDiff = ad;
        }
        se += static_cast<double>(d) * d;
    }
    st.n = n;
    st.mse = (n > 0) ? se / static_cast<double>(n) : 0;
    st.psnr = (st.mse > 0) ? (10.0 * std::log10(255.0 * 255.0 / st.mse)) : 99.0;
    return st;
}

void Case(int32_t sw, int32_t sh, int32_t dw, int32_t dh, const char *name)
{
    std::vector<uint8_t> rgba;
    MakePattern(rgba, sw, sh);
    const int32_t stride = sw * 4;

    std::vector<uint8_t> got(piik::I420Size(dw, dh), 0);
    std::vector<uint8_t> ref(piik::I420Size(dw, dh), 0);
    uint8_t *gy = got.data();
    uint8_t *gu = gy + static_cast<size_t>(dw) * dh;
    uint8_t *gv = gu + static_cast<size_t>(dw / 2) * (dh / 2);
    uint8_t *ry = ref.data();
    uint8_t *ru = ry + static_cast<size_t>(dw) * dh;
    uint8_t *rv = ru + static_cast<size_t>(dw / 2) * (dh / 2);

    const auto t0 = std::chrono::steady_clock::now();
    const int32_t rc = piik::RgbaToI420Scaled(rgba.data(), stride, sw, sh, gy, gu, gv, dw, dh);
    const auto t1 = std::chrono::steady_clock::now();
    piik::RgbaToI420Reference(rgba.data(), stride, sw, sh, ry, ru, rv, dw, dh);

    const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const DiffStat st = Compare(got, ref);
    char detail[192];
    snprintf(detail, sizeof(detail), "rc=%d maxdiff=%d psnr=%.1fdB bytes=%zu %.1fms",
        rc, st.maxDiff, st.psnr, got.size(), ms);
    Check(rc == 0 && st.maxDiff <= 2, name, detail);
}

/*
 * I420 → RGBA 的正确性（浏览器分享通道的颜色）
 *
 * 为什么拆成两条：4:2:0 本身就是有损的 —— 一个 2×2 块只保留一份色度，
 * 块内出现强色边（白边框贴着渐变）时，反变换再精确也回不去原像素，
 * 拿「往返 maxdiff」当判据会把「色度抽样」误判成「系数写错」。
 * 所以：
 *   1) 与 double 参考公式逐像素比 —— 判的是定点化是否精确（maxdiff ≤ 2）；
 *   2) 平滑内容做往返 —— 判的是「整体不偏色、不整体位移」（maxdiff ≤ 8）。
 */
void CheckI420ToRgbaFixedPoint(int32_t w, int32_t h, const std::string &name)
{
    const size_t ySize = static_cast<size_t>(w) * h;
    const size_t cSize = static_cast<size_t>(w / 2) * (h / 2);
    std::vector<uint8_t> i420(ySize + cSize * 2, 0);
    uint8_t *y = i420.data();
    uint8_t *u = y + ySize;
    uint8_t *v = u + cSize;
    // 铺满整个有限范围，别只测中间灰：越界与 clamp 只有端点能碰到
    for (size_t i = 0; i < ySize; i++) {
        y[i] = static_cast<uint8_t>(16 + (i * 219) / (ySize > 1 ? ySize - 1 : 1));
    }
    for (size_t i = 0; i < cSize; i++) {
        u[i] = static_cast<uint8_t>(16 + (i * 224) / (cSize > 1 ? cSize - 1 : 1));
        v[i] = static_cast<uint8_t>(240 - (i * 224) / (cSize > 1 ? cSize - 1 : 1));
    }
    std::vector<uint8_t> got(ySize * 4, 0);
    piik::I420ToRgba(y, u, v, w, h, got.data());

    int32_t maxd = 0;
    for (int32_t j = 0; j < h; j++) {
        for (int32_t i = 0; i < w; i++) {
            const int32_t yy = y[static_cast<size_t>(j) * w + i];
            const int32_t uu = u[static_cast<size_t>(j / 2) * (w / 2) + i / 2];
            const int32_t vv = v[static_cast<size_t>(j / 2) * (w / 2) + i / 2];
            const double base = 1.164 * (yy - 16);
            const double dr = base + 1.596 * (vv - 128);
            const double dg = base - 0.391 * (uu - 128) - 0.813 * (vv - 128);
            const double db = base + 2.018 * (uu - 128);
            const int32_t ref[3] = {
                static_cast<int32_t>(dr < 0 ? 0 : (dr > 255 ? 255 : dr + 0.5)),
                static_cast<int32_t>(dg < 0 ? 0 : (dg > 255 ? 255 : dg + 0.5)),
                static_cast<int32_t>(db < 0 ? 0 : (db > 255 ? 255 : db + 0.5))
            };
            const uint8_t *p = got.data() + (static_cast<size_t>(j) * w + i) * 4;
            for (int c = 0; c < 3; c++) {
                const int32_t d = static_cast<int32_t>(p[c]) - ref[c];
                const int32_t ad = (d < 0) ? -d : d;
                if (ad > maxd) {
                    maxd = ad;
                }
            }
            if (p[3] != 255) {
                maxd = 999;
            }
        }
    }
    char detail[160];
    snprintf(detail, sizeof(detail), "%dx%d maxdiff=%d（对照 double 公式）", w, h, maxd);
    Check(maxd <= 2, name, detail);
}

/** 平滑内容（每 16 像素一个色块）做往返，避开 4:2:0 的固有损失 */
void CheckRgbaRoundtripSmooth(int32_t w, int32_t h, const std::string &name)
{
    std::vector<uint8_t> src(static_cast<size_t>(w) * h * 4, 0);
    for (int32_t j = 0; j < h; j++) {
        for (int32_t i = 0; i < w; i++) {
            uint8_t *p = src.data() + (static_cast<size_t>(j) * w + i) * 4;
            const int32_t bx = (i / 16) * 16;
            const int32_t by = (j / 16) * 16;
            p[0] = static_cast<uint8_t>(bx * 255 / (w > 1 ? w - 1 : 1));
            p[1] = static_cast<uint8_t>(by * 255 / (h > 1 ? h - 1 : 1));
            p[2] = static_cast<uint8_t>(128 - (bx * 64) / (w > 1 ? w - 1 : 1));
            p[3] = 255;
        }
    }
    std::vector<uint8_t> i420(piik::I420Size(w, h), 0);
    uint8_t *y = i420.data();
    uint8_t *u = y + static_cast<size_t>(w) * h;
    uint8_t *v = u + static_cast<size_t>(w / 2) * (h / 2);
    piik::RgbaToI420Scaled(src.data(), static_cast<int32_t>(static_cast<size_t>(w) * 4), w, h,
        y, u, v, w, h);
    std::vector<uint8_t> back(static_cast<size_t>(w) * h * 4, 0);
    piik::I420ToRgba(y, u, v, w, h, back.data());

    int32_t maxd = 0;
    bool alphaOk = true;
    for (int32_t j = 0; j < h; j++) {
        for (int32_t i = 0; i < w; i++) {
            const uint8_t *a = src.data() + (static_cast<size_t>(j) * w + i) * 4;
            const uint8_t *b = back.data() + (static_cast<size_t>(j) * w + i) * 4;
            for (int c = 0; c < 3; c++) {
                const int32_t d = static_cast<int32_t>(a[c]) - static_cast<int32_t>(b[c]);
                const int32_t ad = (d < 0) ? -d : d;
                if (ad > maxd) {
                    maxd = ad;
                }
            }
            if (b[3] != 255) {
                alphaOk = false;
            }
        }
    }
    char detail[160];
    snprintf(detail, sizeof(detail), "%dx%d maxdiff=%d alpha=%s", w, h, maxd, alphaOk ? "ok" : "BAD");
    Check(maxd <= 8 && alphaOk, name, detail);
}

void CheckSizes()
{
    const size_t y = static_cast<size_t>(1920) * 1280;
    const size_t c = static_cast<size_t>(960) * 640;
    char detail[160];
    snprintf(detail, sizeof(detail), "Y=%zu U=V=%zu total=%zu", y, c, y + c * 2);
    Check(piik::I420Size(1920, 1280) == 3686400 && y == 2457600 && c == 614400,
        "L0-2 1920x1280 I420 尺寸断言", detail);
    snprintf(detail, sizeof(detail), "1560x1040=%zu", piik::I420Size(1560, 1040));
    Check(piik::I420Size(1560, 1040) == 2433600, "L0-2 1560x1040 I420 尺寸断言", detail);
}

void CheckParams()
{
    std::vector<uint8_t> rgba(64, 0);
    std::vector<uint8_t> out(piik::I420Size(8, 8), 0);
    uint8_t *y = out.data();
    uint8_t *u = y + 64;
    uint8_t *v = u + 16;
    Check(piik::RgbaToI420Scaled(nullptr, 32, 8, 8, y, u, v, 8, 8) == -1,
        "参数：src=null 返回 -1", "");
    Check(piik::RgbaToI420Scaled(rgba.data(), 32, 8, 8, y, u, v, 8, 7) == -1,
        "参数：奇数高返回 -1（I420 硬要求）", "");
    Check(piik::RgbaToI420Scaled(rgba.data(), 16, 8, 8, y, u, v, 8, 8) == -1,
        "参数：stride 小于一行返回 -1", "");
    int32_t w = 5000;
    int32_t h = 5000;
    piik::SanitizeOutputSize(3120, 2080, w, h);
    char detail[64];
    snprintf(detail, sizeof(detail), "%dx%d", w, h);
    Check(w == 3120 && h == 2080, "Sanitize：超过采集尺寸时钳到采集尺寸", detail);
}

} // namespace

int main()
{
    printf("=== Piik 缩放内核单测 ===\n");
    CheckSizes();
    CheckParams();
    Case(3120, 2080, 1920, 1280, "L0-3 3120x2080 → 1920x1280（通用面积平均）");
    Case(3120, 2080, 1560, 1040, "L0-3 3120x2080 → 1560x1040（2x 盒式快路）");
    Case(3120, 2080, 3120, 2080, "L0-3 3120x2080 → 同尺寸（直通）");
    Case(2560, 1600, 1920, 1200, "L0-3 2560x1600 → 1920x1200（非整数比）");
    Case(1280, 720, 854, 480, "L0-3 1280x720 → 854x480（降档路径）");
    CheckI420ToRgbaFixedPoint(64, 48, "I420→RGBA 定点 vs double 参考 64x48");
    CheckI420ToRgbaFixedPoint(1560, 1040, "I420→RGBA 定点 vs double 参考 1560x1040");
    CheckRgbaRoundtripSmooth(320, 240, "I420→RGBA 平滑往返 320x240");
    printf("=== %s（失败 %d 项）===\n", g_fail == 0 ? "全部通过" : "存在失败", g_fail);
    return g_fail == 0 ? 0 : 1;
}
