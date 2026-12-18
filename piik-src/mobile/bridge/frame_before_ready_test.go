package bridge

import (
	"context"
	"testing"

	"github.com/TNTcraftHIM/Piik/internal/app/nativecapture"
)

// The HarmonyOS recorder starts pushing access units the moment
// StartScreenCapture returns, which is before the shell gets to call
// PiikVideoReady with the encoder's real format. A frame that arrives in that
// window must not retire the stream: Runtime.Video closes any stream whose
// format is still unset, and that turned a healthy capture into
// "app/start-share/rejected" on the device.
func TestVideoBeforeReadyOnlyDropsTheFrame(t *testing.T) {
	p := &testPlatform{videoStarted: func(int64, string) {}}
	c := &capture{
		platform: p,
		encoders: []encoderCapability{{Codec: "h264"}},
		streams:  make(map[int64]*captureStream),
	}
	r := &Runtime{capture: c}
	ctx, cancel := context.WithCancel(context.Background())
	t.Cleanup(cancel)

	stream, err := c.Video(ctx, nativecapture.VideoOptions{
		Target:  nativecapture.CaptureTarget{Kind: "picker", SourceID: "1", Title: "Screen"},
		Codec:   "h264",
		Profile: nativecapture.VideoProfile{Width: 1280, Height: 720, Framerate: 30, Bitrate: 2_000_000},
	})
	if err != nil {
		t.Fatalf("Video() error = %v", err)
	}
	t.Cleanup(func() { _ = stream.Close() })

	id := stream.(*captureStream).id
	// This is exactly what the shell used to do: a key frame handed over before
	// the format announcement.
	r.Video(id, []byte{0, 0, 0, 1, 0x65}, 0, 33_000, true)

	if !r.CaptureCurrent(id) {
		t.Fatal("a frame before VideoReady retired a healthy capture stream")
	}

	// The announcement still arrives and admits the stream.
	if !r.VideoReady(id, "h264", 1280, 720, "42e01f") {
		t.Fatal("VideoReady rejected the announced format")
	}
	if !r.CaptureCurrent(id) {
		t.Fatal("stream did not survive the announcement")
	}
}
