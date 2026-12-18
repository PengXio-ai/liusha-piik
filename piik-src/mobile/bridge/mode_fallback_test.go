package bridge

import (
	"testing"

	"github.com/TNTcraftHIM/Piik/internal/app/lan"
	"github.com/TNTcraftHIM/Piik/internal/server/webassets"
)

// The HarmonyOS package ships no cloudflared, so a saved "link" preference must
// not stop the App from opening. It falls back to the LAN room instead of
// failing every start with "tunnel unavailable", which is what the App showed
// after a previous build saved link mode.
func TestConnectLocalFallsBackWithoutATunnelHelper(t *testing.T) {
	if webassets.FS() == nil {
		t.Skip("mobile runtime requires built Web assets")
	}
	addresses, err := lan.Addresses()
	if err != nil || len(addresses) == 0 {
		t.Skip("no LAN address to bind")
	}
	runtime, err := Start(&testPlatform{}, "", `{"platform":"harmonyos","provider":"fixture","encoders":[{"name":"h264","codec":"h264"}]}`,
		t.TempDir(), t.TempDir(), "", "")
	if err != nil {
		t.Fatal(err)
	}
	defer runtime.Close()

	address := addresses[0]
	target, err := runtime.ConnectLocal("link", &address)
	if err != nil {
		t.Fatalf("ConnectLocal(link) without a helper: %v", err)
	}
	if target == "" {
		t.Fatal("ConnectLocal returned an empty entry URL")
	}
	// The room that actually came up must be the LAN one, not a half-started
	// tunnel attempt that only recorded the mode.
	runtime.configMu.Lock()
	invitation := runtime.invitation
	runtime.configMu.Unlock()
	if invitation == "" {
		t.Fatal("the fallback room produced no invitation origin")
	}
}

// Without a LAN address the Local contract cannot be met — an invitation to
// 127.0.0.1 is unjoinable — so the failure has to be reported rather than
// silently turned into a room nobody can reach.
func TestConnectLocalReportsAMissingLANAddress(t *testing.T) {
	if webassets.FS() == nil {
		t.Skip("mobile runtime requires built Web assets")
	}
	runtime, err := Start(&testPlatform{}, "", `{"platform":"harmonyos","provider":"fixture","encoders":[{"name":"h264","codec":"h264"}]}`,
		t.TempDir(), t.TempDir(), "", "")
	if err != nil {
		t.Fatal(err)
	}
	defer runtime.Close()

	empty := ""
	if _, err := runtime.ConnectLocal("local", &empty); err == nil {
		t.Fatal("a local room without an address was reported as ready")
	}
}
