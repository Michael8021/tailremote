package main

import (
	"context"
	"encoding/json"
	"errors"
	"net"
	"net/http"
	"strings"
	"sync"
	"time"
	"unicode"

	"github.com/Michael8021/tailremote/assist/internal/tunnel"
	"github.com/coder/websocket"
)

const (
	codeLifetime    = 10 * time.Minute
	approvalTimeout = 60 * time.Second
	resumeWindow    = 60 * time.Second
	pingInterval    = 20 * time.Second
	writeTimeout    = 20 * time.Second

	maxAgents      = 200
	maxAgentsPerIP = 4
)

type agentState int

const (
	stateWaiting   agentState = iota // Showing a code.
	stateRequested                   // A viewer entered it; the person decides.
	stateActive                      // Allowed.
	stateEnded
)

type message struct {
	Type      string `json:"type"`
	Name      string `json:"name,omitempty"`
	Key       string `json:"key,omitempty"`
	Code      string `json:"code,omitempty"`
	ExpiresIn int    `json:"expiresIn,omitempty"`
	Token     string `json:"token,omitempty"`
	Address   string `json:"address,omitempty"`
	Port      int    `json:"port,omitempty"`
}

// agent is one computer asking for help. All fields below mu are guarded by hub.mu.
type agent struct {
	key       string // Resume secret, known only to the host.
	ip        string
	name      string
	code      string
	codeUntil time.Time

	state     agentState
	since     time.Time
	token     string // Loopback credential for the host's own HTTP server.
	turnUser  string
	turnPass  string
	viewer    *viewer
	link      *link
	lostSince time.Time
	pages     map[string]bool // Open desktop pages.
	transport *http.Transport
	detours   int // Open media links, for a host without UDP.

	traceID    string    // Tells the viewer's page which session its notes belong to.
	traceUntil time.Time // The page is asked for its notes until then.
}

// link is one WebSocket connection of an agent; resuming replaces it.
type link struct {
	ws  *websocket.Conn
	mux *tunnel.Mux
	wmu sync.Mutex
}

func (l *link) write(kind websocket.MessageType, b []byte) error {
	l.wmu.Lock()
	defer l.wmu.Unlock()
	ctx, cancel := context.WithTimeout(context.Background(), writeTimeout)
	defer cancel()
	return l.ws.Write(ctx, kind, b)
}

func (l *link) writeJSON(m message) error {
	b, _ := json.Marshal(m)
	return l.write(websocket.MessageText, b)
}

func (l *link) sendJSON(m message) {
	// Off the caller's goroutine: a stalled host must not hold up the hub.
	go func() {
		if l.writeJSON(m) != nil {
			l.ws.CloseNow()
		}
	}()
}

type hub struct {
	mu     sync.Mutex
	agents map[string]*agent // By key.
	codes  map[string]*agent
	now    func() time.Time
	onEnd  func(turnUser string) // Cuts media still being relayed. Must not need hub.mu.
	// Opens a public UDP port that onEnd closes.
	openDetour func(turnUser string) (net.PacketConn, *net.UDPAddr, error)
}

func newHub() *hub {
	return &hub{agents: map[string]*agent{}, codes: map[string]*agent{}, now: time.Now}
}

func (h *hub) clock() time.Time {
	h.mu.Lock()
	defer h.mu.Unlock()
	return h.now()
}

func cleanName(s string) string {
	s = strings.TrimSpace(strings.Map(func(r rune) rune {
		if !unicode.IsPrint(r) {
			return -1
		}
		return r
	}, s))
	if r := []rune(s); len(r) > 64 {
		s = string(r[:64])
	}
	if s == "" {
		s = "PC"
	}
	return s
}

func (h *hub) newCodeLocked(a *agent) {
	delete(h.codes, a.code)
	for {
		code := randomDigits(6)
		if h.codes[code] == nil {
			a.code, a.codeUntil = code, h.now().Add(codeLifetime)
			h.codes[code] = a
			return
		}
	}
}

func (h *hub) sendCodeLocked(a *agent) {
	h.newCodeLocked(a)
	a.state, a.since = stateWaiting, h.now()
	if a.link != nil {
		a.link.sendJSON(message{Type: "code", Code: a.code, Key: a.key, ExpiresIn: int(codeLifetime.Seconds())})
	}
}

// endLocked drops an agent; reason is what the viewer's page shows.
func (h *hub) endLocked(a *agent, reason string) {
	if a.state == stateEnded {
		return
	}
	a.state = stateEnded
	delete(h.agents, a.key)
	delete(h.codes, a.code)
	h.detachViewerLocked(a, reason)
	if h.onEnd != nil && a.turnUser != "" {
		h.onEnd(a.turnUser)
	}
	if a.transport != nil {
		go a.transport.CloseIdleConnections() // Writes to the host; never under the hub lock.
	}
	if a.link != nil {
		a.link.sendJSON(message{Type: "end"})
		a.link.mux.Close()
	}
}

func (h *hub) detachViewerLocked(a *agent, reason string) {
	if a.viewer != nil {
		a.viewer.agent, a.viewer.reason = nil, reason
		a.viewer = nil
	}
}

func (h *hub) register(ip string, hello message, l *link) (*agent, error) {
	h.mu.Lock()
	defer h.mu.Unlock()
	if hello.Key != "" {
		a := h.agents[hello.Key]
		if a == nil || a.state != stateActive {
			return nil, errors.New("session is over")
		}
		if a.link != nil {
			a.link.mux.Close()
			go a.link.ws.CloseNow()
		}
		go a.transport.CloseIdleConnections()
		a.link, a.lostSince = l, time.Time{}
		l.sendJSON(message{Type: "resumed"})
		return a, nil
	}
	same := 0
	for _, a := range h.agents {
		if a.ip == ip {
			same++
		}
	}
	if len(h.agents) >= maxAgents || same >= maxAgentsPerIP {
		return nil, errors.New("too many hosts")
	}
	a := &agent{key: randomToken(), ip: ip, name: cleanName(hello.Name), link: l, pages: map[string]bool{}}
	a.transport = &http.Transport{
		DialContext: func(ctx context.Context, _, _ string) (net.Conn, error) {
			h.mu.Lock()
			l := a.link
			ok := a.state == stateActive && l != nil
			h.mu.Unlock()
			if !ok {
				return nil, tunnel.ErrClosed
			}
			return l.mux.Open(ctx)
		},
		MaxConnsPerHost:       tunnel.MaxStreams / 2,
		MaxIdleConnsPerHost:   4,
		IdleConnTimeout:       20 * time.Second,
		ResponseHeaderTimeout: 60 * time.Second,
		DisableCompression:    true,
	}
	h.agents[a.key] = a
	h.sendCodeLocked(a)
	return a, nil
}

func (h *hub) onMessage(a *agent, l *link, m message) {
	h.mu.Lock()
	defer h.mu.Unlock()
	if a.link != l || a.state == stateEnded {
		return
	}
	switch m.Type {
	case "allow":
		if a.state != stateRequested || a.viewer == nil || len(m.Token) < 32 || strings.ContainsAny(m.Token, "; \t\r\n") {
			h.endLocked(a, "closed")
			return
		}
		a.state, a.since, a.token = stateActive, h.now(), m.Token
		a.turnUser, a.turnPass, a.traceID = randomToken(), randomToken(), randomToken()
	case "deny":
		if a.state == stateRequested {
			h.detachViewerLocked(a, "denied")
			h.sendCodeLocked(a)
		}
	case "end":
		h.endLocked(a, "closed")
	}
}

func (h *hub) onLost(a *agent, l *link) {
	h.mu.Lock()
	defer h.mu.Unlock()
	l.mux.Close()
	if a.link != l {
		return
	}
	a.link = nil
	if a.state != stateActive {
		h.endLocked(a, "closed")
		return
	}
	a.lostSince = h.now()
}

// sweep expires codes, unanswered requests and hosts that never came back.
func (h *hub) sweep() {
	h.mu.Lock()
	defer h.mu.Unlock()
	now := h.now()
	for _, a := range h.agents {
		switch {
		case a.state == stateWaiting && now.After(a.codeUntil):
			h.sendCodeLocked(a)
		case a.state == stateRequested && now.Sub(a.since) > approvalTimeout:
			h.detachViewerLocked(a, "timeout")
			h.sendCodeLocked(a)
		case a.state == stateActive && a.link == nil && now.Sub(a.lostSince) > resumeWindow:
			h.endLocked(a, "closed")
		}
	}
}

// closePageLocked ends the session with its last page. Reloading is not leaving: a browser
// unloads a page only once the next one has arrived, and that one is counted by then.
func (h *hub) closePageLocked(a *agent, page string) {
	if a.pages[page] {
		delete(a.pages, page)
		if len(a.pages) == 0 {
			h.endLocked(a, "")
		}
	}
}

func (h *hub) turnPassword(user string) (string, bool) {
	h.mu.Lock()
	defer h.mu.Unlock()
	for _, a := range h.agents {
		if a.state == stateActive && a.turnUser == user {
			return a.turnPass, true
		}
	}
	return "", false
}

func (s *server) serveAgent(w http.ResponseWriter, r *http.Request) {
	if r.Header.Get("Origin") != "" { // Hosts are native programs, never web pages.
		http.Error(w, "forbidden", http.StatusForbidden)
		return
	}
	ip := s.clientIP(r)
	if !s.agentLimit.allow(ip) {
		http.Error(w, "too many requests", http.StatusTooManyRequests)
		return
	}
	ws, err := websocket.Accept(w, r, nil)
	if err != nil {
		return
	}
	defer ws.CloseNow()
	ws.SetReadLimit(tunnel.FrameHeader + tunnel.MaxFrameData)

	ctx, cancel := context.WithTimeout(r.Context(), 10*time.Second)
	kind, b, err := ws.Read(ctx)
	cancel()
	var hello message
	if err != nil || kind != websocket.MessageText || json.Unmarshal(b, &hello) != nil {
		return
	}
	if hello.Type == "media" {
		s.serveDetour(ws, hello.Key)
		return
	}
	if hello.Type != "hello" {
		return
	}
	l := &link{ws: ws}
	l.mux = tunnel.New(func(b []byte) error { return l.write(websocket.MessageBinary, b) })
	a, err := s.hub.register(ip, hello, l)
	if err != nil {
		_ = l.write(websocket.MessageText, []byte(`{"type":"end"}`))
		return
	}
	defer s.hub.onLost(a, l)

	stop := make(chan struct{})
	defer close(stop)
	go func() {
		t := time.NewTicker(pingInterval)
		defer t.Stop()
		for {
			select {
			case <-stop:
				return
			case <-t.C:
				l.sendJSON(message{Type: "ping"})
			}
		}
	}()

	for {
		// The host answers every ping, so silence means the connection is gone.
		ctx, cancel := context.WithTimeout(context.Background(), 3*pingInterval)
		kind, b, err := ws.Read(ctx)
		cancel()
		if err != nil {
			return
		}
		if kind == websocket.MessageBinary {
			if l.mux.Handle(b) != nil {
				return
			}
			continue
		}
		var m message
		if json.Unmarshal(b, &m) != nil {
			return
		}
		s.hub.onMessage(a, l, m)
	}
}
