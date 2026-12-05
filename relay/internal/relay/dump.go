package relay

import (
	"encoding/binary"
	"io"
	"log/slog"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"time"
)

// sessionDump writes the two 16 kHz PCM streams of one call to WAV files when
// debug_dump_dir is configured: what the board sent us (uplink, before Opus)
// and what we sent the board (downlink, after Opus decode + downsample).
type sessionDump struct {
	up   *wavWriter
	down *wavWriter
	log  *slog.Logger
	once sync.Once
}

// newSessionDump creates the pair of files in dir. A failure to create one
// file is logged and leaves that side disabled; nil means no dumping.
func newSessionDump(dir, peer string, log *slog.Logger) *sessionDump {
	if dir == "" {
		return nil
	}
	if err := os.MkdirAll(dir, 0o700); err != nil {
		log.Warn("debug dump dir", "dir", dir, "error", err)
		return nil
	}
	base := time.Now().UTC().Format("20060102T150405.000000000Z") + "-" + sanitizeName(peer)
	d := &sessionDump{log: log}
	for _, w := range []struct {
		dst  **wavWriter
		name string
	}{
		{&d.up, base + "-uplink-16k.wav"},
		{&d.down, base + "-downlink-16k.wav"},
	} {
		path := filepath.Join(dir, w.name)
		f, err := newWAVWriter(path, audioSampleRate)
		if err != nil {
			log.Warn("debug dump file", "path", path, "error", err)
			continue
		}
		*w.dst = f
		log.Info("debug dump started", "path", path)
	}
	if d.up == nil && d.down == nil {
		return nil
	}
	return d
}

func (d *sessionDump) close() {
	if d == nil {
		return
	}
	d.up.close()
	d.down.close()
}

// writeUp dumps raw board PCM; writeDown dumps the PCM sent to the board.
// Both are best effort: the first error is logged once and the call goes on.
func (d *sessionDump) writeUp(p []byte) {
	if d == nil {
		return
	}
	d.report(d.up.write(p))
}

func (d *sessionDump) writeDown(p []byte) {
	if d == nil {
		return
	}
	d.report(d.down.write(p))
}

func (d *sessionDump) report(err error) {
	if err == nil || d.log == nil {
		return
	}
	d.once.Do(func() { d.log.Warn("debug dump write failed", "error", err) })
}

// sanitizeName makes a peer address safe for a file name.
func sanitizeName(s string) string {
	var b strings.Builder
	for _, r := range s {
		switch {
		case r >= 'a' && r <= 'z', r >= 'A' && r <= 'Z', r >= '0' && r <= '9', r == '-', r == '_':
			b.WriteRune(r)
		default:
			b.WriteByte('_')
		}
	}
	return b.String()
}

const audioSampleRate = 16000

// wavWriter is a mono PCM16 WAV file written incrementally: a placeholder
// header first, then raw samples, with the sizes patched on Close.
type wavWriter struct {
	mu        sync.Mutex
	f         *os.File
	dataBytes int64
	writeErr  bool
}

func newWAVWriter(path string, sampleRate int) (*wavWriter, error) {
	f, err := os.Create(path)
	if err != nil {
		return nil, err
	}
	w := &wavWriter{f: f}
	if err := w.writeHeader(sampleRate); err != nil {
		f.Close()
		return nil, err
	}
	return w, nil
}

func (w *wavWriter) write(p []byte) error {
	if w == nil || len(p) == 0 {
		return nil
	}
	w.mu.Lock()
	defer w.mu.Unlock()
	if w.f == nil {
		return io.ErrClosedPipe
	}
	n, err := w.f.Write(p)
	w.dataBytes += int64(n)
	if err != nil && !w.writeErr {
		w.writeErr = true
		return err
	}
	return nil
}

func (w *wavWriter) close() {
	if w == nil {
		return
	}
	w.mu.Lock()
	defer w.mu.Unlock()
	if w.f == nil {
		return
	}
	if err := w.writeHeaderLocked(audioSampleRate); err != nil {
		w.f.Close()
		w.f = nil
		return
	}
	_ = w.f.Close()
	w.f = nil
}

func (w *wavWriter) writeHeader(sampleRate int) error {
	w.mu.Lock()
	defer w.mu.Unlock()
	return w.writeHeaderLocked(sampleRate)
}

func (w *wavWriter) writeHeaderLocked(sampleRate int) error {
	if _, err := w.f.Seek(0, io.SeekStart); err != nil {
		return err
	}
	var h [44]byte
	copy(h[0:4], "RIFF")
	binary.LittleEndian.PutUint32(h[4:8], uint32(36+w.dataBytes))
	copy(h[8:12], "WAVE")
	copy(h[12:16], "fmt ")
	binary.LittleEndian.PutUint32(h[16:20], 16)
	binary.LittleEndian.PutUint16(h[20:22], 1) // PCM
	binary.LittleEndian.PutUint16(h[22:24], 1) // mono
	binary.LittleEndian.PutUint32(h[24:28], uint32(sampleRate))
	binary.LittleEndian.PutUint32(h[28:32], uint32(sampleRate*2))
	binary.LittleEndian.PutUint16(h[32:34], 2)  // block align
	binary.LittleEndian.PutUint16(h[34:36], 16) // bits per sample
	copy(h[36:40], "data")
	binary.LittleEndian.PutUint32(h[40:44], uint32(w.dataBytes))
	if _, err := w.f.Write(h[:]); err != nil {
		return err
	}
	_, err := w.f.Seek(44+w.dataBytes, io.SeekStart)
	return err
}
