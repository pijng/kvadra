package relay

import (
	"encoding/binary"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// TestDebugDumpWAV checks that debug_dump_dir produces two valid 16 kHz mono
// WAV files and that the session hooks (raw board PCM in, playout frame out)
// land in them.
func TestDebugDumpWAV(t *testing.T) {
	dir := t.TempDir()
	s := testSession(t)
	s.dump = newSessionDump(dir, "127.0.0.1:4567", s.log)
	if s.dump == nil {
		t.Fatal("no dump created")
	}

	// Board uplink: the dump must capture the raw PCM even before the call
	// is ready (pushAudio dumps before its upReady gate).
	s.pushAudio(make([]byte, 640))
	// Downlink: one 20 ms frame as playoutLoop would write to the board.
	s.dump.writeDown([]byte{1, 0, 2, 0, 3, 0})
	s.dump.close()

	entries, err := os.ReadDir(dir)
	if err != nil {
		t.Fatal(err)
	}
	if len(entries) != 2 {
		t.Fatalf("want 2 files, got %d: %v", len(entries), entries)
	}

	var sawUp, sawDown bool
	for _, e := range entries {
		name := e.Name()
		raw, err := os.ReadFile(filepath.Join(dir, name))
		if err != nil {
			t.Fatal(err)
		}
		if len(raw) < 44 {
			t.Fatalf("%s: file too short (%d bytes)", name, len(raw))
		}
		if string(raw[0:4]) != "RIFF" || string(raw[8:12]) != "WAVE" {
			t.Fatalf("%s: not a WAV file", name)
		}
		if got := binary.LittleEndian.Uint32(raw[24:28]); got != audioSampleRate {
			t.Fatalf("%s: sample rate %d, want %d", name, got, audioSampleRate)
		}
		dataBytes := binary.LittleEndian.Uint32(raw[40:44])
		if int(dataBytes) != len(raw)-44 {
			t.Fatalf("%s: data chunk %d, file body %d", name, dataBytes, len(raw)-44)
		}
		switch {
		case strings.Contains(name, "-uplink-16k.wav"):
			sawUp = true
			if dataBytes != 640 {
				t.Fatalf("uplink data %d bytes, want 640", dataBytes)
			}
		case strings.Contains(name, "-downlink-16k.wav"):
			sawDown = true
			if dataBytes != 6 {
				t.Fatalf("downlink data %d bytes, want 6", dataBytes)
			}
		default:
			t.Fatalf("unexpected dump file %s", name)
		}
	}
	if !sawUp || !sawDown {
		t.Fatalf("missing dump files: up=%v down=%v", sawUp, sawDown)
	}
}

func TestSessionDumpDisabled(t *testing.T) {
	if d := newSessionDump("", "peer", testLogger()); d != nil {
		t.Fatal("empty debug_dump_dir must disable dumping")
	}
}
