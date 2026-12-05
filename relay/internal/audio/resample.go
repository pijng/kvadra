package audio

import "math"

// Downsampler converts 48 kHz mono PCM16 to 16 kHz with a windowed-sinc
// low-pass and 3:1 decimation. One instance keeps filter history between
// packets; it is not safe for concurrent use.
type Downsampler struct {
	coef  []float64
	hist  []float64
	pos   int
	phase int
}

// NewDownsampler builds a 63-tap Kaiser-windowed low-pass at 7 kHz.
func NewDownsampler() *Downsampler {
	const taps = 63
	const cutoff = 7000.0
	const fs = 48000.0
	const beta = 6.0

	h := make([]float64, taps)
	m := float64(taps-1) / 2
	norm := 2 * cutoff / fs
	sum := 0.0
	for i := range taps {
		n := float64(i) - m
		var sinc float64
		if n == 0 {
			sinc = norm
		} else {
			sinc = math.Sin(math.Pi*norm*n) / (math.Pi * n)
		}
		// Kaiser window
		r := 2 * n / float64(taps-1)
		w := besselI0(beta*math.Sqrt(math.Max(0, 1-r*r))) / besselI0(beta)
		h[i] = sinc * w
		sum += h[i]
	}
	for i := range h {
		h[i] /= sum
	}
	return &Downsampler{coef: h, hist: make([]float64, taps)}
}

// Process appends a chunk of 48 kHz samples and returns the 16 kHz output.
// The output length is ceil((phase+len(in))/3) at most.
func (d *Downsampler) Process(in []int16) []int16 {
	out := make([]int16, 0, len(in)/3+1)
	n := len(d.coef)
	for _, s := range in {
		d.hist[d.pos] = float64(s)
		var acc float64
		idx := d.pos
		for k := range n {
			acc += d.coef[k] * d.hist[idx]
			idx--
			if idx < 0 {
				idx = n - 1
			}
		}
		d.pos++
		if d.pos == n {
			d.pos = 0
		}
		d.phase++
		if d.phase == 3 {
			d.phase = 0
			if acc > 32767 {
				acc = 32767
			} else if acc < -32768 {
				acc = -32768
			}
			out = append(out, int16(acc))
		}
	}
	return out
}

// besselI0 is the zeroth-order modified Bessel function of the first kind,
// used for the Kaiser window.
func besselI0(x float64) float64 {
	sum := 1.0
	term := 1.0
	for k := 1; k < 32; k++ {
		term *= (x / 2) * (x / 2) / float64(k*k)
		sum += term
		if term < 1e-12*sum {
			break
		}
	}
	return sum
}
