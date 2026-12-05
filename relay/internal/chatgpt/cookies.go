package chatgpt

import (
	"encoding/json"
	"fmt"
	"net/http"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"time"
)

const sessionCookiePrefix = "__Secure-next-auth.session-token"

// cookieState is the JSON persisted in CookieFile (mode 0600).
type cookieState struct {
	Cookies  map[string]string `json:"cookies"`
	DeviceID string            `json:"device_id"`
	Updated  string            `json:"updated,omitempty"`
}

// cookieStamp identifies the on-disk version of the cookie file.
type cookieStamp struct {
	mod    time.Time
	size   int64
	exists bool
}

func (a cookieStamp) equal(b cookieStamp) bool {
	return a.exists == b.exists && a.size == b.size && a.mod.Equal(b.mod)
}

func statCookie(path string) cookieStamp {
	st, err := os.Stat(path)
	if err != nil {
		return cookieStamp{}
	}
	return cookieStamp{mod: st.ModTime(), size: st.Size(), exists: true}
}

// CookieStore owns the ChatGPT web-session cookies. The session token is
// rotated by chatgpt.com on every request, so the store persists the rotated
// value before it is used. The file may also be replaced by a separate
// `kvadra-relay -set-cookie` process, so ReloadIfChanged re-reads it.
type CookieStore struct {
	mu    sync.Mutex
	path  string
	state cookieState
	stamp cookieStamp
}

// OpenCookieStore loads path, creating an empty store if the file is absent.
func OpenCookieStore(path string) (*CookieStore, error) {
	s := &CookieStore{path: path, state: cookieState{Cookies: map[string]string{}}}
	data, err := os.ReadFile(path)
	switch {
	case err == nil:
		if err := json.Unmarshal(data, &s.state); err != nil {
			return nil, fmt.Errorf("parse cookie file %s: %w", path, err)
		}
		if s.state.Cookies == nil {
			s.state.Cookies = map[string]string{}
		}
	case os.IsNotExist(err):
	default:
		return nil, fmt.Errorf("read cookie file %s: %w", path, err)
	}
	if s.state.DeviceID == "" {
		id, err := randomUUID()
		if err != nil {
			return nil, err
		}
		s.state.DeviceID = id
	}
	s.stamp = statCookie(path)
	return s, nil
}

// ReloadIfChanged re-reads the cookie file when another process
// (`kvadra-relay -set-cookie`) replaced it. It returns true when the in-memory
// cookies were updated. A file written by this store is never re-read because
// saveLocked advances the stamp.
func (s *CookieStore) ReloadIfChanged() (bool, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	st := statCookie(s.path)
	if st.equal(s.stamp) {
		return false, nil
	}
	data, err := os.ReadFile(s.path)
	if err != nil {
		if os.IsNotExist(err) {
			s.stamp = st
			return false, nil
		}
		return false, fmt.Errorf("reload cookie file %s: %w", s.path, err)
	}
	var next cookieState
	if err := json.Unmarshal(data, &next); err != nil {
		return false, fmt.Errorf("parse cookie file %s: %w", s.path, err)
	}
	if next.Cookies == nil {
		next.Cookies = map[string]string{}
	}
	if next.DeviceID == "" {
		next.DeviceID = s.state.DeviceID
	}
	s.state = next
	s.stamp = st
	return true, nil
}

// Header renders the Cookie request header. Missing stores return "".
func (s *CookieStore) Header() string {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.headerLocked()
}

func (s *CookieStore) headerLocked() string {
	names := make([]string, 0, len(s.state.Cookies)+1)
	for k := range s.state.Cookies {
		names = append(names, k)
	}
	if _, ok := s.state.Cookies["oai-did"]; !ok {
		names = append(names, "oai-did")
	}
	sort.Strings(names)
	parts := make([]string, 0, len(names))
	for _, n := range names {
		v := s.state.Cookies[n]
		if n == "oai-did" && v == "" {
			v = s.state.DeviceID
		}
		if v == "" {
			continue
		}
		parts = append(parts, n+"="+v)
	}
	return strings.Join(parts, "; ")
}

// DeviceID returns the stable oai-did used in the OAI-Device-Id header.
func (s *CookieStore) DeviceID() string {
	s.mu.Lock()
	defer s.mu.Unlock()
	if v := s.state.Cookies["oai-did"]; v != "" {
		return v
	}
	if v := s.state.Cookies["oai-device-id"]; v != "" {
		return v
	}
	return s.state.DeviceID
}

// HasSession reports whether a ChatGPT session token is stored.
func (s *CookieStore) HasSession() bool {
	s.mu.Lock()
	defer s.mu.Unlock()
	for name := range s.state.Cookies {
		if strings.HasPrefix(name, sessionCookiePrefix) && s.state.Cookies[name] != "" {
			return true
		}
	}
	return false
}

// SetHelloCookie stores the cookie received in the board's hello frame.
// raw is either a full Cookie header value or a bare session-token value.
func (s *CookieStore) SetHelloCookie(raw string) (bool, error) {
	raw = strings.TrimSpace(raw)
	if raw == "" {
		return false, nil
	}
	s.mu.Lock()
	defer s.mu.Unlock()

	before := s.headerLocked()
	pairs := parseCookieHeader(raw)
	if len(pairs) == 0 {
		// A bare token: accept it both as a chunked .0 cookie and as the
		// legacy un-chunked name; chatgpt.com ignores the extra one.
		pairs = map[string]string{
			sessionCookiePrefix:        raw,
			sessionCookiePrefix + ".0": raw,
		}
	}
	hasSession := false
	for name := range pairs {
		if strings.HasPrefix(name, sessionCookiePrefix) {
			hasSession = true
			break
		}
	}
	if hasSession {
		for name := range s.state.Cookies {
			if strings.HasPrefix(name, sessionCookiePrefix) {
				delete(s.state.Cookies, name)
			}
		}
	}
	for name, value := range pairs {
		s.state.Cookies[name] = value
		if name == "oai-did" || name == "oai-device-id" {
			s.state.DeviceID = value
		}
	}
	after := s.headerLocked()
	if before == after {
		return false, nil
	}
	return true, s.saveLocked()
}

// ApplySetCookies persists the rotated session cookies from a chatgpt.com
// response. It must run before the access token is used.
func (s *CookieStore) ApplySetCookies(resp *http.Response) (bool, error) {
	if resp == nil {
		return false, nil
	}
	s.mu.Lock()
	defer s.mu.Unlock()

	changed := false
	for _, c := range resp.Cookies() {
		if !strings.HasPrefix(c.Name, sessionCookiePrefix) && c.Name != "oai-did" {
			continue
		}
		old, had := s.state.Cookies[c.Name]
		if c.MaxAge < 0 || c.Value == "" {
			if had {
				delete(s.state.Cookies, c.Name)
				changed = true
			}
			continue
		}
		if !had || old != c.Value {
			s.state.Cookies[c.Name] = c.Value
			changed = true
		}
	}
	if !changed {
		return false, nil
	}
	return true, s.saveLocked()
}

// saveLocked writes the state atomically with mode 0600.
func (s *CookieStore) saveLocked() error {
	if err := os.MkdirAll(filepath.Dir(s.path), 0o700); err != nil {
		return fmt.Errorf("create cookie dir: %w", err)
	}
	data, err := json.MarshalIndent(s.state, "", "  ")
	if err != nil {
		return err
	}
	tmp, err := os.CreateTemp(filepath.Dir(s.path), ".cookie-*.json")
	if err != nil {
		return err
	}
	tmpName := tmp.Name()
	defer os.Remove(tmpName)
	if err := tmp.Chmod(0o600); err != nil {
		tmp.Close()
		return err
	}
	if _, err := tmp.Write(append(data, '\n')); err != nil {
		tmp.Close()
		return err
	}
	if err := tmp.Sync(); err != nil {
		tmp.Close()
		return err
	}
	if err := tmp.Close(); err != nil {
		return err
	}
	if err := os.Rename(tmpName, s.path); err != nil {
		return err
	}
	if err := os.Chmod(s.path, 0o600); err != nil {
		return err
	}
	s.stamp = statCookie(s.path)
	return nil
}

// parseCookieHeader parses "a=b; c=d" without validating cookie syntax.
func parseCookieHeader(raw string) map[string]string {
	out := map[string]string{}
	for _, part := range strings.Split(raw, ";") {
		part = strings.TrimSpace(part)
		if part == "" {
			continue
		}
		name, value, ok := strings.Cut(part, "=")
		if !ok || name == "" {
			continue
		}
		out[strings.TrimSpace(name)] = strings.TrimSpace(value)
	}
	return out
}
