// omc-client queues one computer at one or several matchmakers (open protocol, and YouGame's socket), takes
// the first match, and hands it to the game. See matchmaker/README.md "Client".
package main

import (
	"bufio"
	"bytes"
	"context"
	"crypto/ed25519"
	"crypto/rand"
	"encoding/base64"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"os"
	"os/exec"
	"os/signal"
	"path/filepath"
	"regexp"
	"runtime"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"

	"github.com/coder/websocket"
	"github.com/yougame-co/omc/matchmaker/mm"
	"github.com/yougame-co/omc/matchmaker/omcfmt"
)

type list []string

func (l *list) String() string     { return strings.Join(*l, ",") }
func (l *list) Set(v string) error { *l = append(*l, v); return nil }

var (
	mms, ygs, engineCaps                    list
	profile, fpHex, mode, channel, declPath string
	keysDir, sessionPath, run, harness      string
	playerName, engineRelease               string
	matchTicket, matchTID                   []byte // the matchmaker's signed ticket and its id, once a go came (handOff)
	rating                                  float64
	udpPort, waitPass                       int
	matchmade, relayOnly, meshMode          bool
	localSeats                              int
	issuerHex                               string
	b64                                     = base64.StdEncoding
	privHost                                bool   // -host: set up a private match and show its code
	joinCode, rendezvousURL                 string // -join: a private match code or a same-network join code
	privRole, privCode                      string // "host" or "join" at the rendezvous; the code -host shows
)

type event struct {
	q      *Queue
	m      map[string]any
	closed string
}

func loadPlayer() ed25519.PrivateKey {
	os.MkdirAll(keysDir, 0o700)
	p := filepath.Join(keysDir, "player-"+profile+".key")
	if b, err := os.ReadFile(p); err == nil && len(b) == 32 {
		return ed25519.NewKeyFromSeed(b)
	}
	seed := make([]byte, 32)
	rand.Read(seed)
	if err := os.WriteFile(p, seed, 0o600); err != nil {
		log.Fatal(err)
	}
	return ed25519.NewKeyFromSeed(seed)
}

// Each additional player is a guest for this launch. The primary player's
// existing key stays local. All seats delegate to the same fresh session.
func delegatedRows(players []ed25519.PrivateKey, session ed25519.PrivateKey, notAfter uint64) [][]byte {
	pub := session.Public().(ed25519.PublicKey)
	rows := make([][]byte, len(players))
	for i, player := range players {
		row := binary.BigEndian.AppendUint64(bytes.Clone(player.Public().(ed25519.PublicKey)), notAfter)
		rows[i] = append(row, omcfmt.Sign(player, "omc deleg1", omcfmt.Delegation(profile, pub, byte(i), notAfter))...)
	}
	return rows
}

func identity(players []ed25519.PrivateKey, session ed25519.PrivateKey, notAfter uint64) []byte {
	nonce := make([]byte, 16)
	rand.Read(nonce)
	b := omcfmt.Put(omcfmt.Put(nil, 1, session.Public().(ed25519.PublicKey)), 2, nonce)
	for _, row := range delegatedRows(players, session, notAfter) {
		b = omcfmt.Put(b, 3, row)
	}
	return b
}

func handedSeats(players []ed25519.PrivateKey, notAfter uint64) string {
	_, game, _ := ed25519.GenerateKey(rand.Reader)
	b := game.Seed()
	for _, row := range delegatedRows(players, game, notAfter) {
		b = append(b, row...)
	}
	return hex.EncodeToString(b)
}

var seat string // OMC_IDENTITY, made once a match is found

var skew int64 // seconds to add to our clock, learned from a time refusal

// Do not let a redirect downgrade signalling or forward signed headers to another host.
var signalling = &http.Client{CheckRedirect: func(*http.Request, []*http.Request) error {
	return http.ErrUseLastResponse
}}

func dialSignalling(ctx context.Context, url string, h http.Header) (*websocket.Conn, error) {
	if !strings.HasPrefix(url, "wss://") {
		return nil, errors.New("session secrets require WSS")
	}
	c, _, err := websocket.Dial(ctx, url, &websocket.DialOptions{HTTPHeader: h, HTTPClient: signalling})
	if err != nil {
		return nil, errors.New("socket refused") // the URL may contain a ticket
	}
	return c, nil
}

func post(base, path string, body []byte, session ed25519.PrivateKey) (map[string]any, error) {
	for try := 0; try < 2; try++ {
		q, _ := http.NewRequest("POST", base+path, bytes.NewReader(body))
		q.Header.Set("Content-Type", "application/json")
		mm.NewAuth(session, base+path, uint64(time.Now().Unix()+skew), body).Set(q.Header)
		r, err := signalling.Do(q)
		if err != nil {
			return nil, err
		}
		var j map[string]any
		json.NewDecoder(io.LimitReader(r.Body, 1<<20)).Decode(&j)
		r.Body.Close()
		if r.StatusCode == 401 && j["error"] == "time" {
			t, _ := j["time"].(float64)
			skew = int64(t) - time.Now().Unix()
			continue
		}
		if r.StatusCode >= 300 {
			return j, fmt.Errorf("%s%s: HTTP %d %v", base, path, r.StatusCode, j)
		}
		return j, nil
	}
	return nil, errors.New("clock refused twice")
}

func localAddrs(port int) (out [][6]byte) {
	as, _ := net.InterfaceAddrs()
	for _, a := range as {
		if n, ok := a.(*net.IPNet); ok && n.IP.To4() != nil && !n.IP.IsLoopback() && len(out) < 4 {
			var b [6]byte
			copy(b[:], n.IP.To4())
			binary.BigEndian.PutUint16(b[4:], uint16(port))
			out = append(out, b)
		}
	}
	return out
}

func addr6(s string) ([6]byte, bool) {
	var b [6]byte
	a, err := net.ResolveUDPAddr("udp4", s)
	if err != nil || a.IP.To4() == nil {
		return b, false
	}
	copy(b[:], a.IP.To4())
	binary.BigEndian.PutUint16(b[4:], uint16(a.Port))
	return b, true
}

func selectMode(requested string, decl []byte) (string, error) {
	if requested != "" {
		return requested, nil
	}
	if decl == nil {
		return "1v1", nil
	}
	var d mm.Declaration
	if err := json.Unmarshal(decl, &d); err != nil {
		return "", err
	}
	if len(d.Modes) == 0 || d.Modes[0].ID == "" {
		return "", errors.New("declaration needs a mode id")
	}
	return d.Modes[0].ID, nil
}

func main() {
	exitOnSignal()
	flag.Var(&mms, "mm", "a matchmaker's base URL (repeat for several)")
	flag.Var(&ygs, "yougame", "YouGame's match socket URL, wss://<rooms>/match?ticket=<site ticket>&accept=1 (repeatable)")
	flag.StringVar(&profile, "profile", "toy", "game profile")
	flag.StringVar(&fpHex, "fingerprint", os.Getenv("OMC_FINGERPRINT"), "current gameplay fingerprint, 32 bytes hex")
	flag.StringVar(&engineRelease, "engine-release", os.Getenv("OMC_ENGINE_RELEASE"), "netcode release, independent of the build name")
	flag.StringVar(&mode, "mode", os.Getenv("OMC_MODE"), "mode (default $OMC_MODE, then first declared mode, else 1v1)")
	flag.StringVar(&channel, "channel", "", "pool channel (private test pools)")
	flag.StringVar(&declPath, "declaration", "", "declaration JSON to register at each matchmaker")
	flag.Float64Var(&rating, "rating", -1, "rating hint")
	flag.StringVar(&playerName, "name", os.Getenv("OMC_PLAYER_NAME"), "the player's display name, handed to the game (OMC_PLAYER_NAME, session and omc_match player_name); default $OMC_PLAYER_NAME")
	flag.StringVar(&keysDir, "keys", ".omc-keys", "folder for this computer's player key (made on first use)")
	flag.IntVar(&udpPort, "udp", 0, "UDP port the game will play on (probed from; 0 picks one)")
	flag.StringVar(&sessionPath, "session", "omc-session.json", "where to write the match for the game")
	flag.StringVar(&run, "run", "", "game command; gets OMC_HOST=<udp port> (host) or OMC_JOIN=<code> (guest), OMC_SESSION")
	flag.StringVar(&harness, "harness", "", "Brawl Online harness address (127.0.0.1:N): sends omc_match instead of -run")
	flag.IntVar(&waitPass, "wait", 60, "seconds a guest waits for the host game's secret")
	flag.BoolVar(&matchmade, "matchmade", false, "both computers run -run with the go itself (OMC_SECRET, OMC_PEERS, OMC_RELAY…): no join code, no pass")
	flag.BoolVar(&relayOnly, "relay-only", false, "with -matchmade: give the game no direct entries, only the relay")
	flag.BoolVar(&privHost, "host", false, "set up a private match at the rendezvous and print its code (needs -run)")
	flag.StringVar(&joinCode, "join", "", "play the private match with this code (or join a same-network join code)")
	flag.StringVar(&stunServer, "stun", "stun.cloudflare.com:3478", "STUN server asked for the game port's public address when queueing at YouGame (\"\" = off)")
	flag.StringVar(&ygSite, "yougame-site", "", "queue at this YouGame site as a guest, no site ticket (e.g. https://staging.yougame.co)")
	flag.StringVar(&ygGame, "yougame-game", "", "with -yougame-site: the listing's slug or id")
	flag.StringVar(&ygMode, "yougame-mode", "", "with -yougame-site: the listing's mode (default -mode)")
	flag.StringVar(&ygBuild, "yougame-build", os.Getenv("OMC_BUILD"), "with -yougame-site: the game's name and version as its HELLO gives it (OMC_BUILD), for the pool's build pair record")
	flag.StringVar(&ygPool, "yougame-pool", "", "with -yougame-site: the pool name, if the mode has several")
	flag.StringVar(&rendezvousURL, "rendezvous", "", "matchmaker for -host (default $OMC_RENDEZVOUS, else the first -mm, else "+defaultRendezvous+")")
	flag.Var(&engineCaps, "engine-cap", "one token from the game’s capability list (repeatable, e.g. omc1:0)")
	flag.BoolVar(&meshMode, "omc1", false, "queue for a committed OMC1 match (requires an OMC1 issuer)")
	flag.IntVar(&localSeats, "seats", 1, "local seats in port order (additional seats are guests)")
	flag.StringVar(&issuerHex, "issuer-public", "", "trusted OMC1 issuer public key in hex (required for a supplied room socket)")
	flag.Parse()
	if localSeats < 1 || localSeats > 7 {
		log.Fatal("-seats: expected 1..7")
	}
	if localSeats > 1 {
		meshMode = true
	}
	if meshMode {
		if !supportsMesh(engineCaps) {
			log.Fatal("the game must advertise omc1:<minor>")
		}
		if privHost || joinCode != "" {
			log.Fatal("OMC1 needs an issuer commit, not a legacy join code")
		}
		matchmade = true
	}
	var decl []byte
	var err error
	if declPath != "" {
		if decl, err = os.ReadFile(declPath); err != nil {
			log.Fatal(err)
		}
	}
	mode, err = selectMode(mode, decl)
	if err != nil {
		log.Fatal(err)
	}
	os.Setenv("OMC_MODE", mode)
	if !mm.ValidRelease(engineRelease) {
		log.Fatal("-engine-release: expected up to 64 visible ASCII bytes")
	}
	os.Setenv("OMC_ENGINE_RELEASE", engineRelease)
	if privHost || joinCode != "" {
		setupPrivate()
	}
	if os.Getenv("OMC_TEST_FORCE_RELAY") == "1" { // test switch, never set by games: as -relay-only, for -harness too
		relayOnly = true
		log.Printf("OMC_TEST_FORCE_RELAY=1: no direct entries, relay only")
	}
	if playerName = strings.TrimSpace(playerName); playerName == "" {
		playerName = "Player" // HELLO's name is never empty
	}
	os.Setenv("OMC_PLAYER_NAME", playerName) // libomc sends it in HELLO when the game names nobody
	if ygMode == "" {
		ygMode = mode
	}
	if ygSite != "" && ygGame == "" {
		log.Fatal("-yougame-site needs -yougame-game")
	}
	if len(mms)+len(ygs) == 0 && ygSite == "" {
		log.Fatal("give -mm and/or -yougame")
	}
	fpHex = pickFingerprint(fpHex)
	os.Setenv("OMC_FINGERPRINT", fpHex)
	player := loadPlayer()
	players := []ed25519.PrivateKey{player}
	for len(players) < localSeats {
		_, guest, err := ed25519.GenerateKey(rand.Reader)
		if err != nil {
			log.Fatal("guest identity unavailable")
		}
		players = append(players, guest)
	}
	_, session, _ := ed25519.GenerateKey(rand.Reader)
	uc, err := net.ListenUDP("udp4", &net.UDPAddr{Port: udpPort})
	if err != nil {
		log.Fatal(err)
	}
	udpPort = uc.LocalAddr().(*net.UDPAddr).Port
	log.Printf("player %x…, game port %d", player.Public().(ed25519.PublicKey)[:6], udpPort)

	events := make(chan event, 64)
	var qs []*Queue
	var mu sync.Mutex
	probes := map[string][]byte{}  // queue id -> probe key
	issuers := map[*Queue][]byte{} // queue -> matchmaker's ticket key
	ctx, stop := context.WithCancel(context.Background())
	defer stop()
	open := func(q *Queue, url string, h http.Header, auth bool) error {
		c, err := dialSignalling(ctx, url, h)
		if err != nil {
			return err
		}
		q.URL = url
		var wmu sync.Mutex
		q.Send = func(m map[string]any) {
			b, _ := json.Marshal(m)
			wmu.Lock()
			c.Write(ctx, websocket.MessageText, b)
			wmu.Unlock()
			log.Printf("%s -> %s", q.Name, m["type"])
		}
		if auth {
			a := mm.NewAuth(session, url, uint64(time.Now().Unix()+skew), nil)
			q.Send(map[string]any{"type": "auth", "key": a.Key, "time": a.Time, "nonce": a.Nonce, "sig": a.Sig})
		}
		go func() {
			for {
				_, b, err := c.Read(ctx)
				if err != nil {
					events <- event{q: q, closed: closedAs(int(websocket.CloseStatus(err)), err.Error())}
					return
				}
				var m map[string]any
				if json.Unmarshal(b, &m) == nil {
					events <- event{q: q, m: normalize(m, q.YG)}
				}
			}
		}()
		return nil
	}
	notAfter := uint64(time.Now().Unix()+skew) + 12*3600
	for _, base := range mms {
		if !strings.HasPrefix(base, "https://") {
			log.Print("matchmaker refused: session secrets require HTTPS and WSS")
			continue
		}
		base = strings.TrimRight(base, "/")
		q := &Queue{Name: base}
		var iss struct {
			Keys    []struct{ Key string }
			Results string
		}
		if r, err := signalling.Get(base + "/.well-known/omc/issuer.json"); err == nil {
			json.NewDecoder(r.Body).Decode(&iss)
			r.Body.Close()
			if len(iss.Keys) > 0 {
				issuers[q], _ = hex.DecodeString(iss.Keys[0].Key)
			}
			q.Results = iss.Results
		}
		pool := queuePool(mode, fpHex)
		pool["channel"] = channel
		body := map[string]any{"pool": pool,
			"connect": map[string]any{"direct": true, "port": udpPort}}
		if decl != nil {
			j, err := post(base, "/declarations", decl, session)
			if err != nil {
				log.Printf("%s: %v", base, err)
				continue
			}
			body["declaration"] = j["declaration"]
		}
		body["computers"] = []map[string]any{{"identity": identity(players, session, notAfter)}}
		if rating >= 0 {
			body["rating_hint"] = []map[string]any{{"by": "omc-client", "rating": rating}}
		}
		if privRole != "" {
			body["private"] = privRole
		}
		b, _ := json.Marshal(body)
		j, err := post(base, "/queue", b, session)
		if c, _ := j["code"].(string); err != nil && privRole == "join" && (c == "unknown_code" || c == "other_pool" || c == "engine_release") {
			privateEnd(c)
		}
		if err != nil {
			log.Printf("%s: %v", base, err)
			continue
		}
		id, _ := j["queue"].(string)
		sock, _ := j["socket"].(string)
		if err := open(q, sock, nil, true); err != nil {
			log.Printf("%s: socket: %v", base, err)
			continue
		}
		qs = append(qs, q)
		if p, ok := j["probe"].(map[string]any); ok {
			key, _ := b64.DecodeString(fmt.Sprint(p["key"]))
			to, err := net.ResolveUDPAddr("udp4", fmt.Sprint(p["address"]))
			if err == nil {
				mu.Lock()
				probes[id] = key
				mu.Unlock()
				go func() { // probe until seen, from the game's own port
					pkt := omcfmt.Probe(id, key, localAddrs(udpPort))
					for i := 0; i < 20 && ctx.Err() == nil; i++ {
						mu.Lock()
						done := probes[id] == nil
						mu.Unlock()
						if done {
							return
						}
						uc.WriteToUDP(pkt, to)
						time.Sleep(500 * time.Millisecond)
					}
				}()
			}
		}
		log.Printf("%s: queued %s", base, id)
	}
	go func() {
		buf := make([]byte, 1500)
		for {
			n, from, err := uc.ReadFromUDP(buf)
			if err != nil {
				return
			}
			mu.Lock()
			for id, key := range probes {
				if a, ok := omcfmt.ReadSeen(buf[:n], id, key); ok && key != nil {
					log.Printf("probe seen as %d.%d.%d.%d:%d", a[0], a[1], a[2], a[3], binary.BigEndian.Uint16(a[4:]))
					addSeen(a)
					probes[id] = nil
				}
			}
			mu.Unlock()
			if a, ok := stunAnswer(buf[:n], from); ok {
				log.Printf("stun: game port seen as %d.%d.%d.%d:%d", a[0], a[1], a[2], a[3], binary.BigEndian.Uint16(a[4:]))
				addSeen(a)
			}
		}
	}()
	if stunServer != "" && (ygSite != "" || len(ygs) > 0) {
		go stunAsk(uc) // YouGame's go has no probe: learn the public address for the room hello
	}
	for _, u := range ygs {
		q := &Queue{Name: "yougame", YG: true}
		if err := open(q, u, nil, false); err != nil {
			log.Printf("yougame: %v", err)
			continue
		}
		qs = append(qs, q)
	}
	if ygSite != "" {
		q := &Queue{Name: "yougame", YG: true}
		if sock, h, err := ygGuestQueue(session, players, notAfter, q, issuers); err != nil {
			log.Printf("yougame: %v", err)
		} else if err := open(q, sock, h, false); err != nil {
			log.Printf("yougame: %v", err)
		} else {
			qs = append(qs, q)
		}
	}
	if len(qs) == 0 {
		log.Fatal("not queued anywhere")
	}
	if privHost {
		showCode()
	}
	c := &Coord{Qs: qs}
	c.Accept = func(q *Queue, p string) map[string]any {
		a := map[string]any{"type": "accept", "proposal": p}
		if q.YG { // identity for YouGame's signedTicket: sig over "yougame accept1" ‖ 16-byte proposal id
			pid, _ := hex.DecodeString(strings.ReplaceAll(p, "-", ""))
			fp, _ := hex.DecodeString(fpHex) // YouGame reads the fingerprint as base64 of its 32 bytes
			a["identity"] = map[string]any{"session": session.Public(), "profile": profile, "fingerprint": fp, "mode": ygMode,
				"seats": ygSeats(players, session, notAfter),
				"sig":   omcfmt.Sign(session, "yougame accept1", pid)}
		}
		return a
	}
	var g map[string]any
	failure := "every queue ended without a match"
	for g == nil {
		e := <-events
		if e.closed != "" {
			log.Printf("%s: socket closed (%s)", e.q.Name, e.closed)
			c.Closed(e.q)
		} else {
			log.Printf("%s <- %s %v", e.q.Name, e.m["type"], logReason(e.m["reason"]))
			if why, _ := e.m["reason"].(string); privRole != "" && e.m["type"] == "cancelled" && e.m["proposal"] == nil &&
				(why == "expired" || why == "host-left") {
				privateEnd(why)
			}
			if e.m["type"] == "cancelled" && e.m["reason"] == mm.EngineMismatch {
				failure = mm.EngineMismatch
			}
			g = c.Handle(e.q, e.m)
		}
		if g == nil && c.AllDead() {
			log.Fatal(failure)
		}
	}
	mu.Lock()
	probes = map[string][]byte{}
	mu.Unlock()
	uc.Close() // the game binds this port now
	seat = handedSeats(players, notAfter)
	handOff(c.Done, g, issuers[c.Done], events)
}

// defaultRendezvous: where a code without "@host" meets (the reference matchmaker on yg-xplay1).
const defaultRendezvous = "https://yg-xplay1.eastus.cloudapp.azure.com:8443"

// setupPrivate turns -host / -join into a matched pair: both queue at the rendezvous in the channel
// "private:<id>", which the matchmaker pairs like any ticket (punch, relay, seat, receipt). A same-network join
// code (secret and the host's addresses) still starts the game with OMC_JOIN.
func setupPrivate() {
	if privHost && joinCode != "" {
		log.Fatal("-host or -join, not both")
	}
	if run == "" && harness == "" {
		log.Fatal("-host and -join need -run (the game, started with the match) or -harness")
	}
	rv := rendezvousURL
	if rv == "" {
		rv = os.Getenv("OMC_RENDEZVOUS")
	}
	if rv == "" && len(mms) > 0 {
		rv = mms[0]
	}
	if rv == "" {
		rv = defaultRendezvous
	}
	var id string
	if privHost {
		id = omcfmt.NewPrivateID()
	} else if _, _, ok := omcfmt.DecodeCode(joinCode); ok {
		fail := func(why string) { log.Fatalf("the game did not start: %s", why) }
		if harness != "" {
			log.Printf("same-network join code: harness omc_match with the code")
			if fpHex != "" { // a direct join never queues; the running game already has its key
				fpHex = pickFingerprint(fpHex)
			}
			harnessMatch(joinCode, 1, "", fail)
			os.Exit(0)
		}
		log.Printf("same-network join code: starting the game with OMC_JOIN")
		runGame([]string{"OMC_JOIN=" + joinCode}, 1, false, fail)
	} else {
		var at string
		var ok bool
		if id, at, ok = omcfmt.ParsePrivateCode(joinCode); !ok {
			log.Fatal("-join: not a code (XXXX-XXXX-XXXX or XXXX-XXXX-XXXX@host, or a same-network join code)")
		}
		rv = defaultRendezvous
		if at != "" {
			rv = at
		}
	}
	rv = strings.TrimRight(rv, "/")
	mms, ygs, channel, matchmade = list{rv}, nil, "private:"+id, true
	privRole = "join"
	if privHost {
		shown := rv
		if rv == defaultRendezvous {
			shown = ""
		}
		privRole, privCode = "host", omcfmt.PrivateCode(id, shown)
	} else {
		log.Printf("private match %s at %s", id, rv)
	}
}

// showCode: once the host waits at the rendezvous, so a join can't arrive before the code exists there.
func showCode() {
	fmt.Printf("code %s\n", privCode) // for a launcher to show
	log.Printf("private match at %s: give the other player the code %s", mms[0], privCode)
	if harness != "" { // the game shows it; a harness that doesn't know omc_code answers an error, which is fine
		if r, err := harnessCall(map[string]any{"cmd": "omc_code", "code": privCode}, true); err != nil || !r.OK {
			log.Printf("harness omc_code: %v %v", err, r.Error)
		}
	}
}

// Keep the fork guidance out of player-facing status and error messages.
func logReason(reason any) string {
	if reason == mm.EngineMismatch {
		return mm.EngineMismatch + ". YouGame forks: bump netplay_key with an engine release that can't play the previous one"
	}
	return fmt.Sprint(reason)
}

// privateCodeText: what a game shows when a private code can't be played (README "Private matches").
var privateCodeText = map[string]string{
	"engine_release": mm.EngineMismatch,
	"unknown_code":   "no match with that code",
	"other_pool":     "That code is for another game, version or mode",
	"expired":        "The code expired: nobody joined within 30 minutes",
	"host-left":      "The player who made that code left",
}

// privateEnd: the code can't be played. Says why on stderr and stdout ("code-error <reason>"), and to the
// harness as omc_code_error {reason, error}, then exits 3.
func privateEnd(reason string) {
	text := privateCodeText[reason]
	fmt.Printf("code-error %s\n", reason)
	log.Printf("private code: %s (%s)", logReason(text), reason)
	if harness != "" {
		if r, err := harnessCall(map[string]any{"cmd": "omc_code_error", "reason": reason, "error": text}, true); err != nil || !r.OK {
			log.Printf("harness omc_code_error: %v %v", err, r.Error)
		}
	}
	os.Exit(3)
}

// A separate launcher must know the current key before it queues. Only the fileless toy has
// a defined default. Never guess from a build, a profile name or a previous game installation.
func pickFingerprint(given string) string {
	if given == "" && (profile == "toy" || profile == "toy@0") {
		return strings.Repeat("00", 32)
	}
	b, err := hex.DecodeString(given)
	if err != nil || len(b) != 32 {
		log.Fatal("supply the game's current -fingerprint (64 hex digits) before queueing")
	}
	return hex.EncodeToString(b)
}

// The reference and YouGame queues differ in fingerprint encoding and mode naming.
func queuePool(name, fingerprint string) map[string]any {
	pool := map[string]any{"profile": profile, "fingerprint": fingerprint, "mode": name}
	if meshMode {
		pool["wire"] = "OMC1"
	}
	if engineRelease != "" {
		pool["engine_release"] = engineRelease
	}
	return pool
}

var codeLine = regexp.MustCompile(`(?i)join code[: ]+([0-9A-Z-]{20,})`)

// handOff gives the match to the game, and always writes it to -session (OMC_SESSION) for a game that reads it.
func handOff(q *Queue, g map[string]any, issuerKey []byte, events chan event) {
	var mesh string
	ticket, _ := b64.DecodeString(fmt.Sprint(g["ticket"]))
	if meshMode || g["wire"] == "OMC1" || g["pairs"] != nil || num(g["machine"]) > 1 || meshTicket(ticket) {
		if issuerHex != "" {
			issuerKey, _ = hex.DecodeString(issuerHex)
		}
		var err error
		mesh, err = prepareMesh(q, g, ticket, issuerKey)
		if err != nil {
			q.Send(map[string]any{"type": "didnt-start", "proposal": g["proposal"]})
			log.Fatal(err)
		}
		matchmade = true
	} else if q.YG && g["secret"] == nil && g["room"] != nil {
		ygBridge(context.Background(), q, g) // YouGame's go names a room and no addresses: signal through the room
	}
	secret, _ := b64.DecodeString(fmt.Sprint(g["secret"]))
	machine := int(num(g["machine"]))
	host := machine == int(num(g["host"]))
	var tid []byte
	if t, ok := omcfmt.ReadTicket(ticket); ok {
		tid = t.ID[:]
		if issuerKey != nil && mesh == "" {
			_, good := omcfmt.TicketCheck(ticket, issuerKey, 0)
			log.Printf("ticket %x: signature good: %v", tid, good)
		}
	} else if id, err := b64.DecodeString(fmt.Sprint(g["ticket_id"])); err == nil && len(id) > 0 {
		tid = id // a ticket this build can't read: the go's ticket_id still names the match
	}
	var hostAddrs [][6]byte
	conns, _ := g["connect"].([]any)
	for _, x := range conns {
		if mesh != "" {
			break
		}
		if c, ok := x.(map[string]any); ok && int(num(c["machine"])) == int(num(g["host"])) {
			if a, ok := addr6(fmt.Sprint(c["address"])); ok {
				hostAddrs = append(hostAddrs, a)
			}
		}
	}
	matchTicket, matchTID = ticket, tid // every omc_match carries them, so a game never needs the session file for its receipt
	os.Setenv("OMC_TICKET", hex.EncodeToString(ticket))
	os.Setenv("OMC_TICKET_ID", hex.EncodeToString(tid))
	s := map[string]any{"matchmaker": q.Name, "ticket": ticket, "ticket_id": tid, "secret": secret, "host": host,
		"machine": machine, "connect": conns, "udp_port": udpPort, "site_ticket": g["site_ticket"], "room": g["room"]}
	if mesh != "" {
		delete(s, "secret")
		delete(s, "connect") // never store TURN logins
		s["wire"], s["mesh"], s["seats"] = "OMC1", mesh, localSeats
	}
	if q.Results != "" {
		s["results"] = q.Results // receipts go here as well as to the game's own log
		os.Setenv("OMC_RESULTS", q.Results)
	}
	abs, _ := filepath.Abs(sessionPath)
	s["didnt_start"] = abs + ".didnt-start"                          // the file omc_didnt_start writes (OMC_DIDNT_START)
	s["profile"], s["mode"], s["fingerprint"] = profile, mode, fpHex // the pool it was queued in (OMC_MODE, OMC_FINGERPRINT)
	if engineRelease != "" {
		s["engine_release"] = engineRelease
	}
	s["identity"] = seat          // the player's seat for the game (OMC_IDENTITY, omc_identity_handed)
	s["player_name"] = playerName // HELLO's name for a game without its own (OMC_PLAYER_NAME)
	os.Setenv("OMC_IDENTITY", seat)
	write := func() {
		b, _ := json.MarshalIndent(s, "", "  ")
		if err := os.WriteFile(sessionPath, b, 0o600); err != nil {
			log.Fatal("cannot write match session")
		}
	}
	write()
	os.Setenv("OMC_SESSION", abs)
	log.Printf("go: machine %d, host %v; match written to %s", machine, host, abs)
	didntStart := func(why string) {
		log.Printf("game did not start (%s): telling the matchmaker", why)
		saidDidntStart.Store(true)
		q.Send(map[string]any{"type": "didnt-start", "ticket": b64.EncodeToString(tid), "proposal": g["proposal"]})
		time.Sleep(500 * time.Millisecond)
		os.Exit(2)
	}
	// libomc's omc_didnt_start writes this file when the game ends the match before its first checkpoint
	// (the player backed out): say didnt-start for it, as for a game that never started.
	signal := abs + ".didnt-start"
	os.Remove(signal)
	os.Setenv("OMC_DIDNT_START", signal)
	checkSignal = func() {
		if b, err := os.ReadFile(signal); err == nil {
			os.Remove(signal)
			if len(b) > 200 {
				b = b[:200]
			}
			didntStart("the game said: " + strings.TrimSpace(string(b)))
		}
	}
	go func() {
		for range time.Tick(250 * time.Millisecond) {
			checkSignal()
		}
	}()
	if matchmade {
		if run == "" && harness == "" {
			log.Fatal("-matchmade needs -run or -harness")
		}
		go func() { // what the matchmaker says after go
			for e := range events {
				if e.closed != "" {
					log.Printf("%s: socket closed (%s)", e.q.Name, e.closed)
					continue
				}
				log.Printf("%s <- %s %v", e.q.Name, e.m["type"], logReason(e.m["reason"]))
				if e.q == q && e.m["type"] == "cancelled" && e.m["reason"] == "didnt-start" && !saidDidntStart.Swap(true) {
					// the other computer backed out and the matchmaker put us back; this client plays one match,
					// so leave rather than hold a place it can't answer (a launcher that stays, like the app, searches)
					log.Printf("the other computer did not start: leaving the queue (run again to search)")
					q.Send(map[string]any{"type": "cancel"})
				}
			}
		}()
		if mesh != "" {
			if harness != "" {
				harnessSend(map[string]any{"matchmade": true, "wire": "OMC1", "machine": machine, "seats": localSeats, "mesh": mesh}, machine, q.Results, didntStart)
				waitHarnessGone()
				return
			}
			runGame([]string{"OMC_WIRE=OMC1", "OMC_MESH=" + mesh, "OMC_MACHINE=" + strconv.Itoa(machine),
				"OMC_SEATS=" + strconv.Itoa(localSeats), "OMC_UDP_PORT=" + strconv.Itoa(udpPort),
				"OMC_SECRET=", "OMC_PEERS=", "OMC_RELAY=", "OMC_RELAY_KEY="}, machine, false, didntStart)
			return
		}
		var peers []string
		var relayAddr, relayKey string
		hasRelay := false
		if ygTurn != nil && len(tid) == 0 { // the local relay needs an id; YouGame's go may carry no OMC ticket
			tid = make([]byte, 16)
			rand.Read(tid)
		}
		env := []string{"OMC_SECRET=" + hex.EncodeToString(secret), "OMC_MACHINE=" + strconv.Itoa(machine),
			"OMC_UDP_PORT=" + strconv.Itoa(udpPort), "OMC_TICKET_ID=" + hex.EncodeToString(tid)}
		for _, x := range conns {
			c, _ := x.(map[string]any)
			switch {
			case c["kind"] == "direct" && int(num(c["machine"])) != machine && !relayOnly:
				// libomc's socket takes IPv4 ip:port only; skip the rest so the relay still gets its chance
				a, _ := c["address"].(string)
				if h, _, err := net.SplitHostPort(a); err == nil && net.ParseIP(h).To4() != nil {
					peers = append(peers, a)
				} else {
					log.Printf("matchmade: skipping direct entry %q (not IPv4 ip:port)", a)
				}
			case c["kind"] == "relay":
				a, _ := c["address"].(string)
				k, err := b64.DecodeString(fmt.Sprint(c["key"]))
				if a == "" || err != nil || len(k) != 32 || len(tid) == 0 {
					log.Printf("matchmaker: skipping a relay entry this build can't use")
					continue
				}
				env = append(env, "OMC_RELAY="+a, "OMC_RELAY_KEY="+hex.EncodeToString(k))
				relayAddr, relayKey, hasRelay = a, hex.EncodeToString(k), true
			}
		}
		if ygTurn != nil && !hasRelay {
			if a, k, err := startTurnBridge(ygTurn, tid, machine, ygTurnPeers); err != nil {
				log.Printf("turn: local relay: %v", err)
			} else {
				env = append(env, "OMC_RELAY="+a, "OMC_RELAY_KEY="+k)
				relayAddr, relayKey, hasRelay = a, k, true
				log.Printf("matchmade: the go's TURN carries the match where direct can't (local relay %s)", a)
			}
		}
		if len(peers) > 4 {
			peers = peers[:4]
		}
		if len(peers) == 0 && !hasRelay {
			log.Printf("matchmade: the go gives no path this build can use; the game will wait out its meet time")
		}
		log.Printf("matchmade: direct %v, relay %v, relay only %v", peers, hasRelay, relayOnly)

		if harness != "" {
			// the same match as -run's environment, as fields of omc_match (README "Private matches", harness)
			// no "code": a harness that doesn't know matchmade refuses this instead of hosting on an empty code
			m := map[string]any{"matchmade": true, "secret": hex.EncodeToString(secret), "machine": machine,
				"ticket_id": hex.EncodeToString(tid), "peers": strings.Join(peers, ","), "relay": relayAddr,
				"relay_key": relayKey}
			harnessSend(m, machine, q.Results, didntStart)
			waitHarnessGone() // the game plays; this process ends when the game does
		}
		runGame(append(env, "OMC_PEERS="+strings.Join(peers, ",")), machine, false, didntStart)
		return
	}
	if host {
		var code string
		switch {
		case harness != "":
			code = harnessMatch("", machine, q.Results, didntStart)
		case run != "":
			code = runGame([]string{"OMC_HOST=" + strconv.Itoa(udpPort)}, machine, true, didntStart)
		default:
			log.Printf("no game hook (-run or -harness): start the game hosting on UDP %d and read %s", udpPort, abs)
			return
		}
		if gs, _, ok := omcfmt.DecodeCode(code); ok && ygBr != nil {
			go func() { // YouGame's socket carries no pass: send it in the room, a few times
				for i := 0; i < 8; i++ {
					ygBr.send(map[string]any{"omc": "pass", "secret": b64.EncodeToString(gs)})
					time.Sleep(time.Second)
				}
			}()
			s["join_code"] = code
			write()
		} else if ok && !q.YG {
			q.Send(map[string]any{"type": "pass", "ticket": b64.EncodeToString(tid), "secret": gs})
			s["join_code"] = code
			write()
		}
		if harness != "" {
			waitHarnessGone()
		}
		select {} // the game runs; -run's process ends ours
	}
	// guest: the host game's secret arrives as pass (reference matchmaker), the address is the one the
	// matchmaker saw the host probe from.
	deadline := time.After(time.Duration(waitPass) * time.Second)
	var gs []byte
	var room <-chan map[string]any
	if ygBr != nil {
		room = ygBr.in
	}
	for gs == nil {
		select {
		case d, ok := <-room:
			if !ok {
				room = nil
			} else if d["omc"] == "pass" && d["_from"] == ygPeer {
				gs, _ = b64.DecodeString(fmt.Sprint(d["secret"]))
			}
		case e := <-events:
			if e.q == q && e.m["type"] == "pass" {
				gs, _ = b64.DecodeString(fmt.Sprint(e.m["secret"]))
			}
			if e.q == q && e.closed != "" && q.YG && ygBr == nil {
				log.Printf("YouGame socket closed (%s); no pass on YouGame's socket", e.closed)
				return
			}
		case <-deadline:
			didntStart("no secret from the host game")
		}
	}
	if len(hostAddrs) == 0 {
		didntStart("the matchmaker saw no address for the host")
	}
	code := omcfmt.EncodeCode(gs, hostAddrs)
	s["join_code"] = code
	write()
	log.Printf("join code %s", code)
	switch {
	case harness != "":
		harnessMatch(code, machine, q.Results, didntStart)
	case run != "":
		runGame([]string{"OMC_JOIN=" + code}, machine, false, didntStart)
	default:
		log.Printf("no game hook: join with code %s (Tools > Play by Join Code), or read %s", code, abs)
	}
}

// saidDidntStart: this computer already said didnt-start, or left after the other did.
var saidDidntStart atomic.Bool

// checkSignal sends didnt-start if the game wrote OMC_DIDNT_START's file (set once the match is known).
var checkSignal = func() {}

func num(v any) float64 { f, _ := v.(float64); return f }

// runGame starts -run with env; a host returns the join code the game logs. Exits when the game does.
func runGame(env []string, machine int, wantCode bool, didntStart func(string)) string {
	cmd := exec.Command("sh", "-c", run)
	if runtime.GOOS == "windows" {
		cmd = exec.Command("cmd", "/C", run)
	}
	cmd.Env = append(os.Environ(), append(env, "OMC_PORT="+strconv.Itoa(machine))...)
	out, _ := cmd.StdoutPipe()
	cmd.Stderr = cmd.Stdout
	if err := cmd.Start(); err != nil {
		didntStart(err.Error())
	}
	started := time.Now()
	code := make(chan string, 1)
	go func() {
		sc := bufio.NewScanner(out)
		for sc.Scan() {
			fmt.Println(sc.Text())
			if m := codeLine.FindStringSubmatch(sc.Text()); m != nil {
				select {
				case code <- m[1]:
				default:
				}
			}
		}
		err := cmd.Wait()
		checkSignal() // a game that said didnt-start and quit at once
		if time.Since(started) < 20*time.Second && err != nil {
			didntStart("game exited: " + err.Error())
		}
		os.Exit(0)
	}()
	if !wantCode {
		select {}
	}
	select {
	case c := <-code:
		return c
	case <-time.After(60 * time.Second):
		didntStart("the game logged no join code")
	}
	return ""
}

// harnessMatch sends Brawl Online's harness omc_match (code empty = host) and returns the code it answers.
// results: the matchmaker's results URL for receipts (the harness never sees the session file); empty = none.
func harnessMatch(code string, machine int, results string, didntStart func(string)) string {
	return harnessSend(map[string]any{"code": code}, machine, results, didntStart)
}

// harnessSend sends omc_match with fields m plus the ones every match carries, and returns the answer's code.
func harnessSend(m map[string]any, machine int, results string, didntStart func(string)) string {
	m["cmd"], m["name"], m["udp_port"], m["port"] = "omc_match", "omc-client", udpPort, machine
	if results != "" {
		m["results"] = results
	}
	m["didnt_start"] = os.Getenv("OMC_DIDNT_START") // the file to write to say didnt-start (as omc_didnt_start does)
	m["mode"] = mode
	if fpHex != "" {
		m["fingerprint"] = fpHex
	}
	if engineRelease != "" {
		m["engine_release"] = engineRelease
	}
	m["identity"] = seat                          // OMC_IDENTITY: the player's seat (omc_identity_handed)
	m["player_name"] = playerName                 // HELLO's name for a game without its own account name
	m["ticket"] = hex.EncodeToString(matchTicket) // the signed ticket for the receipt (identity's ticket); "" with no matchmaker
	m["ticket_id"] = hex.EncodeToString(matchTID) // its id; "" with no matchmaker (a same-network code)
	r, err := harnessCall(m, false)
	if err != nil || !r.OK {
		didntStart(fmt.Sprintf("harness answered %v %v", err, r.Error))
	}
	return r.Result.Code
}

type harnessReply struct {
	OK     bool `json:"ok"`
	Result struct {
		Code string `json:"code"`
	} `json:"result"`
	Error any `json:"error"`
}

// harnessCall sends one newline JSON command to -harness (retrying the connect for 30 s) and reads its answer.
// done: a side command (omc_code): wait at most 5 s for the answer and close; omc_match keeps its connection open.
func harnessCall(m map[string]any, done bool) (harnessReply, error) {
	var r harnessReply
	var c net.Conn
	var err error
	for i := 0; i < 30; i++ {
		if c, err = net.Dial("tcp", harness); err == nil {
			break
		}
		time.Sleep(time.Second)
	}
	if err != nil {
		return r, fmt.Errorf("harness: %w", err)
	}
	rd := bufio.NewReader(c)
	if done {
		defer c.Close()
		c.SetDeadline(time.Now().Add(5 * time.Second))
	} else {
		harnessConn, harnessRd = c, rd // omc_match's connection stays open while the game plays
	}
	m["id"] = 1
	b, _ := json.Marshal(m)
	c.Write(append(b, '\n'))
	line, err := rd.ReadBytes('\n')
	if err == nil {
		err = json.Unmarshal(line, &r)
	}
	if err != nil {
		return r, fmt.Errorf("harness answered %q: %w", bytes.TrimSpace(line), err)
	}
	return r, nil
}

// harnessConn: omc_match's connection to -harness, kept open while the game plays (nil before omc_match).
var (
	harnessConn net.Conn
	harnessRd   *bufio.Reader
)

// waitHarnessGone holds the process while the game plays (its local relay, didnt-start and the room's pass need
// it), and exits once the game is gone: omc_match's connection closed and the harness port no longer answers.
// Before this the client waited forever, so a client whose game quit (or whose launcher died) lived on for days.
func waitHarnessGone() {
	if harnessConn != nil {
		for {
			if _, err := harnessRd.ReadBytes('\n'); err != nil {
				break
			}
		}
		harnessConn.Close()
	}
	misses := 0
	for misses < 3 {
		time.Sleep(5 * time.Second)
		if c, err := net.DialTimeout("tcp", harness, 2*time.Second); err != nil {
			misses++
		} else {
			c.Close()
			misses = 0
		}
	}
	log.Printf("the game's harness is gone: leaving")
	os.Exit(0)
}

// exitOnSignal: Ctrl-C and SIGTERM end the client, even when its launcher started it with them ignored
// (Go keeps an inherited SIG_IGN unless the program asks for the signal).
func exitOnSignal() {
	ch := make(chan os.Signal, 1)
	signal.Notify(ch, os.Interrupt, syscall.SIGTERM)
	go func() {
		sig := <-ch
		log.Printf("%v: leaving", sig)
		os.Exit(1)
	}()
}
