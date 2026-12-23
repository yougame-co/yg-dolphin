package main

// TURN for a go's `turn` connect entry (WIRE.md): the relay for players a direct path can't join (symmetric NAT,
// mobile CGNAT) when the go carries no OMC relay, as YouGame's doesn't. YouGame names TURN logins it already mints
// (Cloudflare Realtime TURN); any matchmaker may name its own.
//
// omc-client allocates on its own socket before the room hello, so the relayed address travels in the hello like
// any other address: the other computer's game sends to it directly. Its own game reaches the TURN server through
// a relay on 127.0.0.1 that speaks docs/RELAY.md (package relay), so every libomc build that takes OMC_RELAY
// already plays through it: no game change. Session packets stay MAC'd with the match secret; the TURN server
// and this process see ciphertext and lengths only.
//
// Minimal RFC 8656 over UDP: Allocate and Refresh with the long-term credential, CreatePermission per peer IP,
// Send and Data indications. No ChannelBind (36 bytes more per packet, well inside 1200 + headers), no TCP/TLS.

import (
	"crypto/hmac"
	"crypto/md5"
	"crypto/rand"
	"crypto/sha1"
	"encoding/binary"
	"encoding/hex"
	"errors"
	"fmt"
	"log"
	"net"
	"net/url"
	"strings"
	"sync"
	"time"

	"github.com/yougame-co/omc/relay"
)

const (
	tAllocate   = 0x003
	tRefresh    = 0x004
	tPermission = 0x008

	aUsername  = 0x0006
	aIntegrity = 0x0008
	aError     = 0x0009
	aLifetime  = 0x000D
	aPeer      = 0x0012
	aData      = 0x0013
	aRealm     = 0x0014
	aNonce     = 0x0015
	aRelayed   = 0x0016
	aTransport = 0x0019
)

// turnPermitLocal: tests against a local TURN server permit loopback peers; games never set it.
var turnPermitLocal bool

// turnEntry is a go's {kind:"turn", urls, username, credential}.
type turnEntry struct {
	urls       []string
	user, pass string
}

// turnEntryOf finds the first usable turn entry in a go's connect list (nil: none).
func turnEntryOf(g map[string]any) *turnEntry {
	conns, _ := g["connect"].([]any)
	for _, x := range conns {
		c, _ := x.(map[string]any)
		if c == nil || c["kind"] != "turn" {
			continue
		}
		e := &turnEntry{}
		e.user, _ = c["username"].(string)
		e.pass, _ = c["credential"].(string)
		us, _ := c["urls"].([]any)
		for _, u := range us {
			if s, ok := u.(string); ok && turnUDP(s) != "" {
				e.urls = append(e.urls, s)
			}
		}
		if e.user != "" && e.pass != "" && len(e.urls) > 0 && len(e.user) <= 512 && len(e.pass) <= 512 {
			return e
		}
	}
	return nil
}

// turnUDP answers host:port for a "turn:host[:port][?transport=udp]" URL, "" for any other (turns:, tcp).
func turnUDP(s string) string {
	if !strings.HasPrefix(s, "turn:") {
		return ""
	}
	rest := strings.TrimPrefix(s, "turn:")
	q := ""
	if i := strings.IndexByte(rest, '?'); i >= 0 {
		rest, q = rest[:i], rest[i+1:]
	}
	if v, err := url.ParseQuery(q); err == nil && v.Get("transport") != "" && v.Get("transport") != "udp" {
		return ""
	}
	if _, _, err := net.SplitHostPort(rest); err != nil {
		rest = net.JoinHostPort(rest, "3478")
	}
	return rest
}

type stunMsg struct {
	typ   uint16
	tx    [12]byte
	attrs map[uint16][]byte
}

func stunBuild(typ uint16, tx [12]byte, attrs [][2]any, key []byte) []byte {
	b := make([]byte, 20, 256)
	binary.BigEndian.PutUint16(b, typ)
	binary.BigEndian.PutUint32(b[4:], stunMagic)
	copy(b[8:], tx[:])
	for _, a := range attrs {
		v := a[1].([]byte)
		b = binary.BigEndian.AppendUint16(b, a[0].(uint16))
		b = binary.BigEndian.AppendUint16(b, uint16(len(v)))
		b = append(b, v...)
		for len(b)%4 != 0 {
			b = append(b, 0)
		}
	}
	if key != nil { // MESSAGE-INTEGRITY: HMAC-SHA1 over the message with its length counting the attribute itself
		binary.BigEndian.PutUint16(b[2:], uint16(len(b)-20+24))
		m := hmac.New(sha1.New, key)
		m.Write(b)
		b = binary.BigEndian.AppendUint16(b, aIntegrity)
		b = binary.BigEndian.AppendUint16(b, 20)
		b = append(b, m.Sum(nil)...)
	}
	binary.BigEndian.PutUint16(b[2:], uint16(len(b)-20))
	return b
}

func stunParse(b []byte) (*stunMsg, bool) {
	if len(b) < 20 || b[0]&0xC0 != 0 || binary.BigEndian.Uint32(b[4:]) != stunMagic {
		return nil, false
	}
	n := int(binary.BigEndian.Uint16(b[2:]))
	if 20+n > len(b) || n%4 != 0 {
		return nil, false
	}
	m := &stunMsg{typ: binary.BigEndian.Uint16(b), attrs: map[uint16][]byte{}}
	copy(m.tx[:], b[8:20])
	for i := 20; i+4 <= 20+n; {
		t, l := binary.BigEndian.Uint16(b[i:]), int(binary.BigEndian.Uint16(b[i+2:]))
		if i+4+l > 20+n {
			return nil, false
		}
		if _, dup := m.attrs[t]; !dup {
			m.attrs[t] = b[i+4 : i+4+l]
		}
		i += 4 + (l+3)&^3
	}
	return m, true
}

func xorAddr(a *net.UDPAddr) []byte {
	ip := a.IP.To4()
	v := []byte{0, 1, 0, 0, 0, 0, 0, 0}
	binary.BigEndian.PutUint16(v[2:], uint16(a.Port)^uint16(stunMagic>>16))
	binary.BigEndian.PutUint32(v[4:], binary.BigEndian.Uint32(ip)^stunMagic)
	return v
}

func unxorAddr(v []byte) *net.UDPAddr {
	if len(v) != 8 || v[1] != 1 {
		return nil
	}
	ip := make(net.IP, 4)
	binary.BigEndian.PutUint32(ip, binary.BigEndian.Uint32(v[4:])^stunMagic)
	return &net.UDPAddr{IP: ip, Port: int(binary.BigEndian.Uint16(v[2:]) ^ uint16(stunMagic>>16))}
}

// turnClient is one allocation on one TURN server.
type turnClient struct {
	c                  *net.UDPConn
	srv                *net.UDPAddr
	user, pass         string
	mu                 sync.Mutex
	realm, nonce       string
	key                []byte
	pending            map[[12]byte]chan *stunMsg
	permitted          map[string]bool
	relayed            *net.UDPAddr
	onData             func(p []byte, from *net.UDPAddr)
	done               chan struct{}
	lifetime           time.Duration
	refreshAt, permsAt time.Time
}

func turnAllocate(e *turnEntry) (*turnClient, error) {
	var last error
	for _, u := range e.urls {
		hp := turnUDP(u)
		srv, err := net.ResolveUDPAddr("udp4", hp)
		if err != nil {
			last = err
			continue
		}
		c, err := net.ListenUDP("udp4", nil)
		if err != nil {
			return nil, err
		}
		t := &turnClient{c: c, srv: srv, user: e.user, pass: e.pass, pending: map[[12]byte]chan *stunMsg{},
			permitted: map[string]bool{}, done: make(chan struct{})}
		go t.read()
		r, err := t.request(tAllocate, [][2]any{{uint16(aTransport), []byte{17, 0, 0, 0}}})
		if err == nil {
			if t.relayed = unxorAddr(r.attrs[aRelayed]); t.relayed == nil {
				err = errors.New("no relayed address")
			}
		}
		if err != nil {
			t.close()
			last = fmt.Errorf("%s: %w", hp, err)
			continue
		}
		t.lifetime = 600 * time.Second
		if v := r.attrs[aLifetime]; len(v) == 4 {
			t.lifetime = time.Duration(binary.BigEndian.Uint32(v)) * time.Second
		}
		go t.keep()
		return t, nil
	}
	if last == nil {
		last = errors.New("no usable URL")
	}
	return nil, last
}

func (t *turnClient) close() {
	select {
	case <-t.done:
	default:
		close(t.done)
		t.c.Close()
	}
}

func (t *turnClient) read() {
	buf := make([]byte, 2048)
	for {
		n, from, err := t.c.ReadFromUDP(buf)
		if err != nil {
			return
		}
		if !from.IP.Equal(t.srv.IP) || from.Port != t.srv.Port {
			continue
		}
		m, ok := stunParse(buf[:n])
		if !ok {
			continue
		}
		if m.typ == 0x0017 { // Data indication
			t.mu.Lock()
			fn := t.onData
			t.mu.Unlock()
			if p, from := m.attrs[aData], unxorAddr(m.attrs[aPeer]); p != nil && from != nil && fn != nil {
				fn(append([]byte(nil), p...), from)
			}
			continue
		}
		if m.typ&0x0100 == 0 { // not a response
			continue
		}
		t.mu.Lock()
		ch := t.pending[m.tx]
		delete(t.pending, m.tx)
		t.mu.Unlock()
		if ch != nil {
			ch <- m
		}
	}
}

// request sends one authenticated request (learning realm and nonce from a 401, a new nonce from a 438),
// resending it every 300 ms up to 7 times.
func (t *turnClient) request(method uint16, attrs [][2]any) (*stunMsg, error) {
	for try := 0; try < 3; try++ {
		var tx [12]byte
		rand.Read(tx[:])
		all := attrs
		t.mu.Lock()
		key := t.key
		if key != nil {
			all = append(append([][2]any{}, attrs...), [2]any{uint16(aUsername), []byte(t.user)},
				[2]any{uint16(aRealm), []byte(t.realm)}, [2]any{uint16(aNonce), []byte(t.nonce)})
		}
		ch := make(chan *stunMsg, 1)
		t.pending[tx] = ch
		t.mu.Unlock()
		b := stunBuild(method, tx, all, key)
		var r *stunMsg
		for i := 0; i < 7 && r == nil; i++ {
			t.c.WriteToUDP(b, t.srv)
			select {
			case r = <-ch:
			case <-time.After(300 * time.Millisecond):
			case <-t.done:
				return nil, errors.New("closed")
			}
		}
		if r == nil {
			t.mu.Lock()
			delete(t.pending, tx)
			t.mu.Unlock()
			return nil, errors.New("no answer")
		}
		if r.typ&0x0110 == 0x0100 {
			return r, nil
		}
		code := 0
		if v := r.attrs[aError]; len(v) >= 4 {
			code = int(v[2]&7)*100 + int(v[3])
		}
		if code == 401 || code == 438 {
			t.mu.Lock()
			if v := r.attrs[aRealm]; v != nil {
				t.realm = string(v)
			}
			if v := r.attrs[aNonce]; v != nil {
				t.nonce = string(v)
			}
			h := md5.Sum([]byte(t.user + ":" + t.realm + ":" + t.pass)) // RFC 8489 long-term key
			t.key = h[:]
			t.mu.Unlock()
			if code == 401 && key != nil && t.realm != "" && try > 0 {
				return nil, errors.New("TURN refused the login")
			}
			continue
		}
		return nil, fmt.Errorf("TURN error %d", code)
	}
	return nil, errors.New("TURN refused the login")
}

// permit lets these peers' IPs send to the relayed address (TURN permissions are by IP, so a symmetric NAT's
// changing ports don't matter). One request per IP: a refused (private) address must not sink the others.
func (t *turnClient) permit(ips []net.IP) {
	for _, ip := range ips {
		ip4 := ip.To4()
		if ip4 == nil || (!turnPermitLocal && (ip4.IsLoopback() || ip4.IsPrivate() || ip4.IsLinkLocalUnicast())) || ip4.IsUnspecified() {
			continue
		}
		t.mu.Lock()
		t.permitted[ip4.String()] = true
		t.mu.Unlock()
		if _, err := t.request(tPermission, [][2]any{{uint16(aPeer), xorAddr(&net.UDPAddr{IP: ip4, Port: 1})}}); err != nil {
			log.Printf("turn: permission for a peer address refused: %v", err)
		}
	}
	t.mu.Lock()
	t.permsAt = time.Now()
	t.mu.Unlock()
}

// keep refreshes the allocation at half its lifetime and the permissions every 4 minutes (they last 5).
func (t *turnClient) keep() {
	t.refreshAt = time.Now()
	for {
		select {
		case <-t.done:
			return
		case <-time.After(10 * time.Second):
		}
		now := time.Now()
		if now.Sub(t.refreshAt) >= t.lifetime/2 {
			t.refreshAt = now
			if _, err := t.request(tRefresh, [][2]any{{uint16(aLifetime), []byte{0, 0, 0x02, 0x58}}}); err != nil {
				log.Printf("turn: refresh: %v", err)
			}
		}
		t.mu.Lock()
		due := !t.permsAt.IsZero() && now.Sub(t.permsAt) >= 4*time.Minute
		var ips []net.IP
		for s := range t.permitted {
			ips = append(ips, net.ParseIP(s))
		}
		t.mu.Unlock()
		if due {
			t.permit(ips)
		}
	}
}

// send hands p to the TURN server for `to` (a Send indication; no answer, no auth).
func (t *turnClient) send(p []byte, to *net.UDPAddr) {
	var tx [12]byte
	rand.Read(tx[:])
	t.c.WriteToUDP(stunBuild(0x0016, tx, [][2]any{{uint16(aPeer), xorAddr(to)}, {uint16(aData), p}}, nil), t.srv)
}

// turnBridge is the relay on 127.0.0.1 the game joins as OMC_RELAY. It seats the TURN side as the other machine,
// so package relay does the join, cookie and forwarding exactly as omc-relay does.
type turnBridge struct {
	t     *turnClient
	lc    *net.UDPConn
	rs    *relay.Server
	virt  *net.UDPAddr
	peers []*net.UDPAddr // the other computer's addresses from its hello, tried until one is heard through TURN
	mu    sync.Mutex
	heard *net.UDPAddr
	at    time.Time
}

// startTurnBridge answers the OMC_RELAY address and hex key for this match's game.
func startTurnBridge(t *turnClient, tid []byte, machine int, peers []string) (string, string, error) {
	lc, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		return "", "", err
	}
	secret := make([]byte, 32)
	rand.Read(secret)
	b := &turnBridge{t: t, lc: lc, rs: relay.New(secret), virt: &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1), Port: 1}}
	for _, p := range peers {
		if a, err := net.ResolveUDPAddr("udp4", p); err == nil && a.IP.To4() != nil {
			b.peers = append(b.peers, a)
		}
	}
	key := relay.Key(secret, tid)
	other := byte(1 - machine)
	out, _ := b.rs.Handle(relay.JoinPacket(relay.Join, tid, other, nil, key), b.virt)
	if len(out) != 7+len(tid)+1+8+8 {
		lc.Close()
		return "", "", errors.New("local relay refused the join")
	}
	cookie := out[8+len(tid) : 16+len(tid)]
	if out, _ = b.rs.Handle(relay.JoinPacket(relay.Join, tid, other, cookie, key), b.virt); len(out) < 6 || out[5] != relay.Joined {
		lc.Close()
		return "", "", errors.New("local relay refused the join")
	}
	t.mu.Lock()
	defer t.mu.Unlock()
	t.onData = func(p []byte, from *net.UDPAddr) {
		b.mu.Lock()
		b.heard, b.at = from, time.Now()
		b.mu.Unlock()
		if out, to := b.rs.Handle(p, b.virt); out != nil && to != nil {
			lc.WriteToUDP(out, to)
		}
	}
	go func() {
		buf := make([]byte, 2048)
		for {
			n, from, err := lc.ReadFromUDP(buf)
			if err != nil {
				return
			}
			out, to := b.rs.Handle(buf[:n], from)
			switch {
			case out == nil || to == nil:
			case to.IP.Equal(b.virt.IP) && to.Port == b.virt.Port:
				b.mu.Lock()
				heard := b.heard
				if time.Since(b.at) > 3*time.Second {
					heard = nil // not heard lately: every address again
				}
				b.mu.Unlock()
				if heard != nil {
					t.send(out, heard)
				} else {
					for _, a := range b.peers {
						t.send(out, a)
					}
				}
			default:
				lc.WriteToUDP(append([]byte(nil), out...), to)
			}
		}
	}()
	return lc.LocalAddr().String(), hex.EncodeToString(key), nil
}

// One allocation, one local OMCP seat, one virtual seat and independent
// destination list per remote. A TURN packet can reach only the local game.
func (m *meshGrant) startTurn(t *turnClient, targets map[int][]*net.UDPAddr) error {
	lc, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		return errors.New("cannot open OMC1 local relay")
	}
	secret := make([]byte, 32)
	rand.Read(secret)
	rs := relay.New(secret)
	n := byte(len(m.peers))
	localKey := relay.SeatKey(secret, m.id, byte(m.local), n)
	virt := make(map[int]*net.UDPAddr)
	dest := make(map[*net.UDPAddr]int)
	for i := range targets {
		a := &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1), Port: 1 + i}
		virt[i], dest[a] = a, i
		key := relay.SeatKey(secret, m.id, byte(i), n)
		var cookie []byte
		for _, typ := range []byte{relay.Cookie, relay.Joined} {
			out, _ := rs.Handle(relay.JoinPacketV1(relay.Join, m.id, byte(i), n, cookie, key), a)
			if len(out) != 41 || out[5] != typ {
				lc.Close()
				return errors.New("cannot seat OMC1 TURN peer")
			}
			cookie = out[25:33]
		}
		m.peers[i].relay = lc.LocalAddr().(*net.UDPAddr).AddrPort()
		m.peers[i].key = localKey
	}
	t.mu.Lock()
	t.onData = func(p []byte, from *net.UDPAddr) {
		if len(p) < 34 || len(p) > relay.Packet || string(p[:4]) != "OMC1" || int(p[25]) != m.local {
			return
		}
		i := int(p[24])
		for _, a := range targets[i] {
			if from.IP.Equal(a.IP) && from.Port == a.Port {
				if out, to := rs.Handle(p, virt[i]); out != nil && to != nil {
					lc.WriteToUDP(out, to)
				}
				return
			}
		}
	}
	t.mu.Unlock()
	go func() {
		buf := make([]byte, relay.Packet+1)
		defer lc.Close()
		for {
			count, from, err := lc.ReadFromUDP(buf)
			if err != nil {
				return
			}
			out, to := rs.Handle(buf[:count], from)
			if out == nil || to == nil {
				continue
			}
			if i, ok := dest[to]; ok {
				for _, a := range targets[i] {
					t.send(out, a)
				}
			} else {
				lc.WriteToUDP(out, to)
			}
		}
	}()
	go func() { <-t.done; lc.Close() }()
	return nil
}
