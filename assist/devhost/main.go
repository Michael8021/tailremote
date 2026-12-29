// Command devhost stands in for the Windows assist host during development: it speaks the
// same relay protocol and answers offers with the real TailRTC engine (enginehost.c).
package main

import (
	"bufio"
	"context"
	"encoding/json"
	"flag"
	"io"
	"log"
	"net"
	"net/http"
	"os"
	"os/exec"
	"strings"
	"sync"

	"github.com/Michael8021/tailremote/assist/internal/tunnel"
	"github.com/coder/websocket"
)

type listener struct{ conns chan net.Conn }

func (l listener) Accept() (net.Conn, error) { return <-l.conns, nil }
func (l listener) Close() error              { return nil }
func (l listener) Addr() net.Addr            { return &net.TCPAddr{} }

func main() {
	relay := flag.String("relay", "ws://127.0.0.1:8790/assist/agent", "relay URL")
	engine := flag.String("engine", "", "enginehost binary")
	stunIP := flag.String("stun-ip", "127.0.0.1", "")
	stunPort := flag.String("stun-port", "3478", "")
	stunAlt := flag.String("stun-alt-port", "0", "")
	hostIP := flag.String("host-ip", "127.0.0.1", "LAN address offered as host candidate")
	video := flag.String("video", "", "H.264 file")
	flag.Parse()

	const token = "devhost-token-devhost-token-devhost"
	ctx := context.Background()
	ws, _, err := websocket.Dial(ctx, *relay, nil)
	if err != nil {
		log.Fatal(err)
	}
	ws.SetReadLimit(tunnel.FrameHeader + tunnel.MaxFrameData)
	var mu sync.Mutex
	write := func(kind websocket.MessageType, b []byte) error {
		mu.Lock()
		defer mu.Unlock()
		return ws.Write(ctx, kind, b)
	}
	say := func(v map[string]string) {
		b, _ := json.Marshal(v)
		if err := write(websocket.MessageText, b); err != nil {
			log.Fatal(err)
		}
	}
	l := listener{make(chan net.Conn, tunnel.MaxStreams)}
	m := tunnel.New(func(b []byte) error { return write(websocket.MessageBinary, b) })
	m.Accept = func(c net.Conn, _ []byte) { l.conns <- c }
	filesPort := serveFiles(l, token)

	reply := func(w http.ResponseWriter, v any) {
		w.Header().Set("Content-Type", "application/json")
		_ = json.NewEncoder(w).Encode(v)
	}
	h := http.NewServeMux()
	h.HandleFunc("GET /api/status", func(w http.ResponseWriter, r *http.Request) {
		reply(w, map[string]any{
			"name": "Dev host", "platform": "windows", "deviceType": "desktop", "screenRecording": true,
			"accessibility": true, "codecs": []string{"H264"}, "connections": 0, "sessions": []any{},
			"displays": []any{map[string]any{
				"id": "d1", "name": "d1", "width": 1280, "height": 720, "pixelWidth": 1280, "pixelHeight": 720,
				"refreshRate": 60, "primary": true, "isVirtual": false,
			}},
		})
	})
	var engineIn io.Writer
	var engineOut *bufio.Reader
	var key, detourLine string
	exchange := func(offer string) (string, error) {
		for _, line := range strings.Split(offer, "\n") {
			if strings.HasPrefix(line, "a=candidate") || strings.HasPrefix(line, "a=x-ports") {
				log.Print("viewer ", strings.TrimSpace(line))
			}
		}
		if _, err := io.WriteString(engineIn, offer+"\x00"); err != nil {
			return "", err
		}
		answer, err := engineOut.ReadString(0)
		answer = strings.TrimSuffix(answer, "\x00")
		if err != nil || answer == "" || strings.Contains(answer, "typ srflx") {
			return answer, err
		}
		if detourLine == "" {
			if detourLine, err = detour(ctx, *relay, key, enginePort(answer)); err != nil {
				log.Print("detour: ", err)
				return answer, nil
			}
		}
		return strings.Replace(answer, "a=end-of-candidates", detourLine+"a=end-of-candidates", 1), nil
	}
	h.HandleFunc("POST /api/sessions/s1/audio", func(w http.ResponseWriter, r *http.Request) {
		var in struct{ SDP string }
		if json.NewDecoder(r.Body).Decode(&in) != nil || engineIn == nil {
			http.Error(w, "bad", 400)
			return
		}
		sdp, err := exchange(in.SDP)
		if err != nil || sdp == "" {
			http.Error(w, "engine", 400)
			return
		}
		reply(w, map[string]string{"sdp": sdp})
	})
	h.HandleFunc("POST /api/offer", func(w http.ResponseWriter, r *http.Request) {
		var in struct{ SDP string }
		if json.NewDecoder(r.Body).Decode(&in) != nil {
			http.Error(w, "bad", 400)
			return
		}
		cmd := exec.Command(*engine, *stunIP, *stunPort, *stunAlt, *hostIP, *video, "60")
		cmd.Stderr = os.Stderr
		cmd.Env = append(os.Environ(), "TR_FILES="+filesPort)
		stdin, inErr := cmd.StdinPipe()
		stdout, outErr := cmd.StdoutPipe()
		if inErr != nil || outErr != nil || cmd.Start() != nil {
			http.Error(w, "engine", 500)
			return
		}
		engineIn, engineOut, detourLine = stdin, bufio.NewReader(stdout), ""
		sdp, err := exchange(in.SDP)
		if err != nil || sdp == "" {
			http.Error(w, "engine", 500)
			return
		}
		go func() { log.Print("engine exit: ", cmd.Wait()) }()
		reply(w, map[string]any{"sessionID": "s1", "sdp": sdp, "iceRestart": true, "files": true})
	})
	h.HandleFunc("POST /api/files/upload", receiveFile)
	h.HandleFunc("GET /api/files/download", sendFile)
	h.HandleFunc("/api/", func(w http.ResponseWriter, r *http.Request) { reply(w, map[string]any{}) })
	go func() {
		_ = http.Serve(l, http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			c, err := r.Cookie("tr_direct")
			if err != nil || c.Value != token {
				http.Error(w, "unauthorized", http.StatusUnauthorized)
				return
			}
			if !strings.HasSuffix(r.URL.Path, "/stats") {
				log.Print(r.Method, " ", r.URL.Path)
			}
			h.ServeHTTP(w, r)
		}))
	}()

	say(map[string]string{"type": "hello", "name": "Dev host"})
	for {
		kind, b, err := ws.Read(ctx)
		if err != nil {
			log.Fatal(err)
		}
		if kind == websocket.MessageBinary {
			if err := m.Handle(b); err != nil {
				log.Fatal(err)
			}
			continue
		}
		var msg struct{ Type, Code, Key string }
		_ = json.Unmarshal(b, &msg)
		switch msg.Type {
		case "ping":
			say(map[string]string{"type": "pong"})
		case "code":
			key = msg.Key
			log.Print("CODE ", msg.Code)
		case "request":
			say(map[string]string{"type": "allow", "token": token})
		case "end":
			log.Print("ended")
			return
		}
	}
}
