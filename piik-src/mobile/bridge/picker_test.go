package bridge

import (
	"context"
	"encoding/json"
	"testing"

	"github.com/TNTcraftHIM/Piik/internal/app/nativecapture"
)

// The HarmonyOS shell arms the system source chooser only when the capture
// configuration carries picker=true. A "picker" target means "ask the user which
// surface to share"; every concrete target (display, window, app) must leave the
// flag false so the recorder captures what was explicitly chosen. This drives the
// real capture.Video path instead of re-declaring the JSON shape, so a field
// rename or a dropped argument fails here rather than on the device.
func TestVideoConfigurationCarriesPickerIntent(t *testing.T) {
	cases := []struct {
		kind string
		want bool
	}{
		{"picker", true},
		{"display", false},
		{"window", false},
		{"app", false},
	}
	for _, test := range cases {
		t.Run(test.kind, func(t *testing.T) {
			started := make(chan string, 1)
			p := &testPlatform{videoStarted: func(_ int64, configuration string) {
				started <- configuration
			}}
			c := &capture{
				platform: p,
				encoders: []encoderCapability{{Codec: "h264"}},
				streams:  make(map[int64]*captureStream),
			}
			ctx, cancel := context.WithCancel(context.Background())
			t.Cleanup(cancel)

			stream, err := c.Video(ctx, nativecapture.VideoOptions{
				Target: nativecapture.CaptureTarget{Kind: test.kind, SourceID: "1", Title: "Fixture"},
				Codec:  "h264",
				Profile: nativecapture.VideoProfile{
					Width: 1280, Height: 720, Framerate: 30, Bitrate: 2_000_000,
				},
			})
			if err != nil {
				t.Fatalf("Video() error = %v", err)
			}
			t.Cleanup(func() { _ = stream.Close() })

			var configuration string
			select {
			case configuration = <-started:
			case <-ctx.Done():
				t.Fatal("capture never reached the platform")
			}
			var decoded struct {
				Picker  *bool  `json:"picker"`
				Codec   string `json:"codec"`
				Width   uint32 `json:"width"`
				Height  uint32 `json:"height"`
				Framerate uint32 `json:"fps"`
			}
			if err := json.Unmarshal([]byte(configuration), &decoded); err != nil {
				t.Fatalf("configuration is not JSON: %v (%s)", err, configuration)
			}
			if decoded.Picker == nil {
				t.Fatalf("picker field missing from %s", configuration)
			}
			if *decoded.Picker != test.want {
				t.Fatalf("kind=%s picker=%v want %v (%s)", test.kind, *decoded.Picker, test.want, configuration)
			}
			if decoded.Codec != "h264" || decoded.Width != 1280 || decoded.Height != 720 || decoded.Framerate != 30 {
				t.Fatalf("profile lost from %s", configuration)
			}
		})
	}
}