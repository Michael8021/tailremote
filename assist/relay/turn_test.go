package main

import (
	"net"
	"strconv"
	"testing"
	"time"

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
