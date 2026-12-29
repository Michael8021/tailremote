package main

import (
	"errors"
	"net"
	"net/netip"
	"strconv"
	"sync"
	"time"

	"github.com/pion/logging"
	"github.com/pion/turn/v4"
)

const turnRealm = "tailremote-assist"

type turnConfig struct {
	listenIP     string
	publicIP     string
	port         int
	altPort      int // A second UDP port, by which both sides can tell whether their NAT changes ports. 0: none.
	minPort      uint16
	maxPort      uint16
	allowPrivate bool // Local tests only.
}

// peerAllowed keeps the relay from reaching this server's own or private services.
func peerAllowed(ip net.IP, publicIP string, allowPrivate bool) bool {
	if allowPrivate {
		return true
	}
	addr, ok := netip.AddrFromSlice(ip)
	if !ok {
		return false
	}
	addr = addr.Unmap()
	if !addr.IsGlobalUnicast() || addr.IsPrivate() || addr.String() == publicIP {
		return false
	}
	for _, p := range blockedPeers {
		if p.Contains(addr) {
			return false
		}
	}
	return true
}

var blockedPeers = []netip.Prefix{
	netip.MustParsePrefix("0.0.0.0/8"),
	netip.MustParsePrefix("100.64.0.0/10"),
	netip.MustParsePrefix("192.0.0.0/24"),
	netip.MustParsePrefix("198.18.0.0/15"),
	netip.MustParsePrefix("240.0.0.0/4"),
}

// startTURN serves STUN for both sides and TURN for signed-in viewers.
// Ending the session closes what its credentials had open; the TURN protocol alone would let
// an allocation run on until it expires.
func startTURN(c turnConfig, h *hub) (*turn.Server, error) {
	addr := net.JoinHostPort(c.listenIP, strconv.Itoa(c.port))
	udp, err := net.ListenPacket("udp4", addr)
	if err != nil {
		return nil, err
	}
	tcp, err := net.Listen("tcp4", addr)
	if err != nil {
		udp.Close()
		return nil, err
	}
	public := net.ParseIP(c.publicIP)
	if public == nil {
		udp.Close()
		tcp.Close()
		return nil, errors.New("invalid public IP")
	}
	tcp = &cappedListener{Listener: tcp, perIP: map[string]int{}}
	open := &relays{conns: map[int]*relayConn{}}
	hosts := &detours{ports: map[int]bool{}}
	limit := hosts
	if c.allowPrivate {
		limit = nil
	}
	relay := func(toHosts *detours) trackedGenerator {
		return trackedGenerator{&turn.RelayAddressGeneratorPortRange{
			RelayAddress: public, Address: c.listenIP, MinPort: c.minPort, MaxPort: c.maxPort,
		}, open, toHosts, public}
	}
	hostPorts := relay(nil)
	if err := hostPorts.Validate(); err != nil {
		udp.Close()
		tcp.Close()
		return nil, err
	}
	h.mu.Lock()
	h.onEnd = open.end
	h.openDetour = func(user string) (net.PacketConn, *net.UDPAddr, error) {
		conn, addr, err := hostPorts.AllocatePacketConn("udp4", 0)
		if err != nil {
			return nil, nil, err
		}
		udp := addr.(*net.UDPAddr)
		open.own(udp, user)
		hosts.set(udp.Port, true)
		return &detourConn{PacketConn: conn, close: func() { hosts.set(udp.Port, false) }}, udp, nil
	}
	h.mu.Unlock()
	// This server itself is let through here only because relayConn.WriteTo then checks the port.
	permit := func(_ net.Addr, peer net.IP) bool {
		return peer.Equal(public) || peerAllowed(peer, c.publicIP, c.allowPrivate)
	}
	packets := []turn.PacketConnConfig{{PacketConn: udp, RelayAddressGenerator: relay(limit), PermissionHandler: permit}}
	if c.altPort != 0 {
		alt, err := net.ListenPacket("udp4", net.JoinHostPort(c.listenIP, strconv.Itoa(c.altPort)))
		if err != nil {
			udp.Close()
			tcp.Close()
			return nil, err
		}
		packets = append(packets, turn.PacketConnConfig{PacketConn: alt, RelayAddressGenerator: relay(limit), PermissionHandler: permit})
	}
	logs := logging.NewDefaultLoggerFactory()
	logs.DefaultLogLevel = logging.LogLevelDisabled
	return turn.NewServer(turn.ServerConfig{
		Realm:         turnRealm,
		LoggerFactory: logs,
		AuthHandler: func(user, realm string, _ net.Addr) ([]byte, bool) {
			pw, ok := h.turnPassword(user)
			if !ok {
				return nil, false
			}
			return turn.GenerateAuthKey(user, realm, pw), true
		},
		EventHandler: turn.EventHandler{
			OnAllocationCreated: func(_, _ net.Addr, _, user, _ string, addr net.Addr, _ int) {
				open.own(addr, user)
				// The session may have ended between the password check and own().
				if _, ok := h.turnPassword(user); !ok {
					open.end(user)
				}
			},
		},
		PacketConnConfigs: packets,
		ListenerConfigs:   []turn.ListenerConfig{{Listener: tcp, RelayAddressGenerator: relay(limit), PermissionHandler: permit}},
	})
}

const (
	maxTCP      = 256
	maxTCPPerIP = 16
	tcpFirst    = 15 * time.Second
	tcpIdle     = 11 * time.Minute // A client refreshes what it holds at least every 10 minutes.
)

// cappedListener keeps idle connections, which cost a stranger nothing, from using up the
// file handles that the website and the media relay need.
type cappedListener struct {
	net.Listener
	mu    sync.Mutex
	total int
	perIP map[string]int
}

func (l *cappedListener) Accept() (net.Conn, error) {
	for {
		c, err := l.Listener.Accept()
		if err != nil {
			return nil, err
		}
		ip, _, _ := net.SplitHostPort(c.RemoteAddr().String())
		l.mu.Lock()
		ok := l.total < maxTCP && l.perIP[ip] < maxTCPPerIP
		if ok {
			l.total++
			l.perIP[ip]++
		}
		l.mu.Unlock()
		if !ok {
			c.Close()
			continue
		}
		_ = c.SetReadDeadline(time.Now().Add(tcpFirst))
		return &cappedConn{Conn: c, l: l, ip: ip}, nil
	}
}

type cappedConn struct {
	net.Conn
	l    *cappedListener
	ip   string
	once sync.Once
}

func (c *cappedConn) Read(b []byte) (int, error) {
	n, err := c.Conn.Read(b)
	if n > 0 {
		_ = c.Conn.SetReadDeadline(time.Now().Add(tcpIdle))
	}
	return n, err
}

func (c *cappedConn) Close() error {
	c.once.Do(func() {
		c.l.mu.Lock()
		c.l.total--
		if c.l.perIP[c.ip]--; c.l.perIP[c.ip] <= 0 {
			delete(c.l.perIP, c.ip)
		}
		c.l.mu.Unlock()
	})
	return c.Conn.Close()
}

// relays knows which session each open relay port belongs to.
type relays struct {
	mu    sync.Mutex
	conns map[int]*relayConn // By port.
}

type relayConn struct {
	net.PacketConn
	r    *relays
	port int
	user string // Guarded by r.mu.
	// Set for TURN: the only ports of this server it may send to.
	hosts  *detours
	public net.IP
}

func (c *relayConn) WriteTo(b []byte, to net.Addr) (int, error) {
	if c.hosts != nil {
		if a, ok := to.(*net.UDPAddr); ok && a.IP.Equal(c.public) && !c.hosts.open(a.Port) {
			return len(b), nil // Dropped, as a firewall would.
		}
	}
	return c.PacketConn.WriteTo(b, to)
}

func (c *relayConn) Close() error {
	c.r.mu.Lock()
	if c.r.conns[c.port] == c {
		delete(c.r.conns, c.port)
	}
	c.r.mu.Unlock()
	return c.PacketConn.Close()
}

func (r *relays) own(addr net.Addr, user string) {
	r.mu.Lock()
	defer r.mu.Unlock()
	if a, ok := addr.(*net.UDPAddr); ok && r.conns[a.Port] != nil {
		r.conns[a.Port].user = user
	}
}

// end closes the sockets, on which the TURN server drops their allocations.
func (r *relays) end(user string) {
	r.mu.Lock()
	var mine []*relayConn
	for _, c := range r.conns {
		if c.user == user {
			mine = append(mine, c)
		}
	}
	r.mu.Unlock()
	for _, c := range mine {
		_ = c.Close()
	}
}

// detourConn takes its port off the list when it goes.
type detourConn struct {
	net.PacketConn
	once  sync.Once
	close func()
}

func (c *detourConn) Close() error {
	c.once.Do(c.close)
	return c.PacketConn.Close()
}

type trackedGenerator struct {
	turn.RelayAddressGenerator
	r      *relays
	hosts  *detours
	public net.IP
}

func (g trackedGenerator) AllocatePacketConn(network string, port int) (net.PacketConn, net.Addr, error) {
	conn, addr, err := g.RelayAddressGenerator.AllocatePacketConn(network, port)
	if err != nil {
		return nil, nil, err
	}
	c := &relayConn{PacketConn: conn, r: g.r, port: addr.(*net.UDPAddr).Port, hosts: g.hosts, public: g.public}
	g.r.mu.Lock()
	g.r.conns[c.port] = c
	g.r.mu.Unlock()
	return c, addr, nil
}
