// Command fakeboard is a test client that behaves like the ESP32 board on the
// relay/voice WebSocket: it streams a 16 kHz mono WAV as 20 ms PCM16 frames,
// saves the audio coming back to a WAV and prints state/error/transcript
// frames. It also emulates the board's certificate pinning.
//
// Usage:
//
//	fakeboard -url wss://127.0.0.1:8443/voice -key <key> -cert /etc/kvadra-relay/cert.pem \
//	          -in speech.wav -out reply.wav -duration 30s
package main

import (
	"bytes"
	"context"
	"crypto/tls"
	"crypto/x509"
	"encoding/binary"
	"encoding/json"
	"encoding/pem"
	"errors"
	"flag"
	"fmt"
	"io"
	"net/http"
	"os"
	"os/signal"
	"sync"
	"sync/atomic"
	"syscall"
	"time"

	"github.com/gorilla/websocket"
)

const (
	sampleRate = 16000
	frameBytes = 640 // 20 ms PCM16 mono
)

func main() {
	var (
		url      = flag.String("url", "wss://127.0.0.1:8443/voice", "relay WebSocket URL")
		key      = flag.String("key", "", "relay key (Bearer token)")
		certPath = flag.String("cert", "", "relay certificate PEM to pin (like the board)")
		insecure = flag.Bool("insecure", false, "skip TLS verification (debug only)")
		inPath   = flag.String("in", "", "16 kHz mono PCM16 WAV to send; empty = silence")
		outPath  = flag.String("out", "reply.wav", "where to save received audio")
		duration = flag.Duration("duration", 30*time.Second, "how long to run (0 = until ended/Ctrl-C)")
		voice    = flag.String("voice", "cove", "voice for hello")
		lang     = flag.String("lang", "ru", "language for hello")
		cookie   = flag.String("cookie", "", "optional ChatGPT cookie for hello")
		stopAt   = flag.Duration("stop-at", 0, "send stop_speaking after this delay (0 = never)")
		endAt    = flag.Duration("end-at", 0, "send end after this delay (0 = never)")
	)
	flag.Parse()

	if *key == "" {
		fmt.Fprintln(os.Stderr, "fakeboard: -key is required")
		os.Exit(2)
	}

	uplink, err := loadUplink(*inPath)
	if err != nil {
		fmt.Fprintln(os.Stderr, "fakeboard:", err)
		os.Exit(2)
	}

	tlsCfg := &tls.Config{InsecureSkipVerify: true, MinVersion: tls.VersionTLS12} //nolint:gosec // pinning below
	if *certPath != "" {
		pinned, err := loadPinnedCert(*certPath)
		if err != nil {
			fmt.Fprintln(os.Stderr, "fakeboard:", err)
			os.Exit(2)
		}
		tlsCfg.VerifyPeerCertificate = func(rawCerts [][]byte, _ [][]*x509.Certificate) error {
			if len(rawCerts) == 0 || !bytes.Equal(rawCerts[0], pinned) {
				return errors.New("server certificate does not match -cert pin")
			}
			return nil
		}
	} else if !*insecure {
		fmt.Fprintln(os.Stderr, "fakeboard: warning: no -cert pin, falling back to -insecure")
	}

	dialer := websocket.Dialer{
		TLSClientConfig:  tlsCfg,
		HandshakeTimeout: 10 * time.Second,
	}
	header := http.Header{"Authorization": []string{"Bearer " + *key}}
	conn, resp, err := dialer.DialContext(context.Background(), *url, header)
	if err != nil {
		if resp != nil {
			body, _ := io.ReadAll(io.LimitReader(resp.Body, 512))
			fmt.Fprintf(os.Stderr, "fakeboard: dial failed: %v (HTTP %s: %s)\n",
				err, resp.Status, bytes.TrimSpace(body))
		} else {
			fmt.Fprintln(os.Stderr, "fakeboard: dial failed:", err)
		}
		os.Exit(1)
	}
	defer conn.Close()

	hello := map[string]any{"type": "hello", "v": 1, "voice": *voice, "language": *lang}
	if *cookie != "" {
		hello["cookie"] = *cookie
	}
	if err := conn.WriteJSON(hello); err != nil {
		fmt.Fprintln(os.Stderr, "fakeboard: hello failed:", err)
		os.Exit(1)
	}

	var outMu sync.Mutex
	var out bytes.Buffer
	var framesIn, framesOut atomic.Int64
	var states []string
	var stopOnce, endOnce sync.Once
	done := make(chan struct{})
	var doneOnce sync.Once
	finish := func() { doneOnce.Do(func() { close(done) }) }

	start := time.Now()
	elapsed := func() string { return fmt.Sprintf("%5.1fs", time.Since(start).Seconds()) }

	// Reader: binary frames -> WAV buffer, text frames -> console.
	go func() {
		for {
			mt, data, err := conn.ReadMessage()
			if err != nil {
				if !websocket.IsCloseError(err, websocket.CloseNormalClosure, websocket.CloseGoingAway) {
					fmt.Fprintf(os.Stderr, "%s read error: %v\n", elapsed(), err)
				}
				finish()
				return
			}
			switch mt {
			case websocket.BinaryMessage:
				framesIn.Add(1)
				outMu.Lock()
				out.Write(data)
				outMu.Unlock()
			case websocket.TextMessage:
				var msg struct {
					Type    string `json:"type"`
					State   string `json:"state"`
					Detail  string `json:"detail"`
					Code    string `json:"code"`
					Message string `json:"message"`
					Role    string `json:"role"`
					Text    string `json:"text"`
				}
				if json.Unmarshal(data, &msg) != nil {
					fmt.Printf("%s text: %s\n", elapsed(), data)
					continue
				}
				switch msg.Type {
				case "state":
					states = append(states, msg.State)
					fmt.Printf("%s state: %s %s\n", elapsed(), msg.State, msg.Detail)
					if msg.State == "ended" {
						finish()
					}
				case "error":
					fmt.Printf("%s ERROR %s: %s\n", elapsed(), msg.Code, msg.Message)
					finish()
				case "transcript":
					fmt.Printf("%s %s: %s\n", elapsed(), msg.Role, msg.Text)
				}
			}
		}
	}()

	send := func(v any) {
		if err := conn.WriteJSON(v); err != nil {
			fmt.Fprintln(os.Stderr, elapsed(), "write failed:", err)
			finish()
		}
	}
	sendRaw := func(b []byte) {
		if err := conn.WriteMessage(websocket.BinaryMessage, b); err != nil {
			fmt.Fprintln(os.Stderr, elapsed(), "audio write failed:", err)
			finish()
		}
	}

	sig, stopSig := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stopSig()

	silence := make([]byte, frameBytes)
	pos := 0
	ticker := time.NewTicker(20 * time.Millisecond)
	defer ticker.Stop()

loop:
	for {
		select {
		case <-sig.Done():
			fmt.Println(elapsed(), "interrupted, sending end")
			send(map[string]string{"type": "end"})
			break loop
		case <-done:
			break loop
		case now := <-ticker.C:
			since := now.Sub(start)
			if *duration > 0 && since >= *duration {
				fmt.Println(elapsed(), "duration reached, sending end")
				send(map[string]string{"type": "end"})
				break loop
			}
			if *stopAt > 0 && since >= *stopAt {
				stopOnce.Do(func() {
					fmt.Println(elapsed(), "sending stop_speaking")
					send(map[string]string{"type": "stop_speaking"})
				})
			}
			if *endAt > 0 && since >= *endAt {
				endOnce.Do(func() {
					fmt.Println(elapsed(), "sending end")
					send(map[string]string{"type": "end"})
				})
			}
			frame := silence
			if len(uplink) > 0 {
				buf := make([]byte, frameBytes)
				n := 0
				for n < frameBytes {
					if pos >= len(uplink) {
						pos = 0
					}
					c := copy(buf[n:], uplink[pos:])
					n += c
					pos += c
				}
				frame = buf
			}
			framesOut.Add(1)
			sendRaw(frame)
		}
	}

	// Give the relay a moment to flush a final "ended" frame, then save.
	time.Sleep(300 * time.Millisecond)
	_ = conn.WriteControl(websocket.CloseMessage,
		websocket.FormatCloseMessage(websocket.CloseNormalClosure, ""), time.Now().Add(time.Second))
	_ = conn.SetReadDeadline(time.Now().Add(time.Second))
	conn.Close()

	outMu.Lock()
	pcm := append([]byte(nil), out.Bytes()...)
	outMu.Unlock()
	if *outPath != "" && len(pcm) > 0 {
		if err := writeWAV(*outPath, pcm); err != nil {
			fmt.Fprintln(os.Stderr, "write out WAV:", err)
		} else {
			fmt.Printf("saved %s (%d bytes, 16 kHz mono)\n", *outPath, len(pcm))
		}
	}
	fmt.Printf("summary: sent %d frames (%.1fs), received %d frames (%.1fs), states: %v\n",
		framesOut.Load(), float64(framesOut.Load())*0.02,
		framesIn.Load(), float64(framesIn.Load())*0.02, states)
}

// loadUplink loads a 16 kHz mono PCM16 WAV; empty path means silence.
func loadUplink(path string) ([]byte, error) {
	if path == "" {
		return nil, nil
	}
	raw, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	if len(raw) < 44 || string(raw[0:4]) != "RIFF" || string(raw[8:12]) != "WAVE" {
		return nil, fmt.Errorf("%s: not a RIFF/WAVE file", path)
	}
	var (
		channels uint16
		rate     uint32
		bits     uint16
		pcm      []byte
		haveFmt  bool
	)
	off := 12
	for off+8 <= len(raw) {
		id := string(raw[off : off+4])
		size := int(binary.LittleEndian.Uint32(raw[off+4 : off+8]))
		body := raw[off+8:]
		if size > len(body) {
			size = len(body)
		}
		switch id {
		case "fmt ":
			if size >= 16 {
				channels = binary.LittleEndian.Uint16(body[2:4])
				rate = binary.LittleEndian.Uint32(body[4:8])
				bits = binary.LittleEndian.Uint16(body[14:16])
				haveFmt = true
			}
		case "data":
			pcm = body[:size]
		}
		off += 8 + size
		if size%2 == 1 {
			off++
		}
	}
	if !haveFmt {
		return nil, fmt.Errorf("%s: no fmt chunk", path)
	}
	if rate != sampleRate || channels != 1 || bits != 16 {
		return nil, fmt.Errorf("%s: need 16000 Hz mono PCM16, got %d Hz %d ch %d bit", path, rate, channels, bits)
	}
	if len(pcm) == 0 {
		return nil, fmt.Errorf("%s: no audio data", path)
	}
	return pcm, nil
}

func loadPinnedCert(path string) ([]byte, error) {
	raw, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	block, _ := pem.Decode(raw)
	if block == nil || block.Type != "CERTIFICATE" {
		return nil, fmt.Errorf("%s: no CERTIFICATE PEM block", path)
	}
	return block.Bytes, nil
}

// writeWAV writes 16 kHz mono PCM16 data with a 44-byte header.
func writeWAV(path string, pcm []byte) error {
	var b bytes.Buffer
	byteRate := sampleRate * 2
	b.WriteString("RIFF")
	binary.Write(&b, binary.LittleEndian, uint32(36+len(pcm)))
	b.WriteString("WAVEfmt ")
	binary.Write(&b, binary.LittleEndian, uint32(16))
	binary.Write(&b, binary.LittleEndian, uint16(1))
	binary.Write(&b, binary.LittleEndian, uint16(1))
	binary.Write(&b, binary.LittleEndian, uint32(sampleRate))
	binary.Write(&b, binary.LittleEndian, uint32(byteRate))
	binary.Write(&b, binary.LittleEndian, uint16(2))
	binary.Write(&b, binary.LittleEndian, uint16(16))
	b.WriteString("data")
	binary.Write(&b, binary.LittleEndian, uint32(len(pcm)))
	b.Write(pcm)
	return os.WriteFile(path, b.Bytes(), 0o644)
}
