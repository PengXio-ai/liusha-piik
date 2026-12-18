// Screen capture half of the HarmonyOS client: one OH_AVScreenCapture instance
// per bridge stream, configured for the system H.264 encoder.
//
// The bridge asks for a codec and a size; this module starts the platform
// recorder, publishes the actual output through PiikVideoReady and then forwards
// every access unit to the Go runtime. Timestamps are rebased per stream because
// the platform clock is absolute while the bridge expects a timeline starting at
// the first submitted frame.
#ifndef PIIK_SCREEN_CAPTURE_H
#define PIIK_SCREEN_CAPTURE_H

#include <cstdint>
#include <string>

namespace piik {

struct VideoRequest {
    int32_t width = 0;
    int32_t height = 0;
    int32_t framerate = 30;
    int32_t bitrate = 0;
    std::string codec;
};

// ParseVideoRequest reads the configuration object that bridge.capture.Video
// sends through bridge.Platform.StartVideo.
VideoRequest ParseVideoRequest(const std::string& configuration);

// StartVideo starts capture for streamId. Returns 0 on success; on failure the
// stream is already retired through PiikCaptureEnded so the bridge can report a
// capture error instead of hanging.
int32_t StartVideo(int64_t streamId, const std::string& configuration);

void StopVideo(int64_t streamId);
void StopAllVideo();

}  // namespace piik

#endif  // PIIK_SCREEN_CAPTURE_H
