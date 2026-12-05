package relay

import (
	"fmt"
	"math"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	"github.com/pion/webrtc/v4"
)

// callStats collects the counters logged every 5 s while a call is active.
// It exists to diagnose "call established but nothing happens" on the VPS.
type callStats struct {
	startedAt atomic.Int64 // unix nano of session start

	boardBytes   atomic.Int64
	boardFrames  atomic.Int64
	boardSamples atomic.Int64
	boardAbsSum  atomic.Int64

	opusPackets atomic.Int64
	opusBytes   atomic.Int64
	encodeErrs  atomic.Int64
	writeCalls  atomic.Int64
	writeErrors atomic.Int64

	rtpPackets  atomic.Int64
	rtpBytes    atomic.Int64
	decodeErrs  atomic.Int64
	decodedOpus atomic.Int64
	pcm48       atomic.Int64

	framesOut  atomic.Int64
	silenceOut atomic.Int64

	dcMu      sync.Mutex
	dcTotal   int64
	dcTypes   map[string]int64
	dcFirst   []string
	dcUnknown map[string]bool

	iceMu    sync.Mutex
	iceState string
	icePair  string
}

func newCallStats() *callStats {
	return &callStats{
		dcTypes:   map[string]int64{},
		dcUnknown: map[string]bool{},
	}
}

func (st *callStats) setICE(state, pair string) {
	st.iceMu.Lock()
	st.iceState = state
	if pair != "" {
		st.icePair = pair
	}
	st.iceMu.Unlock()
}

func (st *callStats) ice() (string, string) {
	st.iceMu.Lock()
	defer st.iceMu.Unlock()
	return st.iceState, st.icePair
}

// sinceStart is zero until start() records the session start time.
func (st *callStats) sinceStart() time.Duration {
	n := st.startedAt.Load()
	if n == 0 {
		return 0
	}
	return time.Since(time.Unix(0, n))
}

// noteDC records one data-channel message and returns the raw message when it
// is among the first three (so the caller can log it) and whether the inner
// type was seen for the first time outside the known set.
func (st *callStats) noteDC(typ, raw string) (first string, logUnknown bool) {
	st.dcMu.Lock()
	defer st.dcMu.Unlock()
	st.dcTotal++
	if typ == "" {
		typ = "<unparsed>"
	}
	st.dcTypes[typ]++
	if len(st.dcFirst) < 3 {
		st.dcFirst = append(st.dcFirst, fmt.Sprintf("%s: %s", typ, raw))
		first = st.dcFirst[len(st.dcFirst)-1]
	}
	if !knownDCTypes[typ] && !st.dcUnknown[typ] {
		st.dcUnknown[typ] = true
		logUnknown = true
	}
	return first, logUnknown
}

func (st *callStats) dcSnapshot() (total int64, types map[string]int64) {
	st.dcMu.Lock()
	defer st.dcMu.Unlock()
	types = make(map[string]int64, len(st.dcTypes))
	for k, v := range st.dcTypes {
		types[k] = v
	}
	return st.dcTotal, types
}

// knownDCTypes is the set seneca/btw/lilo document for oai-events. Anything
// else is logged once with its raw payload.
var knownDCTypes = map[string]bool{
	"state_update":            true,
	"usage_update":            true,
	"goodbye":                 true,
	"close_ready":             true,
	"close_request":           true,
	"chat_message_delta":      true,
	"relay_message":           true,
	"spawn_update":            true,
	"thinking_update":         true,
	"tool_update":             true,
	"session_bootstrap":       true,
	"conversation_update":     true,
	"startup_telemetry":       true,
	"user_transcription_text": true,
	"live_captioning_text":    true,
	"action_request":          true,
	"session.update":          true,
}

// statsLive reports whether pion stats may be read. GetStats walks the ICE
// agent and pion logs "Failed to get candidate pair(s) stats: the agent is
// closed" when it is called on a closed connection, so the final stats line
// of a finished session must not use it.
func statsLive(pc *webrtc.PeerConnection) bool {
	if pc == nil || pc.ConnectionState() == webrtc.PeerConnectionStateClosed {
		return false
	}
	switch pc.ICEConnectionState() {
	case webrtc.ICEConnectionStateClosed, webrtc.ICEConnectionStateFailed:
		return false
	}
	return true
}

// rtpInCounters reads pion's inbound-rtp stats. It deliberately does not try
// to read outbound-rtp: pion v4 never emits that entry for senders (GetStats
// only collects receivers), so the old outbound read was always zero. The
// uplink is measured by the rtpOutCounter interceptor instead. The caller
// must stop using this once the peer connection is closed.
func rtpInCounters(pc *webrtc.PeerConnection) (inPkts uint32, inBytes uint64) {
	if !statsLive(pc) {
		return 0, 0
	}
	for _, s := range pc.GetStats() {
		switch v := s.(type) {
		case webrtc.InboundRTPStreamStats:
			if v.Kind == "audio" {
				inPkts += v.PacketsReceived
				inBytes += v.BytesReceived
			}
		}
	}
	return
}

func round1(f float64) float64 { return math.Round(f*10) / 10 }

// logCallStats writes one INFO line with everything needed to tell whether the
// board audio reaches the track, whether RTP flows both ways, and what the
// data channel is doing.
func (s *session) logCallStats() {
	st := s.st
	boardFrames := st.boardFrames.Load()
	samples := st.boardSamples.Load()
	meanAbs := 0.0
	if samples > 0 {
		meanAbs = float64(st.boardAbsSum.Load()) / float64(samples)
	}
	dcTotal, dcTypes := st.dcSnapshot()
	iceState, icePair := st.ice()
	pcState, connState, dcReady := "", "", false
	select {
	case <-s.dcReady:
		dcReady = true
	default:
	}
	outPkts := s.rtpOut.packets.Load()
	outBytes := s.rtpOut.bytes.Load()
	pc := s.pc.Load()
	var inPkts uint32
	var inBytes uint64
	if !s.closed.Load() && statsLive(pc) {
		inPkts, inBytes = rtpInCounters(pc)
	} else {
		// The final stats line is written after the peer connection was
		// closed. GetStats would log an ICE "agent is closed" error, so
		// report the relay's own readAudio counters instead.
		inPkts = uint32(st.rtpPackets.Load())
		inBytes = uint64(st.rtpBytes.Load())
	}
	if pc != nil {
		pcState = pc.ICEConnectionState().String()
		connState = pc.ConnectionState().String()
	}
	s.log.Info("call stats",
		"board_bytes_in", st.boardBytes.Load(),
		"board_frames_in", boardFrames,
		"board_seconds_in", round1(float64(boardFrames)*0.02),
		"board_mean_abs", int64(meanAbs),
		"opus_packets_enc", st.opusPackets.Load(),
		"opus_bytes_enc", st.opusBytes.Load(),
		"opus_encode_errors", st.encodeErrs.Load(),
		"write_calls", st.writeCalls.Load(),
		"write_errors", st.writeErrors.Load(),
		"rtp_out_packets", outPkts,
		"rtp_out_bytes", outBytes,
		"rtp_out_errors", s.rtpOut.errors.Load(),
		"rtp_in_packets", inPkts,
		"rtp_in_bytes", inBytes,
		"read_rtp_packets", st.rtpPackets.Load(),
		"read_rtp_bytes", st.rtpBytes.Load(),
		"opus_decode_errors", st.decodeErrs.Load(),
		"opus_frames_decoded", st.decodedOpus.Load(),
		"pcm48_samples", st.pcm48.Load(),
		"frames_out", st.framesOut.Load(),
		"silence_frames_out", st.silenceOut.Load(),
		"dc_ready", dcReady,
		"dc_messages", dcTotal,
		"dc_types", dcTypes,
		"ice_state", pcState,
		"ice_state_changes", iceState,
		"ice_pair", icePair,
		"pc_state", connState,
		"up_ready", s.upReady.Load(),
	)
}

// summarizeSDP extracts the media lines of an SDP answer: mids, directions and
// codecs are enough to see whether audio is sendrecv and which PT was chosen.
func summarizeSDP(sdp string) string {
	var parts []string
	for _, line := range strings.Split(sdp, "\r\n") {
		switch {
		case strings.HasPrefix(line, "m="),
			strings.HasPrefix(line, "a=mid:"),
			strings.HasPrefix(line, "a=rtpmap:"),
			strings.HasPrefix(line, "a=setup:"),
			line == "a=sendrecv", line == "a=recvonly", line == "a=sendonly", line == "a=inactive":
			parts = append(parts, line)
		}
	}
	return strings.Join(parts, " | ")
}

func truncateLog(s string, n int) string {
	if len(s) <= n {
		return s
	}
	return s[:n] + "…"
}
