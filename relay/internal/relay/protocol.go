package relay

import "encoding/json"

// States sent to the board in {"type":"state"} frames.
const (
	StateConnecting = "connecting"
	StateListening  = "listening"
	StateThinking   = "thinking"
	StateSpeaking   = "speaking"
	StateEnded      = "ended"
	StateError      = "error"
)

// clientMsg is any text frame from the board.
type clientMsg struct {
	Type     string `json:"type"`
	V        int    `json:"v"`
	Voice    string `json:"voice"`
	Language string `json:"language"`
	Cookie   string `json:"cookie"`
}

type stateMsg struct {
	Type   string `json:"type"`
	State  string `json:"state"`
	Detail string `json:"detail,omitempty"`
}

type errorMsg struct {
	Type    string `json:"type"`
	Code    string `json:"code"`
	Message string `json:"message"`
}

type transcriptMsg struct {
	Type string `json:"type"`
	Role string `json:"role"`
	Text string `json:"text"`
}

// dataMessage is the oai-events envelope.
type dataMessage struct {
	Type string `json:"type"`
	Data string `json:"data"`
}

// innerMessage is the JSON carried inside dataMessage.Data.
type innerMessage struct {
	Type    string          `json:"type"`
	Payload json.RawMessage `json:"payload"`
}

// actionEnvelope wraps a client action_request for the oai-events channel.
func actionEnvelope(action string) []byte {
	inner, _ := json.Marshal(map[string]any{
		"type":    "action_request",
		"payload": map[string]string{"action": action},
	})
	env, _ := json.Marshal(dataMessage{Type: "data_message", Data: string(inner)})
	return env
}

// chatEvent is a parsed, validated oai-events message.
type chatEvent struct {
	Type           string
	State          string
	Detail         string
	Transcript     *transcriptMsg
	End            bool
	Drain          bool // play queued downlink audio before ending
	EndDetail      string
	UsageRemaining int
}

// unwrapDC unwraps up to 4 nested data_message envelopes (string or object
// payload) and also accepts a bare inner JSON object, like the reference
// client and seneca do.
func unwrapDC(raw []byte) (typ string, inner []byte, ok bool) {
	for range 4 {
		var env struct {
			Type string          `json:"type"`
			Data json.RawMessage `json:"data"`
		}
		if json.Unmarshal(raw, &env) != nil || env.Type == "" {
			return "", nil, false
		}
		if env.Type != "data_message" {
			return env.Type, raw, true
		}
		if len(env.Data) == 0 {
			return "", nil, false
		}
		switch env.Data[0] {
		case '"':
			var nested string
			if json.Unmarshal(env.Data, &nested) != nil || nested == "" {
				return "", nil, false
			}
			raw = []byte(nested)
		case '{':
			raw = env.Data
		default:
			return "", nil, false
		}
	}
	return "", nil, false
}

// dcEventType returns the inner type of a data-channel message without
// validating it, so unknown events can still be logged once.
func dcEventType(raw []byte) (string, bool) {
	typ, _, ok := unwrapDC(raw)
	return typ, ok
}

// parseChatGPTEvent parses one raw data-channel message into a chatEvent.
// ok is false for messages the relay does not care about.
func parseChatGPTEvent(raw []byte) (chatEvent, bool) {
	innerType, innerRaw, ok := unwrapDC(raw)
	if !ok {
		return chatEvent{}, false
	}
	var inner innerMessage
	if err := json.Unmarshal(innerRaw, &inner); err != nil {
		return chatEvent{}, false
	}
	inner.Type = innerType
	ev := chatEvent{Type: inner.Type}
	switch inner.Type {
	case "state_update":
		var p struct {
			NewState string `json:"new_state"`
		}
		if json.Unmarshal(inner.Payload, &p) != nil {
			return chatEvent{}, false
		}
		state, ok := mapInnerState(p.NewState)
		if !ok {
			return chatEvent{}, false
		}
		ev.State = state
		ev.Detail = "chatgpt: " + p.NewState
		return ev, true
	case "usage_update":
		var p struct {
			HangUp           bool `json:"hang_up"`
			SessionRemaining int  `json:"session_remaining_s"`
		}
		if json.Unmarshal(inner.Payload, &p) != nil {
			return chatEvent{}, false
		}
		ev.UsageRemaining = p.SessionRemaining
		if p.HangUp {
			ev.End = true
			ev.EndDetail = "chatgpt hang_up"
		}
		return ev, true
	case "goodbye", "close_ready", "close_request":
		ev.End = true
		ev.EndDetail = "chatgpt: " + inner.Type
		return ev, true
	case "tool_update":
		// A tool_update with update_type "hangup" is ChatGPT ending the
		// call of its own accord.
		var p struct {
			UpdateType string `json:"update_type"`
		}
		if json.Unmarshal(inner.Payload, &p) != nil {
			return chatEvent{}, false
		}
		if p.UpdateType == "hangup" {
			ev.End = true
			ev.Drain = true
			ev.EndDetail = "chatgpt: tool_update hangup"
		}
		return ev, true
	case "chat_message_delta", "relay_message":
		var p struct {
			Direction  string `json:"direction"`
			Text       string `json:"text"`
			Delta      string `json:"delta"`
			Transcript string `json:"transcript"`
		}
		if json.Unmarshal(inner.Payload, &p) != nil {
			return chatEvent{}, false
		}
		text := p.Text
		if text == "" {
			text = p.Delta
		}
		if text == "" {
			text = p.Transcript
		}
		if text == "" {
			return chatEvent{}, false
		}
		role := "user"
		if p.Direction == "out" {
			role = "assistant"
		}
		ev.Transcript = &transcriptMsg{Type: "transcript", Role: role, Text: text}
		return ev, true
	default:
		return chatEvent{}, false
	}
}

// mapInnerState translates ChatGPT's state_update to the board's vocabulary.
func mapInnerState(in string) (string, bool) {
	switch in {
	case "listening":
		return StateListening, true
	case "speaking":
		return StateSpeaking, true
	case "responding", "thinking":
		return StateThinking, true
	case "idle":
		return StateListening, true
	default:
		return "", false
	}
}
