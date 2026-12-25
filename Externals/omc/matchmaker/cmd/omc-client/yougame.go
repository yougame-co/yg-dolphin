package main

// YouGame's queue without a site ticket (-yougame-site / -yougame-game: the signed guest queue, POST
// <issuer.json matchmaker>/queue), and the room bridge that turns YouGame's go into a match a game can play.
//
// YouGame's go names a room (`room`, `slot`) and carries no secret and no addresses, because YouGame's own games
// connect through that room. omc-client uses the room only to signal: machine 0 sends a fresh secret, both send the
// addresses the game will listen on (its own, plus the public one a matchmaker's probe saw), and the host's game
// secret travels as `pass`, as it does on the reference matchmaker. Then the game plays exactly as after any other
// go. YouGame's go carries no OMC relay; when it names TURN logins (a `turn` entry), turn.go relays through them.

import (
	"context"
	"crypto/ed25519"
	"crypto/rand"
	"crypto/sha256"
	"encoding/base64"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"net/url"
	"os"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/coder/websocket"
	"github.com/yougame-co/omc/matchmaker/omcfmt"
)

var (
	ygSite, ygGame, ygPool, ygMode string    // -yougame-site, -yougame-game, -yougame-pool, -yougame-mode
	ygBuild                        string    // -yougame-build: the game's name and version as its HELLO gives it
	seenPublic                     [][6]byte // the address a matchmaker's probe saw this computer's game port as
	seenMu                         sync.Mutex
	ygBr                           *ygRoom     // the room of a YouGame go, once handOff opened it
	ygPeer                         string      // the room sender id of the other computer, from its hello
	ygTurn                         *turnClient // the go's turn entry, allocated before the hello; nil = none
	ygTurnPeers                    []string    // the other computer's addresses, for TURN until one is heard
)

const ygUA = "Mozilla/5.0 (compatible; omc-client)" // YouGame's API firewall wants a browser-like agent

// ygHeaders signs a YouGame queue request (or socket upgrade, with an empty body) with the session key:
// "omc queue1" ‖ url ‖ 0 ‖ time ‖ 0 ‖ nonce ‖ 0 ‖ SHA-256(body).
func ygHeaders(session ed25519.PrivateKey, u string, body []byte) http.Header {
	nb := make([]byte, 18)
	rand.Read(nb)
	n := base64.RawURLEncoding.EncodeToString(nb)
	t := strconv.FormatInt(time.Now().Unix()+skew, 10)
	h := sha256.Sum256(body)
	msg := u + "\x00" + t + "\x00" + n + "\x00" + string(h[:])
	hd := http.Header{}
	hd.Set("User-Agent", ygUA)
	hd.Set("omc-time", t)
	hd.Set("omc-nonce", n)
	hd.Set("omc-session", b64.EncodeToString(session.Public().(ed25519.PublicKey)))
	hd.Set("omc-sig", b64.EncodeToString(omcfmt.Sign(session, "omc queue1", []byte(msg))))
	return hd
}

func ygSeats(players []ed25519.PrivateKey, session ed25519.PrivateKey, notAfter uint64) []map[string]any {
	var seats []map[string]any
	for _, row := range delegatedRows(players, session, notAfter) {
		seats = append(seats, map[string]any{"player": row[:32], "notAfter": notAfter, "delegation": row[40:]})
	}
	return seats
}

// ygGuestQueue queues this computer at YouGame as a guest (no account) and answers the socket URL with the
// headers to open it with. The pool is the listing's for -yougame-mode (and -yougame-pool) plus -channel.
func ygGuestQueue(session ed25519.PrivateKey, players []ed25519.PrivateKey, notAfter uint64, queue *Queue, issuers map[*Queue][]byte) (string, http.Header, error) {
	site := strings.TrimRight(ygSite, "/")
	if !strings.HasPrefix(site, "https://") {
		return "", nil, errors.New("YouGame signalling requires HTTPS")
	}
	base := site + "/api/omc"
	req, _ := http.NewRequest("GET", site+"/.well-known/omc/issuer.json", nil)
	req.Header.Set("User-Agent", ygUA)
	if r, err := signalling.Do(req); err == nil {
		var iss struct {
			Matchmaker string
			Keys       []struct{ Key string }
		}
		json.NewDecoder(io.LimitReader(r.Body, 1<<20)).Decode(&iss)
		r.Body.Close()
		if len(iss.Keys) > 0 {
			issuers[queue], _ = hex.DecodeString(iss.Keys[0].Key)
		}
		if iss.Matchmaker != "" {
			if !strings.HasPrefix(iss.Matchmaker, "https://") {
				return "", nil, errors.New("YouGame queue requires HTTPS")
			}
			base = strings.TrimRight(iss.Matchmaker, "/")
		}
	}
	fp, _ := hex.DecodeString(fpHex)
	sp := session.Public().(ed25519.PublicKey)
	pool := queuePool(ygMode, b64.EncodeToString(fp))
	if channel != "" {
		pool["channel"] = channel
	}
	if ygPool != "" {
		pool["name"] = ygPool
	}
	q := map[string]any{"game": ygGame, "pool": pool, "identities": []map[string]any{{
		"session": b64.EncodeToString(sp),
		"seats":   ygSeats(players, session, notAfter),
	}}}
	// The pool's build pair record only (<example code>): never matched or rated on. At most 64 bytes.
	if b := ygBuild; b != "" {
		if len(b) > 64 {
			b = b[:64]
		}
		q["build"] = b
	}
	body, _ := json.Marshal(q)
	for try := 0; try < 4; try++ {
		req, _ := http.NewRequest("POST", base+"/queue", strings.NewReader(string(body)))
		req.Header = ygHeaders(session, base+"/queue", body)
		req.Header.Set("Content-Type", "application/json")
		r, err := signalling.Do(req)
		if err != nil {
			return "", nil, err
		}
		var j map[string]any
		json.NewDecoder(io.LimitReader(r.Body, 1<<20)).Decode(&j)
		r.Body.Close()
		switch {
		case r.StatusCode == 401 && j["code"] == "clock":
			skew = int64(num(j["time"])) - time.Now().Unix()
			continue
		case r.StatusCode == 429 || r.StatusCode == 503:
			log.Printf("yougame: queue %d, waiting", r.StatusCode)
			time.Sleep(map[bool]time.Duration{true: 61 * time.Second, false: 10 * time.Second}[r.StatusCode == 429])
			continue
		case r.StatusCode >= 300:
			delete(j, "socket")
			return "", nil, fmt.Errorf("queue: HTTP %d %v", r.StatusCode, j)
		}
		sock, _ := j["socket"].(string) // holds a ticket: never logged
		if sock == "" {
			return "", nil, errors.New("queue: no socket in the answer")
		}
		log.Printf("yougame: queued %v (guest, %s %s)", j["queue"], ygGame, ygMode)
		return sock, ygHeaders(session, sock, []byte{}), nil
	}
	return "", nil, errors.New("queue: refused four times")
}

// ygRoom is the room a YouGame go names, used only to signal (messages `{"t":"msg","d":{"omc":…}}`).
type ygRoom struct {
	c   *websocket.Conn
	ctx context.Context
	wmu sync.Mutex
	in  chan map[string]any
}

// ygOpenRoom joins the go's room on the queue socket's host with the queue socket's own ticket (YouGame's native
// contract: "open again with the same ticket and room"), else the go's room ticket.
func ygOpenRoom(ctx context.Context, q *Queue, g map[string]any) (*ygRoom, error) {
	u, err := url.Parse(q.URL)
	if err != nil {
		return nil, err
	}
	tickets := []string{u.Query().Get("ticket")}
	if t, _ := g["site_ticket"].(string); t != "" {
		tickets = append(tickets, t)
	}
	var last error
	for _, t := range tickets {
		r := *u
		r.Path = "/room/" + fmt.Sprint(g["room"])
		r.RawQuery = "ticket=" + url.QueryEscape(t)
		h := http.Header{}
		h.Set("User-Agent", ygUA)
		dctx, cancel := context.WithTimeout(ctx, 10*time.Second) // a handshake that never finishes doesn't hold the go
		c, err := dialSignalling(dctx, r.String(), h)
		cancel()
		if err != nil {
			last = errors.New("room refused the ticket") // the error text holds the URL, and so the ticket
			continue
		}
		c.SetReadLimit(1 << 20)
		room := &ygRoom{c: c, ctx: ctx, in: make(chan map[string]any, 16)}
		go func() {
			for {
				_, b, err := c.Read(ctx)
				if err != nil {
					close(room.in)
					return
				}
				var m struct {
					T    string         `json:"t"`
					From any            `json:"from"`
					D    map[string]any `json:"d"`
				}
				if json.Unmarshal(b, &m) == nil && m.T == "msg" && m.D["omc"] != nil {
					m.D["_from"] = fmt.Sprint(m.From) // the room's sender id: hello and pass count only from one peer
					select {
					case room.in <- m.D:
					default: // nobody reads any more (the game plays): drop it rather than stop answering the socket
					}
				}
			}
		}()
		return room, nil
	}
	return nil, last
}

func (r *ygRoom) send(d map[string]any) {
	b, _ := json.Marshal(map[string]any{"t": "msg", "d": d})
	r.wmu.Lock()
	r.c.Write(r.ctx, websocket.MessageText, b)
	r.wmu.Unlock()
}

// ygBridge fills a YouGame go with what the rest of handOff reads from an OMC go: `secret` (made by machine 0)
// and the other machine's `connect` entries (direct only). It exits 2 after didnt-start when the other side never
// answers in the room.
func ygBridge(ctx context.Context, q *Queue, g map[string]any) {
	machine := int(num(g["machine"]))
	fail := func(why string) {
		log.Printf("game did not start (%s): telling the matchmaker", why)
		saidDidntStart.Store(true)
		q.Send(map[string]any{"type": "didnt-start", "proposal": g["proposal"]})
		time.Sleep(500 * time.Millisecond)
		os.Exit(2)
	}
	room, err := ygOpenRoom(ctx, q, g)
	if err != nil {
		fail("YouGame room: " + err.Error())
	}
	ygBr = room
	// A turn entry: allocate now, so the relayed address goes in the hello with the others (turn.go).
	if e := turnEntryOf(g); e != nil {
		if t, err := turnAllocate(e); err != nil {
			log.Printf("turn: no allocation (%v): direct paths only", err)
		} else {
			ygTurn = t
			log.Printf("turn: relayed address %v", t.relayed)
		}
	}
	var mine []string
	fmtAddr := func(a [6]byte) string {
		return fmt.Sprintf("%d.%d.%d.%d:%d", a[0], a[1], a[2], a[3], binary.BigEndian.Uint16(a[4:]))
	}
	seenMu.Lock()
	for _, a := range seenPublic {
		mine = append(mine, fmtAddr(a))
	}
	seenMu.Unlock()
	for _, a := range localAddrs(udpPort) {
		mine = append(mine, fmtAddr(a))
	}
	var secret []byte
	if machine == 0 {
		secret = make([]byte, 16)
		rand.Read(secret)
	}
	var peer map[string]any
	heardBack := false
	tick := time.NewTicker(500 * time.Millisecond)
	defer tick.Stop()
	deadline := time.After(30 * time.Second)
	var settle <-chan time.Time
	hello := func() {
		d := map[string]any{"omc": "hello", "v": 1, "machine": machine, "addrs": mine, "heard": peer != nil}
		if ygTurn != nil { // its own field, never in addrs: libomc counts anything not from its relay as direct
			d["turn"] = ygTurn.relayed.String()
		}
		if secret != nil {
			d["secret"] = hex.EncodeToString(secret)
		}
		room.send(d)
	}
	hello()
	for !(peer != nil && heardBack) {
		select {
		case d, ok := <-room.in:
			if !ok {
				fail("YouGame room closed before the other computer answered")
			}
			if d["omc"] != "hello" || int(num(d["machine"])) == machine || (peer != nil && d["_from"] != peer["_from"]) {
				continue
			}
			if peer == nil {
				peer = d
				settle = time.After(2 * time.Second) // it may have stopped saying hello once it heard ours
				hello()
			}
			if d["heard"] == true {
				heardBack = true
			}
		case <-tick.C:
			hello()
		case <-settle:
			heardBack = true
		case <-deadline:
			fail("the other computer never answered in the YouGame room")
		}
	}
	if machine != 0 {
		if secret, err = hex.DecodeString(fmt.Sprint(peer["secret"])); err != nil || len(secret) < 16 {
			fail("machine 0 sent no secret in the YouGame room")
		}
	}
	var conns []any
	var ips []net.IP
	addrs, _ := peer["addrs"].([]any)
	for _, a := range addrs {
		if s, ok := a.(string); ok {
			conns = append(conns, map[string]any{"machine": num(peer["machine"]), "kind": "direct", "address": s})
			if ua, err := net.ResolveUDPAddr("udp4", s); err == nil {
				ips = append(ips, ua.IP)
				ygTurnPeers = append(ygTurnPeers, s)
			}
		}
	}
	// The other side's relayed address. With TURN of our own, only our local relay talks to it, bridge to bridge, so
	// both games see that path as the relay and libomc keeps direct for a true direct path (a relayed address in the
	// direct list passes as direct, wins the race and adds Cloudflare's round trip: 32 ms became 70, 12-07). Without
	// TURN of our own, the game sends to it as a last direct entry.
	if pt, _ := peer["turn"].(string); pt != "" {
		if ua, err := net.ResolveUDPAddr("udp4", pt); err == nil {
			ips = append(ips, ua.IP)
			if ygTurn != nil {
				ygTurnPeers = []string{pt}
			} else {
				conns = append(conns, map[string]any{"machine": num(peer["machine"]), "kind": "direct", "address": pt})
			}
		}
	}
	if ygTurn != nil {
		ygTurn.permit(ips) // before either game starts, so its first packet to our relayed address gets through
	}
	ygPeer, _ = peer["_from"].(string)
	g["secret"] = b64.EncodeToString(secret)
	g["connect"] = conns
	log.Printf("yougame room: machine %d, the other computer's addresses %v (TURN: %v)", machine, addrs, ygTurn != nil)
}

// A trusted room go supplies the ordered mapping to connection IDs. A peer
// claiming another machine number in a broadcast cannot change that mapping.
func (m *meshGrant) signal(ctx context.Context, q *Queue, g map[string]any) error {
	ids, _ := g["connections"].([]any)
	if len(ids) != len(m.peers) {
		return errors.New("missing OMC1 room connections")
	}
	byID := map[string]int{}
	for i, id := range ids {
		s, ok := id.(string)
		if _, dup := byID[s]; !ok || s == "" || dup {
			return errors.New("invalid OMC1 room connections")
		}
		byID[s] = i
	}
	room, err := ygOpenRoom(ctx, q, g)
	if err != nil {
		return errors.New("OMC1 room unavailable")
	}
	var turn *turnClient
	if e := turnEntryOf(g); e != nil {
		turn, _ = turnAllocate(e)
	}
	seenMu.Lock()
	mine := append([][6]byte(nil), seenPublic...)
	seenMu.Unlock()
	var addrs []string
	for _, a := range append(mine, localAddrs(udpPort)...) {
		addrs = append(addrs, fmt.Sprintf("%d.%d.%d.%d:%d", a[0], a[1], a[2], a[3], binary.BigEndian.Uint16(a[4:])))
	}
	tid := hex.EncodeToString(m.id)
	all := (1 << len(m.peers)) - 1
	heard, confirmed := 1<<m.local, 1<<m.local
	hello := func() {
		d := map[string]any{"omc": "hello", "wire": "OMC1", "ticket_id": tid, "machine": m.local, "addrs": addrs, "heard": heard}
		if turn != nil {
			d["turn"] = turn.relayed.String()
		}
		room.send(d)
	}
	targets := make(map[int][]*net.UDPAddr)
	ticker := time.NewTicker(500 * time.Millisecond)
	defer ticker.Stop()
	timeout := time.After(30 * time.Second)
	hello()
	for heard != all || confirmed != all {
		select {
		case d, ok := <-room.in:
			if !ok {
				return errors.New("OMC1 room closed")
			}
			from, known := byID[fmt.Sprint(d["_from"])]
			id, valid := machineID(d["machine"], len(m.peers))
			if !known || !valid || id != from || id == m.local || d["omc"] != "hello" || d["wire"] != "OMC1" || d["ticket_id"] != tid {
				continue
			}
			if heard&(1<<id) == 0 {
				p := &m.peers[id]
				direct, _ := d["addrs"].([]any)
				for _, a := range direct {
					p.candidate(meshAddr(a))
				}
				remote := meshAddr(d["turn"])
				if !p.relay.IsValid() {
					switch {
					case turn != nil && remote.IsValid():
						targets[id] = []*net.UDPAddr{net.UDPAddrFromAddrPort(remote)}
					case turn != nil:
						for _, a := range p.direct {
							targets[id] = append(targets[id], net.UDPAddrFromAddrPort(a))
						}
					case remote.IsValid():
						p.relay = remote
					}
				}
				heard |= 1 << id
				hello()
			}
			if mask, ok := machineID(d["heard"], all+1); ok && mask&(1<<m.local) != 0 {
				confirmed |= 1 << id
			}
		case <-ticker.C:
			hello()
		case <-timeout:
			return errors.New("incomplete OMC1 room candidate exchange")
		}
	}
	hello()
	if turn != nil {
		if len(targets) == 0 {
			turn.close()
			return nil
		}
		var ips []net.IP
		for _, list := range targets {
			for _, a := range list {
				ips = append(ips, a.IP)
			}
		}
		turn.permit(ips)
		if err := m.startTurn(turn, targets); err != nil {
			turn.close()
			return err
		}
	}
	return nil
}
