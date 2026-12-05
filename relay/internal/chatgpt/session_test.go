package chatgpt

import (
	"encoding/json"
	"testing"
	"time"
)

func TestBuildSessionMatchesReference(t *testing.T) {
	raw, err := BuildSession(SessionOptions{Voice: "cove", Language: "ru"})
	if err != nil {
		t.Fatal(err)
	}
	var m map[string]any
	if err := json.Unmarshal(raw, &m); err != nil {
		t.Fatal(err)
	}
	checks := map[string]any{
		"backend_reasoning_effort":      "instant",
		"language_code":                 "ru",
		"voice":                         "cove",
		"voice_mode":                    "wingman",
		"history_and_training_disabled": false,
		"enable_message_streaming":      true,
	}
	for k, want := range checks {
		if got := m[k]; got != want {
			t.Errorf("%s = %v, want %v", k, got, want)
		}
	}
	if m["voice_session_id"] != m["voice_status_request_id"] {
		t.Errorf("voice_session_id and voice_status_request_id differ")
	}
	mode, _ := m["conversation_mode"].(map[string]any)
	if mode["kind"] != "primary_assistant" {
		t.Errorf("conversation_mode = %v", m["conversation_mode"])
	}
	bad, err := BuildSession(SessionOptions{Voice: "", Language: "ru"})
	if err != nil {
		t.Fatal(err)
	}
	var bm map[string]any
	_ = json.Unmarshal(bad, &bm)
	if bm["voice"] != "cove" {
		t.Errorf("empty voice normalized to %v", bm["voice"])
	}
	bad, _ = BuildSession(SessionOptions{Voice: "NotAVoice"})
	_ = json.Unmarshal(bad, &bm)
	if bm["voice"] != "cove" {
		t.Errorf("unknown voice normalized to %v", bm["voice"])
	}

	_, offset := time.Now().Zone()
	if got := int(m["timezone_offset_min"].(float64)); got != -(offset / 60) {
		t.Errorf("timezone_offset_min = %d, want %d (JS getTimezoneOffset convention)", got, -(offset / 60))
	}
}
