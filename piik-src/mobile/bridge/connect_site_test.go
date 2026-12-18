package bridge

import (
	"testing"

	"github.com/TNTcraftHIM/Piik/internal/server/webassets"
)

// A site that was never approved before the runtime started is the normal case
// on a fresh install: the user picks a destination and expects it to open.
// Approving it has to reach the launcher too, because the launcher re-checks the
// site against its own list when the startup preference is set.
func TestConnectSiteAcceptsANewlyApprovedSite(t *testing.T) {
	if webassets.FS() == nil {
		t.Skip("mobile runtime requires built Web assets")
	}
	runtime, err := Start(&testPlatform{}, "", `{"platform":"harmonyos","provider":"fixture","encoders":[{"name":"h264","codec":"h264"}]}`,
		t.TempDir(), t.TempDir(), "", "")
	if err != nil {
		t.Fatal(err)
	}
	defer runtime.Close()

	target, err := runtime.ConnectSite("https://fresh.example")
	if err != nil {
		t.Fatalf("ConnectSite on a newly approved site: %v", err)
	}
	if target == "" {
		t.Fatal("ConnectSite returned an empty entry URL")
	}
}
