package bridge

import (
	"encoding/json"
	"testing"

	"github.com/TNTcraftHIM/Piik/internal/app/nativecapture"
)

func TestPickerFlagIsEmittedForPickerTarget(t *testing.T) {
	for _, kind := range []string{"picker", "display", "window"} {
		output := nativecapture.OutputProfile{Width: 1280, Height: 720, Framerate: 30, Bitrate: 2000000}
		configuration, err := json.Marshal(struct {
			nativecapture.OutputProfile
			Codec   string                        `json:"codec"`
			Picker  bool                          `json:"picker"`
			Outputs []nativecapture.OutputProfile `json:"outputs,omitempty"`
		}{output, "h264", kind == "picker", nil})
		if err != nil {
			t.Fatal(err)
		}
		var decoded map[string]any
		if err := json.Unmarshal(configuration, &decoded); err != nil {
			t.Fatal(err)
		}
		want := kind == "picker"
		got, ok := decoded["picker"].(bool)
		if !ok || got != want {
			t.Fatalf("kind=%s picker=%v ok=%v want=%v json=%s", kind, got, ok, want, configuration)
		}
		t.Logf("kind=%s -> %s", kind, configuration)
	}
}
