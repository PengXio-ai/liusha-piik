#include "video_encoder.h"

#include <multimedia/player_framework/native_avbuffer.h>
#include <multimedia/player_framework/native_avcodec_base.h>
#include <multimedia/player_framework/native_avcodec_videoencoder.h>
#include <multimedia/player_framework/native_avformat.h>

#include <hilog/log.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <cstring>
#include <mutex>
#include <vector>

#include "screen_preview.h"

namespace piik {
namespace {

constexpr uint32_t kLogDomain = 0xFF13;
constexpr const char* kTag = "PiikEncoder";

// The encoder is a single instance owned by the one live capture session. The
// platform allows one useful recorder per process, and the preview takes the
// same slot, so a second encoder would never have frames to encode.
std::mutex g_mutex;
OH_AVCodec* g_codec = nullptr;
EncoderSink g_sink;
std::atomic<bool> g_running{false};
std::atomic<int64_t> g_frames{0};
std::atomic<bool> g_firstOutput{false};
std::atomic<bool> g_firstNeed{false};
// Reason of the last failure, published as a one-word stage so a caller can name
// the step instead of showing a bare code.
std::mutex g_stageMutex;
char g_stage[48] = "idle";
int32_t g_width = 0;
int32_t g_height = 0;

// Serialises every call that touches the codec *handle* against creation and
// destruction.
//
// g_mutex cannot do this job: it guards the lifecycle bookkeeping and is held
// across the whole of EncoderStart, which is fine for a caller that can wait and
// wrong for a control hint arriving on the runtime's thread — a hint that parks
// there for the length of a codec creation is a stalled UI. The rule is one
// direction only, g_mutex then g_apiMutex, and never the reverse: a hint takes
// g_apiMutex on its own with try_to_lock and drops itself when it cannot have
// it, so it can never be the one holding a lock a stop is waiting for.
std::mutex g_apiMutex;

// The rate-control target currently in force, and how often it moved.
std::atomic<int64_t> g_bitrateInForce{0};
std::atomic<int64_t> g_bitrateApplies{0};
std::atomic<int64_t> g_bitrateRejects{0};
std::atomic<int64_t> g_keyRequests{0};
std::atomic<int64_t> g_keyGranted{0};
std::atomic<int64_t> g_keySuppressed{0};
std::atomic<int64_t> g_lastKeyMs{0};
// The target the room has most recently asked for, held until a frame is about
// to be encoded. 0 means "nothing pending".
std::atomic<int64_t> g_bitratePending{0};

// Bounds of a live retune.
//
// The floor is the room's own minimum, not this module's idea of a legible
// picture, and that is deliberate: the whole point of honouring a rate hint is
// to drain the queue that has built up in front of the link, and clamping back
// up to a "reasonable" bitrate puts that queue straight back. Below the floor
// the picture is unreadable either way, so the floor sits where the information
// stops, not where it starts looking good.
constexpr int64_t kMinControlBitrate = 1000000;
// The room may not ask for more than the encoder's own envelope; anything above
// it is the link pretending to be faster than the hardware can be asked to go.
constexpr int64_t kMaxControlBitrate = kMaxEncodeBitrate;

// A change smaller than this is noise in the estimate, not an instruction.
constexpr int64_t kRetunePercent = 10;

// An IDR costs several times a predicted frame, and the room repeats a key-frame
// request until it is satisfied. Two frame intervals at 30 fps is enough to
// satisfy any single request without turning the stream all-intra when a
// recovery loop asks on every frame.
constexpr int64_t kKeyFrameIntervalMs = 150;

int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// The geometry the encoder's own input buffers use, read once from
// OH_VideoEncoder_GetInputDescription.
//
// This is not `g_width`/`g_height`. A hardware encoder pads every row to a
// multiple of its own alignment, so the buffer holds `stride` bytes per row for
// `width` pixels of picture, and `sliceHeight` rows for `height` rows of
// picture. Writing a compact frame into it row after row by `g_width` makes
// every row start a little further left than the codec expects, and the shift
// grows down the frame: the picture shears into diagonal sand, which decodes as
// horizontal bands of noise. A 1920-wide frame hid this because 1920 is already
// a multiple of the alignment; an 812-wide window is not, and it tore on the
// first frame.
int32_t g_inputStride = 0;
int32_t g_inputSliceHeight = 0;
// A flag rather than std::once_flag: this has to be re-armed when the encoder is
// recreated with a different picture size, and once_flag cannot be reset.
std::atomic<bool> g_inputGeometryLearned{false};

// Reads the input geometry. Zero (or an unusable answer) means "assume compact",
// which is what the code did before and is correct when the codec is not
// padding.
void LearnInputGeometry(OH_AVCodec* codec) {
    if (g_inputGeometryLearned.exchange(true)) {
        return;
    }
    OH_AVFormat* description = OH_VideoEncoder_GetInputDescription(codec);
    if (description == nullptr) {
        return;
    }
    int32_t stride = 0;
    int32_t sliceHeight = 0;
    if (!OH_AVFormat_GetIntValue(description, OH_MD_KEY_VIDEO_STRIDE, &stride) || stride <= 0) {
        stride = 0;
    }
    if (!OH_AVFormat_GetIntValue(description, OH_MD_KEY_VIDEO_SLICE_HEIGHT, &sliceHeight) || sliceHeight <= 0) {
        sliceHeight = 0;
    }
    OH_AVFormat_Destroy(description);
    // Never narrower than the picture: a codec that answers a stride below the
    // width would make the row copies overflow every line.
    if (stride > 0 && stride < g_width) {
        stride = 0;
    }
    if (sliceHeight > 0 && sliceHeight < g_height) {
        sliceHeight = 0;
    }
    g_inputStride = stride;
    g_inputSliceHeight = sliceHeight;
    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag,
                 "input geometry stride=%{public}d slice=%{public}d encode=%{public}dx%{public}d", stride,
                 sliceHeight, g_width, g_height);
}

// Copies a compact NV12 frame into an encoder input buffer, honouring the row
// and column padding the codec asked for.
void CopyIntoInput(uint8_t* dst, const uint8_t* src, int32_t width, int32_t height, int32_t stride,
                   int32_t sliceHeight) {
    const bool padded = stride != width || sliceHeight != height;
    if (!padded) {
        std::memcpy(dst, src, static_cast<size_t>(width) * static_cast<size_t>(height) * 3 / 2);
        return;
    }
    // Luma: one row of picture per row of buffer, `stride` bytes apart.
    for (int32_t row = 0; row < height; row++) {
        std::memcpy(dst + static_cast<size_t>(row) * static_cast<size_t>(stride),
                    src + static_cast<size_t>(row) * static_cast<size_t>(width), static_cast<size_t>(width));
    }
    // Chroma follows the luma plane after the full slice, not after `height`
    // rows: the padding rows belong to luma and the chroma plane starts below
    // them.
    uint8_t* dstUv = dst + static_cast<size_t>(sliceHeight) * static_cast<size_t>(stride);
    const uint8_t* srcUv = src + static_cast<size_t>(width) * static_cast<size_t>(height);
    for (int32_t row = 0; row < height / 2; row++) {
        std::memcpy(dstUv + static_cast<size_t>(row) * static_cast<size_t>(stride),
                    srcUv + static_cast<size_t>(row) * static_cast<size_t>(width), static_cast<size_t>(width));
    }
}

// The number of bytes the input buffer needs for one frame.
size_t InputFrameSize() {
    const int32_t stride = g_inputStride > 0 ? g_inputStride : g_width;
    const int32_t sliceHeight = g_inputSliceHeight > 0 ? g_inputSliceHeight : g_height;
    return static_cast<size_t>(stride) * static_cast<size_t>(sliceHeight) * 3 / 2;
}
// Where the captured content sits inside the encoded frame, last time a frame
// was pushed. Only used to notice a change worth logging.
EncodeFit g_lastFit;
// When the placement line was last written, so a window drag cannot turn into a
// log flood at the exact moment smoothness is being judged.
int64_t g_lastFitLoggedMs = 0;
// The recorder's buffer size, which the region is expressed in. Kept here so the
// push functions do not need it on every call.
int32_t g_bufferWidth = 0;
int32_t g_bufferHeight = 0;

// Profile-level-id read out of the SPS the encoder emitted, in the "420034"
// spelling SDP uses. The bridge needs it before the first picture leaves, and
// guessing it (a hard-coded "42e01f" = level 3.1) makes every receiving decoder
// configure for 720p30 while being handed 3120x1754 frames.
std::mutex g_spsMutex;
char g_profileLevelId[8] = "";
std::atomic<int64_t> g_keyFrames{0};
std::atomic<int32_t> g_keyLogged{0};

// Reads profile_idc/constraint flags/level_idc from the first SPS NAL in an
// Annex-B buffer. Everything the caller forwards is Annex-B, so start codes are
// the only framing this needs to understand.
void CaptureSpsProfile(const uint8_t* data, int32_t size) {
    if (data == nullptr || size < 8) {
        return;
    }
    for (int32_t i = 0; i + 4 < size; ++i) {
        if (!(data[i] == 0 && data[i + 1] == 0 && (data[i + 2] == 1 || (data[i + 2] == 0 && data[i + 3] == 1)))) {
            continue;
        }
        const int32_t header = data[i + 2] == 1 ? i + 3 : i + 4;
        if (header + 3 >= size) {
            return;
        }
        if ((data[header] & 0x1f) != 7) {
            continue;
        }
        char value[8];
        (void)snprintf(value, sizeof(value), "%02x%02x%02x", data[header + 1], data[header + 2], data[header + 3]);
        // Constrained Baseline is what mediaedge advertises; the baseline flag
        // bits are normalised to 0xe0 there, so report the same spelling rather
        // than the encoder's literal flags. The level is left exactly as coded.
        if (data[header + 1] == 0x42) {
            (void)snprintf(value, sizeof(value), "42e0%02x", data[header + 3]);
        }
        {
            std::lock_guard<std::mutex> lock(g_spsMutex);
            (void)snprintf(g_profileLevelId, sizeof(g_profileLevelId), "%s", value);
        }
        OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag,
                     "sps profile=%{public}d level=%{public}d id=%{public}s", static_cast<int32_t>(data[header + 1]),
                     static_cast<int32_t>(data[header + 3]), value);
        return;
    }
}

int32_t FirstNalType(const uint8_t* data, int32_t size) {
    if (data == nullptr || size < 5) {
        return -1;
    }
    for (int32_t i = 0; i + 3 < size; ++i) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            return data[i + 3] & 0x1f;
        }
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0 && data[i + 3] == 1) {
            return i + 4 < size ? (data[i + 4] & 0x1f) : -1;
        }
    }
    return -1;
}

// Walks every NAL in an Annex-B access unit. The sync flag this encoder sets on
// its output buffers is not a reliable "this is an IDR" signal — it reports true
// for units whose first NAL is a plain slice — so the bitstream is asked
// directly. A key frame is an access unit that contains an IDR slice (type 5).
bool HasIdrNal(const uint8_t* data, int32_t size) {
    if (data == nullptr || size < 5) {
        return false;
    }
    int32_t i = 0;
    while (i + 3 < size) {
        if (!(data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1)) {
            ++i;
            continue;
        }
        const int32_t header = i + 3;
        if (header >= size) {
            return false;
        }
        if ((data[header] & 0x1f) == 5) {
            return true;
        }
        i = header + 1;
    }
    return false;
}

void SetStage(const char* stage, int32_t code = 0) {
    std::lock_guard<std::mutex> lock(g_stageMutex);
    if (code != 0) {
        (void)snprintf(g_stage, sizeof(g_stage), "%s(%d)", stage, code);
    } else {
        (void)snprintf(g_stage, sizeof(g_stage), "%s", stage);
    }
}

void OnEncoderError(OH_AVCodec* codec, int32_t errorCode, void* userData) {
    (void)codec;
    (void)userData;
    // A codec error is terminal for this encoder; the pump notices the stage and
    // stops pulling frames, so a broken encoder cannot keep the recorder busy.
    OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kTag, "codec error=%{public}d", errorCode);
    SetStage("codec-error", errorCode);
    g_running.store(false);
}

void OnEncoderStreamChanged(OH_AVCodec* codec, OH_AVFormat* format, void* userData) {
    (void)codec;
    (void)userData;
    int32_t width = 0;
    int32_t height = 0;
    if (format != nullptr) {
        OH_AVFormat_GetIntValue(format, OH_MD_KEY_WIDTH, &width);
        OH_AVFormat_GetIntValue(format, OH_MD_KEY_HEIGHT, &height);
    }
    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag, "stream changed %{public}dx%{public}d", width, height);
}

// Frames are handed to the encoder from its own input callback. The two models
// cannot be mixed: a registered onNeedInputBuffer callback means the encoder
// owns the free-buffer bookkeeping, and an explicit QueryInputBuffer in that
// mode answers "nothing free" forever. That is exactly what happened with the
// previous pull form — every frame was refused (pushed=0 refused=N) while the
// encoder itself reported a healthy "running" stage, so the share had a live
// preview slot and not a single access unit.
//
// Storing the converted frame instead of pushing it also throttles the pump for
// free: the encoder asks when it can take one, at most two are kept, and the
// oldest is dropped under load rather than growing an unbounded queue.
struct PendingFrame {
    std::vector<uint8_t> nv12;
    int64_t ptsUs = 0;
};

// At most this many converted frames wait for the codec.
//
// One, not two. The queue is a latency buffer, and every frame in it is a frame
// the viewer has not seen yet: at 30 fps a depth of two is up to 66 ms of delay
// added to a path whose whole budget is a few hundred. The codec asks for a
// buffer at least as often as the capture produces one, and OnEncoderNeedInput
// waits for the next frame instead of pushing a stale one, so a depth of one
// costs nothing but always hands over the freshest picture.
constexpr size_t kQueueDepth = 1;

std::mutex g_queueMutex;
std::condition_variable g_queueCv;
std::deque<PendingFrame> g_queue;
// The last frame actually handed to the codec. Kept so an input callback that
// arrives with an empty queue can still push *something*: see OnEncoderNeedInput.
std::vector<uint8_t> g_lastNv12;
int64_t g_lastPts = 0;
// One frame period, used to keep submitted timestamps strictly increasing. The
// recorder repeats a timestamp when a source switch lands on the same tick, and
// the bridge rejects the whole unit for it.
//
// Atomic because the capture pump reads it to pace itself against the planned
// frame rate, and that read happens on a different thread from the
// EncoderStart() that writes it. A plain int64_t would be a data race, and the
// failure mode is a pace derived from a half-written value — a stream that
// either runs at 2 fps or floods the encoder depending on which half landed.
std::atomic<int64_t> g_frameUs{33333};
std::vector<uint8_t> g_black;

// Converted frames are reused instead of allocated.
//
// A full NV12 picture is 2.3 MB at 1200p and the pump produces thirty of them a
// second. Allocating and freeing that much per frame means a fresh mmap, thirty
// page-fault storms a second, on the same thread that has to hand the picture to
// the codec before the next one arrives — and a frame that misses that window is
// a frame the viewer sees late. Four slots cover every coexistence there is: one
// frame queued, one being converted, one held as the repeat source, one spare.
constexpr size_t kPoolLimit = 4;
std::mutex g_poolMutex;
std::vector<std::vector<uint8_t>> g_pool;

// Returns a buffer with no size and at least `bytes` of capacity. The contents
// are deliberately left uninitialised: every conversion writes the frame in full
// (the letterbox fill alone touches every byte), so zeroing here would be a
// wasted pass over 2.3 MB per frame.
std::vector<uint8_t> AcquireFrameBuffer(size_t bytes) {
    {
        std::lock_guard<std::mutex> lock(g_poolMutex);
        while (!g_pool.empty()) {
            std::vector<uint8_t> buffer = std::move(g_pool.back());
            g_pool.pop_back();
            if (buffer.capacity() >= bytes) {
                return buffer;
            }
            // A buffer from a previous frame size: it is dropped rather than
            // grown, because growing it would copy the stale picture first.
        }
    }
    std::vector<uint8_t> buffer;
    buffer.reserve(bytes);
    return buffer;
}

void ReleaseFrameBuffer(std::vector<uint8_t>&& buffer) {
    if (buffer.capacity() == 0) {
        return;
    }
    buffer.clear();
    std::lock_guard<std::mutex> lock(g_poolMutex);
    if (g_pool.size() < kPoolLimit) {
        g_pool.push_back(std::move(buffer));
    }
}

void DrainFramePool() {
    std::vector<std::vector<uint8_t>> dropped;
    {
        std::lock_guard<std::mutex> lock(g_poolMutex);
        dropped.swap(g_pool);
    }
    // Released outside the lock so the pool is not held while the memory goes.
    dropped.clear();
}
std::atomic<int64_t> g_outputs{0};
// Bytes of access unit handed out, so the periodic line can say what bitrate the
// encoder is really spending. A blocky picture plus a bitrate at the ceiling is
// "too many pixels for the money"; the same picture plus 300 kbps is a starved
// encoder, which is a different repair.
std::atomic<int64_t> g_outputBytes{0};

void OnEncoderNeedInput(OH_AVCodec* codec, uint32_t index, OH_AVBuffer* buffer, void* userData) {
    (void)userData;
    if (codec == nullptr || buffer == nullptr) {
        return;
    }
    // Deliberately no `!g_running` early return here. The very first request
    // arrives while EncoderStart is still returning — the device log shows
    // `first input request` one millisecond before `encoder started` — so a
    // running-flag guard drops exactly that first buffer, and the codec then
    // waits for an index it never gets back. See the push-always note below.
    // The very first request is also the first moment the codec will answer with
    // its input geometry, and every frame depends on knowing it.
    LearnInputGeometry(codec);
    PendingFrame frame;
    bool have = false;
    if (!g_firstNeed.exchange(true)) {
        OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag, "first input request index=%{public}u",
                     static_cast<unsigned>(index));
    }
    {
        // A short wait instead of an immediate "nothing to do": the callback
        // fires as soon as a buffer is free, which is regularly a few
        // milliseconds before the capture thread has converted the next frame.
        //
        // Half a frame interval, not a flat 40 ms. The old value was longer
        // than the interval it was waiting to cross — 40 ms against 33.3 ms at
        // 30 fps — so a callback that arrived just after a frame was taken never
        // caught the next one and pushed a repeat instead. That is a whole extra
        // frame of delay, every frame, for a wait that can never pay off.
        // Waiting half the interval lets a straggler that is already in flight
        // land, and still leaves the other half as slack before the codec runs
        // dry. When it does run dry the repeat path below covers it: that is
        // what g_lastNv12 is for, and it costs no more than the old behaviour
        // did on every single frame.
        std::unique_lock<std::mutex> lock(g_queueMutex);
        const int64_t frameUs = piik::EncoderFrameIntervalUs();
        const int64_t waitMs = frameUs > 0 ? (frameUs / 2000 > 0 ? frameUs / 2000 : 1) : 16;
        g_queueCv.wait_for(lock, std::chrono::milliseconds(waitMs),
                           [] { return !g_queue.empty() || !g_running.load(); });
        if (!g_queue.empty()) {
            frame = std::move(g_queue.front());
            g_queue.pop_front();
            have = true;
        }
    }
    // The index is ours from the moment this callback hands it over. Returning
    // without pushing it does not "keep it for later": the codec never offers
    // that index again, and after the free list runs dry it stops calling this
    // callback altogether. That was the whole symptom — one `first input
    // request`, then a running stage with a growing input count and not a
    // single access unit. So a frame is always pushed: the newest one when a
    // frame is waiting, the previous one while the pipeline primes, and black
    // if this is the very first request.
    const size_t expected = static_cast<size_t>(g_width) * static_cast<size_t>(g_height) * 3 / 2;
    const uint8_t* source = nullptr;
    size_t length = 0;
    int64_t ptsUs = frame.ptsUs;
    // Exactly one unit per timestamp, whatever the capture clock did: the
    // fallback below repeats a picture, and a repeated pts is what the bridge
    // reports as "encoded video timestamp is not monotonic".
    if (ptsUs <= g_lastPts) {
        ptsUs = g_lastPts + g_frameUs;
    }
    if (have && !frame.nv12.empty()) {
        source = frame.nv12.data();
        length = frame.nv12.size();
    } else if (g_lastNv12.size() == expected) {
        source = g_lastNv12.data();
        length = expected;
        // The timestamp stays the bumped one. Re-using g_lastPts here — which is
        // what this did — hands the bridge two units with the same timestamp,
        // and its packetizer rejects the second outright with "encoded video
        // timestamp is not monotonic". Repeating the picture is the point of
        // this branch; repeating the timestamp silently threw it away.
    } else {
        const size_t luma = static_cast<size_t>(g_width) * static_cast<size_t>(g_height);
        g_black.assign(expected, 128);
        std::memset(g_black.data(), 16, luma);
        source = g_black.data();
        length = expected;
        ptsUs = 0;
    }
    if (source == nullptr || length == 0) {
        SetStage("no-frame");
        return;
    }
    uint8_t* address = OH_AVBuffer_GetAddr(buffer);
    const int32_t capacity = OH_AVBuffer_GetCapacity(buffer);
    // The buffer has to hold the padded frame, not the compact one: a codec that
    // pads rows to 64 bytes needs more room than width*height*3/2, and comparing
    // against the compact size would accept a buffer that overflows on the last
    // row.
    const size_t padded = InputFrameSize();
    const size_t neededCapacity = padded > length ? padded : length;
    if (address == nullptr || capacity < 0 || static_cast<size_t>(capacity) < neededCapacity) {
        SetStage("input-small", capacity);
        return;
    }
    // Written row by row at the codec's own stride. A flat memcpy is only correct
    // when the codec does not pad, and a hardware H.264 encoder pads nearly all
    // the time — that mismatch is what tore the picture into diagonal bands on
    // every width that is not already aligned.
    const int32_t outStride = g_inputStride > 0 ? g_inputStride : g_width;
    const int32_t outSlice = g_inputSliceHeight > 0 ? g_inputSliceHeight : g_height;
    CopyIntoInput(address, source, g_width, g_height, outStride, outSlice);
    OH_AVCodecBufferAttr attr;
    std::memset(&attr, 0, sizeof(attr));
    attr.offset = 0;
    // The codec consumes the whole padded frame; declaring the compact size makes
    // it read past the last row it was told about.
    attr.size = static_cast<int32_t>(static_cast<size_t>(outStride) * static_cast<size_t>(outSlice) * 3 / 2);
    attr.pts = ptsUs;
    attr.flags = AVCODEC_BUFFER_FLAGS_NONE;
    if (OH_AVBuffer_SetBufferAttr(buffer, &attr) != AV_ERR_OK) {
        SetStage("attr");
        return;
    }
    const int32_t pushed = static_cast<int32_t>(OH_VideoEncoder_PushInputBuffer(codec, index));
    if (pushed != 0) {
        SetStage("push", pushed);
        return;
    }
    // Moved, not copied: this vector is about 2.3 MB at 1200p, and a per-frame
    // copy would cost more than the colour conversion it came from. The clock is
    // advanced for every push, including the repeated ones.
    if (have && !frame.nv12.empty()) {
        // The previous repeat source goes back to the pool rather than to the
        // allocator: this callback runs thirty times a second, and the old
        // buffer is exactly the size the next conversion will ask for.
        ReleaseFrameBuffer(std::move(g_lastNv12));
        g_lastNv12 = std::move(frame.nv12);
    }
    g_lastPts = ptsUs;
    g_frames.fetch_add(1);
}

void OnEncoderOutput(OH_AVCodec* codec, uint32_t index, OH_AVBuffer* buffer, void* userData) {
    (void)userData;
    if (codec == nullptr || buffer == nullptr) {
        return;
    }
    OH_AVCodecBufferAttr attr;
    std::memset(&attr, 0, sizeof(attr));
    if (OH_AVBuffer_GetBufferAttr(buffer, &attr) != AV_ERR_OK) {
        (void)OH_VideoEncoder_FreeOutputBuffer(codec, index);
        return;
    }
    if (attr.size > 0) {
        const uint8_t* address = OH_AVBuffer_GetAddr(buffer);
        if (address != nullptr) {
            const uint8_t* payload = address + attr.offset;
            EncoderSink sink = g_sink;
            if ((attr.flags & AVCODEC_BUFFER_FLAGS_CODEC_DATA) != 0) {
                // SPS/PPS arrive as their own buffer, exactly like the
                // platform's encoded-stream mode delivered them, so the caller's
                // existing cache-and-prepend logic keeps working unchanged.
                CaptureSpsProfile(payload, attr.size);
                if (sink.onConfig != nullptr) {
                    sink.onConfig(sink.ctx, payload, attr.size);
                }
            } else if ((attr.flags & AVCODEC_BUFFER_FLAGS_EOS) == 0) {
                const bool flagKey = (attr.flags & AVCODEC_BUFFER_FLAGS_SYNC_FRAME) != 0;
                // The buffer flag alone is not trusted: on this encoder it is set
                // on units that begin with an ordinary slice, so a gate built on
                // it idles open and every unit looks like a recovery point. The
                // bitstream decides.
                const bool keyFrame = HasIdrNal(payload, attr.size);
                if (!g_firstOutput.exchange(true)) {
                    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag,
                                 "first output size=%{public}d keyflag=%{public}d idr=%{public}d nal0=%{public}d "
                                 "pts=%{public}lld",
                                 attr.size, flagKey ? 1 : 0, keyFrame ? 1 : 0, FirstNalType(payload, attr.size),
                                 static_cast<long long>(attr.pts));
                }
                if (keyFrame) {
                    const int64_t keys = g_keyFrames.fetch_add(1) + 1;
                    // The first few IDRs have to be described, not assumed: a
                    // decoder can only start on an IDR that carries its own
                    // parameter sets, and a stream whose IDRs arrive bare still
                    // looks healthy from every counter on the status strip.
                    if (g_keyLogged.fetch_add(1) < 3) {
                        OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag,
                                     "idr n=%{public}lld size=%{public}d nal0=%{public}d",
                                     static_cast<long long>(keys), attr.size, FirstNalType(payload, attr.size));
                    }
                }
                // Every 60 units, one line comparing input and output counts:
                // a stalled codec and a healthy one are then distinguishable
                // from a log alone.
                const int64_t produced = g_outputs.fetch_add(1) + 1;
                const int64_t bytes = g_outputBytes.fetch_add(attr.size) + attr.size;
                if (produced % 60 == 0) {
                    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag,
                                 "encoded in=%{public}lld out=%{public}lld kbytes=%{public}lld",
                                 static_cast<long long>(g_frames.load()), static_cast<long long>(produced),
                                 static_cast<long long>(bytes / 1024));
                }
                if (sink.onUnit != nullptr) {
                    sink.onUnit(sink.ctx, payload, attr.size, attr.pts, keyFrame);
                }
            }
        }
    }
    (void)OH_VideoEncoder_FreeOutputBuffer(codec, index);
}

// RGBA -> NV12. The conversion itself lives in preview_math.cpp so it can be
// asserted off-device: a wrong stride shears the picture and a wrong matrix
// tints it, and neither crashes. It replaced an RGBA -> I420 -> NV12 pair here,
// which cost a second full-frame copy (8 MB per frame at 1754p) for nothing.

int32_t ConfigureFormat(OH_AVCodec* codec, int32_t width, int32_t height, int32_t fps, int32_t bitrate, bool full) {
    OH_AVFormat* format = OH_AVFormat_Create();
    if (format == nullptr) {
        return -1;
    }
    OH_AVFormat_SetIntValue(format, OH_MD_KEY_WIDTH, width);
    OH_AVFormat_SetIntValue(format, OH_MD_KEY_HEIGHT, height);
    // NV12 is the layout the converter produces. RGBA is not an encoder input on
    // this platform, and the surface input mode is not reachable from the
    // recorder's buffer path.
    OH_AVFormat_SetIntValue(format, OH_MD_KEY_PIXEL_FORMAT, AV_PIXEL_FORMAT_NV12);
    OH_AVFormat_SetIntValue(format, OH_MD_KEY_BITRATE, bitrate > 0 ? bitrate : 4000000);
    OH_AVFormat_SetIntValue(format, OH_MD_KEY_FRAME_RATE, fps > 0 ? fps : 30);
    // One second between IDRs.
    //
    // The unit is MILLISECONDS, and a positive value means one key frame every
    // (frameRate * value) / 1000 frames — not "one key frame every `value`
    // frames". This was set to 1, which asks for (30 * 1) / 1000 = 0.03 of a
    // frame, so the encoder keyed essentially every frame. Every unit was then
    // an IDR: intra prediction costs several times what an inter frame does, so
    // the hardware encoder was asked to do 30 intra frames a second instead of
    // one, and the bitrate control was pinned at its ceiling trying to pay for
    // them. That is the stuttering picture and the blocky text, and it is why a
    // stationary desktop still saturated the link.
    //
    // 1000 gives exactly one second per GOP at any frame rate, which is also the
    // documented default. Not 2000: the interval is the worst case a viewer
    // waits to recover after a lost packet, and this platform has no way to
    // request a key frame on demand, so a two-second GOP would turn one lost
    // packet into a two-second freeze.
    OH_AVFormat_SetIntValue(format, OH_MD_KEY_I_FRAME_INTERVAL, 1000);
    // Low latency mode: the encoder must not hold frames to build a reorder
    // window. Baseline has no B-frames, so there is nothing to reorder, and
    // telling the codec so is the difference between a couple of frames of
    // encoder buffering and none.
    OH_AVFormat_SetIntValue(format, OH_MD_KEY_VIDEO_ENABLE_LOW_LATENCY, 1);
    if (full) {
        // Baseline decodes everywhere, including the browser client, and keeps
        // the profile the bridge advertises honest.
        OH_AVFormat_SetIntValue(format, OH_MD_KEY_PROFILE, AVC_PROFILE_BASELINE);
        // VBR rather than CBR: a desktop alternates between static text (which
        // needs almost nothing) and scrolling (which needs a burst), and CBR
        // spends the same on both. The peak is bounded by the bitrate itself.
        OH_AVFormat_SetIntValue(format, OH_MD_KEY_VIDEO_ENCODE_BITRATE_MODE, BITRATE_MODE_VBR);
    }
    const int32_t rc = static_cast<int32_t>(OH_VideoEncoder_Configure(codec, format));
    OH_AVFormat_Destroy(format);
    return rc;
}

// Defined below the queue path, which is where it is called from: a rate change
// is applied immediately before a frame is handed to the encoder.
void ApplyPendingBitrate();

// Queues one already-converted NV12 frame for the encoder's input callback.
// Returning 0 means "accepted for encoding", not "already encoded": the unit
// count moves when the encoder actually takes it.
int32_t QueuePrepared(std::vector<uint8_t>&& nv12, int64_t ptsUs) {
    if (!g_running.load()) {
        return -1;
    }
    // The one place a rate change is allowed to happen: this frame is about to be
    // encoded, so a target the room asked for takes effect from the very next
    // picture and never from the middle of a burst of hints. See
    // ApplyPendingBitrate.
    ApplyPendingBitrate();
    const size_t expected = static_cast<size_t>(g_width) * static_cast<size_t>(g_height) * 3 / 2;
    if (nv12.size() != expected) {
        SetStage("frame-size", static_cast<int32_t>(nv12.size()));
        return -1;
    }
    std::vector<uint8_t> dropped;
    {
        std::lock_guard<std::mutex> lock(g_queueMutex);
        if (g_queue.size() >= kQueueDepth) {
            // Drop the older frame: a capture that is behind by two frames is
            // better served by the newest picture than by a growing backlog of
            // stale ones.
            dropped = std::move(g_queue.front().nv12);
            g_queue.pop_front();
        }
        PendingFrame frame;
        frame.nv12 = std::move(nv12);
        frame.ptsUs = ptsUs;
        g_queue.push_back(std::move(frame));
    }
    // Recycled outside the queue lock: returning a buffer takes a second lock,
    // and holding both here would order them against the input callback.
    if (!dropped.empty()) {
        ReleaseFrameBuffer(std::move(dropped));
    }
    g_queueCv.notify_one();
    return 0;
}

bool RetuneLocked(int64_t target);  // defined below; both run under g_apiMutex

// ApplyPendingBitrate retunes the encoder to the room's latest target, if one is
// waiting.
//
// Called from the frame path, immediately before a frame is handed to the
// encoder, and that placement is the whole design. A plan states one bitrate per
// layer, low layer first, and the single stream this module produces is the top
// layer: applying each hint as it arrives would drop to the low layer's rate and
// climb back on every single frame — a sawtooth whose low half is exactly the
// blocky picture this is supposed to fix. Deferring to the frame consolidates a
// whole plan into its last value (the top layer's budget), costs at most one
// frame interval of delay, and means a static screen — which produces no frames,
// and therefore no queue — is not retuned at all.
void ApplyPendingBitrate() {
    const int64_t target = g_bitratePending.load();
    if (target <= 0) {
        return;
    }
    std::unique_lock<std::mutex> api(g_apiMutex, std::try_to_lock);
    if (!api.owns_lock()) {
        // A restart is in flight; leave the hint pending for the next frame.
        return;
    }
    if (!g_running.load() || g_codec == nullptr) {
        g_bitrateRejects.fetch_add(1);
        return;
    }
    // Cleared only if no newer hint arrived while this one was being applied.
    // A blind store(0) would discard a target that landed in between.
    int64_t expected = target;
    g_bitratePending.compare_exchange_strong(expected, 0);
    const int64_t inForce = g_bitrateInForce.load();
    if (inForce > 0) {
        const int64_t delta = target > inForce ? target - inForce : inForce - target;
        // A tenth of the current target is the smallest change that is a
        // decision rather than estimation noise.
        if (delta * 100 < inForce * kRetunePercent) {
            return;
        }
    }
    RetuneLocked(target);
}

// RetuneLocked tells a running encoder a new rate-control target. Caller holds
// g_apiMutex (`_Locked` is that contract, not a claim about g_mutex).
bool RetuneLocked(int64_t target) {
    if (g_codec == nullptr || !g_running.load()) {
        g_bitrateRejects.fetch_add(1);
        return false;
    }
    const int64_t previous = g_bitrateInForce.load();
    OH_AVFormat* format = OH_AVFormat_Create();
    if (format == nullptr) {
        g_bitrateRejects.fetch_add(1);
        return false;
    }
    // int64: the documented type of OH_MD_KEY_BITRATE, and the one the rate
    // control reads back.
    OH_AVFormat_SetLongValue(format, OH_MD_KEY_BITRATE, target);
    const int32_t rc = static_cast<int32_t>(OH_VideoEncoder_SetParameter(g_codec, format));
    OH_AVFormat_Destroy(format);
    if (rc != 0) {
        g_bitrateRejects.fetch_add(1);
        OH_LOG_Print(LOG_APP, LOG_WARN, kLogDomain, kTag, "bitrate retune refused rc=%{public}d target=%{public}lld",
                     rc, static_cast<long long>(target));
        return false;
    }
    g_bitrateInForce.store(target);
    const int64_t applied = g_bitrateApplies.fetch_add(1) + 1;
    // One line per real change: the number, what it replaced, and how many times
    // the encoder has been retuned. "The picture got worse and never recovered"
    // is answered by this sequence.
    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag,
                 "bitrate retuned n=%{public}lld to=%{public}lld from=%{public}lld",
                 static_cast<long long>(applied), static_cast<long long>(target),
                 static_cast<long long>(previous));
    return true;
}

}  // namespace

int32_t EncoderStart(const EncodePlan& plan, int32_t captureWidth, int32_t captureHeight, EncoderSink sink) {
    std::lock_guard<std::mutex> lock(g_mutex);
    // Held for the whole create/configure/start sequence, so a control hint
    // cannot address the codec between CreateByMime and Prepare — that window is
    // exactly where SetParameter answers AV_ERR_INVALID_STATE, and a hint applied
    // to a half-built codec would be reported as "the room's bitrate was
    // refused" for the rest of the session.
    std::lock_guard<std::mutex> api(g_apiMutex);
    if (g_codec != nullptr) {
        return 0;
    }
    if (plan.width < 2 || plan.height < 2) {
        SetStage("invalid-size");
        return -1;
    }
    g_width = plan.width;
    g_height = plan.height;
    g_bufferWidth = captureWidth;
    g_bufferHeight = captureHeight;
    g_lastFit = EncodeFit();
    // A restart is exactly when the placement is worth one clean line: the size
    // the encoder was rebuilt for may differ from the one it just logged.
    g_lastFitLoggedMs = 0;
    // A new codec may align its rows differently from the previous one — the
    // alignment follows the picture size — so the geometry is learned again for
    // every instance rather than remembered across a restart.
    g_inputStride = 0;
    g_inputSliceHeight = 0;
    g_inputGeometryLearned.store(false);
    if (g_width <= 0 || g_height <= 0) {
        SetStage("invalid-size");
        return -1;
    }

    OH_AVCodec* codec = OH_VideoEncoder_CreateByMime(OH_AVCODEC_MIMETYPE_VIDEO_AVC);
    if (codec == nullptr) {
        SetStage("create");
        return -1;
    }
    OH_AVCodecCallback callback;
    // Zeroed first: the struct has grown across API levels, and leaving the
    // fields this build does not know about uninitialised lets RegisterCallback
    // read whatever was on the stack. The registration still returns 0 in that
    // case, which is how a "successfully registered" encoder ends up never
    // asking for a single input buffer.
    std::memset(&callback, 0, sizeof(callback));
    callback.onError = OnEncoderError;
    callback.onStreamChanged = OnEncoderStreamChanged;
    callback.onNeedInputBuffer = OnEncoderNeedInput;
    callback.onNewOutputBuffer = OnEncoderOutput;
    int32_t rc = static_cast<int32_t>(OH_VideoEncoder_RegisterCallback(codec, callback, nullptr));
    if (rc != 0) {
        (void)OH_VideoEncoder_Destroy(codec);
        SetStage("callback", rc);
        return rc;
    }
    // The narrowed configuration is tried first. A device that rejects the
    // profile or the rate-control mode still encodes with the platform defaults,
    // which is better than refusing the whole share — the same widening the
    // audio ladder does.
    rc = ConfigureFormat(codec, g_width, g_height, plan.fps, plan.bitrate, true);
    if (rc != 0) {
        OH_LOG_Print(LOG_APP, LOG_WARN, kLogDomain, kTag, "configure(full)=%{public}d, retrying minimal", rc);
        rc = ConfigureFormat(codec, g_width, g_height, plan.fps, plan.bitrate, false);
        if (rc != 0) {
            (void)OH_VideoEncoder_Destroy(codec);
            SetStage("configure", rc);
            return rc;
        }
    }
    rc = static_cast<int32_t>(OH_VideoEncoder_Prepare(codec));
    if (rc != 0) {
        (void)OH_VideoEncoder_Destroy(codec);
        SetStage("prepare", rc);
        return rc;
    }
    // Published before Start: the input callback can fire inside Start, and it
    // reads g_sink and the counters.
    g_sink = sink;
    g_codec = codec;
    g_frames.store(0);
    g_outputs.store(0);
    g_outputBytes.store(0);
    g_firstOutput.store(false);
    g_firstNeed.store(false);
    g_keyFrames.store(0);
    g_keyLogged.store(0);
    {
        std::lock_guard<std::mutex> lock(g_spsMutex);
        g_profileLevelId[0] = '\0';
    }
    g_frameUs = plan.fps > 0 ? 1000000 / plan.fps : 33333;
    // The plan's bitrate is what the codec was configured with, so that is the
    // target in force. Recording it here is what lets the first control hint be
    // judged as a change rather than applied blind: a hint that restates the
    // configuration must not trigger a retune.
    g_bitrateInForce.store(plan.bitrate);
    // A target left over from the previous encoder would silently override the
    // plan this one was just configured with.
    g_bitratePending.store(0);
    g_lastKeyMs.store(0);
    {
        std::lock_guard<std::mutex> lock(g_queueMutex);
        g_lastNv12.clear();
        g_lastPts = 0;
    }
    g_running.store(true);
    rc = static_cast<int32_t>(OH_VideoEncoder_Start(codec));
    if (rc != 0) {
        g_running.store(false);
        g_codec = nullptr;
        g_sink = EncoderSink();
        (void)OH_VideoEncoder_Destroy(codec);
        SetStage("start", rc);
        return rc;
    }
    SetStage("running");
    // The capture size, the encoded size and the money behind it belong in one
    // line: "the picture is blocky" is answered by bitrate vs pixel count, and
    // "the picture is sheared" by factor vs capture size.
    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag,
                 "encoder started %{public}dx%{public}d@%{public}d bitrate=%{public}d capture=%{public}dx%{public}d "
                 "raised=%{public}d",
                 g_width, g_height, plan.fps, plan.bitrate, captureWidth, captureHeight,
                 plan.bitrateRaised ? 1 : 0);
    return 0;
}

void EncoderStop() {
    OH_AVCodec* codec = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        codec = g_codec;
        g_codec = nullptr;
        g_running.store(false);
        g_sink = EncoderSink();
        // Taken while g_mutex is still held, so the order is the same one
        // EncoderStart uses and a hint cannot slip in between "the handle is
        // still published" and "Stop has begun".
        std::unique_lock<std::mutex> api(g_apiMutex, std::try_to_lock);
        if (!api.owns_lock()) {
            // A hint is inside SetParameter. Destroy waits for that call anyway,
            // so waiting here only serialises the two without changing the
            // outcome.
            api.lock();
        }
        if (codec == nullptr) {
            return;
        }
        // Stop before release so the output callback is known to have returned:
        // the caller may be retiring the stream these units were being delivered
        // into.
        (void)OH_VideoEncoder_Stop(codec);
        (void)OH_VideoEncoder_Destroy(codec);
        // The next encoder has its own target; carrying this one across would
        // make the first hint of the next session look like "no change".
        g_bitrateInForce.store(0);
        g_bitratePending.store(0);
    }
    {
        std::lock_guard<std::mutex> lock(g_queueMutex);
        g_queue.clear();
        g_lastNv12.clear();
        g_lastPts = 0;
    }
    // The pool is sized for the picture that just ended. A different plan would
    // only drop those buffers on the first AcquireFrameBuffer anyway, so they are
    // released now instead of being held through the gap between two shares.
    DrainFramePool();
    g_queueCv.notify_all();
    SetStage("stopped");
}

bool EncoderRunning() {
    return g_running.load();
}

namespace {

// The content rectangle a frame should be encoded from: the region the recorder
// reported when it fits the buffer, otherwise the whole buffer.
FrameRegion ContentOf(const FrameRegion& region) {
    const bool usable = region.width >= 2 && region.height >= 2 && region.x >= 0 && region.y >= 0 &&
                        region.x + region.width <= g_bufferWidth && region.y + region.height <= g_bufferHeight;
    if (usable) {
        return region;
    }
    return FrameRegion{0, 0, g_bufferWidth, g_bufferHeight};
}

// Logs the placement whenever it changes. A window drag changes it continuously,
// so this is rate-limited to the first frame and to real changes in *size*:
// a moving window that keeps its size is encoded the same way.
void LogPlacement(const FrameRegion& source, const EncodeFit& fit) {
    if (fit.width == g_lastFit.width && fit.height == g_lastFit.height && fit.x == g_lastFit.x &&
        fit.y == g_lastFit.y) {
        return;
    }
    // At most four lines a second. Dragging a window changes the fit on every
    // frame, and a hilog write per frame lands exactly when the user is judging
    // whether the share is smooth — the log then becomes part of the stutter it
    // is meant to explain. The samples are still dense enough to read the
    // sequence back.
    const int64_t now = NowMs();
    if (g_lastFitLoggedMs != 0 && now - g_lastFitLoggedMs >= 0 && now - g_lastFitLoggedMs < 250) {
        return;
    }
    g_lastFitLoggedMs = now;
    g_lastFit = fit;
    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag,
                 "content region=%{public}dx%{public}d+%{public}d+%{public}d fit=%{public}dx%{public}d+%{public}d+%{public}d "
                 "encode=%{public}dx%{public}d buffer=%{public}dx%{public}d",
                 source.width, source.height, source.x, source.y, fit.width, fit.height, fit.x, fit.y, g_width,
                 g_height, g_bufferWidth, g_bufferHeight);
}

}  // namespace

int32_t EncoderPushRgba(const uint8_t* rgba, int32_t strideBytes, const FrameRegion& region, int64_t ptsUs) {
    if (rgba == nullptr) {
        return -1;
    }
    if (!g_running.load() || g_codec == nullptr) {
        return -1;
    }
    if (g_bufferWidth < 2 || g_bufferHeight < 2) {
        SetStage("no-buffer", 0);
        return -1;
    }
    const FrameRegion source = ContentOf(region);
    const EncodeFit fit = FitRegion(source.width, source.height, g_width, g_height);
    LogPlacement(source, fit);
    // From the pool, not fresh: see AcquireFrameBuffer.
    std::vector<uint8_t> nv12 = AcquireFrameBuffer(static_cast<size_t>(g_width) * static_cast<size_t>(g_height) * 3 / 2);
    if (!RgbaRegionToNv12(rgba, strideBytes, source.x, source.y, source.width, source.height, fit, g_width, g_height,
                          &nv12)) {
        ReleaseFrameBuffer(std::move(nv12));
        SetStage("convert", strideBytes);
        return -1;
    }
    return QueuePrepared(std::move(nv12), ptsUs);
}

int32_t EncoderPushNv12(const uint8_t* y, int32_t yStride, const uint8_t* uv, int32_t uvStride,
                        const FrameRegion& region, bool vuOrder, int64_t ptsUs) {
    if (y == nullptr || uv == nullptr) {
        return -1;
    }
    if (!g_running.load() || g_codec == nullptr) {
        return -1;
    }
    if (g_bufferWidth < 2 || g_bufferHeight < 2) {
        SetStage("no-buffer", 0);
        return -1;
    }
    const FrameRegion source = ContentOf(region);
    const EncodeFit fit = FitRegion(source.width, source.height, g_width, g_height);
    LogPlacement(source, fit);
    std::vector<uint8_t> nv12 = AcquireFrameBuffer(static_cast<size_t>(g_width) * static_cast<size_t>(g_height) * 3 / 2);
    if (!Nv12RegionCopy(y, yStride, uv, uvStride, source.x, source.y, source.width, source.height, fit, g_width,
                        g_height, vuOrder, &nv12)) {
        ReleaseFrameBuffer(std::move(nv12));
        SetStage("nv12-copy", yStride);
        return -1;
    }
    return QueuePrepared(std::move(nv12), ptsUs);
}

int32_t EncoderWidth() {
    return g_width;
}

int32_t EncoderHeight() {
    return g_height;
}

int64_t EncoderFrameIntervalUs() {
    const int64_t interval = g_frameUs.load();
    return interval > 0 ? interval : 33333;
}

const char* EncoderStage() {
    std::lock_guard<std::mutex> lock(g_stageMutex);
    return g_stage;
}

int64_t EncoderFrames() {
    return g_frames.load();
}

int64_t EncoderOutputs() {
    return g_outputs.load();
}

int64_t EncoderKeyFrames() {
    return g_keyFrames.load();
}

const char* EncoderProfileLevelId() {
    std::lock_guard<std::mutex> lock(g_spsMutex);
    return g_profileLevelId;
}

// ---------------------------------------------------------------------------
// Live control from the room
// ---------------------------------------------------------------------------
//
// Both entry points share one shape: take g_apiMutex without waiting, and if it
// is not free, say so. The caller is the runtime's control event, which runs on
// the App's UI thread; blocking it behind a codec restart would stutter the
// interface for a hint that the room will restate on the next frame anyway.

bool EncoderRequestKeyFrame() {
    g_keyRequests.fetch_add(1);
    std::unique_lock<std::mutex> api(g_apiMutex, std::try_to_lock);
    if (!api.owns_lock() || !g_running.load() || g_codec == nullptr) {
        g_keySuppressed.fetch_add(1);
        return false;
    }
    const int64_t now = NowMs();
    const int64_t last = g_lastKeyMs.load();
    if (last != 0 && now - last >= 0 && now - last < kKeyFrameIntervalMs) {
        g_keySuppressed.fetch_add(1);
        return false;
    }
    OH_AVFormat* format = OH_AVFormat_Create();
    if (format == nullptr) {
        g_keySuppressed.fetch_add(1);
        return false;
    }
    OH_AVFormat_SetIntValue(format, OH_MD_KEY_REQUEST_I_FRAME, 1);
    const int32_t rc = static_cast<int32_t>(OH_VideoEncoder_SetParameter(g_codec, format));
    OH_AVFormat_Destroy(format);
    if (rc != 0) {
        g_keySuppressed.fetch_add(1);
        OH_LOG_Print(LOG_APP, LOG_WARN, kLogDomain, kTag, "key frame request refused rc=%{public}d", rc);
        return false;
    }
    g_lastKeyMs.store(now);
    const int64_t granted = g_keyGranted.fetch_add(1) + 1;
    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kTag,
                 "key frame granted n=%{public}lld requested=%{public}lld",
                 static_cast<long long>(granted), static_cast<long long>(g_keyRequests.load()));
    return true;
}

bool EncoderApplyBitrate(int64_t bitsPerSecond) {
    if (bitsPerSecond <= 0) {
        return false;
    }
    if (!g_running.load()) {
        // Nothing is encoding, so there is nothing to retune. The room restates
        // its plan on every frame, so the target is not lost: it will be sent
        // again the moment a frame exists.
        g_bitrateRejects.fetch_add(1);
        return false;
    }
    int64_t target = bitsPerSecond;
    if (target < kMinControlBitrate) {
        target = kMinControlBitrate;
    }
    if (target > kMaxControlBitrate) {
        target = kMaxControlBitrate;
    }
    // Recorded, not applied. Applying it here would act on the low layer of the
    // plan and then climb back on the high one, on every frame; the frame path
    // collapses a whole plan into its last value instead. See
    // ApplyPendingBitrate.
    g_bitratePending.store(target);
    return true;
}

// The bytes actually produced by the encoder since the last start, summed from
// the buffers the codec handed back — not from the frames pushed in. The two
// differ whenever rate control does its job, and the difference is exactly what
// a "how much is this share costing the link" reading has to report.
int64_t EncoderOutputBytes() {
    return g_outputBytes.load(std::memory_order_relaxed);
}

int64_t EncoderKeyRequests() {
    return g_keyRequests.load();
}

int64_t EncoderKeyFramesGranted() {
    return g_keyGranted.load();
}

int64_t EncoderBitrateApplied() {
    return g_bitrateApplies.load();
}

}  // namespace piik
