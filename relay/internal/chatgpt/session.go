package chatgpt

import (
	"encoding/json"
	"os"
	"strings"
	"time"
)

// SessionOptions configures the "session" form field of the /realtime/wm call.
type SessionOptions struct {
	Voice    string
	Language string
}

// BuildSession builds the session JSON sent alongside the SDP offer.
func BuildSession(opts SessionOptions) ([]byte, error) {
	id, err := randomUUID()
	if err != nil {
		return nil, err
	}
	voice := normalizeVoice(opts.Voice)
	lang := opts.Language
	if lang == "" {
		lang = "auto"
	}
	_, offset := time.Now().Zone()
	tz := localTimezoneName()
	session := map[string]any{
		"backend_reasoning_effort": "instant",
		"language_code":            lang,
		"requested_default_model":  "",
		"voice":                    voice,
		"voice_session_id":         id,
		"voice_status_request_id":  id,
		// Same convention as JavaScript's Date#getTimezoneOffset: minutes
		// behind UTC (UTC+3 -> -180), as the reference client sends.
		"timezone_offset_min":           -(offset / 60),
		"timezone":                      tz,
		"voice_mode":                    "wingman",
		"model_slug":                    "",
		"model_slug_advanced":           "",
		"client_tools":                  []any{},
		"history_and_training_disabled": false,
		"conversation_mode":             map[string]string{"kind": "primary_assistant"},
		"enable_message_streaming":      true,
	}
	return json.Marshal(session)
}

// knownVoices are the voice names the web client offers.
var knownVoices = map[string]bool{
	"cove": true, "juniper": true, "maple": true, "ember": true, "breeze": true,
	"fathom": true, "glimmer": true, "orbit": true, "vale": true,
	"viola": true, "rio": true, "aube": true, "rivage": true, "sonna": true,
	"miko": true, "leher": true, "neer": true, "himari": true, "rindo": true,
	"haetsal": true, "hanul": true, "tinta": true, "arrullo": true, "bubbie": true,
}

func normalizeVoice(voice string) string {
	voice = strings.ToLower(strings.TrimSpace(voice))
	if knownVoices[voice] {
		return voice
	}
	return "cove"
}

// localTimezoneName returns an IANA zone name even when Go reports "Local"
// (Debian/Ubuntu keep the name in /etc/timezone).
func localTimezoneName() string {
	loc := time.Now().Location().String()
	if loc != "Local" && loc != "UTC" {
		return loc
	}
	if data, err := os.ReadFile("/etc/timezone"); err == nil {
		if name := strings.TrimSpace(string(data)); name != "" && strings.Contains(name, "/") {
			return name
		}
	}
	return loc
}

var languageRegions = map[string]string{
	"ar": "ar-SA",
	"de": "de-DE",
	"en": "en-US",
	"es": "es-ES",
	"fr": "fr-FR",
	"hi": "hi-IN",
	"it": "it-IT",
	"ja": "ja-JP",
	"ko": "ko-KR",
	"nl": "nl-NL",
	"pl": "pl-PL",
	"pt": "pt-BR",
	"ru": "ru-RU",
	"tr": "tr-TR",
	"uk": "uk-UA",
	"zh": "zh-CN",
}

// LanguageHeader maps "ru" to "ru-RU" for the OAI-Language header.
func LanguageHeader(lang string) string {
	lang = strings.TrimSpace(lang)
	if lang == "" || strings.EqualFold(lang, "auto") {
		return "en-US"
	}
	if strings.Contains(lang, "-") {
		return lang
	}
	if region, ok := languageRegions[strings.ToLower(lang)]; ok {
		return region
	}
	return lang + "-" + strings.ToUpper(lang)
}

// SetHelloCookie forwards the cookie from a hello frame to the store.
func (c *Client) SetHelloCookie(raw string) (bool, error) { return c.cookies.SetHelloCookie(raw) }

// ReloadCookies picks up a cookie file written by `kvadra-relay -set-cookie`
// while this process is running.
func (c *Client) ReloadCookies() (bool, error) { return c.cookies.ReloadIfChanged() }

// HasSession reports whether a ChatGPT session cookie is stored.
func (c *Client) HasSession() bool { return c.cookies.HasSession() }
