// Package relay is the OMC relay (docs/RELAY.md): it carries one match's packets between its
// computers when no direct path opens. It routes by header. Only the endpoints
// have the keys to authenticate game packets. No dependencies.
//
// SPDX-License-Identifier: MIT OR Apache-2.0
package relay

import (
	"bytes"
	"crypto/hmac"
	"crypto/sha256"
	"encoding/binary"
	"net"
	"sync"
	"time"
)

const (
	Join   = 3
	Joined = 4
	// Cookie answers a join that has no cookie, or one for another address or an old minute.
	Cookie = 5
	// Packet is the largest packet carried, as libomc's OMC_PACKET.
	Packet = 1200
	// Idle is how long a match is kept with no packet from either side.
	Idle = 2 * time.Minute
	// PerSecond caps the packets one computer may send through the relay each second.
	PerSecond = 1000
	// MaxMatches caps the matches held at once.
	MaxMatches = 100000
	MaxPeers   = 4
)

// Key is the relay key a matchmaker puts in go for one match, from the secret it shares with the relay.
func Key(secret, id []byte) []byte {
	m := hmac.New(sha256.New, secret)
	m.Write([]byte("omc relay1"))
	m.Write(id)
	return m.Sum(nil)
}

// SeatKey binds an OMC1 reservation to one machine and the committed size.
func SeatKey(secret, id []byte, peer, n byte) []byte {
	m := hmac.New(sha256.New, secret)
	m.Write([]byte("omc1 relay"))
	m.Write(id)
	m.Write([]byte{peer, n})
	return m.Sum(nil)
}

// JoinPacketV1 encodes OMCP version 1. The same seat key authenticates all three types.
func JoinPacketV1(typ byte, id []byte, peer, n byte, cookie, key []byte) []byte {
	if len(id) != 16 || n < 2 || n > MaxPeers || peer >= n || len(key) != 32 || (cookie != nil && len(cookie) != 8) {
		return nil
	}
	return joinPacket(typ, id, peer, n, cookie, key)
}

// JoinPacket builds a join (game to relay), joined or cookie (relay to game): "OMCP", 0, type, u8 id
// length, id, machine u8, cookie[8], then the first 8 bytes of HMAC-SHA256(key, everything before).
// A nil cookie is eight zeros.
func JoinPacket(typ byte, id []byte, machine byte, cookie, key []byte) []byte {
	return joinPacket(typ, id, machine, 0, cookie, key)
}

func joinPacket(typ byte, id []byte, machine, n byte, cookie, key []byte) []byte {
	b := append([]byte{'O', 'M', 'C', 'P', 0, typ, byte(len(id))}, id...)
	b = append(b, machine)
	if n != 0 {
		b[4] = 1
		b = append(b, n)
	}
	if cookie == nil {
		cookie = make([]byte, 8)
	}
	b = append(b, cookie[:8]...)
	m := hmac.New(sha256.New, key)
	m.Write(b)
	return append(b, m.Sum(nil)[:8]...)
}

// cookie proves a join came from the address it says, so a player can't seat another computer's
// address and have the match's packets sent there: HMAC-SHA256(secret, "omc cookie1" ‖ ip4 ‖ port ‖
// u8 id length ‖ id ‖ machine ‖ u64 minute), first 8 bytes. Good this minute and the one before.
func (s *Server) cookie(from *net.UDPAddr, id []byte, machine byte, minute int64) []byte {
	return s.seatCookie(from, id, machine, 0, minute)
}

func (s *Server) seatCookie(from *net.UDPAddr, id []byte, machine, n byte, minute int64) []byte {
	m := hmac.New(sha256.New, s.secret)
	if n == 0 {
		m.Write([]byte("omc cookie1"))
	} else {
		m.Write([]byte("omc1 cookie"))
	}
	m.Write(from.IP.To4())
	m.Write([]byte{byte(from.Port >> 8), byte(from.Port)})
	if n == 0 {
		m.Write([]byte{byte(len(id))})
	}
	m.Write(id)
	m.Write([]byte{machine})
	if n != 0 {
		m.Write([]byte{n})
	}
	binary.Write(m, binary.BigEndian, uint64(minute))
	return m.Sum(nil)[:8]
}

type side struct {
	addr *net.UDPAddr
}

// rate counts one machine's packets this second, joins included. It belongs to the seat, not the
// address, so taking the seat again doesn't start a new count.
type rate struct {
	sec   int64
	count int
}

func (r *rate) take(now time.Time) bool {
	if sec := now.Unix(); sec != r.sec {
		r.sec, r.count = sec, 0
	}
	r.count++
	return r.count <= PerSecond
}

type match struct {
	id    string
	peers byte // zero for legacy reservations
	at    [MaxPeers]*side
	rate  [MaxPeers]rate
	last  time.Time
}

type seat struct {
	m       *match
	machine byte
}
type route struct{ address, prefix string }

func (m *match) route(a *net.UDPAddr) route {
	k := route{address: a.String()}
	if m.peers != 0 {
		k.prefix = m.id[:8]
	}
	return k
}

type Server struct {
	secret []byte
	mu     sync.Mutex
	byID   map[string]*match
	byAddr map[route]seat
	now    func() time.Time
}

func New(secret []byte) *Server {
	return &Server{secret: secret, byID: map[string]*match{}, byAddr: map[route]seat{}, now: time.Now}
}

// Handle takes one packet from `from` and returns where to send what (nil: nothing).
func (s *Server) Handle(p []byte, from *net.UDPAddr) (out []byte, to *net.UDPAddr) {
	if len(p) > Packet || from.IP.To4() == nil {
		return nil, nil
	}
	now := s.now()
	s.mu.Lock()
	defer s.mu.Unlock()
	if len(p) >= 4 && string(p[:4]) == "OMCP" {
		return s.join(p, from, now)
	}
	k := route{address: from.String()}
	if len(p) >= 4 && string(p[:4]) == "OMC1" {
		if len(p) < 34 {
			return nil, nil
		}
		k.prefix = string(p[8:16])
	}
	a, ok := s.byAddr[k]
	if !ok || !a.m.rate[a.machine].take(now) {
		return nil, nil
	}
	dst := 1 - a.machine
	if a.m.peers != 0 {
		dst = p[25]
		if p[24] != a.machine || dst == a.machine || dst >= a.m.peers {
			return nil, nil
		}
	}
	other := a.m.at[dst]
	if other == nil {
		return nil, nil
	}
	a.m.last = now
	return p, other.addr
}

func (s *Server) join(p []byte, from *net.UDPAddr, now time.Time) ([]byte, *net.UDPAddr) {
	if len(p) < 25 || p[4] > 1 || p[5] != Join || p[6] < 1 || p[6] > 64 || len(p) != 7+int(p[6])+1+int(p[4])+16 {
		return nil, nil
	}
	id, machine, got := p[7:7+p[6]], p[7+p[6]], p[len(p)-16:len(p)-8]
	var n byte
	var key []byte
	if p[4] == 1 {
		if len(id) != 16 {
			return nil, nil
		}
		n = p[24]
		if n < 2 || n > MaxPeers || machine >= n {
			return nil, nil
		}
		key = SeatKey(s.secret, id, machine, n)
	} else {
		if machine > 1 {
			return nil, nil
		}
		key = Key(s.secret, id)
	}
	if !hmac.Equal(joinPacket(Join, id, machine, n, got, key), p) {
		return nil, nil
	}
	m := s.byID[string(id)]
	if m != nil && (m.peers != n || !m.rate[machine].take(now)) {
		return nil, nil
	}
	minute := now.Unix() / 60
	want := s.seatCookie(from, id, machine, n, minute)
	if !hmac.Equal(got, want) && !hmac.Equal(got, s.seatCookie(from, id, machine, n, minute-1)) {
		return joinPacket(Cookie, id, machine, n, want, key), from
	}
	fresh := m == nil
	if fresh {
		if len(s.byID) >= MaxMatches {
			return nil, nil
		}
		m = &match{id: string(id), peers: n}
		m.rate[machine].take(now)
	}
	k := m.route(from)
	if prev, ok := s.byAddr[k]; ok && (prev.m != m || prev.machine != machine) {
		// Never replace a live route with an ambiguous OMC1 session prefix.
		if n != 0 {
			return nil, nil
		}
		prev.m.at[prev.machine] = nil
	}
	if fresh {
		s.byID[m.id] = m
	}
	if old := m.at[machine]; old != nil {
		delete(s.byAddr, m.route(old.addr))
	}
	m.at[machine] = &side{addr: from}
	m.last = now
	s.byAddr[k] = seat{m, machine}
	return joinPacket(Joined, id, machine, n, got, key), from
}

// Sweep drops matches idle for longer than Idle.
func (s *Server) Sweep() {
	now := s.now()
	s.mu.Lock()
	defer s.mu.Unlock()
	for id, m := range s.byID {
		if now.Sub(m.last) > Idle {
			for _, sd := range m.at {
				if sd != nil {
					delete(s.byAddr, m.route(sd.addr))
				}
			}
			delete(s.byID, id)
		}
	}
}

// Matches is how many matches are held.
func (s *Server) Matches() int {
	s.mu.Lock()
	defer s.mu.Unlock()
	return len(s.byID)
}

// Serve relays on c until it is closed.
func (s *Server) Serve(c *net.UDPConn) error {
	go func() {
		for range time.Tick(10 * time.Second) {
			s.Sweep()
		}
	}()
	buf := make([]byte, 2048)
	for {
		n, from, err := c.ReadFromUDP(buf)
		if err != nil {
			return err
		}
		if out, to := s.Handle(buf[:n], from); out != nil {
			c.WriteToUDP(bytes.Clone(out), to)
		}
	}
}
