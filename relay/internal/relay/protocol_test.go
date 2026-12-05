package relay

import (
	"encoding/json"
	"testing"
)

func envelope(t *testing.T, inner any) []byte {
	t.Helper()
	data, err := json.Marshal(inner)
	if err != nil {
		t.Fatal(err)
	}
	raw, err := json.Marshal(dataMessage{Type: "data_message", Data: string(data)})
	if err != nil {
		t.Fatal(err)
	}
	return raw
}

func TestParseStateUpdate(t *testing.T) {
	cases := []struct {
		in    string
		state string
	}{
		{"listening", StateListening},
		{"speaking", StateSpeaking},
		{"responding", StateThinking},
		{"idle", StateListening},
	}
	for _, tc := range cases {
		raw := envelope(t, map[string]any{
			"type":    "state_update",
			"payload": map[string]string{"new_state": tc.in},
		})
		ev, ok := parseChatGPTEvent(raw)
		if !ok {
			t.Fatalf("%q: not parsed", tc.in)
		}
		if ev.State != tc.state {
			t.Errorf("%q -> %q, want %q", tc.in, ev.State, tc.state)
		}
	}
}

func TestParseUsageAndGoodbye(t *testing.T) {
	raw := envelope(t, map[string]any{
		"type":    "usage_update",
		"payload": map[string]any{"hang_up": true, "session_remaining_s": 12},
	})
	ev, ok := parseChatGPTEvent(raw)
	if !ok || !ev.End || ev.UsageRemaining != 12 {
		t.Fatalf("usage_update: ok=%v ev=%+v", ok, ev)
	}

	raw = envelope(t, map[string]any{"type": "goodbye"})
	ev, ok = parseChatGPTEvent(raw)
	if !ok || !ev.End {
		t.Fatalf("goodbye: ok=%v ev=%+v", ok, ev)
	}

	// usage_update without hang_up is not an end.
	raw = envelope(t, map[string]any{"type": "usage_update", "payload": map[string]any{}})
	ev, ok = parseChatGPTEvent(raw)
	if !ok || ev.End {
		t.Fatalf("plain usage_update: ok=%v ev=%+v", ok, ev)
	}
}

func TestParseToolUpdateHangup(t *testing.T) {
	raw := envelope(t, map[string]any{
		"type":    "tool_update",
		"payload": map[string]string{"update_type": "hangup"},
	})
	ev, ok := parseChatGPTEvent(raw)
	if !ok || !ev.End || !ev.Drain {
		t.Fatalf("tool_update hangup: ok=%v ev=%+v", ok, ev)
	}
	if ev.EndDetail != "chatgpt: tool_update hangup" {
		t.Fatalf("end detail %q", ev.EndDetail)
	}

	// Any other tool_update is a known event but not an end.
	raw = envelope(t, map[string]any{
		"type":    "tool_update",
		"payload": map[string]string{"update_type": "other"},
	})
	ev, ok = parseChatGPTEvent(raw)
	if !ok || ev.End {
		t.Fatalf("other tool_update: ok=%v ev=%+v", ok, ev)
	}
	if typ, _ := dcEventType(raw); typ != "tool_update" {
		t.Fatalf("dcEventType = %q", typ)
	}
}

func TestParseTranscript(t *testing.T) {
	raw := envelope(t, map[string]any{
		"type":    "chat_message_delta",
		"payload": map[string]string{"direction": "out", "text": "привет"},
	})
	ev, ok := parseChatGPTEvent(raw)
	if !ok || ev.Transcript == nil {
		t.Fatalf("transcript: ok=%v ev=%+v", ok, ev)
	}
	if ev.Transcript.Role != "assistant" || ev.Transcript.Text != "привет" {
		t.Fatalf("unexpected transcript %+v", *ev.Transcript)
	}

	raw = envelope(t, map[string]any{
		"type":    "chat_message_delta",
		"payload": map[string]string{"direction": "in", "delta": "как дела"},
	})
	ev, ok = parseChatGPTEvent(raw)
	if !ok || ev.Transcript == nil || ev.Transcript.Role != "user" || ev.Transcript.Text != "как дела" {
		t.Fatalf("user transcript: ok=%v ev=%+v", ok, ev)
	}
}

func TestParseIgnoresUnknownAndBroken(t *testing.T) {
	if _, ok := parseChatGPTEvent([]byte(`{"type":"other","data":"x"}`)); ok {
		t.Error("non data_message parsed")
	}
	if _, ok := parseChatGPTEvent([]byte(`not json`)); ok {
		t.Error("broken JSON parsed")
	}
	raw := envelope(t, map[string]any{"type": "spawn_update", "payload": map[string]any{}})
	if _, ok := parseChatGPTEvent(raw); ok {
		t.Error("unknown inner type parsed")
	}
}

func TestActionEnvelope(t *testing.T) {
	var env dataMessage
	if err := json.Unmarshal(actionEnvelope("stop_speaking"), &env); err != nil {
		t.Fatal(err)
	}
	if env.Type != "data_message" {
		t.Fatalf("outer type %q", env.Type)
	}
	var inner struct {
		Type    string `json:"type"`
		Payload struct {
			Action string `json:"action"`
		} `json:"payload"`
	}
	if err := json.Unmarshal([]byte(env.Data), &inner); err != nil {
		t.Fatal(err)
	}
	if inner.Type != "action_request" || inner.Payload.Action != "stop_speaking" {
		t.Fatalf("unexpected action envelope: %s", env.Data)
	}
}

func TestParseBareAndNestedMessages(t *testing.T) {
	bare := []byte(`{"type":"state_update","payload":{"new_state":"speaking"}}`)
	ev, ok := parseChatGPTEvent(bare)
	if !ok || ev.State != StateSpeaking {
		t.Fatalf("bare message: ok=%v ev=%+v", ok, ev)
	}
	if typ, ok := dcEventType(bare); !ok || typ != "state_update" {
		t.Fatalf("bare dcEventType = %q, %v", typ, ok)
	}

	// Two nested envelopes must still be unwrapped (seneca supports 4).
	once := envelope(t, map[string]any{
		"type":    "state_update",
		"payload": map[string]string{"new_state": "listening"},
	})
	twice, err := json.Marshal(dataMessage{Type: "data_message", Data: string(once)})
	if err != nil {
		t.Fatal(err)
	}
	ev, ok = parseChatGPTEvent(twice)
	if !ok || ev.State != StateListening {
		t.Fatalf("nested message: ok=%v ev=%+v", ok, ev)
	}
}
