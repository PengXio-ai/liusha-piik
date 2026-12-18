// Package bridge binds mobile capture to Piik's existing native session.
package bridge

import (
	"context"
	"encoding/json"
	"errors"
	"io"
	"sync"
	"sync/atomic"
	"time"

	"github.com/TNTcraftHIM/Piik/internal/app/nativeaudio"
	"github.com/TNTcraftHIM/Piik/internal/app/nativecapture"
	"github.com/TNTcraftHIM/Piik/internal/app/nativehost"
	"github.com/TNTcraftHIM/Piik/internal/media/encoded"
)

// Platform runs Platform-owned permission and codec work on its appropriate threads.
// Byte buffers are copied before returning from a platform callback.
type Platform interface {
	StartVideo(id int64, configuration string)
	PreparationDone(id int64)
	StartAudio(id int64)
	StartMicrophone(id int64, deviceID string)
	Microphones() (string, error)
	Control(id int64, command string, layer int64, value int64)
	Stop(id int64)
	SiteAccessChanged()
	RuntimeStopped(reason string)
}

type capture struct {
	platform    Platform
	multiOutput bool
	encoders    []encoderCapability
	mu          sync.Mutex
	next        int64
	streams     map[int64]*captureStream
}

// Bounds on the hand-off from platform callbacks to the single session reader.
//
// Both ends are constrained. The producer is an OH_VideoEncoder output callback
// or an OH_AudioCapturer read callback: threads the platform owns, which may not
// be parked. The consumer is one goroutine that also packages every access unit
// for every subscribed edge, so its service time is set by the slowest peer and
// has no upper bound. A blocking channel between the two therefore converts a
// slow peer into a stalled encoder, and a stalled capturer into the dropouts
// listeners hear as "the sound keeps breaking up".
const (
	captureQueueDepth = 16
	captureAudioDepth = 8
	// keyFrameRecovery bounds how often a lossy hand-off asks for a fresh IDR.
	// A dropped access unit cannot be resumed mid-GOP, but asking on every
	// backlogged tick would turn a full queue into an IDR storm.
	keyFrameRecovery = 200 * time.Millisecond
)

// frameRing is a fixed-size FIFO with no allocation on push or pop, which is
// what lets a platform callback enqueue without taking a lock of its own.
type frameRing struct {
	slots []nativecapture.Frame
	head  int
	count int
}

func newFrameRing(depth int) frameRing {
	return frameRing{slots: make([]nativecapture.Frame, depth)}
}

func (r *frameRing) push(frame nativecapture.Frame) {
	r.slots[(r.head+r.count)%len(r.slots)] = frame
	r.count++
}

func (r *frameRing) pop() (nativecapture.Frame, bool) {
	if r.count == 0 {
		return nativecapture.Frame{}, false
	}
	frame := r.slots[r.head]
	r.slots[r.head] = nativecapture.Frame{}
	r.head = (r.head + 1) % len(r.slots)
	r.count--
	return frame, true
}

// popOldestVideo retires the oldest picture, leaving the clock ticks in place.
// Dropping a clock tick instead would cost the same frame twice: the session
// advances its input clock from those ticks and rejects any access unit whose
// timestamp it has not seen.
func (r *frameRing) popOldestVideo() bool {
	for offset := 0; offset < r.count; offset++ {
		index := (r.head + offset) % len(r.slots)
		if kind := r.slots[index].Kind; kind != nativecapture.FrameH264 && kind != nativecapture.FrameVP8 {
			continue
		}
		for shift := offset; shift < r.count-1; shift++ {
			from := (r.head + shift + 1) % len(r.slots)
			to := (r.head + shift) % len(r.slots)
			r.slots[to] = r.slots[from]
		}
		r.slots[(r.head+r.count-1)%len(r.slots)] = nativecapture.Frame{}
		r.count--
		return true
	}
	return false
}

type captureStream struct {
	owner         *capture
	id            int64
	ctx           context.Context
	cancel        context.CancelCauseFunc
	outputs       []nativecapture.OutputProfile
	once          sync.Once
	format        atomic.Uint64
	ready         chan struct{}
	readyOnce     sync.Once
	codec         atomic.Uint32
	requested     string
	videoMu       sync.Mutex
	inputPTS      time.Duration
	hasInput      bool
	firstInputPTS time.Duration
	inputReady    bool
	// The two rings are pulled apart because their loss policies differ: a
	// picture may be retired, a clock tick may not. A stream carries one class
	// or the other — the session fails a video pump that receives PCM — so the
	// reader never has to interleave an order between them.
	queueMu      sync.Mutex
	frames       frameRing
	audio        frameRing
	needKeyFrame bool
	signal       chan struct{}
	keyRequested time.Time
}

func (c *capture) stream(ctx context.Context, outputs []nativecapture.OutputProfile) *captureStream {
	c.mu.Lock()
	defer c.mu.Unlock()
	c.next++
	ctx, cancel := context.WithCancelCause(ctx)
	s := &captureStream{owner: c, id: c.next, ctx: ctx, cancel: cancel, outputs: outputs, ready: make(chan struct{}),
		signal: make(chan struct{}, 1)}
	s.frames = newFrameRing(captureQueueDepth)
	s.audio = newFrameRing(captureAudioDepth)
	c.streams[s.id] = s
	go func() { <-ctx.Done(); _ = s.Close() }()
	return s
}

func (c *capture) Video(ctx context.Context, options nativecapture.VideoOptions) (nativehost.CaptureStream, error) {
	available := false
	for _, encoder := range c.encoders {
		if options.Codec == "auto" || options.Codec == encoder.Codec {
			available = true
			break
		}
	}
	if !available {
		return nil, errors.New("requested mobile encoder is unavailable")
	}
	output := nativecapture.OutputProfile{Width: options.Profile.Width, Height: options.Profile.Height, Framerate: options.Profile.Framerate, Bitrate: options.Profile.Bitrate}
	outputs := []nativecapture.OutputProfile{output}
	if c.multiOutput {
		outputs = nativecapture.ScreenShareOutputs(options.Profile)
		for range options.OutputGroups {
			outputs = append(outputs, outputs[0])
		}
	}
	s := c.stream(ctx, outputs)
	s.requested = options.Codec
	// A "picker" target means "let the platform ask the user which surface to
	// share". The HarmonyOS shell reads this flag and arms the system source
	// chooser; without it the recorder silently captures the whole home screen,
	// which is exactly the bug where the share button jumped straight to a
	// full-screen preview and the chooser never appeared.
	configuration, _ := json.Marshal(struct {
		nativecapture.OutputProfile
		Codec   string                        `json:"codec"`
		Picker  bool                          `json:"picker"`
		Outputs []nativecapture.OutputProfile `json:"outputs,omitempty"`
	}{output, options.Codec, options.Target.Kind == "picker", outputs})
	c.platform.StartVideo(s.id, string(configuration))
	return s, nil
}

func (c *capture) Audio(ctx context.Context, _ nativecapture.CaptureTarget, excluded *nativecapture.CaptureTarget) (nativehost.CaptureStream, error) {
	if excluded != nil {
		return nil, errors.New("mobile source exclusion is unavailable")
	}
	s := c.stream(ctx, nil)
	c.platform.StartAudio(s.id)
	select {
	case <-s.ctx.Done():
		return nil, errors.New("mobile playback audio is unavailable")
	case <-s.ready:
		return s, nil
	}
}
func (c *capture) Microphone(ctx context.Context, device string) (nativehost.CaptureStream, error) {
	s := c.stream(ctx, nil)
	c.platform.StartMicrophone(s.id, device)
	select {
	case <-s.ctx.Done():
		return nil, errors.New("mobile commentary microphone is unavailable")
	case <-s.ready:
		return s, nil
	}
}
func (c *capture) ListSources(context.Context) ([]nativecapture.CaptureTarget, error) {
	return []nativecapture.CaptureTarget{{Kind: "picker", SourceID: "1", Title: "Screen"}}, nil
}
func (c *capture) PreviewSource(context.Context, nativecapture.CaptureTarget) ([]byte, error) {
	return nil, errors.New("mobile screen preview is unavailable before system consent")
}
// The handshake that answers this is synchronous across the cgo boundary: Go
// asks, ArkTS answers. The runtime is built on a goroutine while the page is
// still mounting, and an answer that arrives after the deadline used to be
// treated as "this device has no microphone" — a conclusion the page then acted
// on for the rest of the process, because the capability is published once at
// creation. A bounded retry rides out that startup race; a genuinely absent
// device still fails every attempt and keeps the honest answer.
const microphoneHandshakeAttempts = 3

func (c *capture) ListMicrophones(ctx context.Context) ([]nativecapture.Microphone, error) {
	var lastErr error
	for attempt := 0; attempt < microphoneHandshakeAttempts; attempt++ {
		if err := ctx.Err(); err != nil {
			return nil, err
		}
		payload, err := c.platform.Microphones()
		if err != nil {
			lastErr = err
			// A short pause before asking again: the page is mounting, and
			// hammering the same queue only delays the answer that is coming.
			select {
			case <-ctx.Done():
				return nil, ctx.Err()
			case <-time.After(time.Duration(attempt+1) * 100 * time.Millisecond):
			}
			continue
		}
		var devices []nativecapture.Microphone
		if json.Unmarshal([]byte(payload), &devices) != nil || devices == nil || len(devices) > 64 {
			return nil, errors.New("mobile microphone list is invalid")
		}
		for _, device := range devices {
			if device.ID == "" || !nativecapture.ValidDeviceID(device.ID) || device.Label == "" || len(device.Label) > 512 {
				return nil, errors.New("mobile microphone identity is invalid")
			}
		}
		return devices, nil
	}
	return nil, lastErr
}

func (s *captureStream) Read() (nativecapture.Frame, error) {
	for {
		// Reading without the lock keeps the session's hot path off a mutex the
		// platform callbacks also take, and the signal channel turns an empty
		// ring into a wait instead of a spin.
		if frame, ok := s.take(); ok {
			return frame, nil
		}
		select {
		case <-s.ctx.Done():
			if errors.Is(context.Cause(s.ctx), nativecapture.ErrSourceCanceled) {
				return nativecapture.Frame{}, nativecapture.ErrSourceCanceled
			}
			return nativecapture.Frame{}, io.EOF
		case <-s.signal:
		}
	}
}

// take pops one frame, letting audio win a tie. Video is the class that can be
// thinned; sound cannot, because every PCM frame carries a fixed slice of time
// and a hole in it is audible.
func (s *captureStream) take() (nativecapture.Frame, bool) {
	s.queueMu.Lock()
	defer s.queueMu.Unlock()
	if frame, ok := s.audio.pop(); ok {
		return frame, true
	}
	return s.frames.pop()
}
func (s *captureStream) Outputs() []nativecapture.OutputProfile {
	return append([]nativecapture.OutputProfile(nil), s.outputs...)
}
func (s *captureStream) PreparationDone() {
	s.owner.platform.PreparationDone(s.id)
}

func (s *captureStream) Close() error {
	s.once.Do(func() {
		s.cancel(nil)
		s.owner.mu.Lock()
		delete(s.owner.streams, s.id)
		s.owner.mu.Unlock()
		s.owner.platform.Stop(s.id)
	})
	return nil
}
func (s *captureStream) RequestKeyFrame(layer int) error {
	s.owner.platform.Control(s.id, "keyframe", int64(layer), 0)
	return nil
}
func (s *captureStream) SetOutputActive(layer int, active bool) error {
	value := int64(0)
	if active {
		value = 1
	}
	s.owner.platform.Control(s.id, "active", int64(layer), value)
	return nil
}
func (s *captureStream) SetOutputBitrate(layer int, bitrate uint32) error {
	s.owner.platform.Control(s.id, "bitrate", int64(layer), int64(bitrate))
	return nil
}

func (c *capture) get(id int64) *captureStream {
	c.mu.Lock()
	defer c.mu.Unlock()
	return c.streams[id]
}

func (r *Runtime) CaptureCurrent(id int64) bool { return r.capture.get(id) != nil }

// push hands a frame to the session reader without ever blocking the platform
// callback that produced it.
//
// The old hand-off was a blocking channel, which made a slow edge into a stalled
// encoder: session packaging has no upper bound on its service time, so once a
// peer fell behind the buffer filled and the callback parked — inside
// OH_VideoEncoder's output thread, or inside OH_AudioCapturer's read thread.
// The second case is the one listeners noticed, because a parked capturer stops
// draining the platform and the frames it was carrying are simply lost.
//
// Overflow retires the oldest picture instead of refusing the newest. A backlog
// replayed in order is the same picture, later, so the newest is what a viewer
// wants. Losing the oldest access unit does break the GOP, so one key frame is
// requested per gap — rate limited, because a storm of IDRs costs more than the
// frames it replaces.
func (s *captureStream) push(frame nativecapture.Frame) bool {
	if s.ctx.Err() != nil {
		return false
	}
	queue := &s.frames
	if frame.Kind == nativecapture.FramePCM {
		queue = &s.audio
	}
	lossy := false
	s.queueMu.Lock()
	if queue.count >= len(queue.slots) {
		if queue == &s.audio || !queue.popOldestVideo() {
			_, _ = queue.pop()
		} else {
			lossy = true
		}
	}
	queue.push(frame)
	if lossy {
		lossy = time.Since(s.keyRequested) >= keyFrameRecovery
		if lossy {
			s.keyRequested = time.Now()
		}
	}
	s.queueMu.Unlock()
	// The key-frame request crosses back into the platform, and the platform's
	// own callback may be the caller above; it must not run under queueMu.
	if lossy {
		s.owner.platform.Control(s.id, "keyframe", int64(frame.Layer), 0)
	}
	select {
	case s.signal <- struct{}{}:
	default:
	}
	return true
}

// VideoReady publishes actual encoder dimensions and profile, not requested capability.
func (r *Runtime) VideoReady(id int64, codec string, width, height int64, profile string) bool {
	s := r.capture.get(id)
	if s == nil || len(s.outputs) == 0 {
		return false
	}
	if (codec != "h264" && codec != "vp8") || (s.requested != "auto" && s.requested != codec) {
		s.Close()
		return false
	}
	kind := uint32(1)
	if codec == "vp8" {
		kind = 2
	}
	if previous := s.codec.Load(); previous != 0 && previous != kind {
		s.Close()
		return false
	}
	// An incompatible prepared encoder has not committed any state. The platform
	// can try another candidate or restore the existing source on this stream.
	if width < 2 || height < 2 || width > int64(s.outputs[min(1, len(s.outputs)-1)].Width) || height > int64(s.outputs[min(1, len(s.outputs)-1)].Height) || !nativecapture.ValidVideoSize(uint32(width), uint32(height)) || (codec == "h264" && !nativecapture.SupportedH264ProfileLevelID(profile)) || (codec == "vp8" && profile != "") {
		return false
	}
	s.codec.Store(kind)
	s.format.Store(uint64(width)<<32 | uint64(height))
	state := nativehost.CaptureState{State: "active", HardwareOnly: codec == "h264", Codec: codec, Width: uint32(width), Height: uint32(height), FPS: s.outputs[min(1, len(s.outputs)-1)].Framerate, ProfileLevelID: profile, Outputs: s.outputs}
	data, _ := json.Marshal(state)
	s.videoMu.Lock()
	defer s.videoMu.Unlock()
	if !s.push(nativecapture.Frame{Kind: nativecapture.FrameStatus, Data: data}) {
		return false
	}
	if !s.inputReady {
		s.inputReady = true
		if s.hasInput {
			if !s.push(nativecapture.Frame{Kind: nativecapture.FrameBegin, Timestamp: s.firstInputPTS}) {
				return false
			}
			if s.inputPTS > s.firstInputPTS {
				return s.push(nativecapture.Frame{Kind: nativecapture.FrameBegin, Timestamp: s.inputPTS})
			}
		}
	}
	return true
}

// Video accepts a complete codec access unit; AVC recovery includes SPS/PPS.
func (r *Runtime) Video(id int64, data []byte, ptsMicros, durationMicros int64, key bool) {
	s := r.capture.get(id)
	if s == nil {
		return
	}
	format := s.format.Load()
	// A frame may legitimately arrive before the encoder publishes its format:
	// the recorder starts producing the moment the platform starts it, while the
	// announcement travels back through the shell. Dropping it costs one frame;
	// closing the stream there would fail a capture that is working perfectly,
	// which is exactly how a healthy share turned into start-share/rejected.
	if format == 0 {
		return
	}
	if len(data) == 0 || len(data) > encoded.MaxAccessUnitBytes || ptsMicros < 0 || durationMicros <= 0 {
		s.Close()
		return
	}
	r.VideoInput(id, ptsMicros)
	r.VideoLayer(id, int64(min(1, len(s.outputs)-1)), data, ptsMicros, durationMicros, int64(format>>32), int64(uint32(format)), key)
}

// VideoLayerReady admits optional encoders without replacing capture authority.
func (r *Runtime) VideoLayerReady(id, layer int64, codec string, width, height int64, profile string) bool {
	s := r.capture.get(id)
	if s == nil || layer < 0 || layer >= int64(len(s.outputs)) || s.format.Load() == 0 {
		return false
	}
	if (s.codec.Load() == 1 && codec != "h264") || (s.codec.Load() == 2 && codec != "vp8") {
		return false
	}
	output := s.outputs[layer]
	return width >= 2 && height >= 2 && width <= int64(output.Width) && height <= int64(output.Height) && nativecapture.ValidVideoSize(uint32(width), uint32(height)) && ((codec == "h264" && nativecapture.SupportedH264ProfileLevelID(profile)) || (codec == "vp8" && profile == ""))
}

// VideoInput advances the single capture-image clock before encoder submission.
func (r *Runtime) VideoInput(id, ptsMicros int64) {
	s := r.capture.get(id)
	if s == nil || ptsMicros < 0 {
		return
	}
	s.videoMu.Lock()
	defer s.videoMu.Unlock()
	pts := time.Duration(ptsMicros) * time.Microsecond
	if s.hasInput && pts <= s.inputPTS {
		return
	}
	if !s.hasInput {
		s.firstInputPTS = pts
	}
	s.hasInput, s.inputPTS = true, pts
	if s.inputReady {
		s.push(nativecapture.Frame{Kind: nativecapture.FrameBegin, Timestamp: pts})
	}
}

// VideoLayer preserves one capture timeline across independently completing encoders.
func (r *Runtime) VideoLayer(id, layer int64, data []byte, ptsMicros, durationMicros, width, height int64, key bool) {
	s := r.capture.get(id)
	if s == nil {
		return
	}
	if layer < 0 || layer >= int64(len(s.outputs)) || s.format.Load() == 0 || len(data) == 0 || len(data) > encoded.MaxAccessUnitBytes || ptsMicros < 0 || durationMicros <= 0 || width < 2 || height < 2 || width > int64(s.outputs[layer].Width) || height > int64(s.outputs[layer].Height) || !nativecapture.ValidVideoSize(uint32(width), uint32(height)) {
		s.Close()
		return
	}
	s.videoMu.Lock()
	defer s.videoMu.Unlock()
	pts := time.Duration(ptsMicros) * time.Microsecond
	kind := nativecapture.FrameH264
	if s.codec.Load() == 2 {
		kind = nativecapture.FrameVP8
	}
	s.push(nativecapture.Frame{Kind: kind, Layer: int(layer), Width: uint32(width), Height: uint32(height), Data: append([]byte(nil), data...), Timestamp: pts, Duration: time.Duration(durationMicros) * time.Microsecond, KeyFrame: key})
}

// VideoLayerUnavailable retires optional output demand through the shared planner.
func (r *Runtime) VideoLayerUnavailable(id, layer int64) {
	s := r.capture.get(id)
	if s == nil || layer < 0 || layer >= int64(len(s.outputs)) {
		return
	}
	if layer == int64(min(1, len(s.outputs)-1)) {
		s.Close()
		return
	}
	s.push(nativecapture.Frame{Kind: nativecapture.FrameLayerUnavailable, Layer: int(layer)})
}

func (r *Runtime) Audio(id int64, data []byte) {
	s := r.capture.get(id)
	if s != nil {
		if len(data) != nativeaudio.FrameBytes {
			s.Close()
			return
		}
		s.push(nativecapture.Frame{Kind: nativecapture.FramePCM, Data: append([]byte(nil), data...), Duration: 20 * time.Millisecond})
	}
}
func (r *Runtime) AudioReady(id int64) {
	if s := r.capture.get(id); s != nil {
		s.readyOnce.Do(func() { close(s.ready) })
	}
}

// CaptureCanceled is only for an explicit dismissal of system source selection.
func (r *Runtime) CaptureCanceled(id int64) {
	if s := r.capture.get(id); s != nil {
		s.cancel(nativecapture.ErrSourceCanceled)
		_ = s.Close()
	}
}

func (r *Runtime) CaptureEnded(id int64) {
	if s := r.capture.get(id); s != nil {
		_ = s.Close()
	}
}
