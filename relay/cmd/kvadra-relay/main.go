// Command kvadra-relay is the WebRTC <-> WebSocket relay for the Kvadra
// ESP32-S3 voice assistant. See relay/README.md.
package main

import (
	"context"
	"flag"
	"fmt"
	"io"
	"log/slog"
	"os"
	"os/signal"
	"syscall"
	"time"

	"kvadra-relay/internal/chatgpt"
	"kvadra-relay/internal/config"
	"kvadra-relay/internal/relay"
)

const version = "0.1.0"

func main() {
	var (
		cfgPath   = flag.String("config", "/etc/kvadra-relay/config.json", "path to config.json")
		check     = flag.Bool("check", false, "load the cookie, call /api/auth/session and print OK/expired")
		setCookie = flag.String("set-cookie", "", `store a ChatGPT Cookie header value ("-" reads stdin)`)
		showVer   = flag.Bool("version", false, "print version")
	)
	flag.Parse()

	if *showVer {
		fmt.Println("kvadra-relay", version)
		return
	}
	cfg, err := config.Load(*cfgPath)
	if err != nil {
		fmt.Fprintln(os.Stderr, "config error:", err)
		os.Exit(1)
	}
	log := newLogger(cfg.LogLevel)

	if *setCookie != "" {
		raw := *setCookie
		if raw == "-" {
			data, err := io.ReadAll(os.Stdin)
			if err != nil {
				fmt.Fprintln(os.Stderr, "read stdin:", err)
				os.Exit(1)
			}
			raw = string(data)
		}
		store, err := chatgpt.OpenCookieStore(cfg.CookieFile)
		if err != nil {
			fmt.Fprintln(os.Stderr, err)
			os.Exit(1)
		}
		if _, err := store.SetHelloCookie(raw); err != nil {
			fmt.Fprintln(os.Stderr, "store cookie:", err)
			os.Exit(1)
		}
		fmt.Println("cookie stored in", cfg.CookieFile)
		return
	}

	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()

	if *check {
		os.Exit(runCheck(ctx, cfg, log))
	}

	srv, err := relay.New(ctx, cfg, log)
	if err != nil {
		log.Error("startup failed", "error", err)
		os.Exit(1)
	}
	log.Info("kvadra-relay starting", "version", version, "listen", cfg.Listen,
		"tls_fingerprint", cfg.TLSFingerprint)
	if err := srv.ListenAndServe(ctx); err != nil {
		log.Error("server stopped", "error", err)
		os.Exit(1)
	}
	log.Info("stopped")
}

// runCheck prints whether the stored cookie yields a usable access token.
func runCheck(ctx context.Context, cfg *config.Config, log *slog.Logger) int {
	client, err := chatgpt.New(cfg, log)
	if err != nil {
		fmt.Println("FAIL:", err)
		return 1
	}
	if !client.HasSession() {
		fmt.Println("EXPIRED: no cookie stored; send it in hello or use --set-cookie")
		return 1
	}
	cctx, cancel := context.WithTimeout(ctx, 30*time.Second)
	defer cancel()
	info, err := client.Auth(cctx)
	if err != nil {
		fmt.Println("EXPIRED:", err)
		return 1
	}
	fmt.Println("OK")
	if info.Email != "" {
		fmt.Println("  email:", info.Email)
	}
	if !info.TokenExp.IsZero() {
		fmt.Println("  token expires in:", time.Until(info.TokenExp).Truncate(time.Second).String())
	}
	if !info.Expires.IsZero() {
		fmt.Println("  session expires:", info.Expires.Format(time.RFC3339))
	}
	return 0
}

func newLogger(level string) *slog.Logger {
	var l slog.Level
	switch level {
	case "debug":
		l = slog.LevelDebug
	case "warn":
		l = slog.LevelWarn
	case "error":
		l = slog.LevelError
	default:
		l = slog.LevelInfo
	}
	return slog.New(slog.NewTextHandler(os.Stderr, &slog.HandlerOptions{Level: l}))
}
