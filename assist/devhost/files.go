package main

import (
	"bufio"
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"io"
	"log"
	"net"
	"net/http"
	"net/url"
	"strconv"
	"strings"
	"sync"

	"github.com/Michael8021/tailremote/assist/internal/tunnel"
)

// serveFiles is what windows/assist/AssistFiles.cpp does: the engine passes on the messages of the
// "files" channel, here over a loopback connection, each with its length in front.
func serveFiles(l listener, token string) string {
	in, err := net.Listen("tcp4", "127.0.0.1:0")
	if err != nil {
		log.Fatal(err)
	}
	go func() {
		for {
			c, err := in.Accept()
			if err != nil {
				return
			}
			go serveChannel(c, l, token)
		}
	}()
	_, port, _ := net.SplitHostPort(in.Addr().String())
	return port
}

func serveChannel(c net.Conn, l listener, token string) {
	var mu sync.Mutex
	m := tunnel.New(func(b []byte) error {
		mu.Lock()
		defer mu.Unlock()
		_, err := c.Write(append(binary.BigEndian.AppendUint32(nil, uint32(len(b))), b...))
		return err
	})
	defer m.Close()
	m.Accept = func(s net.Conn, asked []byte) {
		head, ok := requestHead(asked, token)
		if !ok {
			log.Print("files: refused ", string(asked))
			_ = s.Close()
			return
		}
		l.conns <- &prefixed{s, io.MultiReader(strings.NewReader(head), s)}
	}
	r := bufio.NewReaderSize(c, 1<<20)
	for {
		var size [4]byte
		if _, err := io.ReadFull(r, size[:]); err != nil {
			return
		}
		b := make([]byte, binary.BigEndian.Uint32(size[:]))
		if _, err := io.ReadFull(r, b); err != nil {
			return
		}
		if err := m.Handle(b); err != nil {
			log.Print("files: ", err)
			return
		}
	}
}

type prefixed struct {
	net.Conn
	r io.Reader
}

func (p *prefixed) Read(b []byte) (int, error) { return p.r.Read(b) }

func requestHead(asked []byte, token string) (string, bool) {
	var in map[string]string
	if json.Unmarshal(asked, &in) != nil {
		return "", false
	}
	log.Print("direct file request ", string(asked))
	common := " HTTP/1.1\r\nHost: assist-host\r\nCookie: tr_direct=" + token + "\r\nConnection: close\r\n"
	if in["download"] != "" {
		return "GET /api/files/download?token=" + url.QueryEscape(in["download"]) + common + "\r\n", true
	}
	head := "POST /api/files/upload" + common + "Origin: http://assist-host\r\n"
	for name, value := range in {
		if name == "length" {
			name = "Content-Length"
		}
		head += name + ": " + value + "\r\n"
	}
	return head + "\r\n", true
}

func receiveFile(w http.ResponseWriter, r *http.Request) {
	sum := sha256.New()
	n, err := io.Copy(sum, r.Body)
	if err != nil {
		log.Printf("upload cut off after %d bytes", n)
		http.Error(w, "cut off", http.StatusInternalServerError)
		return
	}
	name, _ := url.QueryUnescape(r.Header.Get("X-Filename"))
	w.Header().Set("Content-Type", "application/json")
	_ = json.NewEncoder(w).Encode(map[string]any{"name": name, "path": name, "size": n, "sha256": hex.EncodeToString(sum.Sum(nil))})
}

// The token says how many bytes; each is its position modulo 251.
func sendFile(w http.ResponseWriter, r *http.Request) {
	size, err := strconv.Atoi(r.URL.Query().Get("token"))
	if err != nil {
		http.Error(w, `{"error":"File is no longer available."}`, http.StatusNotFound)
		return
	}
	block := make([]byte, 251*256)
	for i := range block {
		block[i] = byte(i % 251)
	}
	w.Header().Set("Content-Disposition", "attachment")
	w.Header().Set("Content-Length", strconv.Itoa(size))
	for size > 0 {
		n := min(size, len(block))
		if _, err := w.Write(block[:n]); err != nil {
			return
		}
		size -= n
	}
}
