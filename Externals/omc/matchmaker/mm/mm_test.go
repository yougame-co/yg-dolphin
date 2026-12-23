package mm

import (
	"bytes"
	"context"
	"crypto/ed25519"
	"crypto/rand"
	"crypto/sha256"
	"encoding/base64"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"reflect"
	"strings"
	"testing"
	"time"

	"github.com/coder/websocket"
	"github.com/yougame-co/omc/matchmaker/omcfmt"
)

// ---- rules 1-4, no server ----

func sk(pool string, wait time.Duration, rating float64, m *Mode, attrs map[string]any) *Seeker {
	return &Seeker{Pool: pool, Since: time.Unix(1000, 0).Add(-wait), Seats: 1, Mode: m, Rating: rating, Attrs: attrs}
}

func f(v float64) *float64 { return &v }

func TestRules(t *testing.T) {
	now := time.Unix(1000, 0)
	pref := &Mode{ID: "1v1", Players: 2, Matching: Matching{Prefer: []string{"side"},
		Attributes: map[string]Attr{"side": {Match: "same", Strength: "prefer"}}}}
	// rule 1 and 3: a lone pair whose preference does not hold is offered at once
	a, b := sk("p", 0, 1500, pref, map[string]any{"side": "red"}), sk("p", 0, 1500, pref, map[string]any{"side": "blue"})
	if len(Form([]*Seeker{a, b}, now)) != 1 {
		t.Fatal("rule 1/3: lone pair not offered")
	}
	// rule 3: the longest waiter gets its preferred partner
	c := sk("p", 0, 1500, pref, map[string]any{"side": "red"})
	a.Since = now.Add(-time.Minute)
	g := Form([]*Seeker{b, c, a}, now)
	if len(g) != 1 || g[0][0] != a || g[0][1] != c {
		t.Fatal("rule 3: preference did not rank")
	}
	// rule 2: the stricter side's maxGap holds, and a require on either side
	loose := &Mode{ID: "1v1", Players: 2, Matching: Matching{MaxGap: f(1000)}}
	strict := &Mode{ID: "1v1", Players: 2, Matching: Matching{MaxGap: f(100)}}
	if len(Form([]*Seeker{sk("p", time.Minute, 1500, loose, nil), sk("p", 0, 1800, strict, nil)}, now)) != 0 ||
		len(Form([]*Seeker{sk("p", time.Minute, 1500, strict, nil), sk("p", 0, 1800, loose, nil)}, now)) != 0 {
		t.Fatal("rule 2: maxGap of one side ignored")
	}
	req := &Mode{ID: "1v1", Players: 2, Matching: Matching{Attributes: map[string]Attr{"bloc": {Match: "overlap", Strength: "require"}}}}
	if len(Form([]*Seeker{sk("p", 0, 1500, req, map[string]any{"bloc": []any{"x"}}), sk("p", 0, 1500, loose, map[string]any{"bloc": []any{"y"}})}, now)) != 0 {
		t.Fatal("rule 2: require ignored")
	}
	// private channel: the two who chose each other pair whatever their ratings or limits
	pa, pb := sk("p", 0, 1500, strict, nil), sk("p", 0, 2500, req, map[string]any{"bloc": []any{"y"}})
	pa.Private, pb.Private = true, true
	if len(Form([]*Seeker{pa, pb}, now)) != 1 {
		t.Fatal("private pair not formed")
	}
	// rule 4: two pools never meet
	if len(Form([]*Seeker{sk("p", 0, 1500, loose, nil), sk("q", 0, 1500, loose, nil)}, now)) != 0 {
		t.Fatal("rule 4")
	}
}

// ---- the server over HTTP and WebSocket ----

type comp struct {
	t       *testing.T
	player  ed25519.PrivateKey
	session ed25519.PrivateKey
	queue   string
	socket  string
	c       *websocket.Conn
	msgs    chan map[string]any
}

func newServer(t *testing.T, more ...func(*Config)) (*Server, *httptest.Server) {
	_, k, _ := ed25519.GenerateKey(rand.Reader)
	var s *Server
	ts := httptest.NewTLSServer(http.HandlerFunc(func(w http.ResponseWriter, q *http.Request) { s.Handler().ServeHTTP(w, q) }))
	c := Config{URL: ts.URL, Name: "127.0.0.1", Key: k}
	for _, f := range more {
		f(&c)
	}
	s = New(c)
	go s.Run(t.Context())
	t.Cleanup(ts.Close)
	return s, ts
}

func signedPost(t *testing.T, ts *httptest.Server, body []byte, k ed25519.PrivateKey, at time.Time) (int, map[string]any) {
	url := ts.URL + "/queue"
	q, _ := http.NewRequest("POST", url, bytes.NewReader(body))
	NewAuth(k, url, uint64(at.Unix()), body).Set(q.Header)
	r, err := ts.Client().Do(q)
	if err != nil {
		t.Fatal(err)
	}
	defer r.Body.Close()
	var j map[string]any
	json.NewDecoder(r.Body).Decode(&j)
	return r.StatusCode, j
}

func queueBody(player, session ed25519.PrivateKey, signFor ed25519.PrivateKey) []byte {
	na := uint64(time.Now().Unix() + 3600)
	spub := signFor.Public().(ed25519.PublicKey)
	seat := append(append([]byte(player.Public().(ed25519.PublicKey)), binary.BigEndian.AppendUint64(nil, na)...),
		omcfmt.Sign(player, "omc deleg1", omcfmt.Delegation("toy", spub, 0, na))...)
	id := omcfmt.Put(omcfmt.Put(omcfmt.Put(nil, 1, spub), 2, make([]byte, 16)), 3, seat)
	b, _ := json.Marshal(map[string]any{"pool": map[string]any{"profile": "toy", "fingerprint": strings.Repeat("ab", 32), "mode": "1v1"},
		"computers": []map[string]any{{"identity": id}}})
	return b
}

func join(t *testing.T, ts *httptest.Server) *comp {
	c := &comp{t: t, msgs: make(chan map[string]any, 32)}
	_, c.player, _ = ed25519.GenerateKey(rand.Reader)
	_, c.session, _ = ed25519.GenerateKey(rand.Reader)
	code, j := signedPost(t, ts, queueBody(c.player, c.session, c.session), c.session, time.Now())
	if code != 200 {
		t.Fatal(code, j)
	}
	c.queue, c.socket = j["queue"].(string), j["socket"].(string)
	ws, _, err := websocket.Dial(t.Context(), c.socket, &websocket.DialOptions{HTTPClient: ts.Client()})
	if err != nil {
		t.Fatal(err)
	}
	c.c = ws
	a := NewAuth(c.session, c.socket, uint64(time.Now().Unix()), nil)
	c.send(map[string]any{"type": "auth", "key": a.Key, "time": a.Time, "nonce": a.Nonce, "sig": a.Sig})
	go func() {
		for {
			_, b, err := ws.Read(context.Background())
			if err != nil {
				close(c.msgs)
				return
			}
			var m map[string]any
			json.Unmarshal(b, &m)
			c.msgs <- m
		}
	}()
	return c
}

func (c *comp) send(m map[string]any) {
	b, _ := json.Marshal(m)
	c.c.Write(context.Background(), websocket.MessageText, b)
}

func (c *comp) next(typ string) map[string]any {
	c.t.Helper()
	for {
		select {
		case m, ok := <-c.msgs:
			if !ok {
				c.t.Fatalf("socket closed waiting for %s", typ)
			}
			if m["type"] == typ {
				return m
			}
		case <-time.After(7 * time.Second):
			c.t.Fatalf("no %s", typ)
		}
	}
}

func TestSignallingRequiresTLS(t *testing.T) {
	s, ts := newServer(t, func(c *Config) {
		c.Aliases = []string{"http://insecure.example"}
		c.ProbeAddr = "127.0.0.1:7401"
	})
	for _, path := range []string{"/queue", "/socket/reconnect"} {
		for _, base := range []string{"http://mm.example", "https://insecure.example"} {
			q := httptest.NewRequest("POST", base+path, nil)
			q.Header.Set("X-Forwarded-Proto", "https")
			w := httptest.NewRecorder()
			s.Handler().ServeHTTP(w, q)
			if w.Code != http.StatusForbidden || !strings.Contains(w.Body.String(), "HTTPS and WSS") {
				t.Fatalf("insecure signalling allowed at %s%s: %d", base, path, w.Code)
			}
		}
	}
	c := join(t, ts)
	defer c.c.CloseNow()
	if !strings.HasPrefix(c.socket, "wss://") {
		t.Fatal("expected a secure socket")
	}
}

func TestSignatures(t *testing.T) {
	_, ts := newServer(t)
	_, p, _ := ed25519.GenerateKey(rand.Reader)
	_, s, _ := ed25519.GenerateKey(rand.Reader)
	_, other, _ := ed25519.GenerateKey(rand.Reader)
	if code, j := signedPost(t, ts, queueBody(p, s, s), s, time.Now().Add(-10*time.Minute)); code != 401 || j["time"] == nil {
		t.Fatal("stale time", code, j)
	}
	if code, _ := signedPost(t, ts, queueBody(p, other, other), s, time.Now()); code != 403 {
		t.Fatal("identity of another session key accepted", code)
	}
	body := queueBody(p, s, s)
	w, _ := http.NewRequest("POST", ts.URL+"/queue", bytes.NewReader(body))
	NewAuth(s, "http://elsewhere/queue", uint64(time.Now().Unix()), body).Set(w.Header)
	if r, _ := ts.Client().Do(w); r.StatusCode != 401 {
		t.Fatal("signed for another URL accepted")
	}
	q, _ := http.NewRequest("POST", ts.URL+"/queue", bytes.NewReader(body))
	NewAuth(s, ts.URL+"/queue", uint64(time.Now().Unix()), body).Set(q.Header)
	r1, _ := ts.Client().Do(q.Clone(context.Background()))
	q.Body = http.NoBody
	q2, _ := http.NewRequest("POST", ts.URL+"/queue", bytes.NewReader(body))
	q2.Header = q.Header
	r2, _ := ts.Client().Do(q2)
	if r1.StatusCode != 200 || r2.StatusCode != 401 {
		t.Fatal("replay", r1.StatusCode, r2.StatusCode)
	}
}

func TestGoOnlyWhenAllAccept(t *testing.T) {
	s, ts := newServer(t)
	a := join(t, ts)
	b := join(t, ts)
	pa, pb := a.next("proposal"), b.next("proposal")
	a.send(map[string]any{"type": "accept", "proposal": pa["proposal"]})
	select {
	case m := <-a.msgs:
		if m["type"] == "go" {
			t.Fatal("go before everyone accepted")
		}
	case <-time.After(300 * time.Millisecond):
	}
	b.send(map[string]any{"type": "accept", "proposal": pb["proposal"]})
	ga, gb := a.next("go"), b.next("go")
	if ga["secret"] != gb["secret"] || ga["ticket"] != gb["ticket"] {
		t.Fatal("go differs")
	}
	var tb []byte
	json.Unmarshal([]byte(`"`+ga["ticket"].(string)+`"`), &tb)
	tk, ok := omcfmt.TicketCheck(tb, s.cfg.Key.Public().(ed25519.PublicKey), uint64(time.Now().Unix()))
	if !ok || len(tk.Seats) != 2 || tk.Matchmaker != "127.0.0.1" {
		t.Fatal("ticket", ok)
	}
	// didnt-start: the sender leaves, the other is back with its waiting time
	b.send(map[string]any{"type": "didnt-start", "proposal": ga["proposal"]})
	if a.next("cancelled")["reason"] != "didnt-start" || a.next("waiting") == nil {
		t.Fatal("not returned")
	}
}

// The relay entry: its key is the one the relay computes from the ticket id and the shared secret.
func TestRelayEntry(t *testing.T) {
	secret := bytes.Repeat([]byte{9}, 32)
	if k := hex.EncodeToString(RelayKey(secret, []byte("0123456789abcdef"))); k != "d8116598dc7fbaaa4ed3f93410d17edef17a21e782b95d1950d3d6fb0a5675f4" {
		t.Fatal(k)
	}
	_, ts := newServer(t, func(c *Config) { c.RelayAddr, c.RelaySecret = "203.0.113.9:7402", secret })
	a, b := join(t, ts), join(t, ts)
	pa, pb := a.next("proposal"), b.next("proposal")
	a.send(map[string]any{"type": "accept", "proposal": pa["proposal"]})
	b.send(map[string]any{"type": "accept", "proposal": pb["proposal"]})
	for _, g := range []map[string]any{a.next("go"), b.next("go")} {
		var id []byte
		json.Unmarshal([]byte(`"`+g["ticket_id"].(string)+`"`), &id)
		var relays []map[string]any
		for _, c := range g["connect"].([]any) {
			if c := c.(map[string]any); c["kind"] == "relay" {
				relays = append(relays, c)
			}
		}
		want := base64.StdEncoding.EncodeToString(RelayKey(secret, id))
		if len(relays) != 1 || relays[0]["address"] != "203.0.113.9:7402" || relays[0]["key"] != want {
			t.Fatal("relay entry", relays)
		}
	}
}

func TestDeclineKeepsWait(t *testing.T) {
	_, ts := newServer(t)
	a := join(t, ts)
	w0 := a.next("waiting")["since"]
	b := join(t, ts)
	pb := b.next("proposal")
	a.next("proposal")
	b.send(map[string]any{"type": "decline", "proposal": pb["proposal"]})
	if b.next("cancelled")["reason"] != "declined" {
		t.Fatal("decliner not removed")
	}
	a.next("cancelled")
	if w := a.next("waiting"); w["since"] != w0 {
		t.Fatal("waiting time lost", w["since"], w0)
	}
	// pause holds a match back, resume lets it happen
	a.send(map[string]any{"type": "pause"})
	a.next("waiting")
	c := join(t, ts)
	select {
	case m := <-c.msgs:
		if m["type"] == "proposal" {
			t.Fatal("proposed while paused")
		}
	case <-time.After(500 * time.Millisecond):
	}
	a.send(map[string]any{"type": "resume"})
	a.next("proposal")
}

func TestAuthTimeNumberOrString(t *testing.T) {
	for _, in := range []string{`{"key":"k","time":1765000000,"nonce":"n","sig":"s"}`, `{"key":"k","time":"1765000000","nonce":"n","sig":"s"}`} {
		var a Auth
		if err := json.Unmarshal([]byte(in), &a); err != nil || a.Time != "1765000000" || a.Key != "k" || a.Sig != "s" {
			t.Fatalf("%s: %+v %v", in, a, err)
		}
	}
}

// privQueue queues one computer in a private channel as host or join, with fingerprint byte fp.
func privQueue(t *testing.T, ts *httptest.Server, channel, role, fp string) (*comp, int, map[string]any) {
	return queueRelease(t, ts, channel, role, fp, "")
}

func queueRelease(t *testing.T, ts *httptest.Server, channel, role, fp, release string) (*comp, int, map[string]any) {
	c := &comp{t: t, msgs: make(chan map[string]any, 32)}
	_, c.player, _ = ed25519.GenerateKey(rand.Reader)
	_, c.session, _ = ed25519.GenerateKey(rand.Reader)
	var b map[string]any
	json.Unmarshal(queueBody(c.player, c.session, c.session), &b)
	b["pool"].(map[string]any)["channel"], b["pool"].(map[string]any)["fingerprint"] = channel, strings.Repeat(fp, 32)
	if release != "" {
		b["pool"].(map[string]any)["engine_release"] = release
	}
	b["private"] = role
	body, _ := json.Marshal(b)
	code, j := signedPost(t, ts, body, c.session, time.Now())
	if code != 200 {
		return nil, code, j
	}
	c.queue, c.socket = j["queue"].(string), j["socket"].(string)
	ws, _, err := websocket.Dial(t.Context(), c.socket, &websocket.DialOptions{HTTPClient: ts.Client()})
	if err != nil {
		t.Fatal(err)
	}
	c.c = ws
	a := NewAuth(c.session, c.socket, uint64(time.Now().Unix()), nil)
	c.send(map[string]any{"type": "auth", "key": a.Key, "time": a.Time, "nonce": a.Nonce, "sig": a.Sig})
	go func() {
		for {
			_, b, err := ws.Read(context.Background())
			if err != nil {
				close(c.msgs)
				return
			}
			var m map[string]any
			json.Unmarshal(b, &m)
			c.msgs <- m
		}
	}()
	return c, code, j
}

func TestEngineAdmission(t *testing.T) {
	for _, tc := range []struct{ a, b string }{{"r1", "r1"}, {"r1", "r2"}, {"", ""}, {"", "r1"}} {
		t.Run(tc.a+"-"+tc.b, func(t *testing.T) {
			_, ts := newServer(t)
			var players []*comp
			for _, release := range []string{tc.a, tc.b} {
				c, code, j := queueRelease(t, ts, "public", "", "ab", release)
				if code != 200 {
					t.Fatal(code, j)
				}
				defer c.c.CloseNow()
				players = append(players, c)
			}
			for _, c := range players {
				if tc.a == tc.b {
					c.next("proposal")
				} else {
					c.next("waiting") // initial socket replay
					if m := c.next("waiting"); m["reason"] != EngineMismatch {
						t.Fatal(m)
					}
				}
			}
		})
	}
	_, ts := newServer(t)
	host, code, j := queueRelease(t, ts, "private:release", "host", "ab", "r1")
	if code != 200 {
		t.Fatal(code, j)
	}
	defer host.c.CloseNow()
	for _, release := range []string{"r2", ""} {
		_, code, j := queueRelease(t, ts, "private:release", "join", "ab", release)
		if code != 409 || j["code"] != "engine_release" || j["error"] != EngineMismatch {
			t.Fatal(code, j)
		}
	}
}

func TestMixedReleaseQueue(t *testing.T) {
	for _, tc := range []struct {
		mode, other string
		seats       int
	}{
		{"2v2", "net-2", 4},
		{"1v1", "made-up", 2},
	} {
		t.Run(tc.mode+"/"+tc.other, func(t *testing.T) {
			now := time.Unix(1000, 0)
			s := &Server{entries: map[string]*entry{}, now: func() time.Time { return now }}
			mode := &Mode{ID: tc.mode, Players: tc.seats}
			add := func(id, release string) *entry {
				e := &entry{id: id, out: make(chan any, 8), Seeker: Seeker{
					Pool: "p", Mode: mode, Seats: 1, Since: now, EngineRelease: release,
				}}
				s.entries[id] = e
				return e
			}
			for i := 1; i < tc.seats; i++ {
				add(strings.Repeat("a", i), "net-1")
			}
			other := add("other", tc.other)
			s.Match()
			now = now.Add(time.Minute)
			s.Match()
			if len(s.entries) != tc.seats {
				t.Fatal("mixed lineup lost players", len(s.entries))
			}
			for _, e := range s.entries {
				if e.state != waiting || len(e.out) != 1 {
					t.Fatal("expected one waiting update", e.id, e.state, len(e.out))
				}
				m := (<-e.out).(map[string]any)
				if m["type"] != "waiting" || m["reason"] != EngineMismatch || m["since"] != time.Unix(1000, 0).UnixMilli() {
					t.Fatal(m)
				}
			}

			// The missing teammate completes the original lineup, even with the outsider still queued.
			last := add("last", "net-1")
			s.Match()
			if last.prop == nil || len(last.prop.members) != tc.seats {
				t.Fatal("same-release lineup did not form")
			}
			for _, e := range last.prop.members {
				if e.EngineRelease != "net-1" || e.state != proposed {
					t.Fatal("wrong proposal", e.id, e.EngineRelease, e.state)
				}
			}
			if s.entries[other.id] != other || other.state != waiting || len(other.out) != 1 {
				t.Fatal("outsider lost its place or did not receive a status update")
			}
			if m := (<-other.out).(map[string]any); m["type"] != "waiting" || m["reason"] != nil {
				t.Fatal("stale mismatch", m)
			}
		})
	}
}

// A private join meets only a host still waiting with that code; anything else is refused at once, and a code
// nobody joins expires.
func TestPrivateCodes(t *testing.T) {
	_, ts := newServer(t, func(c *Config) { c.PrivateLife = 2 * time.Second })
	if _, code, j := privQueue(t, ts, "private:NOPE", "join", "ab"); code != 404 || j["code"] != "unknown_code" {
		t.Fatal("unknown code", code, j)
	}
	if _, code, _ := privQueue(t, ts, "public", "host", "ab"); code != 400 {
		t.Fatal("private role outside a private channel", code)
	}
	h, _, _ := privQueue(t, ts, "private:A1", "host", "ab")
	time.Sleep(300 * time.Millisecond)
	if _, code, j := privQueue(t, ts, "private:A1", "join", "cd"); code != 409 || j["code"] != "other_pool" {
		t.Fatal("other fingerprint", code, j)
	}
	g, code, _ := privQueue(t, ts, "private:A1", "join", "ab")
	if code != 200 {
		t.Fatal("join", code)
	}
	h.next("proposal")
	g.next("proposal")
	// A host nobody joins: cancelled "expired", and the code is gone.
	e, _, _ := privQueue(t, ts, "private:B2", "host", "ab")
	if m := e.next("cancelled"); m["reason"] != "expired" {
		t.Fatal("expiry", m)
	}
	if _, code, j := privQueue(t, ts, "private:B2", "join", "ab"); code != 404 || j["code"] != "unknown_code" {
		t.Fatal("expired code still joinable", code, j)
	}
	// An older omc-client hosts without saying so: a new joiner still meets it, and it never expires.
	o, _, _ := privQueue(t, ts, "private:C3", "", "ab")
	time.Sleep(2500 * time.Millisecond)
	n, code, j := privQueue(t, ts, "private:C3", "join", "ab")
	if code != 200 {
		t.Fatal("new joiner, older host", code, j)
	}
	o.next("proposal")
	n.next("proposal")
}

func TestLineupSeats(t *testing.T) {
	now := time.Unix(1000, 0)
	for _, tc := range []struct {
		name  string
		total int
		seats []int
	}{
		{"1v1", 2, []int{1, 1}},
		{"three", 3, []int{2, 1}},
		{"four", 4, []int{1, 2, 1}},
		{"doubles", 4, []int{2, 2}},
		{"from setup", 0, []int{2, 1}},
		{"full ticket", 8, []int{4, 4}},
	} {
		t.Run(tc.name, func(t *testing.T) {
			mode := DefaultMode(tc.name)
			if tc.total != 0 {
				mode = &Mode{ID: tc.name, Players: tc.total}
			}
			var ws []*Seeker
			var members []*entry
			var want []omcfmt.TicketSeat
			for i, n := range tc.seats {
				e := &entry{pool: [4]string{"toy", strings.Repeat("ab", 32), tc.name},
					Seeker: Seeker{Seats: n, Mode: mode, Since: now}}
				for j := 0; j < n; j++ {
					key := bytes.Repeat([]byte{byte(len(want) + 1)}, 32)
					e.players = append(e.players, key)
					want = append(want, omcfmt.TicketSeat{Machine: byte(i), Seat: byte(j), Team: byte(i), Player: key})
				}
				members = append(members, e)
				ws = append(ws, &e.Seeker)
			}
			if len(Form(ws[:len(ws)-1], now)) != 0 {
				t.Fatal("started short")
			}
			groups := Form(ws, now)
			if len(groups) != 1 || len(groups[0]) != len(ws) {
				t.Fatal("missing seats")
			}
			for i, seeker := range groups[0] {
				if seeker != ws[i] {
					t.Fatal("seat order changed")
				}
			}
			key := ed25519.NewKeyFromSeed(make([]byte, ed25519.SeedSize))
			s := New(Config{Name: "test", Key: key})
			s.now = func() time.Time { return now }
			s.start(&proposal{members: members})
			wire := members[0].game.gos[0]["ticket"].([]byte)
			ticket, ok := omcfmt.TicketCheck(wire, key.Public().(ed25519.PublicKey), uint64(now.Unix()))
			if !ok || !reflect.DeepEqual(ticket.Seats, want) {
				t.Fatal("ticket lost or reordered seats")
			}
			if tc.total == 2 {
				// Compare the signed ticket JSON to cfe7b4b with only its random ID fixed.
				ticket.ID = [16]byte{}
				data, _ := json.Marshal(omcfmt.WriteTicket(ticket, key))
				sum := sha256.Sum256(data)
				if hex.EncodeToString(sum[:]) != "55f578186b7c932161b8df7c79f328e597a9f1ea29fc43418201a53a73cc9561" {
					t.Fatalf("singles ticket changed: %x", sum)
				}
			}
		})
	}
}

func TestLineupTotals(t *testing.T) {
	now := time.Unix(1000, 0)
	entry := func(total int) *Seeker { return sk("p", 0, 1500, &Mode{ID: "arena", Players: total}, nil) }
	for _, ws := range [][]*Seeker{{entry(2), entry(3)}, {entry(0), entry(3)}} {
		if len(Form(ws, now)) != 0 {
			t.Fatal("ignored a declared total")
		}
	}
	if groups := Form([]*Seeker{entry(0), entry(0), entry(3)}, now); len(groups) != 1 || len(groups[0]) != 3 {
		t.Fatal("missing three-player group")
	}
	a, b := entry(9), entry(9)
	a.Seats, b.Seats = 5, 4
	if len(Form([]*Seeker{a, b}, now)) != 0 {
		t.Fatal("ticket exceeds eight seats")
	}
}
