package chatgpt

import (
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func TestCookieStoreHelloAndRotation(t *testing.T) {
	path := filepath.Join(t.TempDir(), "cookie.json")
	store, err := OpenCookieStore(path)
	if err != nil {
		t.Fatal(err)
	}
	if store.HasSession() {
		t.Fatal("fresh store reports a session")
	}

	changed, err := store.SetHelloCookie(
		"__Secure-next-auth.session-token.0=abc; __Secure-next-auth.session-token.1=def; oai-did=dev-1")
	if err != nil || !changed {
		t.Fatalf("SetHelloCookie changed=%v err=%v", changed, err)
	}
	header := store.Header()
	for _, want := range []string{
		"__Secure-next-auth.session-token.0=abc",
		"__Secure-next-auth.session-token.1=def",
		"oai-did=dev-1",
	} {
		if !strings.Contains(header, want) {
			t.Errorf("header %q missing %q", header, want)
		}
	}
	if !store.HasSession() {
		t.Fatal("store does not report a session after hello")
	}

	info, err := os.Stat(path)
	if err != nil {
		t.Fatal(err)
	}
	if info.Mode().Perm() != 0o600 {
		t.Fatalf("cookie file mode %o, want 600", info.Mode().Perm())
	}

	// Same cookie again must not rewrite the file.
	if changed, err := store.SetHelloCookie(header); err != nil || changed {
		t.Fatalf("repeat hello changed=%v err=%v", changed, err)
	}

	// Rotated cookie from Set-Cookie, with .1 cleared.
	resp := &http.Response{Header: http.Header{}}
	resp.Header.Add("Set-Cookie", "__Secure-next-auth.session-token.0=rotated; Path=/; Secure; HttpOnly")
	resp.Header.Add("Set-Cookie", "__Secure-next-auth.session-token.1=; Path=/; Max-Age=0")
	if changed, err := store.ApplySetCookies(resp); err != nil || !changed {
		t.Fatalf("ApplySetCookies changed=%v err=%v", changed, err)
	}
	header = store.Header()
	if !strings.Contains(header, "__Secure-next-auth.session-token.0=rotated") {
		t.Errorf("rotated value not stored: %q", header)
	}
	if strings.Contains(header, "session-token.1") {
		t.Errorf("cleared cookie still present: %q", header)
	}

	// A bare token is accepted and persisted.
	if _, err := store.SetHelloCookie("bare-token-value"); err != nil {
		t.Fatal(err)
	}
	header = store.Header()
	if !strings.Contains(header, "__Secure-next-auth.session-token.0=bare-token-value") ||
		!strings.Contains(header, "__Secure-next-auth.session-token=bare-token-value") {
		t.Errorf("bare token not stored: %q", header)
	}

	// Reopen from disk: cookies and device id survive.
	reopened, err := OpenCookieStore(path)
	if err != nil {
		t.Fatal(err)
	}
	if !reopened.HasSession() || reopened.DeviceID() != "dev-1" {
		t.Errorf("reopened store: hasSession=%v device=%q", reopened.HasSession(), reopened.DeviceID())
	}
}

func TestCookieStoreReloadsExternalWrite(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "cookie.json")
	store, err := OpenCookieStore(path)
	if err != nil {
		t.Fatal(err)
	}

	// Another process (`kvadra-relay -set-cookie`) creates the file.
	external := `{"cookies":{"__Secure-next-auth.session-token.0":"external","oai-did":"dev-2"},"device_id":"dev-2"}`
	if err := os.WriteFile(path, []byte(external), 0o600); err != nil {
		t.Fatal(err)
	}
	changed, err := store.ReloadIfChanged()
	if err != nil || !changed {
		t.Fatalf("reload changed=%v err=%v", changed, err)
	}
	if !store.HasSession() || store.DeviceID() != "dev-2" {
		t.Fatalf("external cookie not adopted: %q", store.Header())
	}

	// No further writes: no reload.
	if changed, err := store.ReloadIfChanged(); err != nil || changed {
		t.Fatalf("idle reload changed=%v err=%v", changed, err)
	}

	// Our own rotation must update the stamp so a reload does not revert it.
	resp := &http.Response{Header: http.Header{}}
	resp.Header.Add("Set-Cookie", "__Secure-next-auth.session-token.0=rotated; Path=/; Secure; HttpOnly")
	if _, err := store.ApplySetCookies(resp); err != nil {
		t.Fatal(err)
	}
	if changed, err := store.ReloadIfChanged(); err != nil || changed {
		t.Fatalf("reload after own save changed=%v err=%v", changed, err)
	}
	if !strings.Contains(store.Header(), "session-token.0=rotated") {
		t.Fatalf("own rotation lost: %q", store.Header())
	}

	// External overwrite with a new mtime is picked up.
	external2 := `{"cookies":{"__Secure-next-auth.session-token.0":"external-2","oai-did":"dev-2"},"device_id":"dev-2"}`
	if err := os.WriteFile(path, []byte(external2), 0o600); err != nil {
		t.Fatal(err)
	}
	future := time.Now().Add(2 * time.Second)
	if err := os.Chtimes(path, future, future); err != nil {
		t.Fatal(err)
	}
	changed, err = store.ReloadIfChanged()
	if err != nil || !changed {
		t.Fatalf("second reload changed=%v err=%v", changed, err)
	}
	if !strings.Contains(store.Header(), "session-token.0=external") {
		t.Fatalf("second external cookie not adopted: %q", store.Header())
	}

	// A broken file must not destroy the in-memory cookie.
	if err := os.WriteFile(path, []byte("{broken"), 0o600); err != nil {
		t.Fatal(err)
	}
	later := future.Add(2 * time.Second)
	if err := os.Chtimes(path, later, later); err != nil {
		t.Fatal(err)
	}
	if _, err := store.ReloadIfChanged(); err == nil {
		t.Fatal("broken cookie file accepted")
	}
	if !store.HasSession() {
		t.Fatal("in-memory cookie lost after broken reload")
	}
}
