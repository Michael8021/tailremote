package main

import (
	"context"
	"errors"
	"net"
	"net/netip"
	"sync"
	"time"

	"github.com/coder/websocket"
)

// A detour carries a host's media over a WebSocket when its network blocks UDP. The host then
// has a UDP port here instead of one of its own; the viewer reaches it like any other address.
//
// Each binary message is one datagram behind the number of the peer it is from or for. A host
// can only answer peers that wrote to it first, so this is not an open proxy.
const (
	maxDetours     = 3 // Per session: a reconnecting page briefly has two.
	maxDetourPeers = 8
	detourPeerIdle = 15 * time.Second
	maxDatagram    = 2048
)

type detours struct {
	mu    sync.Mutex
	ports map[int]bool
}

// open reports whether a port on this server belongs to a host, so TURN may send there.
func (d *detours) open(port int) bool {
	d.mu.Lock()
	defer d.mu.Unlock()
	return d.ports[port]
}

func (d *detours) set(port int, open bool) {
	d.mu.Lock()
	defer d.mu.Unlock()
	if open {
		d.ports[port] = true
	} else {
		delete(d.ports, port)
	}
}

type detourPeer struct {
	addr netip.AddrPort
	seen time.Time
}

type detourPeers struct {
	mu   sync.Mutex
	list [maxDetourPeers]detourPeer
}

// number finds a peer or, for the ICE check every peer starts with, admits it.
func (p *detourPeers) number(addr netip.AddrPort, packet []byte, now time.Time) (byte, bool) {
	p.mu.Lock()
	defer p.mu.Unlock()
	free := -1
	for i := range p.list {
		e := &p.list[i]
		if e.addr == addr {
			e.seen = now
			return byte(i), true
		}
		if free < 0 && now.Sub(e.seen) > detourPeerIdle {
			free = i
		}
	}
	check := len(packet) >= 20 && packet[0] == 0 && packet[1] == 1 &&
		packet[4] == 0x21 && packet[5] == 0x12 && packet[6] == 0xa4 && packet[7] == 0x42
	if free < 0 || !check {
		return 0, false
	}
	p.list[free] = detourPeer{addr, now}
	return byte(free), true
}

func (p *detourPeers) address(number byte) (netip.AddrPort, bool) {
	if number >= maxDetourPeers {
		return netip.AddrPort{}, false
	}
	p.mu.Lock()
	defer p.mu.Unlock()
	return p.list[number].addr, p.list[number].addr.IsValid()
}

// claimDetour finds the session a media link belongs to.
func (h *hub) claimDetour(key string) (*agent, error) {
	h.mu.Lock()
	defer h.mu.Unlock()
	a := h.agents[key]
	if a == nil || a.state != stateActive || a.detours >= maxDetours || h.openDetour == nil {
		return nil, errors.New("no session")
	}
	a.detours++
	return a, nil
}

func (s *server) serveDetour(ws *websocket.Conn, key string) {
	a, err := s.hub.claimDetour(key)
	if err != nil {
		return
	}
	defer func() {
		s.hub.mu.Lock()
		a.detours--
		s.hub.mu.Unlock()
	}()
	conn, addr, err := s.hub.openDetour(a.turnUser)
	if err != nil {
		return
	}
	// Ending the session closes conn, and the reader below then closes the link.
	defer conn.Close()
	if _, ok := s.hub.turnPassword(a.turnUser); !ok {
		return
	}
	l := &link{ws: ws}
	if l.writeJSON(message{Type: "media", Address: addr.IP.String(), Port: addr.Port}) != nil {
		return
	}

	var peers detourPeers
	go func() {
		defer ws.CloseNow()
		b := make([]byte, 1+maxDatagram)
		for {
			// While the link is full nothing is read, and the socket drops what does not fit, as a slow network would.
			n, from, err := conn.ReadFrom(b[1:])
			if err != nil {
				return
			}
			udp, ok := from.(*net.UDPAddr)
			if !ok {
				continue
			}
			number, ok := peers.number(udp.AddrPort(), b[1:1+n], time.Now())
			if !ok {
				continue
			}
			b[0] = number
			if l.write(websocket.MessageBinary, b[:1+n]) != nil {
				return
			}
		}
	}()
	go func() {
		t := time.NewTicker(pingInterval)
		defer t.Stop()
		for range t.C {
			if l.writeJSON(message{Type: "ping"}) != nil {
				return
			}
		}
	}()
	for {
		ctx, cancel := context.WithTimeout(context.Background(), 3*pingInterval)
		kind, b, err := ws.Read(ctx)
		cancel()
		if err != nil {
			return
		}
		if kind != websocket.MessageBinary || len(b) < 2 || len(b) > 1+maxDatagram {
			continue
		}
		if to, ok := peers.address(b[0]); ok {
			_, _ = conn.WriteTo(b[1:], net.UDPAddrFromAddrPort(to))
		}
	}
}
