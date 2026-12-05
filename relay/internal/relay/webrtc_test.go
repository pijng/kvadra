package relay

import (
	"context"
	"encoding/json"
	"io"
	"log/slog"
	"path/filepath"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"github.com/pion/webrtc/v4"
	"github.com/pion/webrtc/v4/pkg/media"

	"kvadra-relay/internal/audio"
	"kvadra-relay/internal/config"
)

func testConfig(t *testing.T) *config.Config {
	t.Helper()
	cfg := config.Default()
	cfg.Key = "test-key"
	cfg.CookieFile = filepath.Join(t.TempDir(), "cookie.json")
	cfg.CertFile = filepath.Join(t.TempDir(), "cert.pem")
	cfg.KeyFile = filepath.Join(t.TempDir(), "key.pem")
	cfg.Listen = "127.0.0.1:0"
	return cfg
}

func testLogger() *slog.Logger { return slog.New(slog.NewTextHandler(io.Discard, nil)) }

func mustEncode(t *testing.T, enc *audio.Encoder) []byte {
	t.Helper()
	pkt, err := enc.Encode(make([]int16, audio.FrameSamples))
	if err != nil {
		t.Fatal(err)
	}
	return pkt
}

func mediaSample(pkt []byte) media.Sample {
	return media.Sample{Data: pkt, Duration: 20 * time.Millisecond}
}

type recordWriter struct {
	mu   sync.Mutex
	text []string
	bin  int
}

func (r *recordWriter) writeJSON(v any) error {
	b, err := json.Marshal(v)
	if err != nil {
		return err
	}
	r.mu.Lock()
	r.text = append(r.text, string(b))
	r.mu.Unlock()
	return nil
}

func (r *recordWriter) writeBinary([]byte) error {
	r.mu.Lock()
	r.bin++
	r.mu.Unlock()
	return nil
}

func (r *recordWriter) Close() error { return nil }

func (r *recordWriter) snapshot() []string {
	r.mu.Lock()
	defer r.mu.Unlock()
	return append([]string(nil), r.text...)
}

func (r *recordWriter) binaries() int {
	r.mu.Lock()
	defer r.mu.Unlock()
	return r.bin
}

func testSession(t *testing.T) *session {
	t.Helper()
	srv, err := New(context.Background(), testConfig(t), testLogger())
	if err != nil {
		t.Fatal(err)
	}
	ctx, cancel := context.WithCancel(context.Background())
	return &session{
		srv:     srv,
		log:     testLogger(),
		ctx:     ctx,
		cancel:  cancel,
		out:     &recordWriter{},
		dcReady: make(chan struct{}),
		q:       newAudioQueue(maxQueuedFrames),
		st:      newCallStats(),
	}
}

func waitFor(t *testing.T, what string, cond func() bool) {
	t.Helper()
	deadline := time.Now().Add(5 * time.Second)
	for !cond() {
		if time.Now().After(deadline) {
			t.Fatalf("timeout waiting for %s", what)
		}
		time.Sleep(10 * time.Millisecond)
	}
}

func hasState(rec *recordWriter, state string) bool {
	for _, m := range rec.snapshot() {
		if strings.Contains(m, `"type":"state"`) && strings.Contains(m, `"state":"`+state+`"`) {
			return true
		}
	}
	return false
}

// TestToolUpdateHangupDrainsThenEnds checks that ChatGPT's tool_update hangup
// lets the downlink frames already queued for the board play out and only then
// ends the call with a state frame.
func TestToolUpdateHangupDrainsThenEnds(t *testing.T) {
	s := testSession(t)
	rec := s.out.(*recordWriter)
	raw, err := json.Marshal(dataMessage{
		Type: "data_message",
		Data: `{"type":"tool_update","payload":{"update_type":"hangup"}}`,
	})
	if err != nil {
		t.Fatal(err)
	}
	s.onDataChannel(webrtc.DataChannelMessage{Data: raw, IsString: true})
	if !s.draining.Load() || !s.remoteEnd.Load() {
		t.Fatalf("hangup not registered: draining=%v remote_end=%v",
			s.draining.Load(), s.remoteEnd.Load())
	}
	if _, unknown := newCallStats().noteDC("tool_update", "x"); unknown {
		t.Error("tool_update is logged as an unknown dc event")
	}

	s.q.push(make([]byte, audio.FrameBytes))
	s.q.push(make([]byte, audio.FrameBytes))
	go s.playoutLoop()

	waitFor(t, "ended state after drain", func() bool { return hasState(rec, StateEnded) })
	if got := s.st.framesOut.Load(); got != 2 {
		t.Errorf("frames_out = %d, want exactly the 2 queued frames", got)
	}
	if got := s.st.silenceOut.Load(); got != 0 {
		t.Errorf("silence_frames_out = %d, want 0", got)
	}
	if got := rec.binaries(); got != 2 {
		t.Errorf("board received %d binary frames, want 2", got)
	}
}

// TestOfferSDP checks the exact signaling shape documented in
// docs/research/chatgpt-voice.md §8.2 step 2: opus-only audio m-line, SCTP
// data channel, bundle, and setup:active so we are the DTLS client on stream 0.
func TestOfferSDP(t *testing.T) {
	s := testSession(t)
	pc, _, _, err := s.newPeer()
	if err != nil {
		t.Fatal(err)
	}
	defer pc.Close()

	offer, err := pc.CreateOffer(nil)
	if err != nil {
		t.Fatal(err)
	}
	if err := pc.SetLocalDescription(offer); err != nil {
		t.Fatal(err)
	}
	sdp := strings.ReplaceAll(pc.LocalDescription().SDP, "a=setup:actpass", "a=setup:active")
	for _, want := range []string{
		"m=audio",
		"a=sendrecv",
		"a=rtcp-mux",
		"opus/48000/2",
		"a=setup:active",
		"m=application",
		"a=sctp-port:5000",
		"a=group:BUNDLE",
		"a=ice-ufrag:",
		"a=fingerprint:sha-256",
	} {
		if !strings.Contains(sdp, want) {
			t.Errorf("offer is missing %q\n%s", want, sdp)
		}
	}
	if strings.Contains(sdp, "actpass") {
		t.Errorf("offer still contains a=setup:actpass")
	}
	t.Logf("offer SDP:\n%s", sdp)
	if strings.Contains(sdp, "PCMU") || strings.Contains(sdp, "PCMA") {
		t.Errorf("offer must advertise Opus only:\n%s", sdp)
	}
	if got := strings.Count(sdp, "m=audio"); got != 1 {
		t.Errorf("offer has %d audio m-lines, want exactly 1:\n%s", got, sdp)
	}
	if !strings.Contains(sdp, "a=ssrc:") {
		t.Errorf("offer has no a=ssrc line, so the server cannot learn our SSRC:\n%s", sdp)
	}
}

// TestPeerAudioLoopback connects the relay's peer connection to a local
// answerer that mimics chatgpt.com: it answers SDP, opens negotiated stream 0
// and exchanges Opus audio. This exercises both directions without network.
func TestPeerAudioLoopback(t *testing.T) {
	s := testSession(t)
	enc, err := audio.NewEncoder(audio.SampleRate, 24000)
	if err != nil {
		t.Fatal(err)
	}
	dec, err := audio.NewDecoder()
	if err != nil {
		t.Fatal(err)
	}
	s.enc, s.dec, s.ds = enc, dec, audio.NewDownsampler()

	pc, track, _, err := s.newPeer()
	if err != nil {
		t.Fatal(err)
	}
	s.track.Store(track)
	defer pc.Close()

	offer, err := pc.CreateOffer(nil)
	if err != nil {
		t.Fatal(err)
	}
	if err := pc.SetLocalDescription(offer); err != nil {
		t.Fatal(err)
	}
	<-webrtc.GatheringCompletePromise(pc)
	// Send the same rewritten offer the live code posts to chatgpt.com. The
	// old test discarded this rewrite and answered actpass, so it never
	// exercised the setup:active -> setup:passive role path that live uses.
	offerSDP := strings.ReplaceAll(pc.LocalDescription().SDP, "a=setup:actpass", "a=setup:active")
	if !strings.Contains(offerSDP, "a=setup:active") {
		t.Fatal("offer was not rewritten to setup:active")
	}

	// Answerer: pion with the same media engine; it plays the "ChatGPT" role.
	me := &webrtc.MediaEngine{}
	if err := me.RegisterCodec(webrtc.RTPCodecParameters{
		RTPCodecCapability: webrtc.RTPCodecCapability{
			MimeType:  webrtc.MimeTypeOpus,
			ClockRate: 48000,
			Channels:  2,
		},
		PayloadType: 111,
	}, webrtc.RTPCodecTypeAudio); err != nil {
		t.Fatal(err)
	}
	apc, err := webrtc.NewAPI(webrtc.WithMediaEngine(me)).NewPeerConnection(webrtc.Configuration{})
	if err != nil {
		t.Fatal(err)
	}
	defer apc.Close()

	atrack, err := webrtc.NewTrackLocalStaticSample(webrtc.RTPCodecCapability{
		MimeType:  webrtc.MimeTypeOpus,
		ClockRate: 48000,
		Channels:  2,
	}, "audio", "chatgpt")
	if err != nil {
		t.Fatal(err)
	}
	if _, err := apc.AddTrack(atrack); err != nil {
		t.Fatal(err)
	}

	var gotRTP atomic.Int64
	apc.OnTrack(func(tr *webrtc.TrackRemote, _ *webrtc.RTPReceiver) {
		for {
			if _, _, err := tr.ReadRTP(); err != nil {
				return
			}
			gotRTP.Add(1)
		}
	})
	neg, id := true, uint16(0)
	adc, err := apc.CreateDataChannel("oai-events", &webrtc.DataChannelInit{Negotiated: &neg, ID: &id})
	if err != nil {
		t.Fatal(err)
	}
	adc.OnOpen(func() {})

	if err := apc.SetRemoteDescription(webrtc.SessionDescription{
		Type: webrtc.SDPTypeOffer,
		SDP:  offerSDP,
	}); err != nil {
		t.Fatal(err)
	}
	answer, err := apc.CreateAnswer(nil)
	if err != nil {
		t.Fatal(err)
	}
	if err := apc.SetLocalDescription(answer); err != nil {
		t.Fatal(err)
	}
	// An answerer that sees setup:active must answer setup:passive. This is
	// the role arrangement of the real chatgpt.com answer, which the old test
	// never reached because it answered the un-rewritten actpass offer.
	if got := apc.LocalDescription().SDP; !strings.Contains(got, "a=setup:passive") {
		t.Fatalf("answerer did not answer setup:passive:\n%s", got)
	}
	if err := pc.SetRemoteDescription(*apc.LocalDescription()); err != nil {
		t.Fatal(err)
	}

	select {
	case <-s.dcReady:
	case <-time.After(10 * time.Second):
		t.Fatal("data channel did not open")
	}

	// Uplink: board-grade 20 ms PCM frames must reach the answerer through
	// the session's own buffer -> Opus encoder -> track path.
	if err := track.WriteSample(mediaSample(mustEncode(t, enc))); err != nil {
		t.Fatal(err)
	}
	s.upReady.Store(true)
	s.pushAudio(make([]byte, audio.FrameBytes*2)) // two 20 ms frames in one call
	deadline := time.Now().Add(5 * time.Second)
	for gotRTP.Load() < 2 && time.Now().Before(deadline) {
		time.Sleep(10 * time.Millisecond)
	}
	if gotRTP.Load() < 2 {
		t.Fatalf("answerer received %d uplink RTP packets, want >= 2", gotRTP.Load())
	}
	// The live stat used to read outbound-rtp from pc.GetStats(), which pion
	// v4 never emits for senders, so rtp_out_packets was always 0 no matter
	// what really left the socket. The interceptor counter is independent of
	// the answerer and must show the same packets.
	if n := s.rtpOut.packets.Load(); n < gotRTP.Load() {
		t.Fatalf("rtpOut counter = %d, answerer received %d", n, gotRTP.Load())
	}
	if s.rtpOut.bytes.Load() == 0 {
		t.Fatal("rtpOut counter saw no bytes")
	}

	// Downlink: an Opus packet from the "server" must appear in the playout
	// queue resampled to 16 kHz (320 samples = 640 bytes).
	if err := atrack.WriteSample(mediaSample(mustEncode(t, enc))); err != nil {
		t.Fatal(err)
	}
	deadline = time.Now().Add(5 * time.Second)
	var frame []byte
	for frame == nil && time.Now().Before(deadline) {
		frame = s.q.pop()
		if frame == nil {
			time.Sleep(10 * time.Millisecond)
		}
	}
	if frame == nil {
		t.Fatal("no downlink audio frame was queued")
	}
	if len(frame) != audio.FrameBytes {
		t.Fatalf("downlink frame is %d bytes, want %d", len(frame), audio.FrameBytes)
	}

	// Data channel: a state_update from "ChatGPT" must reach the board as a
	// state frame. This is the live path that was silent on the VPS.
	rec := s.out.(*recordWriter)
	sendDC := func(inner string) {
		raw, err := json.Marshal(dataMessage{Type: "data_message", Data: inner})
		if err != nil {
			t.Fatal(err)
		}
		if err := adc.SendText(string(raw)); err != nil {
			t.Fatal(err)
		}
	}
	sendDC(`{"type":"state_update","payload":{"new_state":"speaking"}}`)
	waitFor(t, "speaking state", func() bool { return hasState(rec, StateSpeaking) })

	// Binary PPID must be parsed too (the live server's messages may not be
	// text frames as far as pion is concerned).
	bin, _ := json.Marshal(dataMessage{Type: "data_message", Data: `{"type":"state_update","payload":{"new_state":"responding"}}`})
	if err := adc.Send(bin); err != nil {
		t.Fatal(err)
	}
	waitFor(t, "thinking state", func() bool { return hasState(rec, StateThinking) })

	// A bare inner message (no data_message envelope) must also be accepted.
	if err := adc.SendText(`{"type":"state_update","payload":{"new_state":"idle"}}`); err != nil {
		t.Fatal(err)
	}
	waitFor(t, "bare listening state", func() bool { return hasState(rec, StateListening) })

	// Unknown events are counted and must not break the session.
	sendDC(`{"type":"mystery_event","payload":{"x":1}}`)
	waitFor(t, "unknown event counted", func() bool {
		_, types := s.st.dcSnapshot()
		return types["mystery_event"] == 1
	})

	if s.st.boardFrames.Load() < 1 || s.st.opusPackets.Load() < 1 {
		t.Fatalf("uplink counters empty: frames=%d opus=%d",
			s.st.boardFrames.Load(), s.st.opusPackets.Load())
	}
	if s.st.rtpPackets.Load() < 1 || s.st.decodedOpus.Load() < 1 {
		t.Fatalf("downlink counters empty: rtp=%d decoded=%d",
			s.st.rtpPackets.Load(), s.st.decodedOpus.Load())
	}
	s.logCallStats() // must not panic and must read all counters
}
