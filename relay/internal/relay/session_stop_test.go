package relay

import (
	"bytes"
	"sync"
	"testing"
	"time"

	"github.com/pion/webrtc/v4"

	"kvadra-relay/internal/audio"
)

// frameWriter records the binary downlink frames the board would receive.
type frameWriter struct {
	mu     sync.Mutex
	frames [][]byte
}

func (w *frameWriter) writeJSON(any) error { return nil }

func (w *frameWriter) writeBinary(b []byte) error {
	w.mu.Lock()
	w.frames = append(w.frames, append([]byte(nil), b...))
	w.mu.Unlock()
	return nil
}

func (w *frameWriter) Close() error { return nil }

func (w *frameWriter) has(frame []byte) bool {
	w.mu.Lock()
	defer w.mu.Unlock()
	for _, f := range w.frames {
		if bytes.Equal(f, frame) {
			return true
		}
	}
	return false
}

// TestBargeInDropsDownlink is the relay half of barge-in: a stop_speaking from
// the board clears the queue and discards audio already in flight, until
// ChatGPT's next non-speaking state_update.
func TestBargeInDropsDownlink(t *testing.T) {
	s := testSession(t)
	defer s.cancel()
	fw := &frameWriter{}
	s.out = fw

	stale := bytes.Repeat([]byte{1}, audio.FrameBytes)
	s.q.push(stale)
	s.bargeIn() // no data channel in this session: the queue/mute path is what matters

	if !s.stopMuting() {
		t.Fatal("stop_speaking did not start the downlink mute")
	}
	if f := s.q.pop(); f != nil {
		t.Fatal("stop_speaking did not clear the queued downlink")
	}

	go s.playoutLoop()
	late := bytes.Repeat([]byte{2}, audio.FrameBytes)
	s.q.push(late) // decoded just after the stop: still stale
	time.Sleep(100 * time.Millisecond)
	if fw.has(late) {
		t.Fatal("a frame queued during the mute reached the board")
	}

	// ChatGPT leaves speaking: the answer is over, play again.
	s.onDataChannel(webrtc.DataChannelMessage{
		Data: []byte(`{"type":"state_update","payload":{"new_state":"listening"}}`),
	})
	if s.stopMuting() {
		t.Fatal("a non-speaking state_update did not end the mute")
	}
	s.q.push(late)
	waitFor(t, "downlink after the mute", func() bool { return fw.has(late) })
}
