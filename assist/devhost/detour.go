package main

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"regexp"
	"sync"

	"github.com/coder/websocket"
)

var hostCandidate = regexp.MustCompile(`a=candidate:\S+ 1 udp \d+ \S+ (\d+) typ host`)

func enginePort(answer string) string {
	if m := hostCandidate.FindStringSubmatch(answer); m != nil {
		return m[1]
	}
	return "0"
}

// detour is windows/assist/AssistDetour.cpp for this host: media over a WebSocket. To the
// engine, every peer is a socket of its own on this computer.
func detour(ctx context.Context, relay, key, port string) (string, error) {
	ws, _, err := websocket.Dial(ctx, relay, nil)
	if err != nil {
		return "", err
	}
	hello, _ := json.Marshal(map[string]string{"type": "media", "key": key})
	if err := ws.Write(ctx, websocket.MessageText, hello); err != nil {
		return "", err
	}
	_, b, err := ws.Read(ctx)
	var at struct {
		Address string
		Port    int
	}
	if err != nil || json.Unmarshal(b, &at) != nil || at.Port == 0 {
		return "", errors.New("refused")
	}
	go func() {
		var mu sync.Mutex
		peers := map[byte]net.Conn{}
		for {
			kind, b, err := ws.Read(ctx)
			if err != nil {
				for _, c := range peers {
					c.Close()
				}
				return
			}
			if kind != websocket.MessageBinary {
				mu.Lock()
				_ = ws.Write(ctx, websocket.MessageText, []byte(`{"type":"pong"}`))
				mu.Unlock()
				continue
			}
			c := peers[b[0]]
			if c == nil {
				if c, err = net.Dial("udp4", "127.0.0.1:"+port); err != nil {
					continue
				}
				peers[b[0]] = c
				go func(number byte) {
					out := make([]byte, 2049)
					out[0] = number
					for {
						n, err := c.Read(out[1:])
						if errors.Is(err, net.ErrClosed) {
							return
						}
						mu.Lock()
						_ = ws.Write(ctx, websocket.MessageBinary, out[:1+n])
						mu.Unlock()
					}
				}(b[0])
			}
			_, _ = c.Write(b[1:])
		}
	}()
	return fmt.Sprintf("a=candidate:97 1 udp 16777215 %s %d typ relay raddr 0.0.0.0 rport 0\r\n", at.Address, at.Port), nil
}
