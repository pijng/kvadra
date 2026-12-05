package relay

import (
	"encoding/json"
	"sync"
	"sync/atomic"
	"time"

	"github.com/gorilla/websocket"
)

const writeTimeout = 10 * time.Second

// wsConn serializes all writes to one WebSocket connection.
type wsConn struct {
	c      *websocket.Conn
	mu     sync.Mutex
	closed atomic.Bool
}

func newWSConn(c *websocket.Conn) *wsConn { return &wsConn{c: c} }

func (w *wsConn) writeJSON(v any) error {
	b, err := json.Marshal(v)
	if err != nil {
		return err
	}
	return w.write(websocket.TextMessage, b)
}

func (w *wsConn) writeText(b []byte) error { return w.write(websocket.TextMessage, b) }

func (w *wsConn) writeBinary(b []byte) error { return w.write(websocket.BinaryMessage, b) }

func (w *wsConn) write(messageType int, b []byte) error {
	if w.closed.Load() {
		return websocket.ErrCloseSent
	}
	w.mu.Lock()
	defer w.mu.Unlock()
	_ = w.c.SetWriteDeadline(time.Now().Add(writeTimeout))
	return w.c.WriteMessage(messageType, b)
}

// ping sends a WebSocket ping. WriteControl is safe alongside data writes.
func (w *wsConn) ping() error {
	if w.closed.Load() {
		return websocket.ErrCloseSent
	}
	return w.c.WriteControl(websocket.PingMessage, nil, time.Now().Add(5*time.Second))
}

func (w *wsConn) Close() error {
	if !w.closed.CompareAndSwap(false, true) {
		return nil
	}
	_ = w.c.WriteControl(websocket.CloseMessage,
		websocket.FormatCloseMessage(websocket.CloseNormalClosure, ""),
		time.Now().Add(2*time.Second))
	return w.c.Close()
}
