// Package audio implements the Opus encode/decode and the 48 kHz -> 16 kHz
// downsampler used by the relay.
package audio

import (
	"fmt"

	"gopkg.in/hraban/opus.v2"
)

const (
	// SampleRate is the PCM rate on the board <-> relay WebSocket.
	SampleRate = 16000
	// FrameSamples is 20 ms at 16 kHz.
	FrameSamples = SampleRate / 50
	// FrameBytes is a mono PCM16 20 ms frame.
	FrameBytes = FrameSamples * 2
	// OpusRate is the RTP clock of the Opus payload negotiated with chatgpt.com.
	OpusRate = 48000
)

// Encoder encodes mono PCM16 at the given sample rate (16 kHz for the board
// uplink) into Opus packets. Opus always advertises a 48 kHz RTP clock.
type Encoder struct {
	enc *opus.Encoder
	buf []byte
}

// NewEncoder creates an Opus encoder for PCM16 mono input. The bitrate is in
// bits per second (24000 is the value seneca-speaker uses).
func NewEncoder(sampleRate, bitrate int) (*Encoder, error) {
	enc, err := opus.NewEncoder(sampleRate, 1, opus.AppVoIP)
	if err != nil {
		return nil, fmt.Errorf("opus encoder: %w", err)
	}
	if err := enc.SetBitrate(bitrate); err != nil {
		return nil, fmt.Errorf("opus bitrate: %w", err)
	}
	_ = enc.SetComplexity(5)
	_ = enc.SetInBandFEC(true)
	_ = enc.SetPacketLossPerc(10)
	_ = enc.SetDTX(false)
	return &Encoder{enc: enc, buf: make([]byte, 1500)}, nil
}

// Encode returns a fresh Opus packet. pcm must hold a valid Opus frame size
// (320 samples = 20 ms at 16 kHz).
func (e *Encoder) Encode(pcm []int16) ([]byte, error) {
	n, err := e.enc.Encode(pcm, e.buf)
	if err != nil {
		return nil, err
	}
	out := make([]byte, n)
	copy(out, e.buf[:n])
	return out, nil
}

// Decoder decodes Opus packets from chatgpt.com (48 kHz RTP clock) into mono
// PCM. libopus downmixes stereo streams when the decoder is mono.
type Decoder struct {
	dec *opus.Decoder
	buf []int16
}

// NewDecoder creates a mono decoder at 48 kHz.
func NewDecoder() (*Decoder, error) {
	dec, err := opus.NewDecoder(OpusRate, 1)
	if err != nil {
		return nil, fmt.Errorf("opus decoder: %w", err)
	}
	// 120 ms is the longest Opus packet; libopus rejects larger buffers.
	return &Decoder{dec: dec, buf: make([]int16, OpusRate*120/1000)}, nil
}

// Decode returns the decoded PCM for one Opus packet. The returned slice is
// only valid until the next call.
func (d *Decoder) Decode(pkt []byte) ([]int16, error) {
	n, err := d.dec.Decode(pkt, d.buf)
	if err != nil {
		return nil, err
	}
	return d.buf[:n], nil
}
