package relay

import (
	"context"
	"encoding/binary"
	"errors"
	"io"
	"log/slog"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	"github.com/pion/interceptor"
	"github.com/pion/webrtc/v4"
	"github.com/pion/webrtc/v4/pkg/media"

	"kvadra-relay/internal/audio"
	"kvadra-relay/internal/chatgpt"
)

const (
	callTimeout     = 25 * time.Second
	maxQueuedFrames = 10 // 200 ms of downlink audio

	// downlinkFrameMS is the duration of one PCM16 frame sent to the board.
	downlinkFrameMS = 20
	// SPEAK_LEVEL is the mean |PCM16| sample value above which a downlink
	// frame counts as ChatGPT talking. Opus silence/DTX decodes to near
	// zero, so real speech is far above this.
	SPEAK_LEVEL = 100
	// SPEAK_HANGOVER_MS keeps the board in "speaking" after the last loud
	// frame. It is the hysteresis that stops word gaps from flapping the
	// state to "listening".
	SPEAK_HANGOVER_MS = 600
	// speakHangoverFrames is SPEAK_HANGOVER_MS in 20 ms frames.
	speakHangoverFrames = SPEAK_HANGOVER_MS / downlinkFrameMS
)

// audioQueue is a bounded downlink FIFO. When full, the oldest frame is
// dropped so latency stays under 200 ms.
type audioQueue struct {
	mu     sync.Mutex
	frames [][]byte
	max    int
}

func newAudioQueue(max int) *audioQueue { return &audioQueue{max: max} }

func (q *audioQueue) push(f []byte) {
	q.mu.Lock()
	defer q.mu.Unlock()
	if len(q.frames) >= q.max {
		q.frames = q.frames[1:]
	}
	q.frames = append(q.frames, f)
}

func (q *audioQueue) pop() []byte {
	q.mu.Lock()
	defer q.mu.Unlock()
	if len(q.frames) == 0 {
		return nil
	}
	f := q.frames[0]
	q.frames = q.frames[1:]
	return f
}

func (q *audioQueue) clear() {
	q.mu.Lock()
	q.frames = nil
	q.mu.Unlock()
}

// boardConn is the session's text/binary sink. wsConn implements it; tests
// substitute a recorder.
type boardConn interface {
	writeJSON(v any) error
	writeBinary(b []byte) error
	Close() error
}

// session is one voice call: a board WebSocket plus one WebRTC peer
// connection to chatgpt.com.
type session struct {
	srv   *Server
	ws    *wsConn
	out   boardConn
	hello clientMsg
	log   *slog.Logger

	ctx    context.Context
	cancel context.CancelFunc
	closed atomic.Bool
	// remoteEnd is set when ChatGPT sends goodbye/close_*/hang_up, so the
	// data-channel close log can tell a server-initiated end from a local or
	// transport one.
	remoteEnd atomic.Bool
	// draining is set by a tool_update hangup: the downlink frames already
	// queued for the board play out first, then the session ends.
	draining atomic.Bool
	drainMu  sync.Mutex
	drainWhy string
	// stopUntil is set by a board stop_speaking: downlink decoded before the
	// next non-speaking state_update (or 800 ms) is stale audio, dropped.
	stopUntil atomic.Int64

	enc     *audio.Encoder
	dec     *audio.Decoder
	ds      *audio.Downsampler
	pc      atomic.Pointer[webrtc.PeerConnection]
	dc      atomic.Pointer[webrtc.DataChannel]
	track   atomic.Pointer[webrtc.TrackLocalStaticSample]
	rtpOut  rtpOutCounter
	dcReady chan struct{}
	dcOnce  sync.Once

	dump *sessionDump

	upMu    sync.Mutex
	upBuf   []byte
	upReady atomic.Bool

	downBuf []int16
	q       *audioQueue

	stateMu   sync.Mutex
	sentState string

	// audioMu guards the audio-derived board state. ChatGPT web voice does
	// not send speaking/thinking state_updates, so the playout frames are
	// the only reliable source for barge-in arming and the face.
	audioMu       sync.Mutex
	audioSpeaking bool
	audioQuiet    int // consecutive non-loud frames since the last loud one

	st *callStats
}

func (s *Server) newSession(w *wsConn, hello clientMsg) *session {
	ctx, cancel := context.WithCancel(s.ctx)
	sess := &session{
		srv:     s,
		ws:      w,
		out:     w,
		hello:   hello,
		log:     s.log.With("conn", w.c.RemoteAddr().String()),
		ctx:     ctx,
		cancel:  cancel,
		dcReady: make(chan struct{}),
		q:       newAudioQueue(maxQueuedFrames),
		st:      newCallStats(),
	}
	sess.dump = newSessionDump(s.cfg.DebugDumpDir, w.c.RemoteAddr().String(), sess.log)
	return sess
}

// start runs the whole call. It returns only when the session is over.
func (s *session) start() {
	defer func() {
		if r := recover(); r != nil {
			s.log.Error("session panic", "panic", r)
			s.fail(&chatgpt.Error{Code: chatgpt.CodeInternal, Message: "internal relay panic"})
		}
	}()
	s.log.Info("session starting", "voice", s.hello.Voice, "language", s.hello.Language,
		"cookie_in_hello", s.hello.Cookie != "")
	s.sendState(StateConnecting, "")
	s.st.startedAt.Store(time.Now().UnixNano())
	go s.playoutLoop()
	go s.statsLoop()

	// A cookie may have been installed by `kvadra-relay -set-cookie` after
	// the service started: reload the file before every call.
	if changed, err := s.srv.chat.ReloadCookies(); err != nil {
		s.log.Warn("reload cookie file failed", "error", err)
	} else if changed {
		s.log.Info("reloaded ChatGPT cookie file")
	}

	authCtx, cancelAuth := context.WithTimeout(s.ctx, 45*time.Second)
	info, err := s.srv.chat.Auth(authCtx)
	cancelAuth()
	if err != nil {
		s.fail(err)
		return
	}
	if err := s.openCall(info.AccessToken); err != nil {
		s.fail(err)
		return
	}
	s.log.Info("call established")
}

func (s *session) openCall(token string) error {
	enc, err := audio.NewEncoder(audio.SampleRate, 24000)
	if err != nil {
		return &chatgpt.Error{Code: chatgpt.CodeInternal, Message: "opus encoder: " + err.Error()}
	}
	dec, err := audio.NewDecoder()
	if err != nil {
		return &chatgpt.Error{Code: chatgpt.CodeInternal, Message: "opus decoder: " + err.Error()}
	}
	s.enc, s.dec, s.ds = enc, dec, audio.NewDownsampler()

	pc, track, dc, err := s.newPeer()
	if err != nil {
		return err
	}
	s.pc.Store(pc)
	s.track.Store(track)
	s.dc.Store(dc)

	offer, err := pc.CreateOffer(nil)
	if err != nil {
		pc.Close()
		return &chatgpt.Error{Code: chatgpt.CodeInternal, Message: "create offer: " + err.Error()}
	}
	if err := pc.SetLocalDescription(offer); err != nil {
		pc.Close()
		return &chatgpt.Error{Code: chatgpt.CodeInternal, Message: "set local description: " + err.Error()}
	}

	gathered := webrtc.GatheringCompletePromise(pc)
	select {
	case <-gathered:
	case <-time.After(4 * time.Second):
		s.log.Warn("ICE gathering timed out, sending current candidates")
	case <-s.ctx.Done():
		pc.Close()
		return &chatgpt.Error{Code: chatgpt.CodeNetwork, Message: "session cancelled"}
	}
	// seneca-speaker's working client forces setup:active so it is the DTLS
	// client and owns SCTP stream 0, which is the only stream ChatGPT uses.
	// This rewrite is only in the SDP we send: pion keeps actpass locally and
	// takes its real DTLS role from the answer.
	local := pc.LocalDescription().SDP
	if !strings.Contains(local, "a=setup:actpass") {
		pc.Close()
		return &chatgpt.Error{Code: chatgpt.CodeInternal, Message: "offer has no a=setup:actpass to rewrite"}
	}
	sdp := strings.ReplaceAll(local, "a=setup:actpass", "a=setup:active")
	if !strings.HasSuffix(sdp, "\r\n") {
		sdp += "\r\n"
	}
	s.log.Debug("sdp offer", "sdp", sdp)

	sessJSON, err := chatgpt.BuildSession(chatgpt.SessionOptions{
		Voice:    s.hello.Voice,
		Language: s.hello.Language,
	})
	if err != nil {
		pc.Close()
		return &chatgpt.Error{Code: chatgpt.CodeInternal, Message: "session json: " + err.Error()}
	}

	s.log.Debug("session json", "json", string(sessJSON))
	offerCtx, cancelOffer := context.WithTimeout(s.ctx, 60*time.Second)
	answer, err := s.srv.chat.PostOffer(offerCtx, token, sdp, sessJSON, s.hello.Language)
	cancelOffer()
	if err != nil {
		pc.Close()
		return err
	}
	if err := pc.SetRemoteDescription(webrtc.SessionDescription{
		Type: webrtc.SDPTypeAnswer,
		SDP:  answer,
	}); err != nil {
		pc.Close()
		return &chatgpt.Error{Code: chatgpt.CodeInternal, Message: "set remote description: " + err.Error()}
	}
	s.log.Debug("sdp answer", "sdp", answer)
	s.log.Info("sdp answer media", "summary", summarizeSDP(answer))
	for _, tr := range pc.GetTransceivers() {
		s.log.Info("transceiver negotiated", "mid", tr.Mid(),
			"kind", tr.Kind().String(), "direction", tr.Direction().String())
	}
	// A sendrecv transceiver with a bound track and a non-zero encoding SSRC
	// is the precondition for uplink RTP; log it so a silent uplink can be
	// told apart from an unbound sender.
	for i, sender := range pc.GetSenders() {
		params := sender.GetParameters()
		var ssrc webrtc.SSRC
		var pt webrtc.PayloadType
		if len(params.Encodings) > 0 {
			ssrc = params.Encodings[0].SSRC
			pt = params.Encodings[0].PayloadType
		}
		s.log.Info("sender negotiated", "index", i,
			"track", sender.Track() != nil, "encodings", len(params.Encodings),
			"ssrc", ssrc, "payload_type", pt)
	}
	s.upReady.Store(true)

	select {
	case <-s.dcReady:
	case <-time.After(callTimeout):
		pc.Close()
		return &chatgpt.Error{Code: chatgpt.CodeNetwork, Message: "WebRTC data channel did not open"}
	case <-s.ctx.Done():
		pc.Close()
		return &chatgpt.Error{Code: chatgpt.CodeNetwork, Message: "session cancelled"}
	}
	s.sendState(StateListening, "")
	return nil
}

func (s *session) newPeer() (*webrtc.PeerConnection, *webrtc.TrackLocalStaticSample, *webrtc.DataChannel, error) {
	cfg := s.srv.cfg
	se := webrtc.SettingEngine{}
	if cfg.PublicIP != "" {
		se.SetNAT1To1IPs([]string{cfg.PublicIP}, webrtc.ICECandidateTypeHost)
	}
	// Advertise Opus only: the downlink decoder assumes Opus, and ChatGPT
	// picks it anyway. PT 111 matches the reference answer.
	me := &webrtc.MediaEngine{}
	if err := me.RegisterCodec(webrtc.RTPCodecParameters{
		RTPCodecCapability: webrtc.RTPCodecCapability{
			MimeType:    webrtc.MimeTypeOpus,
			ClockRate:   audio.OpusRate,
			Channels:    2,
			SDPFmtpLine: "minptime=10;useinbandfec=1",
		},
		PayloadType: 111,
	}, webrtc.RTPCodecTypeAudio); err != nil {
		return nil, nil, nil, &chatgpt.Error{Code: chatgpt.CodeInternal, Message: "register opus: " + err.Error()}
	}
	// A custom registry replaces the defaults, so register them explicitly
	// and put the outbound RTP counter last, next to the SRTP writer.
	ir := &interceptor.Registry{}
	if err := webrtc.RegisterDefaultInterceptors(me, ir); err != nil {
		return nil, nil, nil, &chatgpt.Error{Code: chatgpt.CodeInternal, Message: "interceptors: " + err.Error()}
	}
	ir.Add(s.rtpOut.factory())
	api := webrtc.NewAPI(webrtc.WithMediaEngine(me), webrtc.WithSettingEngine(se),
		webrtc.WithInterceptorRegistry(ir))
	conf := webrtc.Configuration{}
	if cfg.STUN != "" {
		conf.ICEServers = []webrtc.ICEServer{{URLs: []string{cfg.STUN}}}
	}
	pc, err := api.NewPeerConnection(conf)
	if err != nil {
		return nil, nil, nil, &chatgpt.Error{Code: chatgpt.CodeInternal, Message: "peer connection: " + err.Error()}
	}

	track, err := webrtc.NewTrackLocalStaticSample(webrtc.RTPCodecCapability{
		MimeType:  webrtc.MimeTypeOpus,
		ClockRate: audio.OpusRate,
		Channels:  2,
	}, "audio", "kvadra-relay")
	if err != nil {
		pc.Close()
		return nil, nil, nil, &chatgpt.Error{Code: chatgpt.CodeInternal, Message: "audio track: " + err.Error()}
	}
	sender, err := pc.AddTrack(track)
	if err != nil {
		pc.Close()
		return nil, nil, nil, &chatgpt.Error{Code: chatgpt.CodeInternal, Message: "add track: " + err.Error()}
	}
	go func() {
		buf := make([]byte, 1500)
		for {
			if _, _, err := sender.Read(buf); err != nil {
				return
			}
		}
	}()

	negotiated := true
	id := uint16(0)
	dc, err := pc.CreateDataChannel("oai-events", &webrtc.DataChannelInit{
		Negotiated: &negotiated,
		ID:         &id,
	})
	if err != nil {
		pc.Close()
		return nil, nil, nil, &chatgpt.Error{Code: chatgpt.CodeInternal, Message: "data channel: " + err.Error()}
	}
	dc.OnOpen(func() {
		s.dcOnce.Do(func() { close(s.dcReady) })
		s.log.Info("data channel open", "label", dc.Label(), "id", id)
	})
	dc.OnClose(func() {
		initiator := "peer/transport"
		switch {
		case s.remoteEnd.Load():
			initiator = "chatgpt event (goodbye/close/hang_up/tool_update)"
		case s.closed.Load() || s.ctx.Err() != nil:
			initiator = "relay"
		}
		total, types := s.st.dcSnapshot()
		s.log.Info("data channel closed", "initiator", initiator,
			"after_s", round1(s.st.sinceStart().Seconds()),
			"dc_messages", total, "dc_types", types,
			"ice_state", pc.ICEConnectionState().String(),
			"pc_state", pc.ConnectionState().String())
		s.logCallStats()
	})
	dc.OnError(func(err error) {
		s.log.Warn("data channel error", "error", err)
	})
	dc.OnMessage(func(m webrtc.DataChannelMessage) { s.onDataChannel(m) })
	pc.OnDataChannel(func(in *webrtc.DataChannel) {
		// ChatGPT also opens stream 2; its events come on our negotiated
		// stream 0, but log incoming channels so a wrong stream is visible.
		id := uint16(0)
		if in.ID() != nil {
			id = *in.ID()
		}
		s.log.Info("incoming data channel", "label", in.Label(), "id", id)
		in.OnMessage(func(m webrtc.DataChannelMessage) {
			s.log.Info("message on incoming data channel", "id", id, "raw", truncateLog(string(m.Data), 300))
		})
	})
	pc.OnTrack(func(tr *webrtc.TrackRemote, _ *webrtc.RTPReceiver) {
		if !strings.EqualFold(tr.Codec().MimeType, webrtc.MimeTypeOpus) {
			s.log.Warn("ignoring non-opus track", "codec", tr.Codec().MimeType)
			return
		}
		go s.readAudio(tr)
	})
	pc.OnICEConnectionStateChange(func(state webrtc.ICEConnectionState) {
		s.st.setICE(state.String(), "")
		s.log.Info("ice state", "state", state.String())
		if state == webrtc.ICEConnectionStateConnected || state == webrtc.ICEConnectionStateCompleted {
			s.logSelectedPair(pc)
		}
	})
	pc.OnConnectionStateChange(func(state webrtc.PeerConnectionState) {
		s.log.Info("peer connection state", "state", state.String())
		if state == webrtc.PeerConnectionStateFailed {
			go s.fail(&chatgpt.Error{Code: chatgpt.CodeNetwork, Message: "WebRTC connection failed"})
		}
	})
	return pc, track, dc, nil
}

// pushAudio accepts PCM16 16 kHz mono from the board in 20 ms frames.
func (s *session) pushAudio(data []byte) {
	if s.closed.Load() {
		return
	}
	s.st.boardBytes.Add(int64(len(data)))
	s.dump.writeUp(data)
	tr := s.track.Load()
	if !s.upReady.Load() || tr == nil || s.enc == nil {
		return
	}
	s.upMu.Lock()
	defer s.upMu.Unlock()
	s.upBuf = append(s.upBuf, data...)
	for len(s.upBuf) >= audio.FrameBytes {
		frame := s.upBuf[:audio.FrameBytes]
		pcm := make([]int16, audio.FrameSamples)
		for i := range pcm {
			pcm[i] = int16(binary.LittleEndian.Uint16(frame[i*2:]))
		}
		var abs int64
		for _, v := range pcm {
			if v < 0 {
				abs -= int64(v)
			} else {
				abs += int64(v)
			}
		}
		s.st.boardFrames.Add(1)
		s.st.boardSamples.Add(int64(len(pcm)))
		s.st.boardAbsSum.Add(abs)

		pkt, err := s.enc.Encode(pcm)
		if err != nil {
			s.st.encodeErrs.Add(1)
			s.log.Debug("opus encode failed", "error", err)
		} else {
			s.st.opusPackets.Add(1)
			s.st.opusBytes.Add(int64(len(pkt)))
			s.st.writeCalls.Add(1)
			if err := tr.WriteSample(media.Sample{
				Data:     pkt,
				Duration: 20 * time.Millisecond,
			}); err != nil {
				s.st.writeErrors.Add(1)
				if n := s.st.writeErrors.Load(); n <= 3 {
					s.log.Warn("uplink WriteSample failed", "error", err, "count", n)
				}
			}
		}
		s.upBuf = s.upBuf[audio.FrameBytes:]
	}
	if len(s.upBuf) > 4*audio.FrameBytes {
		s.upBuf = s.upBuf[len(s.upBuf)-audio.FrameBytes:]
	}
}

// readAudio decodes chatgpt.com Opus into 16 kHz frames and queues them.
func (s *session) readAudio(tr *webrtc.TrackRemote) {
	for {
		pkt, _, err := tr.ReadRTP()
		if err != nil {
			if s.ctx.Err() == nil && !errors.Is(err, io.EOF) {
				s.log.Debug("downlink read ended", "error", err)
			}
			return
		}
		s.st.rtpPackets.Add(1)
		s.st.rtpBytes.Add(int64(len(pkt.Payload)))
		pcm, err := s.dec.Decode(pkt.Payload)
		if err != nil {
			s.st.decodeErrs.Add(1)
			s.log.Debug("opus decode failed", "error", err)
			continue
		}
		s.st.decodedOpus.Add(1)
		s.st.pcm48.Add(int64(len(pcm)))
		out := s.ds.Process(pcm)
		if s.stopMuting() {
			// The board stopped this answer: whatever arrives before the
			// next non-speaking state_update is audio already in flight.
			s.downBuf = nil
			continue
		}
		s.downBuf = append(s.downBuf, out...)
		for len(s.downBuf) >= audio.FrameSamples {
			if s.draining.Load() {
				// ChatGPT already decided to hang up: play what the board
				// already has, do not queue anything new.
				s.downBuf = nil
				break
			}
			frame := make([]byte, audio.FrameBytes)
			for i := range audio.FrameSamples {
				binary.LittleEndian.PutUint16(frame[i*2:], uint16(s.downBuf[i]))
			}
			s.downBuf = s.downBuf[audio.FrameSamples:]
			s.q.push(frame)
		}
		if len(s.downBuf) > audio.FrameSamples*25 {
			s.downBuf = s.downBuf[len(s.downBuf)-audio.FrameSamples*25:]
		}
	}
}

// playoutLoop sends one 20 ms frame every 20 ms, silence when nothing is
// queued, so the board always has something to play.
func (s *session) playoutLoop() {
	ticker := time.NewTicker(downlinkFrameMS * time.Millisecond)
	defer ticker.Stop()
	silence := make([]byte, audio.FrameBytes)
	for {
		select {
		case <-s.ctx.Done():
			return
		case <-ticker.C:
			frame := s.q.pop()
			if frame != nil && s.stopMuting() {
				frame = nil // a frame decoded just before the stop: drop it
			}
			if frame == nil {
				if s.draining.Load() {
					// Queued downlink audio has played out: end cleanly.
					s.end(StateEnded, s.drainReason(), true)
					return
				}
				frame = silence
				s.st.silenceOut.Add(1)
			}
			// Derive the board-facing speaking state from the frame the
			// board is about to play, and send it first so barge-in is
			// armed before the audio arrives.
			s.noteBoardFrame(frame)
			if err := s.out.writeBinary(frame); err != nil {
				s.log.Debug("downlink write failed", "error", err)
				go s.fail(&chatgpt.Error{Code: chatgpt.CodeNetwork, Message: "board disconnected"})
				return
			}
			s.dump.writeDown(frame)
			s.st.framesOut.Add(1)
		}
	}
}

// onDataChannel handles one oai-events message from chatgpt.com.
func (s *session) onDataChannel(m webrtc.DataChannelMessage) {
	typ, _ := dcEventType(m.Data)
	raw := string(m.Data)
	first, unknown := s.st.noteDC(typ, truncateLog(raw, 300))
	if first != "" {
		s.log.Info("dc message", "raw", first)
	}
	if unknown {
		s.log.Info("unknown dc event", "type", typ, "raw", truncateLog(raw, 300))
	}
	s.log.Debug("dc message", "type", typ, "is_string", m.IsString, "bytes", len(m.Data))

	ev, ok := parseChatGPTEvent(m.Data)
	if !ok {
		return
	}
	if ev.UsageRemaining > 0 {
		s.log.Info("usage", "session_remaining_s", ev.UsageRemaining)
	}
	switch {
	case ev.State != "":
		if ev.State != StateSpeaking {
			// ChatGPT left speaking: the stopped answer is over, play again.
			s.stopUntil.Store(0)
		}
		// A real update overrides the audio-derived state and seeds the
		// detector, so a later quiet stretch still reports listening even
		// if no loud frame was ever seen. Sync first so a playout tick
		// cannot race a stale audio transition past this update.
		s.syncAudioState(ev.State)
		s.sendState(ev.State, ev.Detail)
	case ev.Transcript != nil:
		if err := s.out.writeJSON(*ev.Transcript); err != nil {
			s.log.Debug("transcript write failed", "error", err)
		}
	case ev.End:
		s.remoteEnd.Store(true)
		if ev.Drain {
			s.beginHangup(ev.EndDetail)
			return
		}
		go s.end(StateEnded, ev.EndDetail, true)
	}
}

// logSelectedPair logs the ICE candidate pair media is using.
func (s *session) logSelectedPair(pc *webrtc.PeerConnection) {
	sctp := pc.SCTP()
	if sctp == nil {
		return
	}
	dtls := sctp.Transport()
	if dtls == nil {
		return
	}
	ice := dtls.ICETransport()
	if ice == nil {
		return
	}
	pair, err := ice.GetSelectedCandidatePair()
	if err != nil || pair == nil {
		return
	}
	local, remote := pair.Local.String(), pair.Remote.String()
	s.st.setICE(pc.ICEConnectionState().String(), local+" -> "+remote)
	s.log.Info("ice selected pair", "local", local, "remote", remote)
}

// statsLoop logs call counters every 5 s.
func (s *session) statsLoop() {
	ticker := time.NewTicker(5 * time.Second)
	defer ticker.Stop()
	for {
		select {
		case <-s.ctx.Done():
			return
		case <-ticker.C:
			s.logCallStats()
		}
	}
}

// stopMuting reports whether the board's stop_speaking is still discarding
// downlink audio.
func (s *session) stopMuting() bool {
	until := s.stopUntil.Load()
	return until != 0 && time.Now().UnixNano() < until
}

// bargeIn tells ChatGPT to stop talking and drops queued downlink audio. New
// audio is discarded until ChatGPT's next non-speaking state_update or 800 ms,
// whichever comes first, so the answer already in flight is never played.
func (s *session) bargeIn() {
	if s.closed.Load() {
		return
	}
	s.stopUntil.Store(time.Now().Add(800 * time.Millisecond).UnixNano())
	s.q.clear()
	// Do not send state here: the board switches to listening locally and
	// keeps its 800 ms in-flight mute until a non-speaking relay state.
	// Restarting the quiet hangover lets listening arrive naturally.
	s.resetAudioHangover()
	if dc := s.dc.Load(); dc != nil {
		if err := dc.SendText(string(actionEnvelope("stop_speaking"))); err != nil {
			s.log.Debug("send stop_speaking failed", "error", err)
		}
	}
	s.log.Info("stop_speaking from board")
}

// beginHangup handles ChatGPT's tool_update hangup: it lets the downlink
// frames already queued finish playing, then playoutLoop ends the call.
func (s *session) beginHangup(detail string) {
	if !s.draining.CompareAndSwap(false, true) {
		return
	}
	s.remoteEnd.Store(true)
	s.drainMu.Lock()
	s.drainWhy = detail
	s.drainMu.Unlock()
	s.log.Info("chatgpt ended the call, draining queued downlink audio", "detail", detail)
}

func (s *session) drainReason() string {
	s.drainMu.Lock()
	defer s.drainMu.Unlock()
	if s.drainWhy == "" {
		return "chatgpt hangup"
	}
	return s.drainWhy
}

// sendState reports a state change to the board, deduplicating repeats and
// returning whether a frame was written.
func (s *session) sendState(state, detail string) bool {
	if s.closed.Load() {
		return false
	}
	s.stateMu.Lock()
	defer s.stateMu.Unlock()
	if state == s.sentState {
		return false
	}
	s.sentState = state
	// Hold the lock through the write so concurrent real and audio-derived
	// updates cannot reach the board out of order.
	s.writeState(state, detail)
	return true
}

func (s *session) writeState(state, detail string) {
	msg := stateMsg{Type: "state", State: state}
	if detail != "" {
		msg.Detail = detail
	}
	if err := s.out.writeJSON(msg); err != nil {
		s.log.Debug("state write failed", "error", err)
	}
}

// noteBoardFrame derives the board-facing speaking state from one 20 ms
// downlink frame that playoutLoop is about to send to the board. A loud
// frame after a non-speaking run switches to speaking at once; quiet frames
// switch back to listening only after SPEAK_HANGOVER_MS, which keeps word
// gaps from flapping the board's barge-in arm and face.
func (s *session) noteBoardFrame(frame []byte) {
	loud := meanAbsPCM16(frame) > SPEAK_LEVEL
	var next string
	s.audioMu.Lock()
	switch {
	case loud:
		s.audioQuiet = 0
		if !s.audioSpeaking {
			s.audioSpeaking = true
			next = StateSpeaking
		}
	case s.audioSpeaking:
		s.audioQuiet++
		if s.audioQuiet >= speakHangoverFrames {
			s.audioSpeaking = false
			s.audioQuiet = 0
			next = StateListening
		}
	}
	s.audioMu.Unlock()
	if next != "" {
		s.sendAudioState(next)
	}
}

// sendAudioState reports an audio-derived transition and logs it at INFO.
// sendState deduplicates against real state_updates.
func (s *session) sendAudioState(state string) {
	if !s.sendState(state, "") {
		return
	}
	switch state {
	case StateSpeaking:
		s.log.Info("board state speaking (audio)")
	case StateListening:
		s.log.Info("board state listening (audio)")
	}
}

// syncAudioState makes a real ChatGPT state_update override the audio
// detector. Seeding speaking is what lets a quiet stretch later report
// listening even if no loud frame was ever observed.
func (s *session) syncAudioState(state string) {
	s.audioMu.Lock()
	s.audioSpeaking = state == StateSpeaking
	s.audioQuiet = 0
	s.audioMu.Unlock()
}

// resetAudioHangover restarts the quiet count after a barge-in. It does not
// send state: the board switches to listening locally and must keep its
// in-flight mute, and a speaking run still ends through the normal hangover.
func (s *session) resetAudioHangover() {
	s.audioMu.Lock()
	s.audioQuiet = 0
	s.audioMu.Unlock()
}

// meanAbsPCM16 returns the mean absolute sample of a little-endian PCM16
// frame. Opus silence and DTX decode to values near zero.
func meanAbsPCM16(frame []byte) int64 {
	n := len(frame) / 2
	if n == 0 {
		return 0
	}
	var sum int64
	for i := range n {
		v := int32(int16(binary.LittleEndian.Uint16(frame[i*2:])))
		if v < 0 {
			v = -v
		}
		sum += int64(v)
	}
	return sum / int64(n)
}

// fail reports a classified error and ends the session.
func (s *session) fail(err error) {
	if s.closed.Load() {
		return
	}
	code, msg := chatgpt.CodeInternal, err.Error()
	var ce *chatgpt.Error
	if errors.As(err, &ce) {
		code, msg = ce.Code, ce.Message
	}
	s.log.Warn("session failed", "code", code, "message", msg)
	if werr := s.out.writeJSON(errorMsg{Type: "error", Code: code, Message: msg}); werr != nil {
		s.log.Debug("error write failed", "error", werr)
	}
	s.end(StateEnded, msg, true)
}

// end tears the session down exactly once. closeWS closes the board socket.
func (s *session) end(state, detail string, closeWS bool) {
	if !s.closed.CompareAndSwap(false, true) {
		if closeWS {
			s.out.Close()
		}
		return
	}
	s.cancel()
	if dc := s.dc.Load(); dc != nil {
		_ = dc.Close()
	}
	if pc := s.pc.Load(); pc != nil {
		_ = pc.Close()
	}
	s.logCallStats()
	if state != "" {
		s.writeState(state, detail)
	}
	s.dump.close()
	if closeWS {
		s.out.Close()
	}
	s.srv.forget(s)
}
