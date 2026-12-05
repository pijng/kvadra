package chatgpt

import (
	"context"
	"io"
	"log/slog"
	"os"
	"path/filepath"
	"testing"
	"time"

	"kvadra-relay/internal/config"
)

// TestLiveOfferShape is a manual diagnostic: it posts a deliberately invalid
// offer with a dummy token to chatgpt.com and expects HTTP 400 invalid_offer
// (not a Cloudflare 403). Run it on the VPS:
//
//	RELAY_LIVE_OFFER=1 go test ./internal/chatgpt -run TestLiveOfferShape -v
func TestLiveOfferShape(t *testing.T) {
	if os.Getenv("RELAY_LIVE_OFFER") != "1" {
		t.Skip("set RELAY_LIVE_OFFER=1")
	}
	cfg := config.Default()
	cfg.CookieFile = filepath.Join(t.TempDir(), "cookie.json")
	cfg.TLSFingerprint = "chrome"
	log := slog.New(slog.NewTextHandler(io.Discard, nil))
	c, err := New(cfg, log)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := c.SetHelloCookie("__Secure-next-auth.session-token.0=dummy"); err != nil {
		t.Fatal(err)
	}
	sdp := "v=0\r\no=- 1 1 IN IP4 0.0.0.0\r\ns=-\r\nt=0 0\r\na=group:BUNDLE 0\r\n" +
		"m=audio 9 UDP/TLS/RTP/SAVPF 111\r\nc=IN IP4 0.0.0.0\r\na=mid:0\r\n" +
		"a=rtcp-mux\r\na=sendrecv\r\na=rtpmap:111 opus/48000/2\r\n"
	sess, _ := BuildSession(SessionOptions{Voice: "cove", Language: "ru"})
	ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
	defer cancel()
	answer, err := c.PostOffer(ctx, "dummy-token", sdp, sess, "ru")
	t.Logf("answer bytes=%d err=%v", len(answer), err)
	if err != nil {
		if ce, ok := err.(*Error); ok {
			t.Logf("classified: code=%s message=%s", ce.Code, ce.Message)
		}
	}
}
