// Command relay pairs a TailRemote assist host with a signed-in viewer, tunnels the
// host's API, and runs the STUN/TURN server both sides use to reach each other.
package main

import (
	"context"
	"crypto/rand"
	"crypto/sha256"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"log"
	"math/big"
	"net"
	"net/http"
	"net/http/httputil"
	"net/url"
	"os"
	"os/signal"
	"path"
	"path/filepath"
	"strings"
	"sync"
	"syscall"
	"time"
)

const (
	cookieName     = "tr_assist"
	viewerLifetime = 12 * time.Hour
	hostAuthority  = "assist-host"
)

// Everything the web client needs while assisting. Updates, settings, wake-up and
// other device management stay out of reach.
const pageHeader = "X-Assist-Page"

var allowedAPI = []string{
	"/api/status", "/api/offer", "/api/control-state", "/api/clipboard", "/api/drop-target",
	"/api/files/", "/api/sessions/",
}

type viewer struct {
	until  time.Time
	agent  *agent
	reason string
}

// agentFor is the computer a request is for. A login has one at a time, so a page left open from before says
// which one it shows (see viewer.js): it must not go on with the next computer as if it were the same.
func (v *viewer) agentFor(r *http.Request) *agent {
	if page := r.Header.Get(pageHeader); page != "" && v.agent != nil && !v.agent.pages[page] {
		return nil
	}
	return v.agent
}

type config struct {
	origin      string
	publicIP    string
	turnHost    string
	turnPort    int
	stunAltPort int
	webDir      string
	portalDir   string
	loginKey    []byte
	relayOnly   bool
	traceDir    string
}

type server struct {
	cfg        config
	host       string
	hub        *hub
	viewers    map[string]*viewer // By SHA-256 of the cookie. Guarded by hub.mu.
	totp       *totp
	loginLimit *limiter
	loginAll   *limiter
	signedIn   map[string]bool // Addresses that signed in before. Guarded by hub.mu.
	codeLimit  *limiter
	agentLimit *limiter
	proxy      *httputil.ReverseProxy
	trace      *traceStore
}

func newServer(cfg config) (*server, error) {
	u, err := url.Parse(cfg.origin)
	if err != nil || u.Host == "" || u.Path != "" {
		return nil, fmt.Errorf("invalid origin %q", cfg.origin)
	}
	s := &server{
		cfg: cfg, host: u.Host, hub: newHub(), viewers: map[string]*viewer{}, signedIn: map[string]bool{},
		totp: &totp{key: cfg.loginKey},
		// Three of a million codes are right at any time, so guessing has to stay slow, from everywhere together.
		loginLimit: newLimiter(10, 15*time.Minute),
		loginAll:   newLimiter(60, time.Hour),
		codeLimit:  newLimiter(10, time.Minute),
		agentLimit: newLimiter(20, time.Minute),
		trace:      newTraceStore(cfg.traceDir),
	}
	s.proxy = &httputil.ReverseProxy{
		Rewrite: func(p *httputil.ProxyRequest) {
			a := p.In.Context().Value(agentKey{}).(proxyTarget)
			p.Out.URL.Scheme, p.Out.URL.Host = "http", hostAuthority
			p.Out.Host = hostAuthority
			p.Out.Header.Del("X-Real-Ip")
			p.Out.Header.Del("Referer")
			p.Out.Header.Del(pageHeader)
			// Hosts before 2.6 know the first name, later ones the second.
			p.Out.Header.Set("Cookie", "tr_direct="+a.token+"; tr_sess="+a.token)
			if p.Out.Method != http.MethodGet && p.Out.Method != http.MethodHead {
				p.Out.Header.Set("Origin", "http://"+hostAuthority)
			} else {
				p.Out.Header.Del("Origin")
			}
		},
		Transport:     agentTransport{},
		FlushInterval: -1,
		ErrorLog:      log.New(io.Discard, "", 0),
		ModifyResponse: func(r *http.Response) error {
			// The host is someone else's computer: nothing it returns may run as this site.
			for _, h := range []string{"Set-Cookie", "Location", "Refresh", "Clear-Site-Data", "Service-Worker-Allowed", "Link"} {
				r.Header.Del(h)
			}
			r.Header.Set("Content-Security-Policy", "sandbox; default-src 'none'")
			r.Header.Set("X-Content-Type-Options", "nosniff")
			return nil
		},
		ErrorHandler: func(w http.ResponseWriter, _ *http.Request, _ error) {
			writeJSON(w, http.StatusBadGateway, map[string]string{"error": "Session closed"})
		},
	}
	return s, nil
}

type agentKey struct{}
type proxyTarget struct {
	token     string
	transport *http.Transport
}
type agentTransport struct{}

func (agentTransport) RoundTrip(r *http.Request) (*http.Response, error) {
	return r.Context().Value(agentKey{}).(proxyTarget).transport.RoundTrip(r)
}

// clientIP trusts X-Real-IP only from the local reverse proxy.
func (s *server) clientIP(r *http.Request) string {
	host, _, _ := net.SplitHostPort(r.RemoteAddr)
	if ip := net.ParseIP(host); ip != nil && ip.IsLoopback() {
		if real := net.ParseIP(r.Header.Get("X-Real-IP")); real != nil {
			return real.String()
		}
	}
	return host
}

func hashKey(v string) string {
	sum := sha256.Sum256([]byte(v))
	return hex.EncodeToString(sum[:])
}

func (s *server) viewerLocked(r *http.Request) *viewer {
	c, err := r.Cookie(cookieName)
	if err != nil {
		return nil
	}
	v := s.viewers[hashKey(c.Value)]
	if v == nil || s.hub.now().After(v.until) {
		return nil
	}
	return v
}

func writeJSON(w http.ResponseWriter, status int, v any) {
	w.Header().Set("Content-Type", "application/json")
	w.Header().Set("Cache-Control", "no-store")
	w.WriteHeader(status)
	_ = json.NewEncoder(w).Encode(v)
}

func fail(w http.ResponseWriter, status int, code string) {
	writeJSON(w, status, map[string]string{"error": code})
}

func (s *server) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	h := w.Header()
	h.Set("X-Content-Type-Options", "nosniff")
	h.Set("X-Frame-Options", "DENY")
	h.Set("Referrer-Policy", "no-referrer")
	if strings.HasPrefix(s.cfg.origin, "https://") {
		h.Set("Strict-Transport-Security", "max-age=31536000")
	}
	if r.Host != s.host {
		http.Error(w, "unknown host", http.StatusMisdirectedRequest)
		return
	}
	if r.URL.Path == "/assist/agent" {
		s.serveAgent(w, r)
		return
	}
	if r.Method != http.MethodGet && r.Method != http.MethodHead && r.Header.Get("Origin") != s.cfg.origin {
		fail(w, http.StatusForbidden, "origin")
		return
	}
	switch {
	case r.URL.Path == "/get": // Short enough to read out.
		// The person who needs help opens this on their own computer.
		w.Header().Set("Vary", "User-Agent")
		page, system := "get.html", r.URL.Query().Get("for")
		if system == "mac" || (system == "" && strings.Contains(r.UserAgent(), "Macintosh")) {
			page = "get-mac.html"
		}
		s.servePage(w, r, page)
	case strings.HasPrefix(r.URL.Path, "/api/"):
		s.serveAPI(w, r)
	case strings.HasPrefix(r.URL.Path, "/assist/"):
		s.servePortal(w, r)
	default:
		s.serveWeb(w, r)
	}
}

func (s *server) serveAPI(w http.ResponseWriter, r *http.Request) {
	clean := path.Clean(r.URL.Path) == strings.TrimSuffix(r.URL.Path, "/") && r.URL.RawPath == ""
	allowed := false
	for _, p := range allowedAPI {
		if r.URL.Path == p || (strings.HasSuffix(p, "/") && strings.HasPrefix(r.URL.Path, p)) {
			allowed = true
		}
	}
	// Existing displays can change mode; creating virtual ones needs a driver install.
	if strings.HasPrefix(r.URL.Path, "/api/displays/") && r.Method != http.MethodDelete {
		allowed = true
	}
	s.hub.mu.Lock()
	v := s.viewerLocked(r)
	var target proxyTarget
	var a *agent
	if v != nil {
		a = v.agentFor(r)
	}
	active := a != nil && a.state == stateActive
	if active {
		target = proxyTarget{a.token, a.transport}
	}
	s.hub.mu.Unlock()
	switch {
	case v == nil:
		fail(w, http.StatusUnauthorized, "Authentication required.")
	case !active:
		fail(w, http.StatusConflict, "Session closed")
	case !allowed || !clean:
		fail(w, http.StatusForbidden, "Not available during remote assistance.")
	default:
		s.proxy.ServeHTTP(w, r.WithContext(context.WithValue(r.Context(), agentKey{}, target)))
	}
}

func (s *server) servePage(w http.ResponseWriter, r *http.Request, name string) {
	w.Header().Set("Content-Security-Policy",
		"default-src 'none'; script-src 'self'; style-src 'self'; img-src 'self' data:; connect-src 'self'; form-action 'none'; base-uri 'none'; frame-ancestors 'none'")
	w.Header().Set("Cache-Control", "no-cache")
	serveFile(w, r, filepath.Join(s.cfg.portalDir, name))
}

func (s *server) servePortal(w http.ResponseWriter, r *http.Request) {
	name := strings.TrimPrefix(r.URL.Path, "/assist/")
	if r.Method == http.MethodGet {
		switch name {
		case "state":
			s.serveState(w, r)
		case "latest.json": // Written by deploy.sh: the exe that /download has.
			s.servePage(w, r, name)
		case "", "get.css", "portal.js", "portal.css", "files.js", "viewer.js":
			if name == "" {
				name = "index.html"
			}
			s.servePage(w, r, name)
		default:
			http.NotFound(w, r)
		}
		return
	}
	if r.Method != http.MethodPost {
		http.Error(w, "method not allowed", http.StatusMethodNotAllowed)
		return
	}
	if name == "trace" { // Larger than the rest.
		s.serveTrace(w, r)
		return
	}
	var body struct{ Code, Page string }
	if json.NewDecoder(http.MaxBytesReader(w, r.Body, 4096)).Decode(&body) != nil {
		fail(w, http.StatusBadRequest, "request")
		return
	}
	switch name {
	case "login":
		s.login(w, r, body.Code)
	case "connect":
		s.connect(w, r, body.Code)
	case "leave":
		s.hub.mu.Lock()
		if v := s.viewerLocked(r); v != nil && v.agent != nil {
			s.hub.closePageLocked(v.agent, body.Page)
		}
		s.hub.mu.Unlock()
		writeJSON(w, http.StatusOK, struct{}{})
	case "end":
		s.hub.mu.Lock()
		if v := s.viewerLocked(r); v != nil {
			if a := v.agent; a != nil {
				if a.state == stateRequested {
					s.hub.detachViewerLocked(a, "")
					s.hub.sendCodeLocked(a)
				} else {
					s.hub.endLocked(a, "")
				}
			}
		}
		s.hub.mu.Unlock()
		writeJSON(w, http.StatusOK, struct{}{})
	default:
		http.NotFound(w, r)
	}
}

func (s *server) serveState(w http.ResponseWriter, r *http.Request) {
	s.hub.mu.Lock()
	out := map[string]any{"state": "login"}
	if v := s.viewerLocked(r); v != nil {
		a := v.agentFor(r)
		// The desktop page asks all the time, so a login does not run out during a session.
		if now := s.hub.now(); a != nil && a.state == stateActive && v.until.Sub(now) < viewerLifetime-time.Minute {
			v.until = now.Add(viewerLifetime)
			if c, err := r.Cookie(cookieName); err == nil {
				s.setCookie(w, c.Value)
			}
		}
		out["state"] = "ready"
		if v.reason != "" {
			out["reason"] = v.reason
		}
		if a != nil {
			out["name"], out["state"] = a.name, "requested"
			if a.state == stateActive {
				out["state"] = "active"
				if s.hub.now().Before(a.traceUntil) {
					out["trace"] = true
				}
			}
		}
	}
	s.hub.mu.Unlock()
	writeJSON(w, http.StatusOK, out)
}

func (s *server) login(w http.ResponseWriter, r *http.Request, code string) {
	ip := s.clientIP(r)
	s.hub.mu.Lock()
	now, known := s.hub.now(), s.signedIn[ip]
	s.hub.mu.Unlock()
	// Strangers who use up the common limit must not lock out the place where the owner usually is.
	if !s.loginLimit.allow(ip) || (!known && !s.loginAll.allow("")) {
		fail(w, http.StatusTooManyRequests, "limited")
		return
	}
	if !s.totp.check(code, now) {
		fail(w, http.StatusUnauthorized, "login")
		return
	}
	token := randomToken()
	s.hub.mu.Lock()
	s.viewers[hashKey(token)] = &viewer{until: now.Add(viewerLifetime)}
	s.signedIn[ip] = true
	s.hub.mu.Unlock()
	s.setCookie(w, token)
	writeJSON(w, http.StatusOK, struct{}{})
}

func (s *server) setCookie(w http.ResponseWriter, token string) {
	http.SetCookie(w, &http.Cookie{
		Name: cookieName, Value: token, Path: "/", HttpOnly: true, SameSite: http.SameSiteStrictMode,
		Secure: strings.HasPrefix(s.cfg.origin, "https://"), MaxAge: int(viewerLifetime.Seconds()),
	})
}

func (s *server) connect(w http.ResponseWriter, r *http.Request, code string) {
	s.hub.mu.Lock()
	defer s.hub.mu.Unlock()
	v := s.viewerLocked(r)
	if v == nil {
		fail(w, http.StatusUnauthorized, "login")
		return
	}
	if !s.codeLimit.allow(s.clientIP(r)) {
		fail(w, http.StatusTooManyRequests, "limited")
		return
	}
	a := s.hub.codes[code]
	if a == nil || a.state != stateWaiting || a.link == nil || s.hub.now().After(a.codeUntil) {
		fail(w, http.StatusNotFound, "code")
		return
	}
	if v.agent != nil {
		s.hub.endLocked(v.agent, "")
	}
	delete(s.hub.codes, code)
	a.code = "" // Another computer may be given it from now on.
	a.state, a.since, a.viewer = stateRequested, s.hub.now(), v
	v.agent, v.reason = a, ""
	a.link.sendJSON(message{Type: "request"})
	writeJSON(w, http.StatusOK, struct{}{})
}

func (s *server) serveWeb(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodGet && r.Method != http.MethodHead {
		http.Error(w, "method not allowed", http.StatusMethodNotAllowed)
		return
	}
	p := path.Clean(r.URL.Path)
	if p != "/" && p != "/index.html" && !strings.HasPrefix(p, "/display/") {
		w.Header().Set("Cache-Control", "no-cache")
		serveFile(w, r, filepath.Join(s.cfg.webDir, filepath.FromSlash(p)))
		return
	}
	s.hub.mu.Lock()
	var ice []map[string]any
	var pageID, traceID string
	if v := s.viewerLocked(r); v != nil && v.agent != nil && v.agent.state == stateActive {
		addr := net.JoinHostPort(s.cfg.turnHost, fmt.Sprint(s.cfg.turnPort))
		stun := []string{"stun:" + addr}
		if s.cfg.stunAltPort != 0 {
			stun = append(stun, "stun:"+net.JoinHostPort(s.cfg.turnHost, fmt.Sprint(s.cfg.stunAltPort)))
		}
		ice = []map[string]any{
			{"urls": stun},
			{
				"urls":     []string{"turn:" + addr + "?transport=udp", "turn:" + addr + "?transport=tcp"},
				"username": v.agent.turnUser, "credential": v.agent.turnPass,
			},
		}
		traceID = v.agent.traceID
		if r.Method == http.MethodGet {
			pageID = randomToken()
			v.agent.pages[pageID] = true
		}
	}
	s.hub.mu.Unlock()
	if ice == nil {
		http.Redirect(w, r, "/assist/", http.StatusSeeOther)
		return
	}
	raw, err := os.ReadFile(filepath.Join(s.cfg.webDir, "index.html"))
	// Names, clipboard and files on this page come from a stranger's computer, so only the scripts
	// written here may run, even if the web client ever puts such text into the page unescaped.
	nonce := randomToken()
	page := strings.ReplaceAll(string(raw), "<script>", `<script nonce="`+nonce+`">`)
	head := strings.Index(page, "<script")
	if err != nil || head < 0 {
		http.Error(w, "web client missing", http.StatusInternalServerError)
		return
	}
	// Part of the page rather than loaded by it: when one of them got lost on the way, as while a computer
	// changes networks, the web client went on without it and could never connect.
	var scripts strings.Builder
	for _, name := range []string{"files.js", "viewer.js"} {
		script, err := os.ReadFile(filepath.Join(s.cfg.portalDir, name))
		if err != nil {
			http.Error(w, "assist scripts missing", http.StatusInternalServerError)
			return
		}
		fmt.Fprintf(&scripts, "<script nonce=\"%s\">%s</script>", nonce, script)
	}
	// The web client would fetch its translations from the official site, which the policy below blocks.
	// json.Marshal escapes <, > and &, so the value cannot leave the script element.
	settings, _ := json.Marshal(map[string]any{"iceServers": ice, "relayOnly": s.cfg.relayOnly, "page": pageID, "trace": traceID})
	w.Header().Set("Content-Type", "text/html; charset=utf-8")
	w.Header().Set("Cache-Control", "no-store")
	w.Header().Set("Content-Security-Policy", "default-src 'none'; script-src 'self' 'nonce-"+nonce+"'; style-src 'self'; "+
		"img-src 'self' data: blob:; media-src 'self' blob:; connect-src 'self'; manifest-src 'self'; "+
		"form-action 'none'; base-uri 'none'; frame-ancestors 'none'")
	fmt.Fprintf(w, "%s<script nonce=\"%s\">window.__trAssist=%s;window.__TAILREMOTE_I18N_BASE__=\"/i18n\"</script>%s%s", page[:head], nonce, settings, scripts.String(), page[head:])
}

func serveFile(w http.ResponseWriter, r *http.Request, name string) {
	if st, err := os.Stat(name); err != nil || !st.Mode().IsRegular() {
		http.NotFound(w, r)
		return
	}
	http.ServeFile(w, r, name)
}

func (s *server) sweepLoop(ctx context.Context) {
	t := time.NewTicker(time.Second)
	defer t.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case <-t.C:
			s.hub.sweep()
			s.hub.mu.Lock()
			for k, v := range s.viewers {
				if s.hub.now().After(v.until) {
					if v.agent != nil {
						s.hub.endLocked(v.agent, "")
					}
					delete(s.viewers, k)
				}
			}
			s.hub.mu.Unlock()
			s.sweepTrace()
		}
	}
}

// limiter allows n events per key in each window.
type limiter struct {
	mu     sync.Mutex
	n      int
	window time.Duration
	start  time.Time
	seen   map[string]int
}

func newLimiter(n int, window time.Duration) *limiter {
	return &limiter{n: n, window: window, seen: map[string]int{}}
}

func (l *limiter) allow(key string) bool {
	l.mu.Lock()
	defer l.mu.Unlock()
	if now := time.Now(); now.Sub(l.start) > l.window {
		l.start, l.seen = now, map[string]int{}
	}
	l.seen[key]++
	return l.seen[key] <= l.n
}

func randomToken() string {
	b := make([]byte, 32)
	_, _ = rand.Read(b)
	return base64.RawURLEncoding.EncodeToString(b)
}

func randomDigits(n int) string {
	limit := new(big.Int).Exp(big.NewInt(10), big.NewInt(int64(n)), nil)
	v, err := rand.Int(rand.Reader, limit)
	if err != nil {
		panic(err)
	}
	return fmt.Sprintf("%0*d", n, v)
}

func main() {
	listen := flag.String("listen", "127.0.0.1:8790", "HTTP address behind the TLS proxy")
	var cfg config
	flag.StringVar(&cfg.origin, "origin", "", "public origin, e.g. https://assist.example.com (required)")
	flag.StringVar(&cfg.publicIP, "public-ip", "", "public IPv4 address for TURN")
	flag.StringVar(&cfg.turnHost, "turn-host", "", "host name viewers use for STUN/TURN (default: public IP)")
	flag.IntVar(&cfg.turnPort, "turn-port", 3478, "STUN/TURN port, UDP and TCP")
	flag.IntVar(&cfg.stunAltPort, "stun-alt-port", 0, "second UDP port, to tell NATs that change ports (0: none)")
	flag.StringVar(&cfg.webDir, "web", "web", "TailRemote web client")
	flag.StringVar(&cfg.portalDir, "portal", "portal", "assist pages")
	flag.BoolVar(&cfg.relayOnly, "relay-only", false, "force media through TURN (testing)")
	flag.StringVar(&cfg.traceDir, "trace-dir", filepath.Join(os.TempDir(), "trace"), "folder for connection notes, see deploy.sh trace")
	minPort := flag.Uint("relay-min", 49160, "first TURN relay port")
	maxPort := flag.Uint("relay-max", 49200, "last TURN relay port")
	turnListen := flag.String("turn-listen", "0.0.0.0", "TURN bind address")
	privatePeers := flag.Bool("allow-private-peers", false, "let TURN reach private addresses (testing)")
	keyFile := flag.String("login-key-file", "", "file holding the key of the authenticator app (required)")
	newKey := flag.Bool("new-login-key", false, "print a new key for an authenticator app")
	flag.Parse()

	if *newKey {
		fmt.Println(newTOTPKey())
		return
	}
	if cfg.origin == "" {
		log.Fatal("-origin is required")
	}
	key, err := os.ReadFile(*keyFile)
	if err != nil {
		log.Fatal(err)
	}
	if cfg.loginKey, err = parseTOTPKey(string(key)); err != nil {
		log.Fatal("login key: ", err)
	}
	if cfg.turnHost == "" {
		cfg.turnHost = cfg.publicIP
	}
	s, err := newServer(cfg)
	if err != nil {
		log.Fatal(err)
	}
	turnServer, err := startTURN(turnConfig{
		listenIP: *turnListen, publicIP: cfg.publicIP, port: cfg.turnPort, altPort: cfg.stunAltPort,
		minPort: uint16(*minPort), maxPort: uint16(*maxPort), allowPrivate: *privatePeers,
	}, s.hub)
	if err != nil {
		log.Fatal("TURN: ", err)
	}
	defer turnServer.Close()

	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	go s.sweepLoop(ctx)
	srv := &http.Server{Addr: *listen, Handler: s, ReadHeaderTimeout: 10 * time.Second, IdleTimeout: 2 * time.Minute}
	go func() {
		<-ctx.Done()
		_ = srv.Close()
	}()
	log.Printf("assist relay for %s on %s", cfg.origin, *listen)
	if err := srv.ListenAndServe(); err != http.ErrServerClosed {
		log.Fatal(err)
	}
}
