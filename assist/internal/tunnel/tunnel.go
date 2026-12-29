// Package tunnel carries TCP-like streams over one message connection.
package tunnel

import (
	"context"
	"encoding/binary"
	"errors"
	"io"
	"net"
	"os"
	"sync"
	"time"
)

// Tunnel frames: type(1) stream(4, big endian) payload.
// The same framing is implemented for Windows in windows/assist/AssistTunnel.cpp.
const (
	frameOpen   = 1
	frameData   = 2
	frameClose  = 3
	frameCredit = 4

	FrameHeader  = 5
	MaxFrameData = 32 << 10
	streamWindow = 1 << 20
	MaxStreams   = 16
)

var ErrClosed = errors.New("tunnel closed")

type Mux struct {
	send   func([]byte) error
	Accept func(c net.Conn, asked []byte) // Host side only. The relay asks for nothing in particular.

	mu      sync.Mutex
	streams map[uint32]*stream
	nextID  uint32
	closed  bool
}

func New(send func([]byte) error) *Mux {
	return &Mux{send: send, streams: map[uint32]*stream{}}
}

func frame(kind byte, id uint32, payload []byte) []byte {
	b := make([]byte, FrameHeader+len(payload))
	b[0] = kind
	binary.BigEndian.PutUint32(b[1:], id)
	copy(b[FrameHeader:], payload)
	return b
}

func (m *Mux) add(id uint32) (*stream, error) {
	m.mu.Lock()
	defer m.mu.Unlock()
	if m.closed {
		return nil, ErrClosed
	}
	if len(m.streams) >= MaxStreams {
		return nil, errors.New("too many tunnel streams")
	}
	if id == 0 {
		m.nextID++
		id = m.nextID
	}
	s := &stream{m: m, id: id, credit: streamWindow}
	s.cond = sync.NewCond(&s.mu)
	m.streams[id] = s
	return s, nil
}

func (m *Mux) Open(context.Context) (net.Conn, error) {
	s, err := m.add(0)
	if err != nil {
		return nil, err
	}
	if err := m.send(frame(frameOpen, s.id, nil)); err != nil {
		s.finish(err)
		m.remove(s.id)
		return nil, err
	}
	return s, nil
}

func (m *Mux) get(id uint32) *stream {
	m.mu.Lock()
	defer m.mu.Unlock()
	return m.streams[id]
}

func (m *Mux) remove(id uint32) {
	m.mu.Lock()
	defer m.mu.Unlock()
	delete(m.streams, id)
}

// Handle never blocks: the credit window bounds what each stream can buffer.
func (m *Mux) Handle(b []byte) error {
	if len(b) < FrameHeader {
		return errors.New("short tunnel frame")
	}
	id := binary.BigEndian.Uint32(b[1:])
	s := m.get(id)
	if b[0] == frameOpen {
		if m.Accept == nil || s != nil || id == 0 {
			return errors.New("unexpected tunnel open")
		}
		s, err := m.add(id)
		if err != nil {
			return err
		}
		go m.Accept(s, append([]byte(nil), b[FrameHeader:]...))
		return nil
	}
	if s == nil {
		return nil // Late frame for a stream that is already gone.
	}
	payload := b[FrameHeader:]
	switch b[0] {
	case frameData:
		s.mu.Lock()
		defer s.mu.Unlock()
		if len(s.buf)+len(payload) > streamWindow {
			return errors.New("tunnel window exceeded")
		}
		s.buf = append(s.buf, payload...)
		s.cond.Broadcast()
	case frameCredit:
		if len(payload) != 4 {
			return errors.New("bad credit frame")
		}
		s.mu.Lock()
		defer s.mu.Unlock()
		s.credit += int(binary.BigEndian.Uint32(payload))
		if s.credit > streamWindow {
			return errors.New("bad tunnel credit")
		}
		s.cond.Broadcast()
	case frameClose:
		m.remove(s.id)
		s.finish(io.EOF)
	default:
		return errors.New("unknown tunnel frame")
	}
	return nil
}

func (m *Mux) Close() {
	m.mu.Lock()
	m.closed = true
	streams := m.streams
	m.streams = map[uint32]*stream{}
	m.mu.Unlock()
	for _, s := range streams {
		s.finish(ErrClosed)
	}
}

type stream struct {
	m  *Mux
	id uint32

	mu       sync.Mutex
	cond     *sync.Cond
	buf      []byte
	consumed int
	credit   int
	err      error
	rd, wd   deadline
}

type deadline struct {
	timer   *time.Timer
	expired bool
}

func (s *stream) finish(err error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.err == nil {
		s.err = err
	}
	s.cond.Broadcast()
}

func (s *stream) Read(p []byte) (int, error) {
	if len(p) == 0 {
		return 0, nil
	}
	s.mu.Lock()
	for len(s.buf) == 0 && s.err == nil && !s.rd.expired {
		s.cond.Wait()
	}
	if len(s.buf) == 0 {
		defer s.mu.Unlock()
		if s.err != nil {
			return 0, s.err
		}
		return 0, os.ErrDeadlineExceeded
	}
	n := copy(p, s.buf)
	s.buf = s.buf[n:]
	if len(s.buf) == 0 {
		s.buf = nil
	}
	s.consumed += n
	grant := 0
	if s.consumed >= streamWindow/4 && s.err == nil {
		grant, s.consumed = s.consumed, 0
	}
	s.mu.Unlock()
	if grant > 0 {
		_ = s.m.send(frame(frameCredit, s.id, binary.BigEndian.AppendUint32(nil, uint32(grant))))
	}
	return n, nil
}

func (s *stream) Write(p []byte) (int, error) {
	total := 0
	for len(p) > 0 {
		s.mu.Lock()
		for s.credit == 0 && s.err == nil && !s.wd.expired {
			s.cond.Wait()
		}
		if s.err != nil || s.wd.expired {
			err := s.err
			s.mu.Unlock()
			if err == nil {
				return total, os.ErrDeadlineExceeded
			}
			if err == io.EOF {
				err = io.ErrClosedPipe
			}
			return total, err
		}
		n := min(len(p), s.credit, MaxFrameData)
		s.credit -= n
		s.mu.Unlock()
		if err := s.m.send(frame(frameData, s.id, p[:n])); err != nil {
			return total, err
		}
		total += n
		p = p[n:]
	}
	return total, nil
}

func (s *stream) Close() error {
	s.mu.Lock()
	already := s.err != nil
	if !already {
		s.err = net.ErrClosed
	}
	s.cond.Broadcast()
	s.mu.Unlock()
	s.m.remove(s.id)
	if !already {
		return s.m.send(frame(frameClose, s.id, nil))
	}
	return nil
}

type tunnelAddr struct{}

func (tunnelAddr) Network() string { return "tunnel" }
func (tunnelAddr) String() string  { return "assist-host" }

func (s *stream) LocalAddr() net.Addr  { return tunnelAddr{} }
func (s *stream) RemoteAddr() net.Addr { return tunnelAddr{} }

func (s *stream) set(d *deadline, t time.Time) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if d.timer != nil {
		d.timer.Stop()
		d.timer = nil
	}
	d.expired = false
	if t.IsZero() {
		return
	}
	var timer *time.Timer
	timer = time.AfterFunc(time.Until(t), func() {
		s.mu.Lock()
		defer s.mu.Unlock()
		if d.timer == timer {
			d.expired = true
			s.cond.Broadcast()
		}
	})
	d.timer = timer
}

func (s *stream) SetReadDeadline(t time.Time) error  { s.set(&s.rd, t); return nil }
func (s *stream) SetWriteDeadline(t time.Time) error { s.set(&s.wd, t); return nil }
func (s *stream) SetDeadline(t time.Time) error {
	s.set(&s.rd, t)
	s.set(&s.wd, t)
	return nil
}
