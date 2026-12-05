package audio

import (
	"math"
	"testing"
)

func sine16(freq float64, start, n int, amp float64) []int16 {
	out := make([]int16, n)
	for i := range out {
		out[i] = int16(amp * math.Sin(2*math.Pi*freq*float64(start+i)/SampleRate))
	}
	return out
}

// TestOpusRoundTrip encodes 1 s of 16 kHz speech-band tone at 16 kHz, decodes
// it at 48 kHz and downsamples back to 16 kHz: the relay's both directions.
func TestOpusRoundTrip(t *testing.T) {
	enc, err := NewEncoder(SampleRate, 24000)
	if err != nil {
		t.Fatal(err)
	}
	dec, err := NewDecoder()
	if err != nil {
		t.Fatal(err)
	}
	ds := NewDownsampler()

	const frames = 50 // 1 s
	var out []int16
	for f := range frames {
		pcm := sine16(440, f*FrameSamples, FrameSamples, 8000)
		pkt, err := enc.Encode(pcm)
		if err != nil {
			t.Fatalf("frame %d: encode: %v", f, err)
		}
		if len(pkt) == 0 {
			t.Fatalf("frame %d: empty packet", f)
		}
		decoded, err := dec.Decode(pkt)
		if err != nil {
			t.Fatalf("frame %d: decode: %v", f, err)
		}
		if len(decoded) != 960 {
			t.Fatalf("frame %d: decoded %d samples, want 960 (20 ms at 48 kHz)", f, len(decoded))
		}
		out = append(out, ds.Process(decoded)...)
	}

	if len(out) != frames*FrameSamples {
		t.Fatalf("downsampled %d samples, want %d", len(out), frames*FrameSamples)
	}
	// Skip the filter/codec transient and compare RMS with 8000/sqrt(2).
	const skip = 400
	var sum float64
	for _, s := range out[skip:] {
		sum += float64(s) * float64(s)
	}
	rms := math.Sqrt(sum / float64(len(out)-skip))
	want := 8000 / math.Sqrt2
	if rms < want*0.6 || rms > want*1.1 {
		t.Fatalf("round-trip RMS %.0f, want around %.0f", rms, want)
	}
}

func TestDownsamplerSilence(t *testing.T) {
	ds := NewDownsampler()
	in := make([]int16, 4800) // 100 ms at 48 kHz
	out := ds.Process(in)
	if len(out) != 1600 {
		t.Fatalf("got %d samples, want 1600", len(out))
	}
	for _, s := range out {
		if s != 0 {
			t.Fatalf("silence produced %d", s)
		}
	}
}

// TestDownsamplerRejectsAliases checks that 12 kHz content (above the 8 kHz
// Nyquist of the 16 kHz side) is attenuated, not folded into the output.
func TestDownsamplerRejectsAliases(t *testing.T) {
	ds := NewDownsampler()
	in := make([]int16, 4800)
	for i := range in {
		in[i] = int16(8000 * math.Sin(2*math.Pi*12000*float64(i)/48000))
	}
	out := ds.Process(in)
	var peak float64
	for _, s := range out[200:] {
		if v := math.Abs(float64(s)); v > peak {
			peak = v
		}
	}
	if peak > 8000*0.1 {
		t.Fatalf("12 kHz alias peak %.0f, want < 800", peak)
	}
}
