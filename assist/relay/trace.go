package main

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"net/http"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"sync"
	"time"
)

// A session that stays on the relay leaves no trace here of what the two sides send each other.
// The viewer's page keeps notes of it, and hands them over only while the owner asks for them: a
// file "on" in the trace folder (deploy.sh trace on) turns that on for the one session running then.

const (
	traceLifetime = 30 * time.Minute
	traceKeep     = 24 * time.Hour
	traceMaxFile  = 1 << 20
	traceMaxPost  = 64 << 10
)

type traceStore struct {
	dir    string // Empty: the feature is off.
	limit  *limiter
	agent  *agent    // Being traced. Used by sweepTrace only; its traceUntil is guarded by hub.mu.
	seen   time.Time // Modification time of the switch that was acted on.
	pruned time.Time
	mu     sync.Mutex // Guards the log file. Never taken while holding hub.mu.
}

func newTraceStore(dir string) *traceStore {
	if dir != "" {
		if err := os.MkdirAll(dir, 0o700); err != nil {
			dir = ""
		}
	}
	return &traceStore{dir: dir, limit: newLimiter(20, time.Minute)}
}

func (t *traceStore) path(name string) string { return filepath.Join(t.dir, name) }

// sweepTrace follows the switch: on for 30 minutes or until the session ends, then the file goes.
func (s *server) sweepTrace() {
	t := s.trace
	if t.dir == "" {
		return
	}
	now := s.hub.clock()
	if now.Sub(t.pruned) >= time.Minute {
		t.pruned = now
		_ = t.append(now, nil)
	}
	st, err := os.Lstat(t.path("on"))
	if err != nil && t.agent == nil {
		return
	}
	fresh := err == nil && !st.ModTime().Equal(t.seen)
	var wanted string
	if fresh {
		b, _ := os.ReadFile(t.path("on"))
		wanted = strings.TrimSpace(string(b))
	}
	status := ""
	s.hub.mu.Lock()
	if t.agent != nil && (err != nil || fresh || t.agent.state == stateEnded || now.After(t.agent.traceUntil)) {
		t.agent.traceUntil = time.Time{}
		t.agent, status = nil, "off"
	}
	if fresh {
		var found []*agent
		for _, a := range s.hub.agents {
			if a.state == stateActive && (wanted == "" || a.name == wanted) {
				found = append(found, a)
			}
		}
		if len(found) == 1 {
			t.agent = found[0]
			t.agent.traceUntil = now.Add(traceLifetime)
			status = "on: " + t.agent.name
		} else {
			status = fmt.Sprintf("not turned on: %d sessions match", len(found))
		}
	}
	s.hub.mu.Unlock()
	if err == nil {
		t.seen = st.ModTime()
	}
	if t.agent == nil {
		t.seen = time.Time{}
		_ = os.Remove(t.path("on"))
	}
	if status != "" {
		_ = os.WriteFile(t.path("status"), []byte(status+"\n"), 0o600)
	}
}

// What a page may say. Anything else in a request is dropped here.
type traceEntry struct {
	Time   int64       `json:"time"` // The viewer's clock, in ms.
	Load   int         `json:"load"`
	Round  int         `json:"round"`
	Kind   string      `json:"kind"`
	Net    string      `json:"net,omitempty"`
	Mine   []string    `json:"mine,omitempty"`
	Theirs []string    `json:"theirs,omitempty"`
	Pairs  []tracePair `json:"pairs,omitempty"`
	Check  string      `json:"check,omitempty"`
	Result string      `json:"result"`
	Error  string      `json:"error,omitempty"`
}

type tracePair struct {
	Local             string `json:"local"`
	Remote            string `json:"remote"`
	State             string `json:"state"`
	Used              bool   `json:"used,omitempty"`
	RequestsSent      uint32 `json:"requestsSent"`
	ResponsesReceived uint32 `json:"responsesReceived"`
	RequestsReceived  uint32 `json:"requestsReceived"`
	ResponsesSent     uint32 `json:"responsesSent"`
}

type traceLine struct {
	At      time.Time `json:"at"`
	Name    string    `json:"name"`
	Session string    `json:"session"`
	traceEntry
}

var (
	traceWord = regexp.MustCompile(`^[A-Za-z][A-Za-z-]{0,39}$`)
	// "srflx 203.0.113.7:50000"; a private address is "lan", one the browser hides is empty.
	traceEnd = regexp.MustCompile(`^(host|srflx|prflx|relay)( (lan|[0-9.]{7,15}|\[[0-9A-Fa-f:.]{2,45}\])?:[0-9]{1,5})?$`)
)

func (e *traceEntry) clean() {
	for _, word := range []*string{&e.Kind, &e.Net, &e.Check, &e.Result, &e.Error} {
		if !traceWord.MatchString(*word) {
			*word = ""
		}
	}
	ends := func(in []string) (out []string) {
		for _, v := range in {
			if traceEnd.MatchString(v) && len(out) < 12 {
				out = append(out, v)
			}
		}
		return
	}
	e.Mine, e.Theirs = ends(e.Mine), ends(e.Theirs)
	pairs := e.Pairs
	e.Pairs = nil
	for _, p := range pairs {
		if traceEnd.MatchString(p.Local) && traceEnd.MatchString(p.Remote) && traceWord.MatchString(p.State) && len(e.Pairs) < 12 {
			e.Pairs = append(e.Pairs, p)
		}
	}
}

func (s *server) serveTrace(w http.ResponseWriter, r *http.Request) {
	s.hub.mu.Lock()
	v := s.viewerLocked(r)
	var name, id string
	now := s.hub.now()
	if v != nil && v.agent != nil && v.agent.state == stateActive && now.Before(v.agent.traceUntil) {
		name, id = v.agent.name, v.agent.traceID
	}
	s.hub.mu.Unlock()
	switch {
	case v == nil:
		fail(w, http.StatusUnauthorized, "login")
		return
	case id == "":
		fail(w, http.StatusForbidden, "off")
		return
	case !s.trace.limit.allow(id):
		fail(w, http.StatusTooManyRequests, "limited")
		return
	}
	var body struct {
		ID      string       `json:"id"`
		Records []traceEntry `json:"records"`
	}
	if err := json.NewDecoder(http.MaxBytesReader(w, r.Body, traceMaxPost)).Decode(&body); err != nil {
		var tooLarge *http.MaxBytesError
		if errors.As(err, &tooLarge) {
			fail(w, http.StatusRequestEntityTooLarge, "size")
		} else {
			fail(w, http.StatusBadRequest, "request")
		}
		return
	}
	if body.ID != id { // Notes of a session that is over.
		fail(w, http.StatusForbidden, "session")
		return
	}
	if len(body.Records) == 0 || len(body.Records) > 20 {
		fail(w, http.StatusBadRequest, "request")
		return
	}
	var lines []byte
	for _, e := range body.Records {
		e.clean()
		line, _ := json.Marshal(traceLine{now.UTC(), name, id[:8], e})
		lines = append(append(lines, line...), '\n')
	}
	if err := s.trace.append(now, lines); err != nil {
		fail(w, http.StatusInternalServerError, "write")
		return
	}
	writeJSON(w, http.StatusOK, struct{}{})
}

// append adds lines to the log and drops the oldest ones that are too old or too many.
func (t *traceStore) append(now time.Time, lines []byte) error {
	t.mu.Lock()
	defer t.mu.Unlock()
	file := t.path("log")
	old, err := os.ReadFile(file)
	if err != nil && !os.IsNotExist(err) {
		return err
	}
	kept := append(old, lines...)
	for len(kept) > 0 {
		line, rest, _ := bytes.Cut(kept, []byte("\n"))
		var first struct {
			At time.Time `json:"at"`
		}
		if len(kept) <= traceMaxFile && json.Unmarshal(line, &first) == nil && now.Sub(first.At) < traceKeep {
			break
		}
		kept = rest
	}
	switch {
	case len(lines) == 0 && len(kept) == len(old):
		return nil
	case len(kept) == 0:
		return os.Remove(file)
	}
	if err := os.WriteFile(file+".new", kept, 0o600); err != nil {
		return err
	}
	return os.Rename(file+".new", file)
}
