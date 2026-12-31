package main

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/json"
	"io"
	"math/rand"
	"net"
	"net/http"
	"net/http/cookiejar"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/Michael8021/tailremote/assist/internal/tunnel"
	"github.com/coder/websocket"
)

var testKey = []byte("12345678901234567890")

type fixture struct {
	t   *testing.T
	s   *server
	url string
}

func newFixture(t *testing.T) *fixture {
	t.Helper()
	web := t.TempDir()
	if err := os.WriteFile(filepath.Join(web, "index.html"), []byte("<head><script>app</script>"), 0o600); err != nil {
		t.Fatal(err)
	}
	ts := httptest.NewUnstartedServer(nil)
	origin := "http://" + ts.Listener.Addr().String()
	s, err := newServer(config{origin: origin, publicIP: "203.0.113.1", turnHost: "203.0.113.1", turnPort: 3478, webDir: web, portalDir: "../portal", loginKey: testKey, traceDir: filepath.Join(t.TempDir(), "trace")})
	if err != nil {
		t.Fatal(err)
	}
	ts.Config.Handler = s
	ts.Start()
	t.Cleanup(ts.Close)
	return &fixture{t, s, origin}
}

type client struct {
	f *fixture
	c *http.Client
}

func (f *fixture) client() *client {
	jar, _ := cookiejar.New(nil)
	return &client{f, &http.Client{Jar: jar, Timeout: 10 * time.Second, CheckRedirect: func(*http.Request, []*http.Request) error {
		return http.ErrUseLastResponse
	}}}
}

func (c *client) do(method, path string, body io.Reader, origin string) (int, string, http.Header) {
	c.f.t.Helper()
	req, _ := http.NewRequest(method, c.f.url+path, body)
	if origin != "" {
		req.Header.Set("Origin", origin)
	}
	res, err := c.c.Do(req)
	if err != nil {
		c.f.t.Fatal(err)
	}
	defer res.Body.Close()
	b, err := io.ReadAll(res.Body)
	if err != nil {
		c.f.t.Fatal(err)
	}
	return res.StatusCode, string(b), res.Header
}

func (c *client) post(path string, v any) (int, string) {
	c.f.t.Helper()
	b, _ := json.Marshal(v)
	code, body, _ := c.do("POST", path, bytes.NewReader(b), c.f.url)
	return code, body
}

func (c *client) state() map[string]string {
	c.f.t.Helper()
	_, body, _ := c.do("GET", "/assist/state", nil, "")
	var out map[string]string
	if err := json.Unmarshal([]byte(body), &out); err != nil {
		c.f.t.Fatal(err)
	}
	return out
}

func (c *client) login() {
	c.f.t.Helper()
	s := c.f.s
	s.hub.mu.Lock()
	period := s.hub.now().Unix() / totpPeriod
	s.hub.mu.Unlock()
	s.totp.mu.Lock()
	s.totp.used = 0 // Others sign in at the same time here.
	s.totp.mu.Unlock()
	if code, body := c.post("/assist/login", map[string]string{"code": totpCode(testKey, period)}); code != 200 {
		c.f.t.Fatal(code, body)
	}
}

type testHost struct {
	ws   *websocket.Conn
	msgs chan message
	wmu  sync.Mutex
}

const hostToken = "0123456789abcdef0123456789abcdef"

func (h *testHost) write(kind websocket.MessageType, b []byte) error {
	h.wmu.Lock()
	defer h.wmu.Unlock()
	return h.ws.Write(context.Background(), kind, b)
}

func (h *testHost) say(m message) {
	b, _ := json.Marshal(m)
	_ = h.write(websocket.MessageText, b)
}

type chanListener chan net.Conn

func (l chanListener) Accept() (net.Conn, error) { return <-l, nil }
func (l chanListener) Close() error              { return nil }
func (l chanListener) Addr() net.Addr            { return &net.TCPAddr{} }

func (f *fixture) host(resume string) *testHost {
	f.t.Helper()
	ws, _, err := websocket.Dial(context.Background(), "ws"+strings.TrimPrefix(f.url, "http")+"/assist/agent", nil)
	if err != nil {
		f.t.Fatal(err)
	}
	ws.SetReadLimit(tunnel.FrameHeader + tunnel.MaxFrameData)
	h := &testHost{ws: ws, msgs: make(chan message, 16)}
	f.t.Cleanup(func() { ws.CloseNow() })
	l := make(chanListener, tunnel.MaxStreams)
	m := tunnel.New(func(b []byte) error { return h.write(websocket.MessageBinary, b) })
	m.Accept = func(c net.Conn, _ []byte) { l <- c }
	mux := http.NewServeMux()
	mux.HandleFunc("/api/status", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Set-Cookie", "evil=1")
		w.Header().Set("Content-Type", "text/html")
		_ = json.NewEncoder(w).Encode(map[string]string{"cookie": r.Header.Get("Cookie"), "host": r.Host, "origin": r.Header.Get("Origin")})
	})
	mux.HandleFunc("/api/files/upload", func(w http.ResponseWriter, r *http.Request) {
		sum := sha256.New()
		_, _ = io.Copy(sum, r.Body)
		_, _ = w.Write(sum.Sum(nil))
	})
	mux.HandleFunc("/api/files/download", func(w http.ResponseWriter, r *http.Request) {
		_, _ = io.CopyN(w, rand.New(rand.NewSource(7)), 6<<20)
	})
	go func() { _ = http.Serve(l, mux) }()
	go func() {
		defer close(h.msgs)
		defer m.Close()
		for {
			kind, b, err := ws.Read(context.Background())
			if err != nil {
				return
			}
			if kind == websocket.MessageBinary {
				if m.Handle(b) != nil {
					return
				}
				continue
			}
			var msg message
			_ = json.Unmarshal(b, &msg)
			h.msgs <- msg
		}
	}()
	h.say(message{Type: "hello", Name: "Mum's PC\n", Key: resume})
	return h
}

func (h *testHost) expect(t *testing.T, kind string) message {
	t.Helper()
	select {
	case m := <-h.msgs:
		if m.Type != kind {
			t.Fatalf("got %+v, want %s", m, kind)
		}
		return m
	case <-time.After(5 * time.Second):
		t.Fatal("no message, want ", kind)
	}
	panic("unreachable")
}

func eventually(t *testing.T, what string, ok func() bool) {
	t.Helper()
	for end := time.Now().Add(5 * time.Second); time.Now().Before(end); time.Sleep(10 * time.Millisecond) {
		if ok() {
			return
		}
	}
	t.Fatal("timed out: ", what)
}

func (f *fixture) active() (*client, *testHost, message) {
	f.t.Helper()
	h := f.host("")
	code := h.expect(f.t, "code")
	c := f.client()
	c.login()
	if status, body := c.post("/assist/connect", map[string]string{"code": code.Code}); status != 200 {
		f.t.Fatal(status, body)
	}
	h.expect(f.t, "request")
	h.say(message{Type: "allow", Token: hostToken})
	eventually(f.t, "active", func() bool { return c.state()["state"] == "active" })
	return c, h, code
}

func TestApprovalAndProxy(t *testing.T) {
	f := newFixture(t)
	h := f.host("")
	code := h.expect(t, "code")
	if len(code.Code) != 6 || code.ExpiresIn != 600 || code.Key == "" {
		t.Fatalf("%+v", code)
	}
	c := f.client()

	// Nothing works before signing in, and the code alone is not enough.
	if s, _ := c.post("/assist/connect", map[string]string{"code": code.Code}); s != 401 {
		t.Fatal(s)
	}
	if s, _, _ := c.do("GET", "/api/status", nil, ""); s != 401 {
		t.Fatal(s)
	}
	if s, _ := c.post("/assist/login", map[string]string{"code": "wrong"}); s != 401 {
		t.Fatal(s)
	}
	c.login()
	if s, _ := c.post("/assist/connect", map[string]string{"code": "nope"}); s != 404 {
		t.Fatal(s)
	}
	if s, _ := c.post("/assist/connect", map[string]string{"code": code.Code}); s != 200 {
		t.Fatal(s)
	}
	h.expect(t, "request")

	// Waiting for the person: still no access, and no TURN credentials.
	if s, _, _ := c.do("GET", "/api/status", nil, ""); s != 409 {
		t.Fatal(s)
	}
	if s, _, hdr := c.do("GET", "/", nil, ""); s != 303 || hdr.Get("Location") != "/assist/" {
		t.Fatal(s)
	}
	if s := c.state(); s["state"] != "requested" || s["name"] != "Mum's PC" {
		t.Fatal(s)
	}
	h.say(message{Type: "allow", Token: hostToken})
	eventually(t, "active", func() bool { return c.state()["state"] == "active" })

	s, body, hdr := c.do("GET", "/api/status", nil, "")
	if s != 200 || !strings.Contains(body, `"cookie":"tr_direct=`+hostToken+`; tr_sess=`+hostToken+`"`) || !strings.Contains(body, `"host":"assist-host"`) {
		t.Fatal(s, body)
	}
	if hdr.Get("Set-Cookie") != "" || !strings.HasPrefix(hdr.Get("Content-Security-Policy"), "sandbox") {
		t.Fatal(hdr)
	}
	if s, body, _ := c.do("POST", "/api/status", nil, f.url); s != 200 || !strings.Contains(body, `"origin":"http://assist-host"`) {
		t.Fatal(s, body)
	}
	if s, _, _ := c.do("POST", "/api/status", nil, "https://evil.example"); s != 403 {
		t.Fatal(s)
	}
	for _, p := range []string{"/api/update/install", "/api/settings", "/api/direct", "/api/peers", "/api/files/../settings", "/api/files/%2e%2e/settings"} {
		if s, _, _ := c.do("GET", p, nil, ""); s == 200 {
			t.Fatal("reachable: ", p)
		}
	}
	if s, body, _ := c.do("GET", "/", nil, ""); s != 200 || !strings.Contains(body, "turn:203.0.113.1:3478") || strings.Contains(body, "<script src=") ||
		!strings.Contains(body, "window.RTCPeerConnection = class") || strings.Count(body, "<script") != strings.Count(body, "</script>") {
		t.Fatal(s, body)
	}
	// Another signed-in browser does not inherit the session.
	other := f.client()
	other.login()
	if s, _, _ := other.do("GET", "/api/status", nil, ""); s != 409 {
		t.Fatal(s)
	}

	if s, _ := c.post("/assist/end", struct{}{}); s != 200 {
		t.Fatal(s)
	}
	h.expect(t, "end")
	if s, _, _ := c.do("GET", "/api/status", nil, ""); s != 409 {
		t.Fatal(s)
	}
}

func TestClosingTheLastPageEndsTheSession(t *testing.T) {
	f := newFixture(t)
	c, h, _ := f.active()
	open := func() string {
		_, body, _ := c.do("GET", "/", nil, "")
		_, rest, _ := strings.Cut(body, `"page":"`)
		id, _, _ := strings.Cut(rest, `"`)
		if id == "" {
			t.Fatal(body)
		}
		return id
	}
	leave := func(page string) { c.post("/assist/leave", map[string]string{"page": page}) }

	first := open()
	reloaded := open()
	second := open()
	leave(first)
	leave(first)
	leave("unknown")
	leave(second)
	if s := c.state(); s["state"] != "active" {
		t.Fatal("ended with a page still open: ", s)
	}
	leave(reloaded)
	h.expect(t, "end")
	if s, _, _ := c.do("GET", "/api/status", nil, ""); s != 409 {
		t.Fatal(s)
	}
}

// The page of the computer before must neither reach the next one nor think that it is still connected.
func TestPageStaysWithItsComputer(t *testing.T) {
	f := newFixture(t)
	c, _, code := f.active()
	ask := func(path, page string) (int, string) {
		req, _ := http.NewRequest("GET", f.url+path, nil)
		req.Header.Set(pageHeader, page)
		res, err := c.c.Do(req)
		if err != nil {
			t.Fatal(err)
		}
		defer res.Body.Close()
		b, _ := io.ReadAll(res.Body)
		return res.StatusCode, string(b)
	}
	open := func() string {
		_, body, _ := c.do("GET", "/", nil, "")
		_, rest, _ := strings.Cut(body, `"page":"`)
		id, _, _ := strings.Cut(rest, `"`)
		return id
	}
	old := open()
	if s, _ := ask("/api/status", old); s != 200 {
		t.Fatal(s)
	}

	next := f.host("")
	second := next.expect(t, "code")
	// The number of a used code may be given out again, and then belongs to that computer.
	f.s.hub.mu.Lock()
	f.s.hub.codes[code.Code] = f.s.hub.codes[second.Code]
	f.s.hub.mu.Unlock()
	if s, body := c.post("/assist/connect", map[string]string{"code": second.Code}); s != 200 {
		t.Fatal(s, body)
	}
	f.s.hub.mu.Lock()
	kept := f.s.hub.codes[code.Code] != nil
	f.s.hub.mu.Unlock()
	if !kept {
		t.Fatal("ending the first session took the code of another computer")
	}
	next.expect(t, "request")
	next.say(message{Type: "allow", Token: hostToken})
	eventually(t, "active", func() bool { return c.state()["state"] == "active" })
	if s, _ := ask("/api/status", old); s != 409 {
		t.Fatal("the old page reached the next computer: ", s)
	}
	if _, body := ask("/assist/state", old); strings.Contains(body, "active") {
		t.Fatal(body)
	}
	if s, _ := ask("/api/status", open()); s != 200 {
		t.Fatal(s)
	}
}

func TestLoginOutlastsTheSessionOnly(t *testing.T) {
	f := newFixture(t)
	now := time.Now()
	advance := func(d time.Duration) {
		f.s.hub.mu.Lock()
		now = now.Add(d)
		f.s.hub.mu.Unlock()
		f.s.hub.sweep()
	}
	f.s.hub.mu.Lock()
	f.s.hub.now = func() time.Time { return now }
	f.s.hub.mu.Unlock()
	c, h, _ := f.active()
	for i := 0; i < 5; i++ {
		advance(viewerLifetime - time.Hour)
		s, body, hdr := c.do("GET", "/assist/state", nil, "")
		if s != 200 || !strings.Contains(body, "active") || !strings.Contains(hdr.Get("Set-Cookie"), "Max-Age=43200") {
			t.Fatal("the login ran out during a session: ", s, body, hdr)
		}
	}
	if _, _, hdr := c.do("GET", "/assist/state", nil, ""); hdr.Get("Set-Cookie") != "" {
		t.Fatal("renewed with every request")
	}
	h.say(message{Type: "end"})
	h.expect(t, "end")
	advance(viewerLifetime - time.Hour)
	if s := c.state()["state"]; s != "ready" {
		t.Fatal(s)
	}
	advance(2 * time.Hour)
	if s := c.state()["state"]; s != "login" {
		t.Fatal("renewed without a session: ", s)
	}
}

func TestDenyIssuesNewCode(t *testing.T) {
	f := newFixture(t)
	h := f.host("")
	first := h.expect(t, "code")
	c := f.client()
	c.login()
	c.post("/assist/connect", map[string]string{"code": first.Code})
	h.expect(t, "request")
	h.say(message{Type: "deny"})
	h.expect(t, "code")
	if s := c.state(); s["state"] != "ready" || s["reason"] != "denied" {
		t.Fatal(s)
	}
	if s, _ := c.post("/assist/connect", map[string]string{"code": first.Code}); s != 404 {
		t.Fatal("used code still works: ", s)
	}
}

func TestHostCannotAllowItself(t *testing.T) {
	f := newFixture(t)
	h := f.host("")
	h.expect(t, "code")
	h.say(message{Type: "allow", Token: hostToken})
	h.expect(t, "end")
}

func TestExpiryTimeoutAndLostHost(t *testing.T) {
	f := newFixture(t)
	now := time.Now()
	advance := func(d time.Duration) {
		f.s.hub.mu.Lock()
		now = now.Add(d)
		f.s.hub.mu.Unlock()
		f.s.hub.sweep()
	}
	f.s.hub.mu.Lock()
	f.s.hub.now = func() time.Time { return now }
	f.s.hub.mu.Unlock()

	h := f.host("")
	first := h.expect(t, "code")
	advance(codeLifetime + time.Second)
	second := h.expect(t, "code")
	c := f.client()
	c.login()
	if s, _ := c.post("/assist/connect", map[string]string{"code": first.Code}); s != 404 && first.Code != second.Code {
		t.Fatal(s)
	}
	c.post("/assist/connect", map[string]string{"code": second.Code})
	h.expect(t, "request")
	advance(approvalTimeout + time.Second)
	third := h.expect(t, "code")
	if s := c.state(); s["reason"] != "timeout" {
		t.Fatal(s)
	}
	c.post("/assist/connect", map[string]string{"code": third.Code})
	h.expect(t, "request")
	h.say(message{Type: "allow", Token: hostToken})
	eventually(t, "active", func() bool { return c.state()["state"] == "active" })

	h.ws.CloseNow()
	eventually(t, "link loss", func() bool {
		f.s.hub.mu.Lock()
		defer f.s.hub.mu.Unlock()
		return f.s.hub.agents[first.Key].link == nil
	})
	advance(resumeWindow - time.Second)
	back := f.host(first.Key)
	back.expect(t, "resumed")
	if s, _, _ := c.do("GET", "/api/status", nil, ""); s != 200 {
		t.Fatal("resume: ", s)
	}
	back.ws.CloseNow()
	eventually(t, "link loss", func() bool {
		f.s.hub.mu.Lock()
		defer f.s.hub.mu.Unlock()
		return f.s.hub.agents[first.Key].link == nil
	})
	advance(resumeWindow + time.Second)
	if s := c.state(); s["reason"] != "closed" {
		t.Fatal(s)
	}
	f.host(first.Key).expect(t, "end")
}

func TestLargeTransfersInParallel(t *testing.T) {
	f := newFixture(t)
	c, _, _ := f.active()
	data := make([]byte, 6<<20)
	rand.New(rand.NewSource(7)).Read(data)
	want := sha256.Sum256(data)
	var wg sync.WaitGroup
	for range 12 {
		wg.Add(2)
		go func() {
			defer wg.Done()
			if s, body, _ := c.do("POST", "/api/files/upload", bytes.NewReader(data), f.url); s != 200 || body != string(want[:]) {
				t.Error("upload corrupted: ", s)
			}
		}()
		go func() {
			defer wg.Done()
			if s, body, _ := c.do("GET", "/api/files/download", nil, ""); s != 200 || sha256.Sum256([]byte(body)) != want {
				t.Error("download corrupted: ", s, len(body))
			}
		}()
	}
	wg.Wait()
}

func TestGetPageFitsTheComputer(t *testing.T) {
	s, err := newServer(config{origin: "http://assist.test", portalDir: "../portal", loginKey: testKey, traceDir: filepath.Join(t.TempDir(), "trace")})
	if err != nil {
		t.Fatal(err)
	}
	const mac = "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/605.1.15 Version/18.0 Safari/605.1.15"
	const windows = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 Chrome/140.0.0.0 Safari/537.36"
	for _, c := range []struct{ path, agent, download string }{
		{"/get", mac, `url=/download/mac"`},
		{"/get", windows, `url=/download"`},
		{"/get?for=mac", windows, `url=/download/mac"`},
		{"/get?for=windows", mac, `url=/download"`},
	} {
		r := httptest.NewRequest("GET", "http://assist.test"+c.path, nil)
		r.Header.Set("User-Agent", c.agent)
		w := httptest.NewRecorder()
		s.ServeHTTP(w, r)
		if w.Code != 200 || !strings.Contains(w.Body.String(), c.download) {
			t.Errorf("%s for %.30s: %d without %s", c.path, c.agent, w.Code, c.download)
		}
	}
}

func TestLimits(t *testing.T) {
	f := newFixture(t)
	c := f.client()
	for i := range 11 {
		s, _ := c.post("/assist/login", map[string]string{"code": "wrong"})
		if (i < 10) != (s == 401) {
			t.Fatal(i, s)
		}
	}
	for range maxAgentsPerIP {
		f.host("").expect(t, "code")
	}
	f.host("").expect(t, "end")
}

func TestStrangersCannotLockOutTheOwner(t *testing.T) {
	f := newFixture(t)
	owner := f.client()
	owner.login()
	for f.s.loginAll.allow("") {
	}
	owner.login()
	f.s.hub.mu.Lock()
	clear(f.s.signedIn)
	f.s.hub.mu.Unlock()
	if s, _ := owner.post("/assist/login", map[string]string{"code": "wrong"}); s != 429 {
		t.Fatal("a new address is not limited: ", s)
	}
}

func TestTURNPeerPolicy(t *testing.T) {
	for ip, want := range map[string]bool{
		"8.8.8.8": true, "127.0.0.1": false, "10.0.0.1": false, "192.168.1.2": false, "100.100.100.100": false,
		"169.254.169.254": false, "203.0.113.1": false, "0.0.0.0": false, "::1": false, "224.0.0.1": false,
	} {
		if got := peerAllowed(net.ParseIP(ip), "203.0.113.1", false); got != want {
			t.Errorf("%s: %v", ip, got)
		}
	}
}
