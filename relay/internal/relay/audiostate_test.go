package relay

import (
	"encoding/binary"
	"strings"
	"testing"

	"kvadra-relay/internal/audio"
)

// pcmFrame builds one 20 ms downlink frame filled with the same sample.
func pcmFrame(value int16) []byte {
	frame := make([]byte, audio.FrameBytes)
	for i := range audio.FrameSamples {
		binary.LittleEndian.PutUint16(frame[i*2:], uint16(value))
	}
	return frame
}

func countState(rec *recordWriter, state string) int {
	n := 0
	for _, m := range rec.snapshot() {
		if strings.Contains(m, `"type":"state"`) && strings.Contains(m, `"state":"`+state+`"`) {
			n++
		}
	}
	return n
}

// TestAudioStateLoudThenQuiet checks the audio-derived state sequence: the
// first loud frame reports speaking once, and the state returns to listening
// only after SPEAK_HANGOVER_MS of quiet frames, exactly once.
func TestAudioStateLoudThenQuiet(t *testing.T) {
	s := testSession(t)
	defer s.cancel()
	rec := s.out.(*recordWriter)

	loud := pcmFrame(SPEAK_LEVEL + 400)
	quiet := pcmFrame(0)

	for range 3 {
		s.noteBoardFrame(loud)
	}
	if got := countState(rec, StateSpeaking); got != 1 {
		t.Fatalf("speaking messages = %d, want 1", got)
	}
	if got := countState(rec, StateListening); got != 0 {
		t.Fatalf("listening messages = %d before the hangover", got)
	}

	for range speakHangoverFrames - 1 {
		s.noteBoardFrame(quiet)
	}
	if got := countState(rec, StateListening); got != 0 {
		t.Fatalf("listening sent after %d quiet frames, want %d",
			speakHangoverFrames-1, speakHangoverFrames)
	}

	s.noteBoardFrame(quiet) // the 600 ms mark
	if got := countState(rec, StateListening); got != 1 {
		t.Fatalf("listening messages = %d, want 1", got)
	}
	for range 10 {
		s.noteBoardFrame(quiet)
	}
	if got := countState(rec, StateSpeaking); got != 1 {
		t.Fatalf("speaking messages = %d, want 1", got)
	}
	if got := countState(rec, StateListening); got != 1 {
		t.Fatalf("listening messages = %d, want 1", got)
	}
}

// TestPlayoutDerivesAudioState checks the playout wiring: a loud queued
// frame arms speaking and the silence the board keeps receiving ends it.
func TestPlayoutDerivesAudioState(t *testing.T) {
	s := testSession(t)
	defer s.cancel()
	rec := s.out.(*recordWriter)
	go s.playoutLoop()

	s.q.push(pcmFrame(SPEAK_LEVEL + 500))
	waitFor(t, "audio-derived speaking", func() bool { return hasState(rec, StateSpeaking) })
	waitFor(t, "audio-derived listening", func() bool { return hasState(rec, StateListening) })

	if got := countState(rec, StateSpeaking); got != 1 {
		t.Fatalf("speaking messages = %d, want 1", got)
	}
	if got := countState(rec, StateListening); got != 1 {
		t.Fatalf("listening messages = %d, want 1", got)
	}
}

// TestBargeInDefersListening checks that a board barge-in sends no state of
// its own: the board switches to listening locally and must keep its 800 ms
// in-flight mute until the quiet hangover ends the speaking run.
func TestBargeInDefersListening(t *testing.T) {
	s := testSession(t)
	defer s.cancel()
	rec := s.out.(*recordWriter)

	s.noteBoardFrame(pcmFrame(SPEAK_LEVEL + 500))
	if !hasState(rec, StateSpeaking) {
		t.Fatal("loud frame did not report speaking")
	}
	s.bargeIn()
	if got := countState(rec, StateListening); got != 0 {
		t.Fatalf("barge-in sent %d listening messages, want 0", got)
	}

	quiet := pcmFrame(0)
	for range speakHangoverFrames {
		s.noteBoardFrame(quiet)
	}
	if got := countState(rec, StateListening); got != 1 {
		t.Fatalf("listening messages after the hangover = %d, want 1", got)
	}
	if got := countState(rec, StateSpeaking); got != 1 {
		t.Fatalf("speaking messages = %d, want 1", got)
	}
}
