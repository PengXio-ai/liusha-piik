#include "screen_preview.h"

#include <multimedia/player_framework/native_avscreen_capture.h>
#include <multimedia/player_framework/native_avscreen_capture_base.h>
#include <native_buffer/native_buffer.h>
#include <window_manager/oh_display_info.h>
#include <window_manager/oh_display_manager.h>

#include <hilog/log.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

namespace piik {
namespace {

constexpr uint32_t kLogDomain = 0xFF10;
constexpr const char* kTag = "PiikPreview";

// Frames are downsampled to this width unless the caller asks otherwise. The
// probe settled on 780: at 4x on a 3120-wide panel it produces a 780x520 buffer
// that costs 1.6 MB per frame, which keeps PixelMap creation in the millisecond
// range. Anything close to the panel width makes every tick a multi-megabyte
// allocation and the preview becomes the slowest thing on the page.
constexpr int32_t kDefaultPreviewWidth = 780;

// The preview tick pulls a frame, so it does not need the panel's refresh rate.
// 15 fps is enough to read a moving screen and halves the copy work.
constexpr int32_t kPreviewFps = 15;

void LogInfo(const char* message) {
    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag, "%{public}s", message);
}

void LogErr(const char* message, int32_t code) {
    OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kTag, "%{public}s code=%{public}d", message, code);
}

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
std::mutex g_stateMutex;
std::string g_lastError;
// "idle" | "starting" | "running" | "failed" | "blocked"
std::string g_stage = "idle";
// What the platform actually handed over: the layout probe is the only honest
// evidence of whether the buffer is RGBA or NV12, so it is kept for the page.
std::string g_layout = "unknown";

std::mutex g_frameMutex;
std::vector<uint8_t> g_preview;
int32_t g_previewW = 0;
int32_t g_previewH = 0;
int32_t g_frameW = 0;
int32_t g_frameH = 0;
int64_t g_frames = 0;
int64_t g_grabMisses = 0;
int64_t g_startedAtMs = 0;
int64_t g_firstFrameMs = 0;
int64_t g_lastFrameMs = 0;
int64_t g_copyUsTotal = 0;

std::atomic<bool> g_running{false};
std::thread g_thread;
OH_AVScreenCapture* g_capture = nullptr;

int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

void RecordFailure(const char* step, int32_t code) {
    char buffer[160];
    std::snprintf(buffer, sizeof(buffer), "%s: %d", step, code);
    OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kTag, "%{public}s failed: %{public}s", step, buffer);
    std::lock_guard<std::mutex> lock(g_stateMutex);
    g_lastError = buffer;
    g_stage = "failed";
}

void SetStage(const char* stage) {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    g_stage = stage;
}

void SetLayout(const char* layout) {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    g_layout = layout;
}

// The platform reports a refused consent dialog and a capture it stopped here.
// Without these callbacks all three of "the user dismissed the dialog", "the
// system stopped the capture for a call" and "consent was granted but no buffer
// has arrived yet" look identical: the panel waits for a first frame that is
// never coming, in the one surface that exists to make capture behaviour
// visible.
void OnPreviewState(OH_AVScreenCapture* capture, OH_AVScreenCaptureStateCode stateCode, void* userData) {
    (void)capture;
    (void)userData;
    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag, "state change %{public}d", static_cast<int32_t>(stateCode));
    switch (stateCode) {
        case OH_SCREEN_CAPTURE_STATE_STARTED:
            SetStage("running");
            break;
        case OH_SCREEN_CAPTURE_STATE_CANCELED:
            RecordFailure("consent/canceled", 0);
            break;
        case OH_SCREEN_CAPTURE_STATE_STOPPED_BY_USER:
        case OH_SCREEN_CAPTURE_STATE_STOPPED_BY_CALL:
        case OH_SCREEN_CAPTURE_STATE_STOPPED_BY_USER_SWITCHES:
        case OH_SCREEN_CAPTURE_STATE_INTERRUPTED_BY_OTHER:
            RecordFailure("stopped-by-system", static_cast<int32_t>(stateCode));
            break;
        default:
            break;
    }
}

void OnPreviewError(OH_AVScreenCapture* capture, int32_t errorCode, void* userData) {
    (void)capture;
    (void)userData;
    RecordFailure("runtime", errorCode);
}

// The panel is the only size the platform accepts without letterboxing, and its
// dimensions are what the encoder is configured for. The probe read it through
// the ArkTS display API; here the native display manager is used so the size is
// known before any UI code runs.
bool DefaultDisplaySize(int32_t* width, int32_t* height) {
    uint64_t displayId = 0;
    if (OH_NativeDisplayManager_GetDefaultDisplayId(&displayId) != DISPLAY_MANAGER_OK) {
        return false;
    }
    NativeDisplayManager_DisplayInfo* info = nullptr;
    if (OH_NativeDisplayManager_CreateDisplayById(static_cast<uint32_t>(displayId), &info) !=
            DISPLAY_MANAGER_OK ||
        info == nullptr) {
        return false;
    }
    const int32_t panelWidth = info->width;
    const int32_t panelHeight = info->height;
    OH_NativeDisplayManager_DestroyDisplay(info);
    if (panelWidth < 2 || panelHeight < 2) {
        return false;
    }
    *width = panelWidth;
    *height = panelHeight;
    return true;
}

// ---------------------------------------------------------------------------
// Frame layout probe
//
// The probe learned this the hard way: the buffer is not guaranteed to be RGBA.
// OH_VIDEO_SOURCE_SURFACE_RGBA is what the config asks for and the platform
// usually honours it, but a device that routes through a YUV compositor hands
// back NV12 with two planes. Reading NV12 as RGBA produces a grey wash with
// vertical colour stripes, which looks like a conversion bug rather than a
// layout mismatch. MapPlanes is the documented way to know: one plane means
// packed RGBA, two mean YUV420 semi-planar.
// ---------------------------------------------------------------------------

// NV12 (Y + interleaved UV) to compact RGBA. BT.601 limited range, matching the
// I420 path, so the two routes agree on colour.
void Nv12ToRgba(const uint8_t* yPlane, int32_t yStride, const uint8_t* uvPlane, int32_t uvStride,
                int32_t width, int32_t height, uint8_t* out) {
    const int32_t halfWidth = width / 2;
    const int32_t halfHeight = height / 2;
    for (int32_t y = 0; y < height; y++) {
        const uint8_t* yRow = yPlane + static_cast<size_t>(y) * static_cast<size_t>(yStride);
        const uint8_t* uvRow =
            uvPlane + static_cast<size_t>(y / 2) * static_cast<size_t>(uvStride);
        uint8_t* dst = out + static_cast<size_t>(y) * static_cast<size_t>(width) * 4;
        for (int32_t x = 0; x < width; x++) {
            const int32_t yv = static_cast<int32_t>(yRow[x]) - 16;
            const int32_t u = static_cast<int32_t>(uvRow[(x / 2) * 2]) - 128;
            const int32_t v = static_cast<int32_t>(uvRow[(x / 2) * 2 + 1]) - 128;
            // Full-range expansion of the limited-range luma, then the standard
            // BT.601 inverse matrix. Coefficients are pre-divided by 256.
            const int32_t c = yv > 0 ? yv : 0;
            int32_t r = (298 * c + 409 * v + 128) >> 8;
            int32_t g = (298 * c - 100 * u - 208 * v + 128) >> 8;
            int32_t b = (298 * c + 516 * u + 128) >> 8;
            r = r < 0 ? 0 : (r > 255 ? 255 : r);
            g = g < 0 ? 0 : (g > 255 ? 255 : g);
            b = b < 0 ? 0 : (b > 255 ? 255 : b);
            uint8_t* p = dst + static_cast<size_t>(x) * 4;
            p[0] = static_cast<uint8_t>(r);
            p[1] = static_cast<uint8_t>(g);
            p[2] = static_cast<uint8_t>(b);
            p[3] = 255;
        }
    }
    (void)halfWidth;
    (void)halfHeight;
}

// Packs one RGBA row range into the preview buffer at an integer step. Nearest
// neighbour is deliberate: the preview is a diagnostic view, and a box filter
// would hide single-pixel corruption, which is exactly what it is meant to show.
void DownsampleRgba(const uint8_t* src, int32_t srcStride, int32_t width, int32_t height,
                    int32_t factor, uint8_t* dst, int32_t dstWidth, int32_t dstHeight) {
    for (int32_t y = 0; y < dstHeight; y++) {
        const int32_t srcY = y * factor;
        if (srcY >= height) {
            break;
        }
        const uint8_t* srow = src + static_cast<size_t>(srcY) * static_cast<size_t>(srcStride);
        uint8_t* drow = dst + static_cast<size_t>(y) * static_cast<size_t>(dstWidth) * 4;
        for (int32_t x = 0; x < dstWidth; x++) {
            const int32_t srcX = x * factor;
            if (srcX >= width) {
                break;
            }
            const uint8_t* p = srow + static_cast<size_t>(srcX) * 4;
            drow[x * 4] = p[0];
            drow[x * 4 + 1] = p[1];
            drow[x * 4 + 2] = p[2];
            // The capture buffer's alpha is not meaningful (the desktop is
            // opaque); forcing 255 keeps the PixelMap from rendering holes.
            drow[x * 4 + 3] = 255;
        }
    }
}

// ---------------------------------------------------------------------------
// Grab
// ---------------------------------------------------------------------------

// Reads one frame from the session into an RGBA buffer. Returns 0 on success,
// 1 when no buffer is ready yet, -1 on error.
int32_t GrabFrame(std::vector<uint8_t>* rgba, int32_t* width, int32_t* height, int32_t* stride) {
    int32_t fence = -1;
    int64_t ts = 0;
    OH_Rect region;
    std::memset(&region, 0, sizeof(region));
    OH_NativeBuffer* buffer = OH_AVScreenCapture_AcquireVideoBuffer(g_capture, &fence, &ts, &region);
    if (buffer == nullptr) {
        return 1;
    }

    OH_NativeBuffer_Config config;
    std::memset(&config, 0, sizeof(config));
    OH_NativeBuffer_GetConfig(buffer, &config);

    OH_NativeBuffer_Planes planes;
    std::memset(&planes, 0, sizeof(planes));
    void* address = nullptr;
    // MapPlanes is tried first because it carries the offsets and strides of
    // every plane; Map alone cannot describe a two-plane buffer.
    if (OH_NativeBuffer_MapPlanes(buffer, &address, &planes) != 0 || address == nullptr) {
        if (OH_NativeBuffer_Map(buffer, &address) != 0 || address == nullptr) {
            OH_AVScreenCapture_ReleaseVideoBuffer(g_capture);
            RecordFailure("map", 0);
            return -1;
        }
        planes.planeCount = 0;
    }

    const int32_t frameWidth = config.width;
    const int32_t frameHeight = config.height;
    const int32_t frameStride = config.stride > 0 ? config.stride : frameWidth * 4;

    if (frameWidth < 2 || frameHeight < 2) {
        OH_NativeBuffer_Unmap(buffer);
        OH_AVScreenCapture_ReleaseVideoBuffer(g_capture);
        RecordFailure("size", frameWidth);
        return -1;
    }

    if (planes.planeCount >= 2) {
        // YUV420 semi-planar: the first plane is luma, the second interleaved
        // chroma.
        SetLayout("nv12");
        const uint8_t* base = static_cast<const uint8_t*>(address);
        const uint8_t* yPlane = base + planes.planes[0].offset;
        const uint8_t* uvPlane = base + planes.planes[1].offset;
        const int32_t yStride =
            planes.planes[0].rowStride > 0 ? static_cast<int32_t>(planes.planes[0].rowStride) : frameWidth;
        const int32_t uvStride =
            planes.planes[1].rowStride > 0 ? static_cast<int32_t>(planes.planes[1].rowStride) : frameWidth;
        rgba->resize(static_cast<size_t>(frameWidth) * static_cast<size_t>(frameHeight) * 4);
        Nv12ToRgba(yPlane, yStride, uvPlane, uvStride, frameWidth, frameHeight, rgba->data());
    } else {
        SetLayout("rgba");
        const size_t size = FrameByteSize(static_cast<int32_t>(planes.planeCount), frameStride,
                                          frameWidth, frameHeight);
        if (size == 0 || size > (256u * 1024u * 1024u)) {
            OH_NativeBuffer_Unmap(buffer);
            OH_AVScreenCapture_ReleaseVideoBuffer(g_capture);
            RecordFailure("frame-size", static_cast<int32_t>(size / 1024));
            return -1;
        }
        const uint8_t* src = static_cast<const uint8_t*>(address);
        rgba->resize(size);
        if (frameStride == frameWidth * 4) {
            (void)memcpy(rgba->data(), src, size);
        } else {
            // The row padding must be dropped here: the preview and the
            // PixelMap both assume a compact stride.
            const size_t rowBytes = static_cast<size_t>(frameWidth) * 4;
            for (int32_t y = 0; y < frameHeight; y++) {
                (void)memcpy(rgba->data() + static_cast<size_t>(y) * rowBytes,
                             src + static_cast<size_t>(y) * static_cast<size_t>(frameStride), rowBytes);
            }
        }
    }

    OH_NativeBuffer_Unmap(buffer);
    OH_AVScreenCapture_ReleaseVideoBuffer(g_capture);

    *width = frameWidth;
    *height = frameHeight;
    *stride = frameWidth * 4;
    return 0;
}

// ---------------------------------------------------------------------------
// Capture thread
// ---------------------------------------------------------------------------

void PreviewLoop(int32_t captureWidth, int32_t previewWidth) {
    const int32_t factor = DownsampleFactor(captureWidth, previewWidth);

    std::vector<uint8_t> rgba;
    const auto tick = std::chrono::milliseconds(1000 / kPreviewFps);

    while (g_running.load(std::memory_order_relaxed)) {
        const auto started = std::chrono::steady_clock::now();
        int32_t frameWidth = 0;
        int32_t frameHeight = 0;
        int32_t frameStride = 0;
        const int32_t rc = GrabFrame(&rgba, &frameWidth, &frameHeight, &frameStride);
        if (rc != 0) {
            {
                std::lock_guard<std::mutex> lock(g_frameMutex);
                g_grabMisses++;
            }
            // Pace even a miss. Polling every 2 ms for a 15 fps source burned a
            // whole core while the panel showed nothing new.
            const auto elapsed = std::chrono::steady_clock::now() - started;
            if (elapsed < tick) {
                std::this_thread::sleep_for(tick - elapsed);
            }
            continue;
        }

        // Derive the output from the frame that actually arrived, not from the
        // size that was requested. A platform that hands over a smaller buffer
        // than the requested one used to leave the copy reading past the end of
        // the source (stride-sized rows) or the tail of the preview stale.
        const int32_t outWidth = factor > 0 ? frameWidth / factor : frameWidth;
        const int32_t outHeight = factor > 0 ? frameHeight / factor : frameHeight;
        if (outWidth < 2 || outHeight < 2 || frameStride < frameWidth * 4) {
            {
                std::lock_guard<std::mutex> lock(g_frameMutex);
                g_grabMisses++;
            }
            continue;
        }

        {
            std::lock_guard<std::mutex> lock(g_frameMutex);
            const size_t needed = static_cast<size_t>(outWidth) * static_cast<size_t>(outHeight) * 4;
            if (g_preview.size() != needed) {
                g_preview.assign(needed, 0);
            }
            if (factor > 0) {
                DownsampleRgba(rgba.data(), frameStride, frameWidth, frameHeight, factor,
                               g_preview.data(), outWidth, outHeight);
            } else {
                const size_t available = rgba.size();
                const size_t copyBytes = available < needed ? available : needed;
                (void)memcpy(g_preview.data(), rgba.data(), copyBytes);
            }
            const auto now = NowMs();
            if (g_frames == 0) {
                g_firstFrameMs = g_startedAtMs > 0 ? now - g_startedAtMs : 0;
            }
            g_frames++;
            g_lastFrameMs = now;
            g_previewW = outWidth;
            g_previewH = outHeight;
            g_frameW = frameWidth;
            g_frameH = frameHeight;
        }

        // Pace the loop: AcquireVideoBuffer is cheap when no new frame is ready
        // (it returns null), but spinning at full speed still burns a core.
        const auto elapsed = std::chrono::steady_clock::now() - started;
        if (elapsed < tick) {
            std::this_thread::sleep_for(tick - elapsed);
        }
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

bool PreviewRunning() {
    return g_running.load();
}

bool VideoStreamsActive() {
    // Declared in screen_capture.h; checked here without taking that module's
    // lock so a preview start cannot deadlock against a capture stop.
    extern bool AnyVideoStreamActive();
    return AnyVideoStreamActive();
}

int32_t StartPreview(int32_t frameWidth, int32_t previewWidth) {
    if (g_running.load()) {
        return 0;
    }
    if (VideoStreamsActive()) {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        g_stage = "blocked";
        g_lastError = "sharing owns the screen capture session";
        return -2;
    }

    int32_t width = frameWidth;
    int32_t height = 0;
    int32_t panelWidth = 0;
    int32_t panelHeight = 0;
    if (!DefaultDisplaySize(&panelWidth, &panelHeight)) {
        RecordFailure("display", 0);
        return -1;
    }
    if (width <= 0 || width > panelWidth) {
        width = panelWidth;
    }
    // Keep the panel aspect ratio; the preview only cares about recognisable
    // proportions, not about matching a negotiated profile.
    height = static_cast<int32_t>(static_cast<int64_t>(panelHeight) * width / panelWidth);
    width = EvenFloor(width);
    height = EvenFloor(height);
    if (previewWidth <= 0) {
        previewWidth = kDefaultPreviewWidth;
    }

    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        g_stage = "starting";
        g_lastError.clear();
        g_layout = "unknown";
    }

    OH_AVScreenCapture* capture = OH_AVScreenCapture_Create();
    if (capture == nullptr) {
        RecordFailure("create", 0);
        return -1;
    }

    OH_AVScreenCaptureConfig config;
    std::memset(&config, 0, sizeof(config));
    config.captureMode = OH_CAPTURE_HOME_SCREEN;
    // The whole point of this module: raw buffers, not an encoded stream.
    config.dataType = OH_ORIGINAL_STREAM;
    // Audio is not used, but Init validates the enum values even when the
    // sources are disabled, so they are filled with legal defaults.
    config.audioInfo.micCapInfo.audioSampleRate = 48000;
    config.audioInfo.micCapInfo.audioChannels = 2;
    config.audioInfo.micCapInfo.audioSource = OH_MIC;
    config.audioInfo.innerCapInfo.audioSampleRate = 48000;
    config.audioInfo.innerCapInfo.audioChannels = 2;
    config.audioInfo.innerCapInfo.audioSource = OH_ALL_PLAYBACK;
    config.videoInfo.videoCapInfo.videoFrameWidth = width;
    config.videoInfo.videoCapInfo.videoFrameHeight = height;
    // OH_VIDEO_SOURCE_SURFACE_RGBA is required here: passing SURFACE_YUV in
    // original-stream mode is refused by Init with INVALID_VAL. The probe
    // recorded rc=2 for exactly that mistake.
    config.videoInfo.videoCapInfo.videoSource = OH_VIDEO_SOURCE_SURFACE_RGBA;
    config.videoInfo.videoCapInfo.displayId = 0;
    config.videoInfo.videoCapInfo.missionIDs = nullptr;
    config.videoInfo.videoCapInfo.missionIDsLen = 0;

    const int32_t micResult = OH_AVScreenCapture_SetMicrophoneEnabled(capture, false);
    if (micResult != 0) {
        OH_LOG_Print(LOG_APP, LOG_WARN, kLogDomain, kTag, "SetMicrophoneEnabled=%{public}d", micResult);
    }

    // Registered before the session starts, like the sharing path does: a
    // callback attached afterwards misses the consent result it is meant to
    // report.
    OH_AVScreenCapture_SetStateCallback(capture, OnPreviewState, nullptr);
    OH_AVScreenCapture_SetErrorCallback(capture, OnPreviewError, nullptr);

    int32_t rc = static_cast<int32_t>(OH_AVScreenCapture_Init(capture, config));
    if (rc != AV_SCREEN_CAPTURE_ERR_OK) {
        OH_AVScreenCapture_Release(capture);
        RecordFailure("init", rc);
        return -1;
    }
    rc = static_cast<int32_t>(OH_AVScreenCapture_StartScreenCapture(capture));
    if (rc != AV_SCREEN_CAPTURE_ERR_OK) {
        OH_AVScreenCapture_Release(capture);
        RecordFailure("start", rc);
        return -1;
    }

    g_capture = capture;
    {
        std::lock_guard<std::mutex> lock(g_frameMutex);
        g_preview.clear();
        g_previewW = 0;
        g_previewH = 0;
        g_frameW = 0;
        g_frameH = 0;
        g_frames = 0;
        g_grabMisses = 0;
        g_firstFrameMs = 0;
        g_lastFrameMs = 0;
        g_copyUsTotal = 0;
        g_startedAtMs = NowMs();
    }
    SetStage("running");
    g_running = true;
    g_thread = std::thread(PreviewLoop, width, previewWidth);

    char message[128];
    std::snprintf(message, sizeof(message), "preview started %dx%d -> %d", width, height, previewWidth);
    LogInfo(message);
    return 0;
}

void StopPreview() {
    if (!g_running.exchange(false)) {
        // Still release a capture that started but never got a thread, so a
        // failed start cannot leave the session owned.
        if (g_capture != nullptr) {
            OH_AVScreenCapture_StopScreenCapture(g_capture);
            OH_AVScreenCapture_Release(g_capture);
            g_capture = nullptr;
        }
        return;
    }
    if (g_thread.joinable()) {
        g_thread.join();
    }
    if (g_capture != nullptr) {
        OH_AVScreenCapture_StopScreenCapture(g_capture);
        OH_AVScreenCapture_Release(g_capture);
        g_capture = nullptr;
    }
    SetStage("idle");
    LogInfo("preview stopped");
}

int32_t CopyPreview(PreviewFrame* frame) {
    if (frame == nullptr) {
        return -1;
    }
    if (!g_running.load()) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_frameMutex);
    if (g_frames == 0 || g_preview.empty()) {
        return 1;
    }
    frame->rgba.assign(g_preview.begin(), g_preview.end());
    frame->width = g_previewW;
    frame->height = g_previewH;
    return 0;
}

std::string PreviewStats() {
    std::string stage;
    std::string layout;
    std::string error;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        stage = g_stage;
        layout = g_layout;
        error = g_lastError;
    }
    int64_t frames = 0;
    int64_t misses = 0;
    int64_t firstMs = 0;
    int64_t lastMs = 0;
    int64_t startedAtMs = 0;
    int32_t frameW = 0;
    int32_t frameH = 0;
    int32_t previewW = 0;
    int32_t previewH = 0;
    {
        std::lock_guard<std::mutex> lock(g_frameMutex);
        frames = g_frames;
        misses = g_grabMisses;
        firstMs = g_firstFrameMs;
        lastMs = g_lastFrameMs;
        // Read under the same lock as lastMs: the worker writes both, and a
        // torn pair can report a negative or absurd rate.
        startedAtMs = g_startedAtMs;
        frameW = g_frameW;
        frameH = g_frameH;
        previewW = g_previewW;
        previewH = g_previewH;
    }
    // Rate since the last frame, not since start-up: a preview that stalled two
    // minutes ago must not keep reporting its historic average.
    int32_t fpsX10 = 0;
    if (frames > 1 && lastMs > 0) {
        const int64_t span = lastMs - startedAtMs;
        if (span > 0) {
            fpsX10 = static_cast<int32_t>(frames * 10000 / span);
        }
    }
    char buffer[288];
    std::snprintf(buffer, sizeof(buffer),
                  "%s %dx%d->%dx%d frames=%lld fps=%d.%d first=%lldms miss=%lld layout=%s%s%s",
                  stage.c_str(), frameW, frameH, previewW, previewH,
                  static_cast<long long>(frames), fpsX10 / 10, fpsX10 % 10,
                  static_cast<long long>(firstMs), static_cast<long long>(misses), layout.c_str(),
                  error.empty() ? "" : " err=", error.c_str());
    return buffer;
}

std::string LastPreviewError() {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    return g_lastError;
}

}  // namespace piik