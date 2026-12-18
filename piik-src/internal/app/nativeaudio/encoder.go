package nativeaudio

import (
	"encoding/binary"
	"errors"

	gopus "github.com/thesyncim/gopus"
)

const (
	SampleRate   = 48_000
	Channels     = 2
	FrameSamples = 960
	FrameBytes   = FrameSamples * Channels * 2
	// Opus RTP keeps each frame intact. Bound VBR peaks at the encoder, reserving
	// 48 bytes for RTP, header extensions and SRTP within a 1200-byte datagram.
	MaxPacketBytes = 1_152
	DefaultBitrate = 128_000
	MinBitrate     = 6_000
	MaxBitrate     = 510_000
	// Keep the 20 ms target below the per-packet ceiling, including VBR headroom.
	MaxSendBitrate = 320_000
	// Opus's search effort, 0..10. 5 is libopus's default and is tuned for a
	// desktop that encodes several streams at once; this process encodes one, on
	// a device that already spends its CPU on the video path. At 10 the encoder
	// spends a few milliseconds more per 20 ms frame to pick better gains and
	// pitch lags, and the difference is audible on the one thing a screen share
	// carries that a phone call does not: steady background audio, where the
	// artefacts are continuous rather than masked by speech.
	defaultComplexity = 10
	// The loss the encoder should assume when deciding how much redundancy to
	// add. A screen share runs over Wi-Fi and the far end is a browser with a
	// jitter buffer, not a reliable link; 10% is the rate at which Opus's in-band
	// FEC starts mattering and at which the redundancy costs a few per cent of a
	// budget that has room for it.
	expectedPacketLoss = 10
)

// Encoder adapts the capture process's fixed 48 kHz PCM frames to WebRTC
// Opus packets. The buffers are owned by the encoder and reused after each
// Encode call; the returned packet must be consumed before the next call.
type Encoder struct {
	codec  *gopus.Encoder
	pcm    [FrameSamples * Channels]int16
	packet [MaxPacketBytes]byte
}

func (encoder *Encoder) Bitrate() int { return encoder.codec.Bitrate() }

func (encoder *Encoder) SetBitrate(bitrate int) error {
	if encoder == nil || encoder.codec == nil || bitrate < MinBitrate || bitrate > MaxBitrate {
		return errors.New("native audio bitrate is outside the Opus range")
	}
	return encoder.codec.SetBitrate(bitrate)
}

func NewEncoder(bitrate int) (*Encoder, error) {
	if bitrate < MinBitrate || bitrate > MaxBitrate {
		return nil, errors.New("native audio bitrate is outside the Opus range")
	}
	codec, err := gopus.NewEncoder(gopus.EncoderConfig{
		SampleRate:  SampleRate,
		Channels:    Channels,
		Application: gopus.ApplicationAudio,
	})
	if err != nil {
		return nil, err
	}
	if err = codec.SetBitrate(bitrate); err != nil {
		return nil, err
	}
	if err = codec.SetComplexity(defaultComplexity); err != nil {
		return nil, err
	}
	codec.SetDTX(false)
	// In-band FEC is what turns a lost Opus packet into a slightly muffled frame
	// instead of a hole. A hole in 20 ms of audio is a click, and a run of them is
	// the stutter listeners report as "the sound keeps breaking up" — while the
	// picture, which recovers through a key frame, looks fine. The redundancy is
	// carried for the *previous* frame, so it costs one frame of extra bitrate
	// and arrives in time to reconstruct the one that went missing.
	if err = codec.SetPacketLoss(expectedPacketLoss); err != nil {
		return nil, err
	}
	if err = codec.SetInBandFEC(gopus.InBandFECEnabled); err != nil {
		return nil, err
	}
	return &Encoder{codec: codec}, nil
}

// Encode accepts one interleaved little-endian PCM16 frame and returns an
// Opus packet backed by the encoder's reusable output buffer.
func (encoder *Encoder) Encode(pcm []byte) ([]byte, error) {
	if encoder == nil || encoder.codec == nil || len(pcm) != FrameBytes {
		return nil, errors.New("native audio PCM frame is invalid")
	}
	for index := range encoder.pcm {
		encoder.pcm[index] = int16(binary.LittleEndian.Uint16(
			pcm[index*2 : index*2+2],
		))
	}
	count, err := encoder.codec.EncodeInt16(encoder.pcm[:], encoder.packet[:])
	if err != nil {
		return nil, err
	}
	if count <= 0 || count > len(encoder.packet) {
		return nil, errors.New("native audio encoder returned an invalid packet")
	}
	return encoder.packet[:count], nil
}
