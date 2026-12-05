package relay

import (
	"context"
	"crypto/subtle"
	"crypto/tls"
	"encoding/json"
	"errors"
	"log/slog"
	"net/http"
	"sync"
	"time"

	"github.com/gorilla/websocket"

	"kvadra-relay/internal/chatgpt"
	"kvadra-relay/internal/config"
)

const (
	readTimeout  = 60 * time.Second
	pingInterval = 15 * time.Second
	maxFrameSize = 64 << 10
)

// Server is the WSS front end. Exactly one voice session is active at a
// time; a new hello replaces the previous one.
type Server struct {
	cfg  *config.Config
	log  *slog.Logger
	chat *chatgpt.Client
	ctx  context.Context

	mu  sync.Mutex
	cur *session
}

// New creates the server and its chatgpt.com client (which loads the cookie
// file). ctx is the process lifetime.
func New(ctx context.Context, cfg *config.Config, log *slog.Logger) (*Server, error) {
	chat, err := chatgpt.New(cfg, log)
	if err != nil {
		return nil, err
	}
	return &Server{cfg: cfg, log: log, chat: chat, ctx: ctx}, nil
}

var upgrader = websocket.Upgrader{
	ReadBufferSize:  4096,
	WriteBufferSize: 4096,
	CheckOrigin:     func(*http.Request) bool { return true }, // the board is not a browser
}

func (s *Server) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	switch r.URL.Path {
	case "/healthz":
		w.Header().Set("Content-Type", "text/plain")
		_, _ = w.Write([]byte("ok\n"))
		return
	case "/voice":
	default:
		http.NotFound(w, r)
		return
	}
	if r.Method != http.MethodGet {
		http.Error(w, "method not allowed", http.StatusMethodNotAllowed)
		return
	}
	if !s.authorized(r.Header.Get("Authorization")) {
		s.log.Warn("rejected connection: bad key", "remote", r.RemoteAddr)
		w.Header().Set("WWW-Authenticate", "Bearer")
		http.Error(w, "unauthorized", http.StatusUnauthorized)
		return
	}

	conn, err := upgrader.Upgrade(w, r, nil)
	if err != nil {
		s.log.Warn("websocket upgrade failed", "error", err)
		return
	}
	s.handleConn(conn)
}

func (s *Server) authorized(header string) bool {
	want := "Bearer " + s.cfg.Key
	return subtle.ConstantTimeCompare([]byte(header), []byte(want)) == 1
}

func (s *Server) handleConn(conn *websocket.Conn) {
	conn.SetReadLimit(maxFrameSize)
	_ = conn.SetReadDeadline(time.Now().Add(readTimeout))
	conn.SetPongHandler(func(string) error {
		return conn.SetReadDeadline(time.Now().Add(readTimeout))
	})

	ws := newWSConn(conn)
	connCtx, cancel := context.WithCancel(s.ctx)
	defer cancel()
	go pingLoop(connCtx, ws)

	var cur *session
	defer func() {
		if cur != nil {
			cur.end("", "", false)
		}
		ws.Close()
	}()

	s.log.Info("board connected", "remote", conn.RemoteAddr().String())
	for {
		mt, data, err := conn.ReadMessage()
		if err != nil {
			if !websocket.IsCloseError(err, websocket.CloseNormalClosure, websocket.CloseGoingAway) {
				s.log.Info("board read loop ended", "error", err)
			}
			return
		}
		_ = conn.SetReadDeadline(time.Now().Add(readTimeout))

		switch mt {
		case websocket.BinaryMessage:
			if cur != nil {
				cur.pushAudio(data)
			}
		case websocket.TextMessage:
			var msg clientMsg
			if err := json.Unmarshal(data, &msg); err != nil {
				s.log.Debug("bad control frame", "error", err)
				continue
			}
			switch msg.Type {
			case "hello":
				if msg.V != 1 {
					_ = ws.writeJSON(errorMsg{Type: "error", Code: chatgpt.CodeInternal,
						Message: "unsupported hello version"})
					return
				}
				if msg.Cookie != "" {
					changed, err := s.chat.SetHelloCookie(msg.Cookie)
					if err != nil {
						s.log.Warn("store hello cookie failed", "error", err)
					} else if changed {
						s.log.Info("stored new ChatGPT cookie from hello")
					}
				}
				if msg.Voice == "" {
					msg.Voice = s.cfg.DefaultVoice
				}
				s.mu.Lock()
				old := s.cur
				cur = s.newSession(ws, msg)
				s.cur = cur
				s.mu.Unlock()
				if old != nil && old != cur {
					s.log.Info("replacing active session")
					if old.ws == ws {
						// Same socket: keep "ended" before the new "connecting".
						old.end(StateEnded, "replaced by a new session", false)
					} else {
						go old.end(StateEnded, "replaced by a new session", true)
					}
				}
				go cur.start()
			case "stop_speaking":
				if cur != nil {
					cur.bargeIn()
				}
			case "end":
				if cur != nil {
					cur.end(StateEnded, "", true)
					cur = nil
				} else {
					ws.Close()
				}
				return
			default:
				s.log.Debug("unknown control frame", "type", msg.Type)
			}
		}
	}
}

func pingLoop(ctx context.Context, ws *wsConn) {
	ticker := time.NewTicker(pingInterval)
	defer ticker.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
			if err := ws.ping(); err != nil {
				return
			}
		}
	}
}

// forget clears the active session pointer if it is sess.
func (s *Server) forget(sess *session) {
	s.mu.Lock()
	if s.cur == sess {
		s.cur = nil
	}
	s.mu.Unlock()
}

// ListenAndServe runs the TLS server until ctx is cancelled.
func (s *Server) ListenAndServe(ctx context.Context) error {
	httpSrv := &http.Server{
		Addr:              s.cfg.Listen,
		Handler:           s,
		ReadHeaderTimeout: 10 * time.Second,
		IdleTimeout:       120 * time.Second,
		MaxHeaderBytes:    8192,
		TLSConfig:         &tls.Config{MinVersion: tls.VersionTLS12},
	}
	errCh := make(chan error, 1)
	go func() {
		errCh <- httpSrv.ListenAndServeTLS(s.cfg.CertFile, s.cfg.KeyFile)
	}()
	select {
	case err := <-errCh:
		if errors.Is(err, http.ErrServerClosed) {
			return nil
		}
		return err
	case <-ctx.Done():
		s.mu.Lock()
		cur := s.cur
		s.mu.Unlock()
		if cur != nil {
			cur.end(StateEnded, "relay shutting down", true)
		}
		shutdownCtx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
		defer cancel()
		_ = httpSrv.Shutdown(shutdownCtx)
		if err := <-errCh; !errors.Is(err, http.ErrServerClosed) {
			return err
		}
		return nil
	}
}
