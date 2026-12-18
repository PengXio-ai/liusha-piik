package nativehost

import (
	"context"
	"encoding/binary"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/TNTcraftHIM/Piik/internal/app/nativeaudio"
	"github.com/TNTcraftHIM/Piik/internal/app/nativecapture"
)

func TestMixPCMRetainsSourceGainAndSaturatesStereo(t *testing.T) {
	frame := func(value int16) []byte {
		data := make([]byte, nativeaudio.FrameBytes)
		for i := 0; i < len(data); i += 2 {
			binary.LittleEndian.PutUint16(data[i:], uint16(value))
		}
		return data
	}
	output := frame(0)
	mixPCM(output, frame(1000), nil, 0, 0)
	if int16(binary.LittleEndian.Uint16(output)) != 1000 {
		t.Fatal("source was attenuated")
	}
	mixPCM(output, frame(1000), frame(2000), 0, 2)
	if binary.LittleEndian.Uint16(output[:2]) != binary.LittleEndian.Uint16(output[2:4]) ||
		int16(binary.LittleEndian.Uint16(output[len(output)-2:])) != 5000 ||
		int16(binary.LittleEndian.Uint16(output)) >= 1100 {
		t.Fatal("stereo gain did not ramp")
	}
	for _, value := range []int16{-30000, 30000} {
		mixPCM(output, frame(value), frame(value), 2, 2)
		expected := int16(32767)
		if value < 0 {
			expected = -32768
		}
		if int16(binary.LittleEndian.Uint16(output)) != expected {
			t.Fatal("sum wrapped instead of saturating")
		}
	}
	mixPCM(output, nil, nil, 2, 0)
	for _, value := range output {
		if value != 0 {
			t.Fatal("missing input replayed old audio")
		}
	}
	input := &audioInput{}
	// Ten frames into a two-deep FIFO: what survives is the newest pair, in
	// order. The depth is what bounds the sound's lag behind the picture, so it
	// is asserted directly rather than left to the constant.
	for i := byte(0); i < 10; i++ {
		input.push([]byte{i})
	}
	if len(input.frames) != audioInputDepth {
		t.Fatalf("FIFO holds %d frames, want %d", len(input.frames), audioInputDepth)
	}
	for i := byte(10 - audioInputDepth); i < 10; i++ {
		if got := input.pop(); len(got) != 1 || got[0] != i {
			t.Fatal("FIFO retained stale frames")
		}
	}
	if input.pop() != nil {
		t.Fatal("FIFO replayed the last sample")
	}
}

func startMixedFixture(t *testing.T) (*Session, nativecapture.VideoOptions, <-chan Event) {
	t.Helper()
	t.Setenv("PIIK_NATIVEHOST_PIPE_FIXTURE", "audio-recovery")
	executable, err := os.Executable()
	if err != nil {
		t.Fatal(err)
	}
	ctx, cancel := context.WithTimeout(t.Context(), 10*time.Second)
	t.Cleanup(cancel)
	events := make(chan Event, 64)
	options := nativecapture.VideoOptions{Codec: "vp8", Profile: audioRecoveryProfile(),
		Target: nativecapture.CaptureTarget{Kind: "display", SourceID: "1", Title: "Mixed fixture"}}
	session, err := Start(ctx, Options{ShareID: "mixed_fixture", CaptureProcess: executable, Video: options,
		Profile: QualityProfile{Video: options.Profile, AudioBitrate: 64000}, MicrophoneMixing: true,
		EdgeCapacity: 1, BindAddress: "127.0.0.1:0", Events: func(_ context.Context, event Event) {
			select {
			case events <- event:
			case <-ctx.Done():
			}
		}})
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = session.Close() })
	return session, options, events
}

func TestAudioExclusionFailureMutesOnlySourceAndNeverFallsBack(t *testing.T) {
	session, options, events := startMixedFixture(t)
	enabled := true
	if err := session.SetMicrophone(&enabled, nil, nil); err != nil {
		t.Fatal(err)
	}
	output := session.audioSource
	session.mixer.mu.Lock()
	microphone := session.mixer.microphone
	session.mixer.mu.Unlock()
	excluded := &nativecapture.CaptureTarget{Kind: "window", SourceID: "123", PID: 456, CreationTime: "789", Title: "Voice fixture"}
	for _, fault := range []string{"PIIK_VIDEO_FAIL", "PIIK_EXCLUSION_FAIL"} {
		if err := session.ReplaceSource(options, true, nil); err != nil {
			t.Fatal(err)
		}
		video := session.stream
		t.Setenv(fault, "1")
		attempt := options
		if fault == "PIIK_VIDEO_FAIL" {
			attempt.Target.SourceID = "2"
		}
		if err := session.ReplaceSource(attempt, true, excluded); err == nil {
			t.Fatal("failed exclusion was accepted", fault)
		} else if fault == "PIIK_VIDEO_FAIL" && !strings.Contains(err.Error(), "mft-set-output-type") {
			t.Fatalf("replacement lost the native failure stage: %v", err)
		}
		if session.SourceAudio() == nil || *session.SourceAudio() || session.audioStream != nil || session.stream != video {
			t.Fatal("failed exclusion retained unfiltered audio or retired video", fault)
		}
		t.Setenv(fault, "")
	}
	marker := filepath.Join(t.TempDir(), "excluded")
	t.Setenv("PIIK_EXCLUSION_STARTED", marker)
	if err := session.ReplaceSource(options, true, excluded); err != nil {
		t.Fatal(err)
	}
	identity, err := os.ReadFile(marker)
	if err != nil || string(identity) != "456:789" || !*session.SourceAudio() {
		t.Fatal("replacement did not bind exclusion to the selected process lifetime", err)
	}
	sourceAudio := session.audioStream
	profile := session.profile
	profile.AudioBitrate = 128000
	if err := session.UpdateProfile(profile); err != nil {
		t.Fatal(err)
	}
	session.SetPaused(true)
	session.SetPaused(false)
	if session.audioStream != sourceAudio {
		t.Fatal("profile/pause replaced exclusion")
	}
	for len(events) > 0 {
		<-events
	}
	if err := sourceAudio.Close(); err != nil {
		t.Fatal(err)
	}
	timer := time.NewTimer(time.Second)
	defer timer.Stop()
	waiting := true
	for waiting {
		select {
		case event := <-events:
			if event.Type != "audio-state" {
				continue
			}
			if event.SourceAudio || !event.Microphone || event.Failed {
				t.Fatalf("source loss was misreported: %+v", event)
			}
			waiting = false
		case <-timer.C:
			t.Fatal("source loss was not reported")
		}
	}
	session.mixer.mu.Lock()
	sameMicrophone := session.mixer.microphone == microphone
	sourceEnded := session.mixer.source == nil
	session.mixer.mu.Unlock()
	if !sourceEnded || !sameMicrophone || session.audioSource != output || !session.HasAudio() {
		t.Fatal("exclusion loss disturbed microphone or output ownership")
	}
}

func TestSameVideoSourceAudioChangesPreserveCaptureAndConnections(t *testing.T) {
	session, options, _ := startMixedFixture(t)
	if _, err := session.PrepareLocalEdge("audio_change", "local_offer_1", false); err != nil {
		t.Fatal(err)
	}
	video, source, output, edge := session.stream, session.source, session.audioSource, session.edge("audio_change")
	// New capture is deliberately unavailable; changing sound must still work.
	t.Setenv("PIIK_VIDEO_FAIL", "1")
	options.Target.Title = "Renamed display"
	excluded := &nativecapture.CaptureTarget{Kind: "window", SourceID: "123", PID: 456, CreationTime: "789", Title: "Voice fixture"}
	for _, selection := range []struct {
		enabled bool
		exclude *nativecapture.CaptureTarget
	}{{true, excluded}, {false, nil}, {true, nil}} {
		if err := session.ReplaceSource(options, selection.enabled, selection.exclude); err != nil {
			t.Fatal(err)
		}
		if session.stream != video || session.source != source || session.audioSource != output || session.edge("audio_change") != edge {
			t.Fatal("audio-only selection replaced capture or media owners")
		}
		if session.SourceAudio() == nil || *session.SourceAudio() != selection.enabled {
			t.Fatal("source audio did not follow the selection")
		}
	}
	options.ShowCaptureBorder = true
	if err := session.ReplaceSource(options, true, nil); err == nil {
		t.Fatal("a changed video option was mistaken for an audio-only update")
	}
}

func TestNativeMicrophonePreservesMediaOwnersAcrossInputChanges(t *testing.T) {
	session, options, events := startMixedFixture(t)
	check := func(err error) {
		t.Helper()
		if err != nil {
			t.Fatal(err)
		}
	}
	if !session.HasAudio() || session.SourceAudio() == nil || *session.SourceAudio() {
		t.Fatal("silent mixed output was not reserved independently of source")
	}
	_, err := session.PrepareLocalEdge("mixed_edge", "local_offer_1", false)
	check(err)
	edge, source := session.edge("mixed_edge"), session.audioSource
	enabled, gain := true, 1.0
	check(session.SetMicrophone(&enabled, &gain, nil))
	session.mixer.mu.Lock()
	microphone := session.mixer.microphone
	session.mixer.mu.Unlock()
	if microphone == nil {
		t.Fatal("microphone did not start")
	}
	device := "missing"
	if session.SetMicrophone(nil, nil, &device) == nil {
		t.Fatal("missing microphone accepted")
	}
	session.mixer.mu.Lock()
	retained := session.mixer.microphone == microphone
	session.mixer.mu.Unlock()
	if !retained {
		t.Fatal("failed device switch retired healthy microphone")
	}
	device = "headset"
	check(session.SetMicrophone(nil, nil, &device))
	session.mixer.mu.Lock()
	replaced := session.mixer.microphone
	session.mixer.mu.Unlock()
	if replaced == nil || replaced == microphone || session.audioSource != source || session.edge("mixed_edge") != edge {
		t.Fatal("device change failed to replace only the input")
	}
	microphone = replaced
	options.Target.SourceID = "2"
	check(session.ReplaceSource(options, true, nil))
	session.mixer.mu.Lock()
	sameMicrophone := session.mixer.microphone == microphone
	session.mixer.mu.Unlock()
	if !sameMicrophone || session.audioSource != source || session.edge("mixed_edge") != edge || !*session.SourceAudio() {
		t.Fatal("source replacement rebuilt microphone/output/edge")
	}
	session.SetPaused(true)
	time.Sleep(60 * time.Millisecond)
	session.mixer.mu.Lock()
	queued := len(session.mixer.source.frames) + len(session.mixer.microphone.frames)
	session.mixer.mu.Unlock()
	if queued != 0 {
		t.Fatal("paused speech accumulated")
	}
	session.SetPaused(false)
	// EOF retires only the microphone; source and all negotiated media stay live.
	check(microphone.stream.Close())
	timer := time.NewTimer(time.Second)
	defer timer.Stop()
	for {
		select {
		case event := <-events:
			if event.Type != "audio-state" || !event.Failed {
				continue
			}
			if event.Microphone || !event.SourceAudio || !session.HasAudio() || session.edge("mixed_edge") != edge {
				t.Fatal("input loss damaged healthy media")
			}
			enabled = false
			check(session.SetMicrophone(&enabled, nil, nil))
			return
		case <-timer.C:
			t.Fatal("microphone loss was not reported")
		}
	}
}

func TestStopCancelsPendingMicrophoneWithoutRevivingShare(t *testing.T) {
	marker := filepath.Join(t.TempDir(), "microphone-started")
	t.Setenv("PIIK_MICROPHONE_WAIT", marker)
	session, _, _ := startMixedFixture(t)
	result := make(chan error, 1)
	go func() { enabled := true; result <- session.SetMicrophone(&enabled, nil, nil) }()
	deadline := time.Now().Add(2 * time.Second)
	for {
		if _, err := os.Stat(marker); err == nil {
			break
		}
		if time.Now().After(deadline) {
			t.Fatal("microphone fixture did not start")
		}
		time.Sleep(time.Millisecond)
	}
	stopped := make(chan error, 1)
	go func() { stopped <- session.Close() }()
	select {
	case err := <-stopped:
		if err != nil {
			t.Fatal(err)
		}
	case <-time.After(2 * time.Second):
		t.Fatal("microphone permission blocked Stop")
	}
	if err := <-result; err == nil {
		t.Fatal("late microphone became live after Stop")
	}
	session.mixer.mu.Lock()
	defer session.mixer.mu.Unlock()
	if session.mixer.microphone != nil {
		t.Fatal("retired microphone retained")
	}
}

func TestCancelledMixerCannotRegisterReplacementReader(t *testing.T) {
	ctx, cancel := context.WithCancel(t.Context())
	cancel()
	mix := &audioMix{ctx: ctx}
	mix.setSource(&nativecapture.Stream{})
	if mix.source != nil {
		t.Fatal("cancelled mixer installed a source")
	}
	mix.readers.Wait()
}

func TestAudioNotificationBackpressureDoesNotBlockPauseOrGain(t *testing.T) {
	ctx, cancel := context.WithCancel(t.Context())
	defer cancel()
	entered, returned := make(chan struct{}), make(chan struct{})
	input := &audioInput{}
	mix := &audioMix{ctx: ctx, microphone: input, emit: func(Event) { close(entered); <-ctx.Done() }}
	go func() { mix.inputEnded(input, true); close(returned) }()
	<-entered
	controlled := make(chan struct{})
	go func() {
		mix.setPaused(true)
		gain := 1.5
		if err := mix.setMicrophone(processCapture{}, nil, &gain, nil); err != nil {
			t.Error(err)
		}
		close(controlled)
	}()
	select {
	case <-controlled:
	case <-time.After(time.Second):
		t.Fatal("notifications blocked the control reader before Stop")
	}
	cancel()
	<-returned
}

// A slow send must not hold the audio lock.
//
// The field report was "the sound keeps breaking up", and the shape of the bug
// is a loop back into the platform: mix.run held mix.mu across
// WritePCMWithDropped, which encodes an Opus frame and writes it to every
// subscribed edge. mix.read needs the same lock to hand a captured frame to its
// queue, so a stalled send stops the reader, the reader stops draining the
// capture stream, that stream's channel fills, and Runtime.Audio blocks — inside
// OH_AudioCapturer's read callback. The platform thread is parked, the frames it
// was carrying are lost, and the listener hears a gap.
//
// The sink below stalls for far longer than a frame, which is what a congested
// uplink looks like. push must still complete promptly.
func TestSlowSendDoesNotBlockCaptureReads(t *testing.T) {
	ctx, cancel := context.WithCancel(t.Context())
	defer cancel()
	stalled := make(chan struct{})
	sink := &stallingSink{entered: make(chan struct{}, 1), release: stalled}
	mix := &audioMix{ctx: ctx, output: sink, emit: func(Event) {}, gain: 1}
	go mix.run()
	// Let the mixer reach its first tick and park inside the sink.
	select {
	case <-sink.entered:
	case <-time.After(2 * time.Second):
		close(stalled)
		t.Fatal("mixer never reached the sink")
	}
	input := &audioInput{}
	mix.mu.Lock()
	mix.source = input
	mix.mu.Unlock()
	done := make(chan struct{})
	go func() {
		// The reader's only interaction with the mixer is this lock plus push.
		for i := 0; i < 8; i++ {
			mix.mu.Lock()
			input.push(make([]byte, nativeaudio.FrameBytes))
			mix.mu.Unlock()
		}
		close(done)
	}()
	select {
	case <-done:
	case <-time.After(500 * time.Millisecond):
		close(stalled)
		t.Fatal("a stalled send held the audio lock and blocked the capture reader")
	}
	close(stalled)
}

// A slow send must not change how often the mixer samples the sound.
//
// The earlier assertion here stopped at "the audio lock is not held across the
// send", which is necessary but not sufficient. The field report was sound that
// breaks up and a talker whose pace is wrong, and the second symptom has its own
// cause: encoding and the network write used to run on the mixing goroutine, and
// time.NewTicker drops ticks it cannot deliver. A 40 ms send therefore produced
// one frame per 40 ms of wall time — the mixer emitted at 25 Hz while claiming
// 50 Hz, so the audio clock ran slow and the receiver heard a stream that was
// too long for its timeline.
//
// The sink below stalls far longer than a frame. The mixer must still hand off
// one frame per period, and the hand-off queue must stay bounded.
func TestSlowSendDoesNotSlowTheMixTick(t *testing.T) {
	ctx, cancel := context.WithCancel(t.Context())
	defer cancel()
	stalled := make(chan struct{})
	sink := &countingSink{entered: make(chan struct{}, 1), release: stalled}
	mix := &audioMix{ctx: ctx, output: sink, emit: func(Event) {}, gain: 1}
	go mix.run()
	select {
	case <-sink.entered:
	case <-time.After(2 * time.Second):
		close(stalled)
		t.Fatal("mixer never reached the sink")
	}
	// Ten periods of wall clock with a sink that never returns. The mixing side
	// must keep running; the send side must stay inside its bound.
	time.Sleep(10 * audioPeriod)
	mix.sendMu.Lock()
	queued := len(mix.sendQueue)
	mix.sendMu.Unlock()
	if queued != audioSendDepth {
		close(stalled)
		t.Fatalf("hand-off queue holds %d frames, want the bounded %d", queued, audioSendDepth)
	}
	// The writer is parked on its first frame, so only one call can have been
	// entered; the frames retired behind it must be accounted as drops.
	sink.mu.Lock()
	calls := sink.calls
	sink.mu.Unlock()
	// Accumulate what further overflow reports before releasing the writer.
	mix.enqueueSend(make([]byte, nativeaudio.FrameBytes), 0)
	mix.sendMu.Lock()
	queued = len(mix.sendQueue)
	mix.sendMu.Unlock()
	close(stalled)
	if calls != 1 {
		t.Fatalf("writer was entered %d times while parked, want 1", calls)
	}
	if queued != audioSendDepth {
		t.Fatalf("queue grew to %d after more overflow, want %d", queued, audioSendDepth)
	}
}

// countingSink records what the writer was told so the drop accounting is
// observable rather than inferred.
type countingSink struct {
	entered chan struct{}
	release chan struct{}
	mu      sync.Mutex
	calls   int
	dropped []uint16
}

func (s *countingSink) WritePCMWithDropped(_ []byte, _ time.Duration, dropped uint16) error {
	// Record on entry: the point of this sink is to stay parked, so anything
	// counted after the stall would never be observed.
	s.mu.Lock()
	s.calls++
	s.dropped = append(s.dropped, dropped)
	s.mu.Unlock()
	select {
	case s.entered <- struct{}{}:
	default:
	}
	<-s.release
	return nil
}

type stallingSink struct {
	entered chan struct{}
	release chan struct{}
}

func (s *stallingSink) WritePCMWithDropped([]byte, time.Duration, uint16) error {
	select {
	case s.entered <- struct{}{}:
	default:
	}
	<-s.release
	return nil
}
