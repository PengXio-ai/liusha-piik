package bridge

import (
	"context"
	"crypto/tls"
	"errors"
	"fmt"
	"log/slog"
	"net"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"slices"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/TNTcraftHIM/Piik/internal/app/buildinfo"
	appconfig "github.com/TNTcraftHIM/Piik/internal/app/config"
	"github.com/TNTcraftHIM/Piik/internal/app/failure"
	"github.com/TNTcraftHIM/Piik/internal/app/lan"
	"github.com/TNTcraftHIM/Piik/internal/app/launcher"
	"github.com/TNTcraftHIM/Piik/internal/app/loopback"
	"github.com/TNTcraftHIM/Piik/internal/app/nativecontrol"
	"github.com/TNTcraftHIM/Piik/internal/app/publictunnel"
	"github.com/TNTcraftHIM/Piik/internal/diagnostics"
	serverapp "github.com/TNTcraftHIM/Piik/internal/server/app"
	"github.com/TNTcraftHIM/Piik/internal/server/config"
	"github.com/TNTcraftHIM/Piik/internal/server/webassets"
	"github.com/TNTcraftHIM/Piik/internal/tlsconfig"
)

// The App process owns the room runtime; the platform owns capture resources.
type Runtime struct {
	capture            *capture
	server             *serverapp.Server
	control            *loopback.Server
	launcher           *launcher.Server
	ctx                context.Context
	cancel             context.CancelFunc
	once               sync.Once
	url                string
	invitation         string
	configMu           sync.Mutex
	configPath         string
	config             appconfig.Config
	tunnel             *publictunnel.Process
	tunnelExecutable   string
	temporaryDirectory string
	launchDone         chan struct{}
	closeErr           error
}

// connectTimeout bounds how long the App waits for a room to come up before it
// reports a failure. Public-tunnel setup dominates this; a LAN room is far
// faster and a site launch only has to wait for the approval round trip.
const connectTimeout = 45 * time.Second

// tunnelAvailable reports whether this build ships the public-tunnel helper. The
// HarmonyOS package has no cloudflared binary, so link mode is never startable
// there and must not be selected as a fallback.
func tunnelAvailable(path string) bool {
	if path == "" {
		return false
	}
	info, err := os.Stat(path)
	return err == nil && filepath.IsAbs(path) && info.Mode().IsRegular()
}

func Start(platform Platform, lanAddress string, codecCapabilities string, dataDirectory, temporaryDirectory, tunnelExecutable, activationURL string) (*Runtime, error) {
	if platform == nil {
		return nil, errors.New("mobile capture platform is unavailable")
	}
	if activationURL != "" && activationURL != "piik://media" {
		return nil, errors.New("mobile media activation URL is invalid")
	}
	if webassets.FS() == nil {
		return nil, errors.New("build the Piik Web assets before the mobile library")
	}
	if !filepath.IsAbs(temporaryDirectory) {
		return nil, errors.New("mobile cache directory is unavailable")
	}
	if err := os.MkdirAll(temporaryDirectory, 0700); err != nil {
		return nil, err
	}
	catalog, err := decodeEncoderCapabilities(codecCapabilities)
	if err != nil {
		return nil, err
	}
	preferences, err := appconfig.LoadOrCreate(filepath.Join(dataDirectory, "client.json"))
	if err != nil {
		return nil, err
	}
	ctx, cancel := context.WithCancel(context.Background())
	r := &Runtime{
		capture: &capture{
			platform:    platform,
			multiOutput: catalog.MultiOutput,
			encoders:    catalog.Encoders,
			streams:     make(map[int64]*captureStream),
		},
		ctx: ctx, cancel: cancel,
		config: preferences, configPath: filepath.Join(dataDirectory, "client.json"),
		temporaryDirectory: temporaryDirectory, tunnelExecutable: tunnelExecutable,
	}
	capabilities := catalog.nativeCapabilities()
	microphones, microphoneErr := r.capture.ListMicrophones(ctx)
	capabilities.Microphone = microphoneErr == nil && len(microphones) > 0
	if microphoneErr != nil {
		slog.Debug("mobile microphone enumeration failed", "error", microphoneErr)
	}
	mediaCapabilities := catalog.mediaCapabilities()
	mediaCapabilities.Microphone = capabilities.Microphone
	mediaCapabilities.SourceCancellation = true
	mediaCapabilities.CaptureFailureDetails = true
	// What the page is actually told, in one line, with the values in the message
	// text rather than only in attributes.
	//
	// The Web UI hides the microphone controls and rejects set-microphone
	// outright when this says microphone=false, so "no commentary audio" has to
	// be readable from the on-device log panel, which renders the message and not
	// the structured attributes.
	slog.Info(fmt.Sprintf("mobile media capabilities mic=%t shareVolume=%t systemAudio=%t devices=%d handshakeErr=%v",
		mediaCapabilities.Microphone, mediaCapabilities.ShareVolume, mediaCapabilities.SystemAudio,
		len(microphones), microphoneErr))
	r.control, err = loopback.Start(ctx, loopback.Options{
		ActivationURL:      activationURL,
		MaxControlSessions: 1,
		AllowedOrigins:     preferences.ApprovedSites(),
		NativeMedia:        mediaCapabilities,
		NewControl: func() loopback.ControlSession {
			return nativecontrol.NewWithCapture(capabilities, false, nil, r.capture)
		},
	})
	if err != nil {
		cancel()
		return nil, err
	}
	startup, err := launcher.LoadStartupSite(r.configPath, preferences.ApprovedSites()...)
	if err != nil {
		return nil, errors.Join(err, r.Close())
	}
	modes := []launcher.Mode{launcher.ModeLocal}
	if helper, statErr := os.Stat(tunnelExecutable); statErr == nil && filepath.IsAbs(tunnelExecutable) && helper.Mode().IsRegular() {
		modes = append(modes, launcher.ModeLink)
	}
	mode, err := launcher.LoadMode(r.configPath)
	if err != nil {
		slog.Debug("Could not restore the last launcher mode", diagnostics.Error(err))
	}
	if mode == "" {
		mode = launcher.ModeLink
	}
	if !slices.Contains(modes, mode) {
		mode = modes[0]
	}
	r.launcher, err = launcher.Start(ctx, webassets.FS(), launcher.Options{
		Version: buildinfo.Version(), Revision: buildinfo.Revision,
		ControlPort: r.control.Endpoint().Port,
		Modes:       modes, LocalAccessPassword: preferences.LocalAccessPassword, DefaultMode: mode, Sites: preferences.ApprovedSites(), StartupSite: startup, LANAddress: lanAddress,
		ChangeSite: func(site string, allowed bool) ([]string, error) {
			var err error
			if allowed {
				_, err = r.approveSite(site)
			} else {
				err = r.revokeSite(site)
			}
			r.configMu.Lock()
			sites := r.config.ApprovedSites()
			r.configMu.Unlock()
			return sites, err
		},
		SaveStartupSite: func(site launcher.StartupIntent) error { return launcher.SaveStartupSite(r.configPath, site) },
	})
	if err != nil {
		return nil, errors.Join(err, r.Close())
	}
	r.control.SetConnectURL(r.launcher.URL())
	r.configMu.Lock()
	err = r.syncAllowedOriginsLocked()
	r.configMu.Unlock()
	if err != nil {
		return nil, errors.Join(err, r.Close())
	}
	if startup.Owned != nil {
		r.launcher.Begin()
	}
	r.launchDone = make(chan struct{})
	go func() {
		defer close(r.launchDone)
		r.runLauncher(lanAddress, startup.Owned)
	}()
	go r.watchServices()
	return r, nil
}

// Failed startup has already retired its resources before a new selection starts.
func (r *Runtime) runLauncher(lanAddress string, initial *launcher.StartupLaunch) {
	for {
		var selected launcher.Selection
		if initial != nil {
			r.configMu.Lock()
			selected = launcher.Selection{Mode: initial.Mode, LANAddress: initial.LANAddress, LocalAccessPassword: r.config.LocalAccessPassword}
			r.configMu.Unlock()
			initial = nil
			// The saved startup intent may name the tunnel mode, which this build
			// cannot run; startLocal would fail on the missing helper and the App
			// would never open. Narrow it here, where the executable is known.
			if selected.Mode == launcher.ModeLink && !tunnelAvailable(r.tunnelExecutable) {
				slog.Info("mobile startup requested the public tunnel, using the LAN room",
					"event", "room-mode-fallback")
				selected.Mode = launcher.ModeLocal
			}
		} else {
			select {
			case selected = <-r.launcher.Selection():
			case <-r.ctx.Done():
				return
			}
		}
		if err := launcher.SaveMode(r.configPath, selected.Mode); err != nil {
			slog.Debug("Could not save the launcher mode", diagnostics.Error(err))
		}
		target, err := r.startLocal(selected, lanAddress)
		if err != nil {
			r.launcher.SetResult(target, err)
		}
		if err == nil {
			r.configMu.Lock()
			invitation, server, tunnel := r.invitation, r.server, r.tunnel
			r.configMu.Unlock()
			r.launcher.SetReady(target, invitation, selected)
			err = r.watchRoom(server, tunnel)
			if r.ctx.Err() != nil {
				r.closeErr = errors.Join(r.closeErr, err)
				return
			}
			r.launcher.SetResult("", err)
		}
	}
}

func (r *Runtime) URL() string      { return r.launcher.URL() }
func (r *Runtime) EntryURL() string { return r.launcher.EntryURL() }

// ConnectSite points the App at an external Piik site instead of the device-owned
// room. The site is approved first — the control plane only accepts origins in
// the approved list, so an unapproved page cannot open a native session — then
// the startup preference is saved so a cold start lands on the same site, and the
// URL carrying the capability fragment is returned for the shell to load.
//
// No room is started here on purpose. A site owns its own server and transport;
// starting a local room as well would bind ports, register a second control
// session and leave a room nobody can reach.
func (r *Runtime) ConnectSite(site string) (string, error) {
	approved, err := r.approveSite(site)
	if err != nil {
		return "", err
	}
	// The launcher keeps its own snapshot of approved origins from Start. The
	// approval above only wrote client.json, so without this sync SetStartup
	// rejects the site the user just chose and connecting to any new site fails
	// with "App startup site is not approved" until the process is restarted.
	if err := r.launcher.SyncSites(r.approvedSites()); err != nil {
		return "", err
	}
	intent := launcher.StartupIntent{Site: approved}
	if err := launcher.SaveStartupSite(r.configPath, intent); err != nil {
		return "", err
	}
	if err := r.launcher.SetStartup(intent); err != nil {
		return "", err
	}
	slog.Info("mobile connected to site", "event", "site-connected", "site", approved)
	return r.launcher.EntryURL(), nil
}

// approvedSites snapshots the approved origin list under the config lock.
func (r *Runtime) approvedSites() []string {
	r.configMu.Lock()
	defer r.configMu.Unlock()
	return r.config.ApprovedSites()
}

// ConnectLocal starts (or joins) the device-owned room with no launcher page in
// front of it. The App shell calls this when no site is configured, which is the
// path that needs no external network at all.
func (r *Runtime) ConnectLocal(mode launcher.Mode, lanAddress *string) (string, error) {
	if mode != launcher.ModeLocal && mode != launcher.ModeLink {
		mode = launcher.ModeLink
	}
	// A saved "link" preference survives an upgrade, but the public tunnel needs
	// the packaged cloudflared helper and no HarmonyOS build of it exists. Honouring
	// the saved choice would fail every start with "tunnel unavailable", so the
	// mode is narrowed to what this build can actually do.
	if mode == launcher.ModeLink && !tunnelAvailable(r.tunnelExecutable) {
		slog.Info("mobile public tunnel unavailable, using the LAN room", "event", "room-mode-fallback",
			"requested", mode, "effective", launcher.ModeLocal)
		mode = launcher.ModeLocal
	}
	r.configMu.Lock()
	password := r.config.LocalAccessPassword
	r.configMu.Unlock()
	slog.Info("mobile starting the device-owned room", "event", "room-start", "mode", mode)
	return r.launchAndAwait(launcher.Selection{
		Mode: mode, Language: "zh", LocalAccessPassword: password, LANAddress: lanAddress,
	})
}

// launchAndAwait requests the room and waits for the URL it actually came up on.
// Returning the launcher's entry URL instead would hand the page a URL that is
// still resolving, and a second READY would have to correct it.
func (r *Runtime) launchAndAwait(selection launcher.Selection) (string, error) {
	if !r.launcher.Launch(selection) {
		// An attempt is already running (a retry, or a page that beat us to it).
		// Join it rather than starting a second room.
		slog.Debug("mobile launch joined the running attempt", "mode", selection.Mode)
	}
	ctx, cancel := context.WithTimeout(r.ctx, connectTimeout)
	defer cancel()
	return r.launcher.Await(ctx)
}

func (r *Runtime) startLocal(selection launcher.Selection, address string) (target string, returnedErr error) {
	r.configMu.Lock()
	next := r.config
	next.LocalAccessPassword = selection.LocalAccessPassword
	err := appconfig.Save(r.configPath, next)
	if err == nil {
		r.config = next
	}
	r.configMu.Unlock()
	if err != nil {
		return "", err
	}
	if selection.LANAddress != nil {
		address = *selection.LANAddress
	}
	link := selection.Mode == launcher.ModeLink
	bind := "127.0.0.1:0"
	if link {
		bind = "0.0.0.0:0"
	}
	local, err := net.Listen("tcp4", bind)
	if err != nil {
		return "", err
	}
	port := local.Addr().(*net.TCPAddr).Port
	listeners := []net.Listener{local}
	var server *serverapp.Server
	var tunnel *publictunnel.Process
	committed := false
	defer func() {
		if committed {
			return
		}
		if server != nil {
			returnedErr = errors.Join(returnedErr, endRuntimeServer(server))
		}
		if tunnel != nil {
			returnedErr = errors.Join(returnedErr, tunnel.Close())
		}
		for _, listener := range listeners {
			_ = listener.Close()
		}
	}()
	options := config.LocalOptions{PublicAddress: address, Port: port, SiteAccessPassword: selection.LocalAccessPassword}
	if link {
		options.STUNURLs, options.NATPredictionSTUNURLs, err = appconfig.PublicSTUNURLs(os.Getenv("PIIK_STUN_URLS"))
		if err != nil {
			return "", err
		}
		tunnel, err = publictunnel.Start(r.ctx, r.tunnelExecutable, "http://127.0.0.1:"+strconv.Itoa(port), r.temporaryDirectory)
		if err != nil {
			return "", err
		}
		options.PublicOrigin = tunnel.Origin()
		options.AllowedAddresses, _ = lan.Addresses()
		// A public invitation does not require a currently selected LAN interface.
		options.PublicAddress = ""
	} else {
		// The invitation listener is bound to the LAN address so a guest can reach
		// it. With no address resolved the Local contract cannot be met, so this is
		// a failure rather than a silent loopback-only room: an invitation pointing
		// at 127.0.0.1 can never be joined, and reporting success would make the
		// App look connected while sharing is impossible. The shell reports the
		// reason and offers the settings panel.
		secure, err := net.Listen("tcp4", net.JoinHostPort(address, strconv.Itoa(port)))
		if err != nil {
			return "", err
		}
		listeners = append(listeners, secure)
		certificate, err := tlsconfig.SelfSigned(address)
		if err != nil {
			return "", err
		}
		listeners[len(listeners)-1] = tls.NewListener(secure, certificate)
	}
	configuration, err := config.Local(options)
	if err != nil {
		return "", err
	}
	server, err = serverapp.New(serverapp.Options{Config: configuration, Assets: webassets.FS(), Listeners: listeners})
	if err != nil {
		return "", err
	}
	if _, err = server.Listen(r.ctx); err != nil {
		return "", err
	}
	target = launcher.LocalEntryURL("http://127.0.0.1:"+strconv.Itoa(port)+"/", selection.LocalAccessPassword, r.control.Endpoint().Port)
	targetURL, _ := url.Parse(target)
	r.configMu.Lock()
	if r.ctx.Err() != nil {
		r.configMu.Unlock()
		return "", r.ctx.Err()
	}
	if err = r.syncAllowedOriginsLocked(targetURL.Scheme + "://" + targetURL.Host); err != nil {
		r.configMu.Unlock()
		return "", err
	}
	r.server, r.tunnel, r.url = server, tunnel, target
	r.invitation = config.Origin(configuration.PublicBaseURL)
	committed = true
	r.configMu.Unlock()
	return target, nil
}

func endRuntimeServer(server *serverapp.Server) error {
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	err := server.End(ctx)
	if errors.Is(err, context.Canceled) || errors.Is(err, http.ErrServerClosed) {
		return nil
	}
	return err
}

func (r *Runtime) watchRoom(server *serverapp.Server, tunnel *publictunnel.Process) error {
	var tunnelDone <-chan struct{}
	if tunnel != nil {
		tunnelDone = tunnel.Done()
	}
	reason := failure.LocalServer
	select {
	case <-r.ctx.Done():
	case <-server.Done():
	case <-tunnelDone:
		reason = failure.TunnelStopped
	}
	err := endRuntimeServer(server)
	if tunnel != nil {
		err = errors.Join(err, tunnel.Close())
	}
	r.configMu.Lock()
	origin := ""
	if r.server == server {
		if r.url != "" {
			origin = r.localOrigin()
		}
		r.server, r.tunnel, r.url = nil, nil, ""
		r.invitation = ""
	}
	r.configMu.Unlock()
	if origin != "" {
		retireErr := r.control.RemoveAllowedOrigin(origin)
		// Whole-runtime cancellation also cancels this permission wait. Close
		// joins control cleanup with its own deadline after launchDone instead.
		if r.ctx.Err() == nil {
			err = errors.Join(err, retireErr)
		}
	}
	if r.ctx.Err() != nil {
		return err
	}
	return errors.Join(reason, err)
}

func (r *Runtime) watchServices() {
	var reason failure.Reason
	select {
	case <-r.ctx.Done():
		return
	case <-r.launcher.Done():
		reason = failure.Launcher
	case <-r.control.Done():
		reason = failure.NativeControl
	}
	r.stop(reason)
}

func (r *Runtime) stop(reason failure.Reason) {
	if r.ctx.Err() != nil {
		return
	}
	if err := r.close(reason); err != nil {
		slog.Warn("mobile runtime cleanup failed", "error", err)
	}
}

// Sites retain the desktop configuration and exact-origin approval owner.
func (r *Runtime) approveSite(value string) (string, error) {
	site, err := appconfig.NormalizeSite(value)
	if err != nil || !strings.HasPrefix(site, "https://") {
		return "", errors.New("Enter an HTTPS Piik site origin")
	}
	r.configMu.Lock()
	sites := r.config.ApprovedSites()
	for _, current := range sites {
		if current == site {
			r.configMu.Unlock()
			return site, nil
		}
	}
	next := r.config
	next.SetApprovedSites(append(sites, site))
	if err = appconfig.Save(r.configPath, next); err != nil {
		r.configMu.Unlock()
		return "", err
	}
	r.config = next
	err = r.syncAllowedOriginsLocked()
	r.configMu.Unlock()
	r.capture.platform.SiteAccessChanged()
	return site, err
}
func (r *Runtime) revokeSite(value string) error {
	r.configMu.Lock()
	var sites []string
	for _, site := range r.config.ApprovedSites() {
		if site != value {
			sites = append(sites, site)
		}
	}
	next := r.config
	next.SetApprovedSites(sites)
	if err := appconfig.Save(r.configPath, next); err != nil {
		r.configMu.Unlock()
		return err
	}
	r.config = next
	err := r.syncAllowedOriginsLocked()
	r.configMu.Unlock()
	r.capture.platform.SiteAccessChanged()
	return err
}

// Caller holds configMu through the permission commit, so room startup cannot
// replay a stale Site snapshot or discard the newly installed local origin.
func (r *Runtime) syncAllowedOriginsLocked(pendingOrigins ...string) error {
	origins := append(r.localOriginsLocked(), pendingOrigins...)
	return r.control.SetAllowedOrigins(append(origins, r.config.ApprovedSites()...))
}

func (r *Runtime) localOrigins() []string {
	r.configMu.Lock()
	defer r.configMu.Unlock()
	return r.localOriginsLocked()
}

func (r *Runtime) localOriginsLocked() []string {
	origins := []string{}
	if r.url != "" {
		origins = append(origins, r.localOrigin())
	}
	if r.launcher != nil {
		u, _ := url.Parse(r.launcher.URL())
		origins = append(origins, u.Scheme+"://"+u.Host)
	}
	return origins
}
func (r *Runtime) localOrigin() string { u, _ := url.Parse(r.url); return u.Scheme + "://" + u.Host }
func (r *Runtime) TrustedURL(value string) bool {
	u, err := url.Parse(value)
	if err != nil || u.User != nil {
		return false
	}
	origin, err := appconfig.NormalizeSite(u.Scheme + "://" + u.Host)
	if err != nil {
		return false
	}
	for _, local := range r.localOrigins() {
		if origin == local {
			return true
		}
	}
	r.configMu.Lock()
	defer r.configMu.Unlock()
	for _, site := range r.config.ApprovedSites() {
		if site == origin {
			return true
		}
	}
	return false
}

func (r *Runtime) Close() error {
	return r.close("")
}

func (r *Runtime) close(reason failure.Reason) error {
	closed := false
	r.once.Do(func() {
		closed = true
		r.cancel()
		if r.launchDone != nil {
			<-r.launchDone
		}
		r.configMu.Lock()
		server := r.server
		tunnel := r.tunnel
		r.configMu.Unlock()
		if server != nil {
			r.closeErr = errors.Join(r.closeErr, endRuntimeServer(server))
		}
		if tunnel != nil {
			r.closeErr = errors.Join(r.closeErr, tunnel.Close())
		}
		if r.control != nil {
			r.closeErr = errors.Join(r.closeErr, r.control.Close())
		}
		if r.launcher != nil {
			r.closeErr = errors.Join(r.closeErr, r.launcher.Close())
		}
		r.capture.mu.Lock()
		streams := make([]*captureStream, 0, len(r.capture.streams))
		for _, s := range r.capture.streams {
			streams = append(streams, s)
		}
		r.capture.mu.Unlock()
		for _, s := range streams {
			r.closeErr = errors.Join(r.closeErr, s.Close())
		}
	})
	if closed && reason != "" {
		r.capture.platform.RuntimeStopped(string(reason))
	}
	return r.closeErr
}
