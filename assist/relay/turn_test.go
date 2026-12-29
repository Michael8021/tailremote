package main

import (
	"bytes"
	"context"
	"encoding/json"
	"net"
	"strconv"
	"strings"
	"testing"
	"time"

	"github.com/coder/websocket"
	"github.com/pion/logging"
	"github.com/pion/turn/v4"
)

func freePort(t *testing.T) int {
	t.Helper()
	l, err := net.Listen("tcp4", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer l.Close()
	return l.Addr().(*net.TCPAddr).Port
}

func allocate(t *testing.T, server, user, pass string) (net.PacketConn, error) {
	t.Helper()
	conn, err := net.ListenPacket("udp4", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	c, err := turn.NewClient(&turn.ClientConfig{
		STUNServerAddr: server, TURNServerAddr: server, Conn: conn, Username: user, Password: pass,
		Realm: turnRealm, RTO: 100 * time.Millisecond, LoggerFactory: logging.NewDefaultLoggerFactory(),
	})
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { c.Close(); conn.Close() })
	if err := c.Listen(); err != nil {
		t.Fatal(err)
	}
	return c.Allocate()
}

// Relay credentials work only while the person's permission lasts, and ending cuts a live relay.
func TestTURNCredentialsEndWithSession(t *testing.T) {
	f := newFixture(t)
	port := freePort(t)
	srv, err := startTURN(turnConfig{listenIP: "127.0.0.1", publicIP: "127.0.0.1", port: port,
		minPort: 30100, maxPort: 30140, allowPrivate: true}, f.s.hub)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { srv.Close() })
	server := net.JoinHostPort("127.0.0.1", strconv.Itoa(port))

	c, _, _ := f.active()
	f.s.hub.mu.Lock()
	var user, pass string
	for _, a := range f.s.hub.agents {
		user, pass = a.turnUser, a.turnPass
	}
	f.s.hub.mu.Unlock()

	if _, err := allocate(t, server, user, "wrong"); err == nil {
		t.Fatal("wrong password accepted")
	}
	relay, err := allocate(t, server, user, pass)
	if err != nil {
		t.Fatal(err)
	}
	peer, err := net.ListenPacket("udp4", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer peer.Close()
	arrives := func() bool {
		_, _ = relay.WriteTo([]byte("x"), peer.LocalAddr())
		_ = peer.SetReadDeadline(time.Now().Add(500 * time.Millisecond))
		_, _, err := peer.ReadFrom(make([]byte, 16))
		return err == nil
	}
	if !arrives() {
		t.Fatal("relay does not work during the session")
	}

	c.post("/assist/end", struct{}{})
	if _, err := allocate(t, server, user, pass); err == nil {
		t.Fatal("credentials outlived the session")
	}
	eventually(t, "the live relay to stop", func() bool { return !arrives() })
}

// A host without UDP borrows a port here. It can answer only who asked, and TURN reaches that
// port but nothing else on this server.
func TestDetour(t *testing.T) {
	f := newFixture(t)
	port, alt := freePort(t), freePort(t)
	srv, err := startTURN(turnConfig{listenIP: "127.0.0.1", publicIP: "127.0.0.1", port: port, altPort: alt,
		minPort: 30200, maxPort: 30240}, f.s.hub)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { srv.Close() })
	c, _, _ := f.active()
	f.s.hub.mu.Lock()
	var user, pass, key string
	for _, a := range f.s.hub.agents {
		user, pass, key = a.turnUser, a.turnPass, a.key
	}
	f.s.hub.mu.Unlock()

	dial := func(key string) (*websocket.Conn, message) {
		ws, _, err := websocket.Dial(t.Context(), strings.Replace(f.url, "http", "ws", 1)+"/assist/agent", nil)
		if err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() { ws.CloseNow() })
		b, _ := json.Marshal(message{Type: "media", Key: key})
		_ = ws.Write(t.Context(), websocket.MessageText, b)
		var m message
		if _, b, err := ws.Read(t.Context()); err == nil {
			_ = json.Unmarshal(b, &m)
		}
		return ws, m
	}
	if _, m := dial("wrong"); m.Port != 0 {
		t.Fatal("a stranger got a port")
	}
	ws, m := dial(key)
	if m.Type != "media" || m.Address != "127.0.0.1" || m.Port == 0 {
		t.Fatalf("no port: %+v", m)
	}
	to := &net.UDPAddr{IP: net.ParseIP(m.Address), Port: m.Port}
	check := append([]byte{0, 1, 0, 0, 0x21, 0x12, 0xa4, 0x42}, make([]byte, 12)...)

	stranger, err := net.ListenPacket("udp4", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer stranger.Close()
	_, _ = stranger.WriteTo([]byte("not an ICE check"), to)

	server := net.JoinHostPort("127.0.0.1", strconv.Itoa(port))
	relay, err := allocate(t, server, user, pass)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := relay.WriteTo(check, to); err != nil {
		t.Fatal(err)
	}
	kind, b, err := ws.Read(t.Context())
	if err != nil || kind != websocket.MessageBinary || !bytes.Equal(b[1:], check) {
		t.Fatal("wrong first datagram", kind, b, err)
	}
	_ = ws.Write(t.Context(), websocket.MessageBinary, []byte{7, 'n', 'o'}) // Nobody has this number.
	_ = ws.Write(t.Context(), websocket.MessageBinary, append([]byte{b[0]}, "answer"...))
	buf := make([]byte, 64)
	_ = relay.SetReadDeadline(time.Now().Add(2 * time.Second))
	if n, _, err := relay.ReadFrom(buf); err != nil || string(buf[:n]) != "answer" {
		t.Fatal("no answer", string(buf[:n]), err)
	}

	service, err := net.ListenPacket("udp4", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer service.Close()
	_, _ = relay.WriteTo(check, service.LocalAddr())
	_ = service.SetReadDeadline(time.Now().Add(300 * time.Millisecond))
	if _, _, err := service.ReadFrom(buf); err == nil {
		t.Fatal("TURN reached another service on this server")
	}

	c.post("/assist/end", struct{}{})
	ctx, cancel := context.WithTimeout(t.Context(), 5*time.Second)
	defer cancel()
	if _, _, err := ws.Read(ctx); err == nil || ctx.Err() != nil {
		t.Fatal("the link outlived the session")
	}
	if _, m := dial(key); m.Port != 0 {
		t.Fatal("a port after the session")
	}
}

// Idle connections are free for a stranger, so they may not pile up.
func TestTURNCapsConnectionsPerAddress(t *testing.T) {
	l, err := net.Listen("tcp4", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	capped := &cappedListener{Listener: l, perIP: map[string]int{}}
	defer capped.Close()
	accepted := make(chan net.Conn, 2*maxTCPPerIP)
	go func() {
		for {
			c, err := capped.Accept()
			if err != nil {
				return
			}
			accepted <- c
		}
	}()
	dial := func() net.Conn {
		c, err := net.Dial("tcp4", l.Addr().String())
		if err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() { c.Close() })
		return c
	}
	var first net.Conn
	for range maxTCPPerIP {
		dial()
		if c := <-accepted; first == nil {
			first = c
		}
	}
	extra := dial()
	_ = extra.SetReadDeadline(time.Now().Add(5 * time.Second))
	if _, err := extra.Read(make([]byte, 1)); err == nil || len(accepted) != 0 {
		t.Fatal("a connection over the limit stayed open")
	}
	first.Close()
	first.Close() // Closing twice frees one place, not two.
	dial()
	<-accepted
	if capped.total != maxTCPPerIP {
		t.Fatalf("%d connections counted", capped.total)
	}
}
