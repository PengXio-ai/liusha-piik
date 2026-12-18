package nativehost

import (
	"context"
	"encoding/binary"
	"errors"
	"log/slog"
	"math"
	"sync"
	"time"

	"github.com/TNTcraftHIM/Piik/internal/app/nativeaudio"
	"github.com/TNTcraftHIM/Piik/internal/app/nativecapture"
	"github.com/TNTcraftHIM/Piik/internal/diagnostics"
)

const audioPeriod = 20 * time.Millisecond

// audioSendDepth is how many mixed frames may wait for the encoder and the
// network before the oldest is discarded.
//
// The mixer's job is to sample the sound at exactly audioPeriod. Encoding an
// Opus frame and writing it to every subscribed edge is not bounded by anything
// the mixer controls, so when it ran on the mixing goroutine a congested uplink
// stretched the tick period itself: time.NewTicker drops ticks it cannot
// deliver, so the mixer emitted one frame per 40 ms instead of per 20 ms and the
// audio clock simply ran slow. That is heard as gaps or as a talker who sounds
// wrong, and it got worse exactly when the network did — which is why it kept
// being diagnosed as a transport fault. Three frames is 60 ms of hand-off slack,
// enough to ride out an encoder hiccup without letting the send become a
// latency tail.
const audioSendDepth = 3

// audioSlice is one mixed frame waiting for the send. Buffers are recycled so
// that handing a frame to the writer never allocates on the audio path.
type audioSlice struct {
	pcm     [nativeaudio.FrameBytes]byte
	dropped uint16
}

// audioInputDepth is how many 20 ms frames may sit between the capture reader
// and the mixer's own tick.
//
// This is the number that decides how far the sound trails the picture. The
// reader pushes as fast as the platform delivers and the mixer pops exactly one
// frame per tick, so the queue settles at whatever depth it last reached and
// stays there — it never drains on its own. At the previous depth of four a
// single scheduling hiccup left the audio permanently 60-100 ms behind the
// video, which is past the point where a lip-sync error reads as a technical
// fault. Two frames absorb a late tick (the mixer still has one frame in hand)
// and bound the cost at 20-40 ms, and the trim below is what makes the bound
// real instead of aspirational.
const audioInputDepth = 2

// Each device is resampled by the platform to PCM48 stereo. This bounded FIFO
// absorbs scheduling jitter; it never replays samples or builds a latency tail.
// It does not claim to eliminate long-term drift between hardware clocks.
type audioInput struct {
	stream CaptureStream
	frames [][]byte
}

func (input *audioInput) push(frame []byte) {
	for len(input.frames) >= audioInputDepth {
		// Drop the oldest, keep the newest. Audio is only useful while it is
		// current: a backlog replayed in order is the same sound, later. Dropping
		// here does not lose audio time — the mixer still emits one frame per
		// tick, so the outcome is that the queue is shorter, not that a gap opens.
		input.frames[0] = nil
		input.frames = input.frames[1:]
	}
	input.frames = append(input.frames, frame)
}

func (input *audioInput) pop() []byte {
	if input == nil || len(input.frames) == 0 {
		return nil
	}
	frame := input.frames[0]
	input.frames[0] = nil
	input.frames = input.frames[1:]
	return frame
}

// One share owns one output/encoder. Replacing an input never replaces that
// output. The session owns source capture; this owner owns microphone capture.
// audioSink is the one thing the mixer needs from the session's audio output,
// narrowed from *mediaedge.AudioSource so a test can substitute an output that
// stalls. The stall is the whole point: the defect being guarded against is a
// slow send holding the audio lock while the capture reader waits for it, and
// that cannot be provoked with a real sink on a fast local link.
type audioSink interface {
	WritePCMWithDropped(pcm []byte, duration time.Duration, dropped uint16) error
}

type audioMix struct {
	ctx     context.Context
	output  audioSink
	emit    func(Event)
	shareID string
	mu      sync.Mutex
	// State delivery is ordered, but backpressure never holds the audio lock.
	eventMu            sync.Mutex
	readers            sync.WaitGroup
	source, microphone *audioInput
	paused             bool
	gain, appliedGain  float64
	microphoneDevice   string
	// sendMu guards only the hand-off queue, never the encoder or the network.
	// Its own condition variable lets the mixer block for a free slot without
	// waiting on anything the sender does under mu.
	sendMu     sync.Mutex
	sendCond   *sync.Cond
	sendQueue  []*audioSlice
	sendFree   []*audioSlice
	senderDone chan struct{}
}

func (mix *audioMix) stateLocked(failed bool) Event {
	return Event{Type: "audio-state", ShareID: mix.shareID,
		SourceAudio: mix.source != nil, Microphone: mix.microphone != nil, Failed: failed}
}

func (mix *audioMix) setSource(stream CaptureStream) {
	mix.eventMu.Lock()
	defer mix.eventMu.Unlock()
	mix.mu.Lock()
	if mix.ctx.Err() != nil {
		mix.mu.Unlock()
		return
	}
	mix.source = nil
	if stream != nil {
		mix.source = &audioInput{stream: stream}
		mix.readers.Add(1)
		go mix.read(mix.source, false)
	}
	state := mix.stateLocked(false)
	mix.mu.Unlock()
	mix.emit(state)
}

func (mix *audioMix) read(input *audioInput, microphone bool) {
	defer mix.readers.Done()
	for {
		frame, err := input.stream.Read()
		mix.mu.Lock()
		current := mix.source
		if microphone {
			current = mix.microphone
		}
		if current != input || mix.ctx.Err() != nil {
			mix.mu.Unlock()
			return
		}
		if err != nil || frame.Kind != nativecapture.FramePCM || len(frame.Data) != nativeaudio.FrameBytes || frame.Duration != audioPeriod {
			mix.mu.Unlock()
			mix.inputEnded(input, microphone)
			slog.DebugContext(mix.ctx, "piik-client", "event", "audio-input-ended", "microphone", microphone, diagnostics.Error(err))
			_ = input.stream.Close()
			return
		}
		if !mix.paused {
			input.push(frame.Data)
		}
		mix.mu.Unlock()
	}
}

func (mix *audioMix) setPaused(paused bool) {
	mix.mu.Lock()
	defer mix.mu.Unlock()
	mix.paused = paused
	for _, input := range []*audioInput{mix.source, mix.microphone} {
		if input != nil {
			input.frames = nil
		}
	}
	// Never carry a pre-pause ramp into the resumed share.
	mix.appliedGain = 0
}

func (mix *audioMix) inputEnded(input *audioInput, microphone bool) {
	mix.eventMu.Lock()
	defer mix.eventMu.Unlock()
	mix.mu.Lock()
	current := mix.source
	if microphone {
		current = mix.microphone
	}
	if current != input || mix.ctx.Err() != nil {
		mix.mu.Unlock()
		return
	}
	if microphone {
		mix.microphone = nil
	} else {
		mix.source = nil
	}
	state := mix.stateLocked(microphone)
	mix.mu.Unlock()
	mix.emit(state)
}

func (mix *audioMix) setMicrophone(capture CaptureProvider, enabled *bool, gain *float64, deviceID *string) error {
	if deviceID != nil && !nativecapture.ValidDeviceID(*deviceID) {
		return errors.New("microphone device is invalid")
	}
	if gain != nil && (math.IsNaN(*gain) || math.IsInf(*gain, 0) || *gain < 0 || *gain > 2) {
		return errors.New("microphone volume is invalid")
	}
	mix.mu.Lock()
	if gain != nil {
		mix.gain = *gain
	}
	wanted := mix.microphone != nil
	if enabled != nil {
		wanted = *enabled
	}
	device := mix.microphoneDevice
	if deviceID != nil {
		device = *deviceID
	}
	unchanged := wanted == (mix.microphone != nil) && device == mix.microphoneDevice
	mix.mu.Unlock()
	if unchanged {
		return nil
	}
	var stream CaptureStream
	if wanted {
		var err error
		stream, err = capture.Microphone(mix.ctx, device)
		if err != nil {
			return err
		}
	}
	mix.eventMu.Lock()
	defer mix.eventMu.Unlock()
	mix.mu.Lock()
	if mix.ctx.Err() != nil {
		mix.mu.Unlock()
		if stream != nil {
			_ = stream.Close()
		}
		return mix.ctx.Err()
	}
	previous := mix.microphone
	mix.microphoneDevice = device
	mix.microphone = nil
	if stream != nil {
		mix.microphone = &audioInput{stream: stream}
		mix.readers.Add(1)
		go mix.read(mix.microphone, true)
	}
	state := mix.stateLocked(false)
	mix.mu.Unlock()
	if previous != nil {
		_ = previous.stream.Close()
	}
	mix.emit(state)
	return nil
}

func (mix *audioMix) run() {
	mix.sendCond = sync.NewCond(&mix.sendMu)
	mix.senderDone = make(chan struct{})
	go mix.send()
	ticker := time.NewTicker(audioPeriod)
	defer ticker.Stop()
	var output [nativeaudio.FrameBytes]byte
	previous := time.Now()
	for {
		select {
		case now := <-ticker.C:
			// Pion advances RTP time across missed ticks; do not burst old speech.
			dropped := uint16(min(max(int(now.Sub(previous)/audioPeriod)-1, 0), 65535))
			previous = now
			// Everything the lock protects is read here, into locals, and the
			// lock is released before any work is done with it.
			mix.mu.Lock()
			source, microphone := mix.source.pop(), mix.microphone.pop()
			gain := mix.gain
			if microphone == nil {
				gain = 0
			}
			paused := mix.paused
			from := mix.appliedGain
			mix.appliedGain = gain
			mix.mu.Unlock()

			mixPCM(output[:], source, microphone, from, gain)
			if paused {
				clear(output[:])
			}
			// Hand the frame to the writer and go straight back to sampling.
			// Encoding and the network write happen on their own goroutine, so a
			// congested uplink can no longer stretch this tick period — which is
			// what made the mixer emit at 25 Hz instead of 50 Hz and run the
			// audio clock slow. See audioSendDepth.
			mix.enqueueSend(output[:], dropped)
		case <-mix.ctx.Done():
			mix.mu.Lock()
			microphone := mix.microphone
			mix.microphone = nil
			mix.mu.Unlock()
			if microphone != nil {
				_ = microphone.stream.Close()
			}
			mix.readers.Wait() // Session cancellation/retirement also closes source.
			mix.sendMu.Lock()
			mix.sendCond.Broadcast()
			mix.sendMu.Unlock()
			<-mix.senderDone
			return
		}
	}
}

// enqueueSend copies one mixed frame into the hand-off queue, retiring the
// oldest when the writer has fallen behind. Blocking here instead would put the
// network back on the mixing tick, which is the defect this queue exists to
// remove; dropping is the honest outcome, and the count is reported to the
// receiver so its jitter buffer can account for the gap.
func (mix *audioMix) enqueueSend(pcm []byte, dropped uint16) {
	mix.sendMu.Lock()
	if len(mix.sendQueue) >= audioSendDepth {
		retired := mix.sendQueue[0]
		mix.sendQueue = mix.sendQueue[1:]
		dropped = min(dropped+retired.dropped+1, 65535)
		mix.sendFree = append(mix.sendFree, retired)
	}
	var slot *audioSlice
	if n := len(mix.sendFree); n > 0 {
		slot = mix.sendFree[n-1]
		mix.sendFree = mix.sendFree[:n-1]
	} else {
		slot = new(audioSlice)
	}
	copy(slot.pcm[:], pcm)
	slot.dropped = dropped
	mix.sendQueue = append(mix.sendQueue, slot)
	mix.sendCond.Signal()
	mix.sendMu.Unlock()
}

// send is the only goroutine that touches the encoder or the network.
func (mix *audioMix) send() {
	defer close(mix.senderDone)
	for {
		mix.sendMu.Lock()
		for len(mix.sendQueue) == 0 && mix.ctx.Err() == nil {
			mix.sendCond.Wait()
		}
		if mix.ctx.Err() != nil {
			mix.sendMu.Unlock()
			return
		}
		slot := mix.sendQueue[0]
		mix.sendQueue = mix.sendQueue[1:]
		mix.sendMu.Unlock()

		// A retired edge cannot end healthy sibling media. mix.output is fixed at
		// construction and never replaced.
		_ = mix.output.WritePCMWithDropped(slot.pcm[:], audioPeriod, slot.dropped)

		mix.sendMu.Lock()
		mix.sendFree = append(mix.sendFree, slot)
		mix.sendMu.Unlock()
	}
}

// Mix once in a wider type, then saturate. Never attenuate source sound just
// because the microphone was enabled. Gain changes span a frame, not a sample.
func mixPCM(output, source, microphone []byte, from, to float64) {
	for sample := range nativeaudio.FrameSamples {
		gain := from + (to-from)*float64(sample+1)/nativeaudio.FrameSamples
		for channel := range nativeaudio.Channels {
			offset := (sample*nativeaudio.Channels + channel) * 2
			value := 0.0
			if source != nil {
				value = float64(int16(binary.LittleEndian.Uint16(source[offset:])))
			}
			if microphone != nil {
				value += gain * float64(int16(binary.LittleEndian.Uint16(microphone[offset:])))
			}
			binary.LittleEndian.PutUint16(output[offset:], uint16(int16(max(-32768, min(32767, value)))))
		}
	}
}
