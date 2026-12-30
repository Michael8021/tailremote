package main

import (
	"encoding/json"
	"fmt"
	"net/url"
	"os"
	"runtime"
	"strings"
	"testing"
	"time"
)

func (f *fixture) traceSwitch(name string) {
	f.t.Helper()
	if err := os.WriteFile(f.s.trace.path("on"), []byte(name+"\n"), 0o600); err != nil {
		f.t.Fatal(err)
	}
	f.s.sweepTrace()
}

func (f *fixture) at(d time.Duration) {
	base := time.Now()
	f.s.hub.mu.Lock()
	f.s.hub.now = func() time.Time { return base.Add(d) }
	f.s.hub.mu.Unlock()
}

func (f *fixture) traceID(c *client) string {
	f.t.Helper()
	_, body, _ := c.do("GET", "/", nil, "")
	_, rest, _ := strings.Cut(body, `"trace":"`)
	id, _, _ := strings.Cut(rest, `"`)
	if len(id) < 32 {
		f.t.Fatal("no trace id in the page: ", body)
	}
	return id
}

func traced(c *client) bool {
	_, body, _ := c.do("GET", "/assist/state", nil, "")
	return strings.Contains(body, `"trace":true`)
}

func note(id string) map[string]any {
	return map[string]any{"id": id, "records": []any{map[string]any{
		"time": 1, "load": 1, "round": 2, "kind": "search", "result": "relay", "check": "same",
		"mine": []string{"srflx 203.0.113.7:50000"}, "theirs": []string{"srflx 198.51.100.9:6000", "<script>"},
		"pairs": []any{map[string]any{"local": "host", "remote": "prflx :6001", "state": "in-progress", "requestsReceived": 3, "ufrag": "secret"}},
		"sdp":   "secret", "at": "2001-01-01T00:00:00Z", "error": "a cookie=secret",
	}}}
}

func (f *fixture) traceLog() string {
	b, _ := os.ReadFile(f.s.trace.path("log"))
	return string(b)
}

func TestTraceOnlyWhenAsked(t *testing.T) {
	f := newFixture(t)
	c, h, _ := f.active()
	id := f.traceID(c)
	refused := func(what string, want int, who *client, body any) {
		t.Helper()
		if code, out := who.post("/assist/trace", body); code != want {
			t.Fatalf("%s: %d %s", what, code, out)
		}
	}
	refused("switched off", 403, c, note(id))
	if traced(c) {
		t.Fatal("asked for notes without the switch")
	}
	f.traceSwitch("")
	if !traced(c) {
		t.Fatal("the switch does nothing")
	}
	stranger := f.client()
	refused("not signed in", 401, stranger, note(id))
	stranger.login()
	refused("no session", 403, stranger, note(id))
	refused("another session's notes", 403, c, note(id[1:]+"x"))
	refused("nothing in it", 400, c, map[string]any{"id": id})
	refused("too large", 413, c, map[string]any{"id": id, "filler": strings.Repeat("x", traceMaxPost)})
	b, _ := json.Marshal(note(id))
	for _, origin := range []string{"", "https://evil.example"} {
		if code, _, _ := c.do("POST", "/assist/trace", strings.NewReader(string(b)), origin); code != 403 {
			t.Fatalf("origin %q: %d", origin, code)
		}
	}
	if f.traceLog() != "" {
		t.Fatal("refused notes were written")
	}
	refused("notes", 200, c, note(id))
	line := f.traceLog()
	for _, bad := range []string{"secret", "script", "2001-01-01", id, "sdp", "ufrag"} {
		if strings.Contains(line, bad) {
			t.Fatalf("%q was written: %s", bad, line)
		}
	}
	for _, good := range []string{`"remote":"prflx :6001"`, `"requestsReceived":3`, `"mine":["srflx 203.0.113.7:50000"]`, `"theirs":["srflx 198.51.100.9:6000"]`} {
		if !strings.Contains(line, good) {
			t.Fatalf("%s is missing: %s", good, line)
		}
	}
	if st, _ := os.Stat(f.s.trace.path("log")); runtime.GOOS != "windows" && st.Mode().Perm() != 0o600 {
		t.Fatal("others can read the notes: ", st.Mode())
	}
	f.s.trace.limit = newLimiter(1, time.Minute)
	refused("first", 200, c, note(id))
	refused("too often", 429, c, note(id))

	// The end of the session turns it off for good.
	h.say(message{Type: "end"})
	eventually(t, "end", func() bool { return c.state()["state"] == "ready" })
	f.s.sweepTrace()
	if _, err := os.Stat(f.s.trace.path("on")); !os.IsNotExist(err) {
		t.Fatal("the switch is still there")
	}
	next, _, _ := f.active()
	f.s.sweepTrace()
	if traced(next) {
		t.Fatal("the next session is traced as well")
	}
	if f.traceID(next) == id {
		t.Fatal("two sessions share an id")
	}
}

func TestTraceSwitch(t *testing.T) {
	f := newFixture(t)
	status := func() string { b, _ := os.ReadFile(f.s.trace.path("status")); return strings.TrimSpace(string(b)) }
	gone := func() bool { _, err := os.Stat(f.s.trace.path("on")); return os.IsNotExist(err) }
	f.traceSwitch("")
	if status() != "not turned on: 0 sessions match" || !gone() {
		t.Fatal("without a session: ", status())
	}
	a, _, _ := f.active()
	b, _, _ := f.active()
	f.traceSwitch("")
	if traced(a) || traced(b) || !gone() || status() != "not turned on: 2 sessions match" {
		t.Fatal("two sessions and no name: ", status())
	}
	f.s.hub.mu.Lock()
	for _, v := range f.s.hub.agents {
		if v.viewer == f.s.viewerOf(a) {
			v.name = "书房 PC"
		}
	}
	f.s.hub.mu.Unlock()
	f.traceSwitch("书房 PC")
	if !traced(a) || traced(b) || status() != "on: 书房 PC" {
		t.Fatal("by name: ", status())
	}
	f.at(traceLifetime - time.Minute)
	f.s.sweepTrace()
	if !traced(a) {
		t.Fatal("off too early")
	}
	f.at(traceLifetime + time.Minute)
	if traced(a) {
		t.Fatal("still on after 30 minutes")
	}
	f.s.sweepTrace()
	if !gone() || status() != "off" {
		t.Fatal("the switch outlived its time: ", status())
	}
	f.traceSwitch("书房 PC")
	if !traced(a) {
		t.Fatal("cannot be turned on again")
	}
	_ = os.Remove(f.s.trace.path("on"))
	f.s.sweepTrace()
	if traced(a) {
		t.Fatal("removing the switch does not turn it off")
	}
}

func TestTraceLogStaysSmallAndShort(t *testing.T) {
	store := newTraceStore(t.TempDir())
	now := time.Now()
	line := func(at time.Time, n int) []byte {
		return []byte(fmt.Sprintf("{\"at\":%q,\"n\":%d,\"x\":%q}\n", at.Format(time.RFC3339Nano), n, strings.Repeat("x", 60000)))
	}
	for i := 0; i < 40; i++ {
		if err := store.append(now, line(now.Add(time.Duration(i-40)*time.Minute), i)); err != nil {
			t.Fatal(err)
		}
	}
	b, _ := os.ReadFile(store.path("log"))
	if len(b) > traceMaxFile || len(b) < traceMaxFile-70000 || !strings.Contains(string(b), `"n":39,`) || strings.Contains(string(b), `"n":0,`) {
		t.Fatal("wrong part kept, bytes: ", len(b))
	}
	_ = store.append(now.Add(traceKeep-10*time.Minute), nil)
	b, _ = os.ReadFile(store.path("log"))
	if strings.Count(string(b), "\n") != 9 {
		t.Fatal("lines left after most of a day: ", strings.Count(string(b), "\n"))
	}
	_ = store.append(now.Add(traceKeep), nil)
	if _, err := os.Stat(store.path("log")); !os.IsNotExist(err) {
		t.Fatal("notes outlived a day")
	}
}

func (s *server) viewerOf(c *client) *viewer {
	for _, k := range c.c.Jar.Cookies(mustURL(c.f.url)) {
		if v := s.viewers[hashKey(k.Value)]; v != nil {
			return v
		}
	}
	return nil
}

func mustURL(raw string) *url.URL {
	u, err := url.Parse(raw)
	if err != nil {
		panic(err)
	}
	return u
}
