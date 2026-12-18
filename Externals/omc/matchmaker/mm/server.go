package mm

import (
	"context"
	"crypto/ed25519"
	"crypto/hmac"
	"crypto/rand"
	"crypto/sha256"
	"encoding/base64"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/coder/websocket"
	"github.com/yougame-co/omc/matchmaker/omcfmt"
)

const (
	Stands      = 5                // seconds a proposal stands
	Reconnect   = 60 * time.Second // a queue entry lives this long without its socket
	MaxSkew     = 120 * time.Second
	AfterGo     = 90 * time.Second // the socket stays open this long after go, for didnt-start
	keepMatched = 10 * time.Minute
)

type Config struct {
	URL       string   // canonical base, e.g. "https://mm.example:7400": requests are signed over it
	Aliases   []string // other bases this host answers on (a LAN address); a request is signed over the one it used
	Name      string   // matchmaker name in tickets: the URL's host
	ProbeAddr string   // "ip:port" players send UDP probes to
	// RelayAddr is the relay go names (docs/RELAY.md), "ip:port"; empty: none. RelaySecret is the secret
	// shared with it, 16 to 64 bytes.
	RelayAddr   string
	RelaySecret []byte
	Key         ed25519.PrivateKey
	Decls       map[string]*Declaration // by game and by SHA-256 hex of the registered JSON
	Results     *Results
	// PrivateLife: how long a private code's host waits for the other player before the code expires
	// (default 30 minutes).
	PrivateLife time.Duration
}

type state int

const (
	waiting state = iota
	paused
	proposed
	matched
)

// closing asks a socket's writer to close it (1000 with this reason) after what was queued before it.
type closing string

type entry struct {
	Seeker
	id       string
	pool     [4]string // profile, fingerprint hex, mode, channel
	session  []byte
	players  [][]byte
	state    state
	waitNote string // reason for waiting, replayed on reconnect
	probeKey []byte
	httpIP   net.IP
	udpPort  int
	observed *net.UDPAddr
	private  [][6]byte
	out      chan any // the open socket's, or nil
	gone     time.Time
	prop     *proposal
	game     *game
	privRole string // "host" or "join" in a private channel, when the queue request said which
}

type proposal struct {
	id       string
	members  []*entry
	accepted map[*entry]bool
	until    time.Time
}

type game struct {
	ticketID []byte
	proposal string
	closed   bool
	dead     bool
	members  []*entry
	gos      []map[string]any
	pass     map[string]any
	at       time.Time
}

type Server struct {
	cfg     Config
	keyID   [8]byte
	mu      sync.Mutex
	entries map[string]*entry
	nonces  map[string]time.Time
	now     func() time.Time
}

func New(cfg Config) *Server {
	if cfg.Decls == nil {
		cfg.Decls = map[string]*Declaration{}
	}
	if cfg.PrivateLife == 0 {
		cfg.PrivateLife = 30 * time.Minute
	}
	s := &Server{cfg: cfg, entries: map[string]*entry{}, nonces: map[string]time.Time{}, now: time.Now}
	h := sha256.Sum256(cfg.Key.Public().(ed25519.PublicKey))
	copy(s.keyID[:], h[:8])
	return s
}

func (s *Server) Handler() http.Handler {
	m := http.NewServeMux()
	m.HandleFunc("/.well-known/omc/issuer.json", s.issuer)
	m.HandleFunc("/declarations", s.declarations)
	m.HandleFunc("/queue", s.queue)
	m.HandleFunc("/socket/", s.socket)
	if s.cfg.Results != nil {
		m.Handle("/results/", s.cfg.Results)
	}
	return m
}

// base is the configured base URL the request came in on (by Host), else the canonical one.
func (s *Server) base(q *http.Request) string {
	for _, b := range s.cfg.Aliases {
		if strings.TrimPrefix(strings.TrimPrefix(b, "http://"), "https://") == q.Host {
			return b
		}
	}
	return s.cfg.URL
}

func (s *Server) issuer(w http.ResponseWriter, q *http.Request) {
	pub := s.cfg.Key.Public().(ed25519.PublicKey)
	writeJSON(w, 200, map[string]any{
		"matchmaker": s.base(q), "results": s.base(q) + "/results", "withdrawn": []string{},
		"keys": []map[string]string{{"id": hex.EncodeToString(s.keyID[:]), "key": hex.EncodeToString(pub)}},
		// rule 7: what this matchmaker applies of a declaration. Not applied: speed (no ping data), lobbies,
		// startAfter, parties across computers, relay, frame reports.
		"honours": map[string]any{"prefer": []string{"rating", "region", "build", "attributes"}, "attributes": true,
			"rating_hint": true, "speed": false},
	})
}

// RequestMessage is what a computer's session key signs: the URL it called, the time, a nonce and the body's
// SHA-256, so a request cannot be replayed later or at another matchmaker.
func RequestMessage(url string, t uint64, nonce, body []byte) []byte {
	h := sha256.Sum256(body)
	m := append([]byte(url), 0)
	m = binary.BigEndian.AppendUint64(m, t)
	return append(append(m, nonce...), h[:]...)
}

// Auth is a signed request's four values, as headers or a socket's first frame.
type Auth struct {
	Key   string `json:"key"`
	Time  string `json:"time"`
	Nonce string `json:"nonce"`
	Sig   string `json:"sig"`
}

// UnmarshalJSON takes a socket auth frame's time as a JSON number (as the kit and browsers send it) or a string.
func (a *Auth) UnmarshalJSON(b []byte) error {
	var v struct {
		Key   string          `json:"key"`
		Time  json.RawMessage `json:"time"`
		Nonce string          `json:"nonce"`
		Sig   string          `json:"sig"`
	}
	if err := json.Unmarshal(b, &v); err != nil {
		return err
	}
	a.Key, a.Nonce, a.Sig, a.Time = v.Key, v.Nonce, v.Sig, ""
	if len(v.Time) > 0 && v.Time[0] == '"' {
		return json.Unmarshal(v.Time, &a.Time)
	}
	if len(v.Time) > 0 && string(v.Time) != "null" {
		var n json.Number
		if err := json.Unmarshal(v.Time, &n); err != nil {
			return err
		}
		a.Time = n.String()
	}
	return nil
}

func NewAuth(k ed25519.PrivateKey, url string, t uint64, body []byte) Auth {
	nonce := make([]byte, 16)
	rand.Read(nonce)
	b := base64.StdEncoding.EncodeToString
	return Auth{b(k.Public().(ed25519.PublicKey)), strconv.FormatUint(t, 10), b(nonce),
		b(omcfmt.Sign(k, "omc request1", RequestMessage(url, t, nonce, body)))}
}

func (a Auth) Set(h http.Header) {
	h.Set("OMC-Key", a.Key)
	h.Set("OMC-Time", a.Time)
	h.Set("OMC-Nonce", a.Nonce)
	h.Set("OMC-Signature", a.Sig)
}

func headerAuth(h http.Header) Auth {
	return Auth{h.Get("OMC-Key"), h.Get("OMC-Time"), h.Get("OMC-Nonce"), h.Get("OMC-Signature")}
}

// check returns the signing key, or the refusal. A refusal for time carries ours.
func (s *Server) check(a Auth, url string, body []byte) ([]byte, int, map[string]any) {
	d := base64.StdEncoding.DecodeString
	key, e1 := d(a.Key)
	nonce, e2 := d(a.Nonce)
	sig, e3 := d(a.Sig)
	t, e4 := strconv.ParseUint(a.Time, 10, 64)
	now := s.now()
	if e1 != nil || e2 != nil || e3 != nil || e4 != nil || len(nonce) != 16 {
		return nil, 401, map[string]any{"error": "unsigned"}
	}
	if skew := now.Sub(time.Unix(int64(t), 0)); skew > MaxSkew || skew < -MaxSkew {
		return nil, 401, map[string]any{"error": "time", "time": now.Unix()}
	}
	if !omcfmt.Verify(key, "omc request1", RequestMessage(url, t, nonce, body), sig) {
		return nil, 401, map[string]any{"error": "signature"}
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	n := string(key) + string(nonce)
	if _, used := s.nonces[n]; used {
		return nil, 401, map[string]any{"error": "replay"}
	}
	s.nonces[n] = now
	return key, 0, nil
}

func (s *Server) signedPost(w http.ResponseWriter, q *http.Request) ([]byte, []byte) {
	if q.Method != http.MethodPost {
		writeJSON(w, 405, map[string]any{"error": "POST"})
		return nil, nil
	}
	body, _ := io.ReadAll(io.LimitReader(q.Body, 64<<10))
	key, code, why := s.check(headerAuth(q.Header), s.base(q)+q.URL.Path, body)
	if key == nil {
		w.Header().Set("OMC-Time", strconv.FormatInt(s.now().Unix(), 10))
		writeJSON(w, code, why)
	}
	return key, body
}

// declarations registers a game's declaration; the queue request names it by the SHA-256 of these bytes.
func (s *Server) declarations(w http.ResponseWriter, q *http.Request) {
	key, body := s.signedPost(w, q)
	if key == nil {
		return
	}
	var d Declaration
	if err := json.Unmarshal(body, &d); err != nil || d.Game == "" || len(d.Modes) == 0 {
		writeJSON(w, 400, map[string]any{"error": "a declaration needs game and modes"})
		return
	}
	sum := sha256.Sum256(body)
	h := hex.EncodeToString(sum[:])
	s.mu.Lock()
	s.cfg.Decls[h] = &d
	s.mu.Unlock()
	writeJSON(w, 200, map[string]any{"declaration": h})
}

const EngineMismatch = "the other player is on a different engine release"

// ValidRelease accepts the same keys as libomc. Missing means unknown, never a wildcard.
func ValidRelease(key string) bool {
	if len(key) > 64 {
		return false
	}
	for i := range key {
		if key[i] < '!' || key[i] > '~' {
			return false
		}
	}
	return true
}

// QueueRequest is POST /queue's body (kit-mm README, "Wire the kit speaks").
type QueueRequest struct {
	Pool struct {
		Profile       string `json:"profile"`
		Fingerprint   string `json:"fingerprint"` // hex, 32 bytes
		Mode          string `json:"mode"`
		Channel       string `json:"channel,omitempty"`
		EngineRelease string `json:"engine_release,omitempty"`
	} `json:"pool"`
	Declaration string `json:"declaration,omitempty"` // SHA-256 hex of a registered declaration
	Computers   []struct {
		Identity []byte `json:"identity"` // IDENTITY.md HELLO field 16: 1 session, 2 nonce, 3 seat (repeated)
	} `json:"computers"`
	Build    string `json:"build,omitempty"`
	Settings struct {
		Region     string         `json:"region,omitempty"`
		Attributes map[string]any `json:"attributes,omitempty"`
	} `json:"settings"`
	RatingHint []struct {
		By     string  `json:"by"`
		Rating float64 `json:"rating"`
	} `json:"rating_hint,omitempty"`
	Connect struct {
		Port int `json:"port,omitempty"` // the UDP port the game will play on, if no probe arrives
	} `json:"connect"`
	// Private, in a "private:<id>" channel: "host" made the code, "join" has one. A join meets only a host
	// that is still waiting; otherwise it is refused at once (404 unknown_code, 409 other_pool).
	Private string `json:"private,omitempty"`
}

// privateHost: the waiting host of a private channel, or nil. An entry without a role (an older omc-client
// that hosts or joins without saying which) counts too, so a new joiner still meets an older host. Caller holds s.mu.
func (s *Server) privateHost(channel string) *entry {
	for _, e := range s.entries {
		if e.privRole != "join" && e.pool[3] == channel && e.state != matched {
			return e
		}
	}
	return nil
}

// privateJoiner: whether someone already joined this private channel and waits for more players. Caller holds s.mu.
func (s *Server) privateJoiner(channel string) bool {
	for _, e := range s.entries {
		if e.privRole == "join" && e.pool[3] == channel && e.state == waiting {
			return true
		}
	}
	return false
}

// ParseIdentity reads an identity: the session key and each seat's player key, not-after and delegation.
func ParseIdentity(b []byte) (session []byte, seats [][3][]byte, ok bool) {
	fs, ok := omcfmt.Fields(b, 1<<3)
	if !ok {
		return nil, nil, false
	}
	for _, f := range fs {
		switch {
		case f.Key == 1 && len(f.V) == 32:
			session = f.V
		case f.Key == 3 && len(f.V) >= 104:
			seats = append(seats, [3][]byte{f.V[:32], f.V[32:40], f.V[40:104]})
		}
	}
	return session, seats, session != nil && len(seats) > 0 && len(seats) <= 8
}

func rnd(n int) []byte { b := make([]byte, n); rand.Read(b); return b }

// Both the probe key and the go/pass secrets require a confidential channel.
// Check the actual connection on every upgrade, including reconnects and aliases.
func (s *Server) secureSignalling(w http.ResponseWriter, q *http.Request) bool {
	if q.TLS != nil && strings.HasPrefix(s.base(q), "https://") {
		return true
	}
	const reason = "matchmaking requires HTTPS and WSS to protect session secrets"
	log.Print(reason)
	writeJSON(w, http.StatusForbidden, map[string]any{"error": reason})
	return false
}

func (s *Server) queue(w http.ResponseWriter, q *http.Request) {
	if !s.secureSignalling(w, q) {
		return
	}
	key, body := s.signedPost(w, q)
	if key == nil {
		return
	}
	var r QueueRequest
	if err := json.Unmarshal(body, &r); err != nil {
		writeJSON(w, 400, map[string]any{"error": "body: " + err.Error()})
		return
	}
	p := r.Pool
	if !ValidRelease(p.EngineRelease) {
		writeJSON(w, 400, map[string]any{"error": "invalid engine release"})
		return
	}
	if fp, err := hex.DecodeString(p.Fingerprint); err != nil || len(fp) != 32 || p.Profile == "" || p.Mode == "" {
		writeJSON(w, 400, map[string]any{"error": "pool needs profile, mode and a 32-byte fingerprint"})
		return
	}
	if len(r.Computers) != 1 {
		writeJSON(w, 400, map[string]any{"error": "one computer per queue entry (parties across computers: not supported)"})
		return
	}
	session, seats, ok := ParseIdentity(r.Computers[0].Identity)
	if !ok {
		writeJSON(w, 400, map[string]any{"error": "identity"})
		return
	}
	if string(session) != string(key) {
		writeJSON(w, 403, map[string]any{"error": "identity is not the signer's"})
		return
	}
	now := uint64(s.now().Unix())
	var players [][]byte
	for i, st := range seats {
		if !omcfmt.SeatCheck(st[0], p.Profile, key, byte(i), binary.BigEndian.Uint64(st[1]), now, st[2]) {
			writeJSON(w, 403, map[string]any{"error": fmt.Sprintf("delegation: seat %d", i)})
			return
		}
		players = append(players, st[0])
	}
	s.mu.Lock()
	d := s.cfg.Decls[r.Declaration]
	if r.Declaration == "" {
		d = s.cfg.Decls[p.Profile]
	}
	s.mu.Unlock()
	var mode *Mode
	switch {
	case r.Declaration != "" && d == nil:
		writeJSON(w, 400, map[string]any{"error": "declaration not registered"})
		return
	case d != nil && d.Game != p.Profile:
		writeJSON(w, 400, map[string]any{"error": "declaration is for another game"})
		return
	case d != nil:
		if mode = d.Mode(p.Mode); mode == nil {
			writeJSON(w, 400, map[string]any{"error": "mode not in declaration"})
			return
		}
	default:
		mode = DefaultMode(p.Mode)
	}
	if mode.Players < 0 || mode.Players > maxTicketSeats {
		writeJSON(w, 400, map[string]any{"error": "invalid player count for ticket"})
		return
	}
	if mode.Players > 0 && len(seats) > mode.Players {
		writeJSON(w, 400, map[string]any{"error": "more seats than the mode has"})
		return
	}
	private := strings.HasPrefix(p.Channel, "private:")
	if r.Private != "" && (!private || (r.Private != "host" && r.Private != "join")) {
		writeJSON(w, 400, map[string]any{"error": "private is host or join, in a private: channel"})
		return
	}
	if r.Private == "join" {
		s.mu.Lock()
		h := s.privateHost(p.Channel)
		s.mu.Unlock()
		switch {
		case h == nil:
			writeJSON(w, 404, map[string]any{"error": "no match with that code", "code": "unknown_code"})
			return
		case h.EngineRelease != p.EngineRelease:
			writeJSON(w, 409, map[string]any{"error": EngineMismatch, "code": "engine_release"})
			return
		case h.pool != [4]string{p.Profile, strings.ToLower(p.Fingerprint), p.Mode, p.Channel}:
			writeJSON(w, 409, map[string]any{"error": "that code is for another game, version or mode", "code": "other_pool"})
			return
		}
	}
	e := &entry{id: hex.EncodeToString(rnd(12)), privRole: r.Private, pool: [4]string{p.Profile, strings.ToLower(p.Fingerprint), p.Mode, p.Channel},
		session: key, players: players, probeKey: rnd(32), udpPort: r.Connect.Port, gone: s.now()}
	e.Seeker = Seeker{Pool: strings.Join(e.pool[:], "\x00"), Since: s.now(), Seats: len(seats), Mode: mode,
		Rating: 1500, Region: r.Settings.Region, Build: r.Build, Attrs: map[string]any{},
		Private: private, EngineRelease: p.EngineRelease}
	if len(r.RatingHint) > 0 {
		e.Rating = r.RatingHint[0].Rating
	}
	for k, v := range r.Settings.Attributes { // only what the game declared
		if _, ok := mode.Matching.Attributes[k]; ok {
			e.Attrs[k] = v
		}
	}
	if host, _, err := net.SplitHostPort(q.RemoteAddr); err == nil {
		e.httpIP = net.ParseIP(host)
	}
	s.mu.Lock()
	s.entries[e.id] = e
	s.mu.Unlock()
	ws := "ws" + strings.TrimPrefix(s.base(q), "http")
	out := map[string]any{"queue": e.id, "socket": ws + "/socket/" + e.id}
	if s.cfg.ProbeAddr != "" {
		pa := s.cfg.ProbeAddr
		if b := s.base(q); b != s.cfg.URL { // came in on an alias: probe at that host too
			_, port, _ := net.SplitHostPort(pa)
			host, _, _ := net.SplitHostPort(strings.TrimPrefix(strings.TrimPrefix(b, "http://"), "https://"))
			pa = net.JoinHostPort(host, port)
		}
		out["probe"] = map[string]any{"address": pa, "key": e.probeKey}
	}
	writeJSON(w, 200, out)
}

// socket: authenticated by OMC-* upgrade headers or, without them, by a first frame
// {type:"auth", key, time, nonce, sig} signed like a request over the socket URL with an empty body (4003 if bad).
func (s *Server) socket(w http.ResponseWriter, q *http.Request) {
	if !s.secureSignalling(w, q) {
		return
	}
	id := strings.TrimPrefix(q.URL.Path, "/socket/")
	url := "ws" + strings.TrimPrefix(s.base(q), "http") + "/socket/" + id
	s.mu.Lock()
	e := s.entries[id]
	s.mu.Unlock()
	if e == nil {
		writeJSON(w, 404, map[string]any{"error": "no such queue entry"})
		return
	}
	headers := q.Header.Get("OMC-Signature") != ""
	if headers {
		key, code, why := s.check(headerAuth(q.Header), url, nil)
		if key == nil {
			writeJSON(w, code, why)
			return
		}
		if string(key) != string(e.session) {
			writeJSON(w, 403, map[string]any{"error": "not your queue entry"})
			return
		}
	}
	c, err := websocket.Accept(w, q, &websocket.AcceptOptions{InsecureSkipVerify: true})
	if err != nil {
		return
	}
	defer c.CloseNow()
	ctx, cancel := context.WithCancel(q.Context())
	defer cancel()
	if !headers {
		fc, done := context.WithTimeout(ctx, 10*time.Second)
		_, b, err := c.Read(fc)
		done()
		var t struct {
			Type string `json:"type"`
		}
		var a Auth
		if err != nil || json.Unmarshal(b, &t) != nil || t.Type != "auth" || json.Unmarshal(b, &a) != nil {
			c.Close(4003, "auth")
			return
		}
		key, _, why := s.check(a, url, nil)
		if key == nil || string(key) != string(e.session) {
			if why != nil && why["error"] == "time" {
				b, _ := json.Marshal(map[string]any{"type": "error", "error": "time", "time": s.now().Unix()})
				c.Write(ctx, websocket.MessageText, b)
			}
			c.Close(4003, "auth")
			return
		}
	}
	out := make(chan any, 64)
	go func() {
		for {
			select {
			case m := <-out:
				if why, ok := m.(closing); ok {
					c.Close(websocket.StatusNormalClosure, string(why))
					cancel()
					return
				}
				wc, done := context.WithTimeout(ctx, 5*time.Second)
				b, _ := json.Marshal(m)
				err := c.Write(wc, websocket.MessageText, b)
				done()
				if err != nil {
					cancel()
					return
				}
			case <-ctx.Done():
				return
			}
		}
	}()
	s.mu.Lock()
	if s.entries[e.id] == e {
		e.out = out
		s.replay(e)
	} else {
		out <- closing("gone")
	}
	s.mu.Unlock()
	for {
		_, b, err := c.Read(ctx)
		if err != nil {
			break
		}
		var m Message
		if json.Unmarshal(b, &m) == nil {
			s.mu.Lock()
			s.message(e, m)
			s.mu.Unlock()
		}
	}
	s.mu.Lock()
	if e.out == out {
		e.out, e.gone = nil, s.now()
	}
	s.mu.Unlock()
}

// Message is what a game sends on its socket.
type Message struct {
	Type     string `json:"type"`
	Proposal string `json:"proposal,omitempty"`
	Ticket   string `json:"ticket,omitempty"` // didnt-start, pass: the ticket id, base64 or hex
	Secret   []byte `json:"secret,omitempty"` // pass
}

func (e *entry) send(m any) {
	if e.out != nil {
		select {
		case e.out <- m:
		default:
		}
	}
}

func (e *entry) waitingMsg() map[string]any {
	m := map[string]any{"type": "waiting", "queue": e.id, "since": e.Since.UnixMilli(), "paused": e.state == paused}
	if e.waitNote != "" {
		m["reason"] = e.waitNote
	}
	return m
}

// replay sends what a reconnecting socket missed: where it stands, a standing proposal, its go.
func (s *Server) replay(e *entry) {
	e.send(e.waitingMsg())
	switch e.state {
	case proposed:
		if !e.prop.accepted[e] {
			e.send(propMsg(e.prop))
		}
	case matched:
		for i, m := range e.game.members {
			if m == e {
				e.send(e.game.gos[i])
			}
		}
		if e.game.pass != nil && e.game.members[0] != e {
			e.send(e.game.pass)
		}
	}
	if e.observed != nil {
		e.send(map[string]any{"type": "seen", "address": e.observed.String()})
	}
	if e.state == matched && e.game.closed {
		e.send(closing("matched"))
	}
}

func propMsg(p *proposal) map[string]any {
	return map[string]any{"type": "proposal", "proposal": p.id, "mode": p.members[0].pool[2], "stands": Stands,
		"expires": p.until.UnixMilli()}
}

func sameTicket(id []byte, s string) bool {
	if b, err := base64.StdEncoding.DecodeString(s); err == nil && string(b) == string(id) {
		return true
	}
	b, err := hex.DecodeString(s)
	return err == nil && string(b) == string(id)
}

// remove takes an entry out of the queue and tells it why.
func (s *Server) remove(e *entry, reason string) {
	delete(s.entries, e.id)
	e.send(map[string]any{"type": "cancelled", "queue": e.id, "reason": reason})
}

func (s *Server) back(e *entry, reason, prop string) {
	e.state, e.prop, e.game = waiting, nil, nil // Since is kept: rule 5, nobody loses their place
	e.send(map[string]any{"type": "cancelled", "proposal": prop, "reason": reason})
	e.send(e.waitingMsg())
}

// fallThrough ends a proposal: the ones it names leave the queue, everyone else goes back with their waiting time.
func (s *Server) fallThrough(p *proposal, out map[*entry]bool, reason string) {
	for _, m := range p.members {
		if out[m] {
			s.remove(m, reason)
		} else {
			s.back(m, reason, p.id)
		}
	}
	s.Match()
}

func (s *Server) message(e *entry, m Message) {
	if s.entries[e.id] != e {
		return
	}
	switch m.Type {
	case "accept":
		if e.state == proposed && e.prop.id == m.Proposal {
			e.prop.accepted[e] = true
			if len(e.prop.accepted) == len(e.prop.members) {
				s.start(e.prop)
			}
		}
	case "decline":
		if e.state == proposed && e.prop.id == m.Proposal {
			s.fallThrough(e.prop, map[*entry]bool{e: true}, "declined")
		}
	case "pause", "resume":
		if e.state == waiting || e.state == paused {
			e.state = map[string]state{"pause": paused, "resume": waiting}[m.Type]
			e.waitNote = ""
			e.send(e.waitingMsg())
			s.Match()
		}
	case "cancel":
		switch e.state {
		case proposed:
			s.fallThrough(e.prop, map[*entry]bool{e: true}, "cancelled")
		case waiting, paused:
			s.remove(e, "cancelled")
		}
	case "didnt-start": // by the go's ticket id (base64 or hex) or its proposal id, as YouGame takes it
		g := e.game
		if e.state == matched && !g.dead && !g.closed && (sameTicket(g.ticketID, m.Ticket) || g.proposal == m.Proposal) {
			g.dead = true
			for _, o := range g.members {
				if o != e && s.entries[o.id] == o {
					s.back(o, "didnt-start", g.proposal)
				}
			}
			s.remove(e, "didnt-start")
			e.send(closing("didnt-start"))
			s.Match()
		}
	case "pass": // the host game's own secret, for games that cannot host on the go's (README "pass")
		g := e.game
		if e.state == matched && sameTicket(g.ticketID, m.Ticket) && g.members[0] == e && len(m.Secret) >= 10 && len(m.Secret) <= 64 {
			g.pass = map[string]any{"type": "pass", "ticket": g.ticketID, "secret": m.Secret}
			for _, o := range g.members[1:] {
				o.send(g.pass)
			}
		}
	}
}

func addr6(a *net.UDPAddr) [6]byte {
	var b [6]byte
	copy(b[:], a.IP.To4())
	binary.BigEndian.PutUint16(b[4:], uint16(a.Port))
	return b
}

func show(a [6]byte) string {
	return fmt.Sprintf("%d.%d.%d.%d:%d", a[0], a[1], a[2], a[3], binary.BigEndian.Uint16(a[4:]))
}

// where: how others reach e, best first, as this matchmaker saw it (never as an opponent said).
func (e *entry) where(other *entry) (list []map[string]any) {
	if e.observed != nil {
		list = append(list, map[string]any{"address": e.observed.String(), "seen": "udp"})
		if other.observed != nil && e.observed.IP.Equal(other.observed.IP) { // one house: private ones too
			for _, p := range e.private {
				list = append(list, map[string]any{"address": show(p), "seen": "private"})
			}
		}
	} else if e.httpIP != nil && e.udpPort > 0 {
		list = append(list, map[string]any{"address": net.JoinHostPort(e.httpIP.String(), strconv.Itoa(e.udpPort)), "seen": "https"})
	}
	return list
}

// start sends go: every computer accepted (rule 5). Machine 0, the longest waiter, hosts.
func (s *Server) start(p *proposal) {
	a := p.members[0]
	t := omcfmt.Ticket{Matchmaker: s.cfg.Name, KeyID: s.keyID, NotAfter: uint64(s.now().Add(3 * time.Hour).Unix()),
		Profile: a.pool[0], Mode: a.pool[2]}
	copy(t.ID[:], rnd(16))
	fp, _ := hex.DecodeString(a.pool[1])
	copy(t.Fingerprint[:], fp)
	for i, m := range p.members {
		team := byte(i)
		if a.Mode.Teams > 0 {
			team = byte(i % a.Mode.Teams)
		}
		for j, pl := range m.players {
			t.Seats = append(t.Seats, omcfmt.TicketSeat{Machine: byte(i), Seat: byte(j), Team: team, Player: pl})
		}
	}
	ticket := omcfmt.WriteTicket(&t, s.cfg.Key)
	g := &game{ticketID: t.ID[:], proposal: p.id, members: p.members, at: s.now()}
	secret := rnd(16)
	for i, m := range p.members {
		connect := []map[string]any{}
		for j, o := range p.members {
			if j != i {
				for _, c := range o.where(m) {
					c["kind"], c["machine"] = "direct", j
					connect = append(connect, c)
				}
			}
		}
		if s.cfg.RelayAddr != "" {
			connect = append(connect, map[string]any{"kind": "relay", "address": s.cfg.RelayAddr,
				"key": RelayKey(s.cfg.RelaySecret, t.ID[:])})
		}
		g.gos = append(g.gos, map[string]any{"type": "go", "proposal": p.id, "ticket": ticket, "ticket_id": t.ID[:],
			"machine": i, "host": 0, "secret": secret, "connect": connect})
	}
	for i, m := range p.members {
		m.state, m.prop, m.game = matched, nil, g
		m.send(g.gos[i])
	}
}

// Match proposes every lineup the rules allow right now. Called with s.mu held.
func (s *Server) Match() {
	var ws []*Seeker
	by := map[*Seeker]*entry{}
	for _, e := range s.entries {
		if e.state == waiting {
			ws = append(ws, &e.Seeker)
			by[&e.Seeker] = e
		}
	}
	for _, group := range Form(ws, s.now()) {
		p := &proposal{id: hex.EncodeToString(rnd(16)), accepted: map[*entry]bool{}, until: s.now().Add(Stands * time.Second)}
		for _, sk := range group {
			e := by[sk]
			e.state, e.prop, e.waitNote = proposed, p, ""
			p.members = append(p.members, e)
		}
		if group[0].EngineRelease == "" {
			log.Print("omc: matching players with unknown engine releases")
		}
		for _, e := range p.members {
			e.send(propMsg(p))
		}
	}

	// Diagnose otherwise complete lineups without changing anyone's place in the queue.
	releases := make(map[string]string)
	mixed := make(map[string]bool)
	for _, sk := range ws {
		if e := by[sk]; e.state == waiting && e.out != nil {
			if first, ok := releases[sk.Pool]; ok && first != sk.EngineRelease {
				mixed[sk.Pool] = true
			}
			releases[sk.Pool] = sk.EngineRelease
		}
	}
	var remaining []*Seeker
	for _, sk := range ws {
		if e := by[sk]; mixed[sk.Pool] && e.state == waiting && e.out != nil {
			candidate := *sk
			candidate.EngineRelease = ""
			remaining = append(remaining, &candidate)
			by[&candidate] = e
		}
	}
	notes := make(map[*entry]string)
	for _, group := range Form(remaining, s.now()) {
		for _, sk := range group[1:] {
			if by[sk].EngineRelease != by[group[0]].EngineRelease {
				for _, member := range group {
					notes[by[member]] = EngineMismatch
				}
				break
			}
		}
	}
	// Only send changes, including a plain waiting update when the mismatch clears.
	for _, sk := range ws {
		e := by[sk]
		if e.state == waiting && e.waitNote != notes[e] {
			e.waitNote = notes[e]
			e.send(e.waitingMsg())
		}
	}
}

// Tick expires proposals, entries without a socket, old matches and nonces, then matches.
func (s *Server) Tick() {
	s.mu.Lock()
	defer s.mu.Unlock()
	now := s.now()
	for id, e := range s.entries {
		if s.entries[id] != e {
			continue
		}
		switch {
		case e.state == proposed && now.After(e.prop.until):
			out := map[*entry]bool{}
			for _, m := range e.prop.members {
				out[m] = !e.prop.accepted[m]
			}
			s.fallThrough(e.prop, out, "timeout")
		case e.out == nil && now.Sub(e.gone) > Reconnect && e.state != matched:
			if e.state == proposed {
				s.fallThrough(e.prop, map[*entry]bool{e: true}, "gone")
			} else {
				delete(s.entries, id)
			}
		case e.state == matched && !e.game.closed && now.Sub(e.game.at) > AfterGo: // as YouGame: 1000 "matched"
			e.game.closed = true
			for _, m := range e.game.members {
				m.send(closing("matched"))
			}
		case e.state == matched && now.Sub(e.game.at) > keepMatched:
			delete(s.entries, id)
		case e.privRole == "host" && e.state == waiting && now.Sub(e.Since) > s.cfg.PrivateLife &&
			!s.privateJoiner(e.pool[3]):
			s.remove(e, "expired") // nobody joined: the code is over (a mode for 3+ machines keeps it while some wait)
		case e.privRole == "join" && e.state == waiting && s.privateHost(e.pool[3]) == nil:
			s.remove(e, "host-left") // its host left or expired: nobody else can hold that code
		}
	}
	for n, t := range s.nonces {
		if now.Sub(t) > 2*MaxSkew {
			delete(s.nonces, n)
		}
	}
	s.Match()
}

// ServeUDP answers address probes (docs/MATCHMAKER.md).
func (s *Server) ServeUDP(c *net.UDPConn) {
	buf := make([]byte, 1500)
	for {
		n, from, err := c.ReadFromUDP(buf)
		if err != nil {
			return
		}
		p := buf[:n]
		q, ok := omcfmt.ProbeQueue(p)
		if !ok || from.IP.To4() == nil {
			continue
		}
		s.mu.Lock()
		e := s.entries[q]
		var reply []byte
		if e != nil {
			if priv, ok := omcfmt.ReadProbe(p, e.probeKey); ok {
				e.observed, e.private = from, priv
				reply = omcfmt.Seen(q, e.probeKey, addr6(from))
				e.send(map[string]any{"type": "seen", "address": from.String()})
			}
		}
		s.mu.Unlock()
		if reply != nil {
			c.WriteToUDP(reply, from)
		}
	}
}

func (s *Server) Run(ctx context.Context) {
	t := time.NewTicker(250 * time.Millisecond)
	defer t.Stop()
	for {
		select {
		case <-t.C:
			s.Tick()
		case <-ctx.Done():
			return
		}
	}
}

// RelayKey is the key go's relay entry carries for one match: HMAC-SHA256(secret, "omc relay1" ‖ ticket
// id), as the relay computes it again from each join (docs/RELAY.md, relay.Key).
func RelayKey(secret, ticketID []byte) []byte {
	m := hmac.New(sha256.New, secret)
	m.Write([]byte("omc relay1"))
	m.Write(ticketID)
	return m.Sum(nil)
}
