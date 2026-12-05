// Package chatgpt talks to the unofficial chatgpt.com web voice endpoint:
// it refreshes the access token from the session cookie, posts the SDP offer
// to /realtime/wm and parses the answer.
package chatgpt

import (
	"bytes"
	"context"
	"crypto/tls"
	"encoding/base64"
	"encoding/json"
	"fmt"
	"io"
	"log/slog"
	"mime/multipart"
	"net"
	"net/http"
	"strings"
	"time"

	utls "github.com/refraction-networking/utls"

	"kvadra-relay/internal/config"
)

const (
	baseURL      = "https://chatgpt.com"
	sessionURL   = baseURL + "/api/auth/session"
	realtimeURL  = baseURL + "/realtime/wm?dcid=0"
	chromeUA     = "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/136.0.0.0 Safari/537.36"
	acceptLang   = "ru-RU,ru;q=0.9,en-US;q=0.8,en;q=0.7"
	clientVer    = "prod-9f3c2a1b7d"
	clientBuild  = "5847317"
	minimumToken = 5 * time.Minute
)

// Error codes sent to the board.
const (
	CodeAuth     = "auth"
	CodeQuota    = "quota"
	CodeNetwork  = "network"
	CodeInternal = "internal"
)

// Error is a classified relay error.
type Error struct {
	Code    string
	Message string
}

func (e *Error) Error() string { return e.Code + ": " + e.Message }

func newError(code, format string, args ...any) *Error {
	return &Error{Code: code, Message: fmt.Sprintf(format, args...)}
}

// SessionInfo is the result of GET /api/auth/session.
type SessionInfo struct {
	AccessToken string
	Email       string
	Expires     time.Time // session expiry reported by the server (may be zero)
	TokenExp    time.Time // accessToken JWT exp (may be zero)
}

// Client is an HTTP client for chatgpt.com. It is safe for concurrent use.
type Client struct {
	cfg     *config.Config
	log     *slog.Logger
	http    *http.Client
	cookies *CookieStore
}

// New creates the client and loads the persisted cookie file.
func New(cfg *config.Config, log *slog.Logger) (*Client, error) {
	store, err := OpenCookieStore(cfg.CookieFile)
	if err != nil {
		return nil, err
	}
	dialer := &net.Dialer{Timeout: 10 * time.Second, KeepAlive: 30 * time.Second}
	tr := &http.Transport{
		DialContext:           dialer.DialContext,
		ForceAttemptHTTP2:     false,
		TLSNextProto:          map[string]func(string, *tls.Conn) http.RoundTripper{},
		MaxIdleConns:          2,
		MaxIdleConnsPerHost:   2,
		IdleConnTimeout:       60 * time.Second,
		TLSHandshakeTimeout:   10 * time.Second,
		ResponseHeaderTimeout: 40 * time.Second,
	}
	if cfg.TLSFingerprint == "go" {
		tr.DialTLSContext = dialTLSStdlib
	} else {
		tr.DialTLSContext = dialTLSChrome
	}
	c := &Client{
		cfg:     cfg,
		log:     log,
		cookies: store,
		http: &http.Client{
			Transport: tr,
			Timeout:   0, // per-request contexts carry the deadline
		},
	}
	return c, nil
}

// dialTLSChrome performs a TLS handshake that imitates Chrome's ClientHello
// (HTTP/1.1 ALPN only, which is what passes Cloudflare on the VPS).
func dialTLSChrome(ctx context.Context, network, addr string) (net.Conn, error) {
	d := &net.Dialer{Timeout: 10 * time.Second}
	raw, err := d.DialContext(ctx, network, addr)
	if err != nil {
		return nil, err
	}
	host, _, err := net.SplitHostPort(addr)
	if err != nil {
		raw.Close()
		return nil, err
	}
	cfg := &utls.Config{
		ServerName: host,
		NextProtos: []string{"http/1.1"},
		MinVersion: utls.VersionTLS12,
	}
	conn := utls.UClient(raw, cfg, utls.HelloChrome_Auto)
	// The Chrome preset offers h2, but chatgpt.com behind Cloudflare rejects
	// the relay's HTTP/2 fingerprint; HTTP/1.1 is what works from the VPS.
	if err := conn.BuildHandshakeState(); err != nil {
		raw.Close()
		return nil, fmt.Errorf("utls handshake state: %w", err)
	}
	replaced := false
	for i, ext := range conn.Extensions {
		if _, ok := ext.(*utls.ALPNExtension); ok {
			conn.Extensions[i] = &utls.ALPNExtension{AlpnProtocols: []string{"http/1.1"}}
			replaced = true
		}
	}
	if !replaced {
		conn.Extensions = append(conn.Extensions, &utls.ALPNExtension{AlpnProtocols: []string{"http/1.1"}})
	}
	if err := conn.HandshakeContext(ctx); err != nil {
		raw.Close()
		return nil, fmt.Errorf("utls handshake: %w", err)
	}
	return conn, nil
}

// dialTLSStdlib is the fallback for hosts where the uTLS fingerprint is not
// needed (tls_fingerprint: "go").
func dialTLSStdlib(ctx context.Context, network, addr string) (net.Conn, error) {
	d := &net.Dialer{Timeout: 10 * time.Second}
	raw, err := d.DialContext(ctx, network, addr)
	if err != nil {
		return nil, err
	}
	host, _, err := net.SplitHostPort(addr)
	if err != nil {
		raw.Close()
		return nil, err
	}
	conn := tls.Client(raw, &tls.Config{
		ServerName: host,
		NextProtos: []string{"http/1.1"},
		MinVersion: tls.VersionTLS12,
	})
	if err := conn.HandshakeContext(ctx); err != nil {
		raw.Close()
		return nil, err
	}
	return conn, nil
}

func (c *Client) setBrowserHeaders(req *http.Request) {
	h := req.Header
	h.Set("User-Agent", chromeUA)
	h.Set("Accept-Language", acceptLang)
	h.Set("Origin", "https://chatgpt.com")
	h.Set("Referer", "https://chatgpt.com/")
	h.Set("OAI-Device-Id", c.cookies.DeviceID())
	h.Set("sec-ch-ua", `"Chromium";v="136", "Google Chrome";v="136", "Not.A/Brand";v="99"`)
	h.Set("sec-ch-ua-mobile", "?0")
	h.Set("sec-ch-ua-platform", `"Linux"`)
	if cookie := c.cookies.Header(); cookie != "" {
		h.Set("Cookie", cookie)
	}
}

// Auth fetches /api/auth/session and returns a usable access token. The
// rotated cookie is persisted before the token is handed back. When the token
// has less than 5 minutes left, one refresh attempt is made and a fresh
// error is returned if the server did not extend it.
func (c *Client) Auth(ctx context.Context) (*SessionInfo, error) {
	info, err := c.fetchSession(ctx)
	if err != nil {
		return nil, err
	}
	if !info.TokenExp.IsZero() && time.Until(info.TokenExp) < minimumToken {
		c.log.Warn("access token expires soon, refreshing",
			"left", time.Until(info.TokenExp).Truncate(time.Second).String())
		info2, err2 := c.fetchSession(ctx)
		if err2 == nil {
			info = info2
		}
		if left := time.Until(info.TokenExp); info.TokenExp.IsZero() || left < minimumToken {
			return nil, newError(CodeAuth, "access token expires in %s; update the ChatGPT cookie",
				left.Truncate(time.Second))
		}
	}
	return info, nil
}

func (c *Client) fetchSession(ctx context.Context) (*SessionInfo, error) {
	if !c.cookies.HasSession() {
		return nil, newError(CodeAuth, "no ChatGPT session cookie on the relay; send it in hello or run --set-cookie")
	}
	var lastErr error
	for attempt := 0; attempt < 2; attempt++ {
		if attempt > 0 {
			select {
			case <-ctx.Done():
				return nil, newError(CodeNetwork, "session refresh cancelled")
			case <-time.After(time.Second):
			}
		}
		req, err := http.NewRequestWithContext(ctx, http.MethodGet, sessionURL, nil)
		if err != nil {
			return nil, newError(CodeInternal, "build session request: %v", err)
		}
		c.setBrowserHeaders(req)
		req.Header.Set("Accept", "application/json")
		resp, err := c.http.Do(req)
		if err != nil {
			lastErr = newError(CodeNetwork, "session request failed: %v", err)
			continue
		}
		if _, cerr := c.cookies.ApplySetCookies(resp); cerr != nil {
			c.log.Warn("persist rotated cookie failed", "error", cerr)
		}
		body, rerr := io.ReadAll(io.LimitReader(resp.Body, 1<<20))
		resp.Body.Close()
		if rerr != nil {
			lastErr = newError(CodeNetwork, "read session response: %v", rerr)
			continue
		}
		if resp.StatusCode != http.StatusOK {
			if resp.StatusCode == http.StatusUnauthorized || resp.StatusCode == http.StatusForbidden {
				return nil, newError(CodeAuth, "chatgpt.com session returned HTTP %d (cookie expired?)", resp.StatusCode)
			}
			return nil, newError(CodeNetwork, "chatgpt.com session returned HTTP %d", resp.StatusCode)
		}
		var raw struct {
			AccessToken string `json:"accessToken"`
			Expires     string `json:"expires"`
			User        struct {
				Email string `json:"email"`
			} `json:"user"`
		}
		if err := json.Unmarshal(body, &raw); err != nil {
			return nil, newError(CodeAuth, "session response is not JSON; cookie likely expired")
		}
		if raw.AccessToken == "" {
			return nil, newError(CodeAuth, "chatgpt.com returned no accessToken; the session cookie is dead")
		}
		info := &SessionInfo{AccessToken: raw.AccessToken, Email: raw.User.Email}
		if raw.Expires != "" {
			if t, err := time.Parse(time.RFC3339, raw.Expires); err == nil {
				info.Expires = t
			}
		}
		if exp, ok := jwtExpiry(raw.AccessToken); ok {
			info.TokenExp = exp
		} else {
			c.log.Warn("access token has no readable exp claim")
		}
		c.log.Info("chatgpt session ok", "email", info.Email,
			"token_expires_in", time.Until(info.TokenExp).Truncate(time.Second).String())
		return info, nil
	}
	return nil, lastErr
}

// PostOffer sends the SDP offer + session JSON as multipart/form-data and
// returns the SDP answer.
func (c *Client) PostOffer(ctx context.Context, token, sdp string, sessJSON []byte, language string) (string, error) {
	var buf bytes.Buffer
	mw := multipart.NewWriter(&buf)
	if err := mw.WriteField("sdp", sdp); err != nil {
		return "", newError(CodeInternal, "multipart sdp: %v", err)
	}
	if err := mw.WriteField("session", string(sessJSON)); err != nil {
		return "", newError(CodeInternal, "multipart session: %v", err)
	}
	if err := mw.Close(); err != nil {
		return "", newError(CodeInternal, "multipart close: %v", err)
	}

	req, err := http.NewRequestWithContext(ctx, http.MethodPost, realtimeURL, &buf)
	if err != nil {
		return "", newError(CodeInternal, "build offer request: %v", err)
	}
	c.setBrowserHeaders(req)
	sid, err := randomUUID()
	if err != nil {
		return "", newError(CodeInternal, "uuid: %v", err)
	}
	req.Header.Set("Authorization", "Bearer "+token)
	req.Header.Set("Content-Type", mw.FormDataContentType())
	req.Header.Set("Accept", "application/sdp")
	req.Header.Set("OAI-Session-Id", sid)
	req.Header.Set("OAI-Language", LanguageHeader(language))
	req.Header.Set("OAI-Client-Version", clientVer)
	req.Header.Set("OAI-Client-Build-Number", clientBuild)
	req.Header.Set("X-OpenAI-Target-Path", "/realtime/wm")
	req.Header.Set("X-OpenAI-Target-Route", "/realtime/wm")

	resp, err := c.http.Do(req)
	if err != nil {
		return "", newError(CodeNetwork, "offer request failed: %v", err)
	}
	if _, cerr := c.cookies.ApplySetCookies(resp); cerr != nil {
		c.log.Warn("persist rotated cookie failed", "error", cerr)
	}
	body, rerr := io.ReadAll(io.LimitReader(resp.Body, 1<<20))
	resp.Body.Close()
	if rerr != nil {
		return "", newError(CodeNetwork, "read offer response: %v", rerr)
	}
	answer := string(body)
	switch {
	case resp.StatusCode == http.StatusOK || resp.StatusCode == http.StatusCreated:
		if !strings.HasPrefix(strings.TrimSpace(answer), "v=0") {
			return "", newError(CodeInternal, "chatgpt.com returned HTTP %d without SDP: %s",
				resp.StatusCode, snippet(answer))
		}
		c.log.Info("realtime offer accepted", "status", resp.StatusCode, "sdp_bytes", len(answer))
		return answer, nil
	case resp.StatusCode == http.StatusUnauthorized:
		return "", newError(CodeAuth, "realtime endpoint: HTTP 401 (access token rejected)")
	case resp.StatusCode == http.StatusForbidden:
		return "", newError(CodeNetwork, "realtime endpoint: HTTP 403 (Cloudflare/region); %s", snippet(answer))
	case resp.StatusCode == http.StatusTooManyRequests:
		return "", newError(CodeQuota, "realtime endpoint: HTTP 429 (rate limited)")
	case resp.StatusCode >= 500:
		return "", newError(CodeNetwork, "realtime endpoint: HTTP %d", resp.StatusCode)
	default:
		return "", newError(CodeInternal, "realtime endpoint: HTTP %d: %s", resp.StatusCode, snippet(answer))
	}
}

func snippet(s string) string {
	s = strings.Join(strings.Fields(s), " ")
	if len(s) > 200 {
		s = s[:200]
	}
	return s
}

// jwtExpiry extracts the exp claim without verifying the signature.
func jwtExpiry(token string) (time.Time, bool) {
	parts := strings.Split(token, ".")
	if len(parts) < 2 {
		return time.Time{}, false
	}
	payload, err := base64.RawURLEncoding.DecodeString(parts[1])
	if err != nil {
		return time.Time{}, false
	}
	var claims struct {
		Exp int64 `json:"exp"`
	}
	if err := json.Unmarshal(payload, &claims); err != nil || claims.Exp == 0 {
		return time.Time{}, false
	}
	return time.Unix(claims.Exp, 0), true
}
