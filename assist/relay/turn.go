package main

import (
	"errors"
	"net"
	"net/netip"
	"strconv"

	"github.com/pion/logging"
	"github.com/pion/turn/v4"
)

const turnRealm = "tailremote-assist"

type turnConfig struct {
	listenIP     string
	publicIP     string
	port         int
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
func startTURN(c turnConfig, password func(user string) (string, bool)) (*turn.Server, error) {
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
	relay := func() turn.RelayAddressGenerator {
		return &turn.RelayAddressGeneratorPortRange{
			RelayAddress: public, Address: c.listenIP, MinPort: c.minPort, MaxPort: c.maxPort,
		}
	}
	permit := func(_ net.Addr, peer net.IP) bool { return peerAllowed(peer, c.publicIP, c.allowPrivate) }
	logs := logging.NewDefaultLoggerFactory()
	logs.DefaultLogLevel = logging.LogLevelDisabled
	return turn.NewServer(turn.ServerConfig{
		Realm:         turnRealm,
		LoggerFactory: logs,
		AuthHandler: func(user, realm string, _ net.Addr) ([]byte, bool) {
			pw, ok := password(user)
			if !ok {
				return nil, false
			}
			return turn.GenerateAuthKey(user, realm, pw), true
		},
		PacketConnConfigs: []turn.PacketConnConfig{{PacketConn: udp, RelayAddressGenerator: relay(), PermissionHandler: permit}},
		ListenerConfigs:   []turn.ListenerConfig{{Listener: tcp, RelayAddressGenerator: relay(), PermissionHandler: permit}},
	})
}
