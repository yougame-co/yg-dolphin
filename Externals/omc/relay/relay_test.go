package relay

import (
	"bytes"
	"encoding/hex"
	"net"
	"testing"
	"time"
)

var id = []byte("0123456789abcdef")

func addr(s string) *net.UDPAddr { a, _ := net.ResolveUDPAddr("udp4", s); return a }

// The same bytes as libomc's tests/test_udp.c and docs/RELAY.md: a first join, with no cookie yet.
func TestVector(t *testing.T) {
	got := hex.EncodeToString(JoinPacket(Join, id, 1, nil, bytes.Repeat([]byte{7}, 16)))
	if got != "4f4d43500003103031323334353637383961626364656601000000000000000019480d372fb60fac" {
		t.Fatal(got)
	}
}

// join takes machine m's seat from `from` as a game does: join, take the cookie, join with it.
func join(t *testing.T, s *Server, key []byte, m byte, from *net.UDPAddr) {
	t.Helper()
	out, to := s.Handle(JoinPacket(Join, id, m, nil, key), from)
	if len(out) != 7+16+1+8+8 || out[5] != Cookie || to != from {
		t.Fatalf("no cookie for %v", from)
	}
	cookie := out[24:32]
	if !bytes.Equal(out, JoinPacket(Cookie, id, m, cookie, key)) {
		t.Fatal("cookie packet not under the key")
	}
	out, to = s.Handle(JoinPacket(Join, id, m, cookie, key), from)
	if !bytes.Equal(out, JoinPacket(Joined, id, m, cookie, key)) || to != from {
		t.Fatalf("%v not joined", from)
	}
}

func TestRelay(t *testing.T) {
	secret := bytes.Repeat([]byte{9}, 32)
	s := New(secret)
	clock := time.Unix(1800000000, 0)
	s.now = func() time.Time { return clock }
	key := Key(secret, id)
	a, b, c, victim := addr("198.51.100.1:5000"), addr("203.0.113.2:6000"), addr("192.0.2.3:7000"), addr("192.0.2.99:80")
	pkt := []byte("OMC0 a session packet")

	// A wrong key, a third machine, a bad type, the old size: nothing.
	for _, p := range [][]byte{
		JoinPacket(Join, id, 0, nil, Key([]byte("another relay's secret"), id)),
		JoinPacket(Join, id, 2, nil, key),
		JoinPacket(Joined, id, 0, nil, key),
		append(JoinPacket(Join, id, 0, nil, key), 0),
		JoinPacket(Join, id, 0, nil, key)[:32],
	} {
		if out, _ := s.Handle(p, a); out != nil {
			t.Fatalf("answered %x", p)
		}
	}
	// A joins; nothing goes anywhere until B joins.
	join(t, s, key, 0, a)
	if out, _ := s.Handle(pkt, a); out != nil {
		t.Fatal("forwarded with no B")
	}
	// B, who holds the key, claims a victim's address for its seat: it gets a cookie sent there, which it
	// can't read, and A's packets go nowhere near the victim.
	out, to := s.Handle(JoinPacket(Join, id, 1, nil, key), victim)
	if to != victim || out[5] != Cookie || len(out) != 40 {
		t.Fatal("not a cookie the join's size")
	}
	aCookie := s.cookie(a, id, 1, clock.Unix()/60)
	if out, _ := s.Handle(JoinPacket(Join, id, 1, aCookie, key), victim); out[5] != Cookie {
		t.Fatal("another address's cookie seated the victim")
	}
	if out, _ := s.Handle(pkt, a); out != nil {
		t.Fatal("A's packets went to the victim")
	}
	join(t, s, key, 1, b)
	if out, to := s.Handle(pkt, a); !bytes.Equal(out, pkt) || to != b {
		t.Fatal("A to B")
	}
	if out, to := s.Handle(pkt, b); !bytes.Equal(out, pkt) || to != a {
		t.Fatal("B to A")
	}
	if out, _ := s.Handle(pkt, c); out != nil {
		t.Fatal("a stranger's packet went through")
	}
	if out, _ := s.Handle(make([]byte, Packet+1), a); out != nil {
		t.Fatal("oversize went through")
	}
	// A cookie lasts this minute and the next; an old one is answered with a new cookie, and the seat stays.
	bCookie := s.cookie(b, id, 1, clock.Unix()/60)
	clock = clock.Add(61 * time.Second)
	if out, _ := s.Handle(JoinPacket(Join, id, 1, bCookie, key), b); out[5] != Joined {
		t.Fatal("last minute's cookie refused")
	}
	clock = clock.Add(60 * time.Second)
	if out, _ := s.Handle(JoinPacket(Join, id, 1, bCookie, key), b); out[5] != Cookie {
		t.Fatal("an old cookie took a seat")
	}
	if out, to := s.Handle(pkt, a); out == nil || to != b {
		t.Fatal("an old cookie cost B its seat")
	}
	// A's router moves it: the new address takes the seat, the old one is dropped.
	join(t, s, key, 0, c)
	if out, to := s.Handle(pkt, b); to != c || out == nil {
		t.Fatal("B to A's new address")
	}
	if out, _ := s.Handle(pkt, a); out != nil {
		t.Fatal("A's old address still relayed")
	}
	// A flood is cut at PerSecond, joins counted, and comes back the next second.
	clock = clock.Add(time.Second)
	n := 0
	for i := 0; i < PerSecond+50; i++ {
		if out, _ := s.Handle(pkt, b); out != nil {
			n++
		}
	}
	if n != PerSecond {
		t.Fatalf("%d through", n)
	}
	// Taking the seat again doesn't reset the count.
	if out, _ := s.Handle(JoinPacket(Join, id, 1, nil, key), b); out != nil {
		t.Fatal("a join over the cap answered")
	}
	if out, _ := s.Handle(pkt, b); out != nil {
		t.Fatal("over the cap after a join")
	}
	clock = clock.Add(time.Second)
	if out, _ := s.Handle(pkt, b); out == nil {
		t.Fatal("not back after a second")
	}
	// Idle matches go.
	clock = clock.Add(Idle + time.Second)
	s.Sweep()
	if s.Matches() != 0 {
		t.Fatal("idle match kept")
	}
	if out, _ := s.Handle(pkt, b); out != nil {
		t.Fatal("relayed after the sweep")
	}
}

// Over real sockets on this computer.
func TestServe(t *testing.T) {
	secret := bytes.Repeat([]byte{5}, 16)
	rc, _ := net.ListenUDP("udp4", addr("127.0.0.1:0"))
	defer rc.Close()
	go New(secret).Serve(rc)
	key := Key(secret, id)
	var cs [2]*net.UDPConn
	for m := range cs {
		cs[m], _ = net.ListenUDP("udp4", addr("127.0.0.1:0"))
		defer cs[m].Close()
		var cookie []byte
		for _, typ := range []byte{Cookie, Joined} {
			cs[m].WriteToUDP(JoinPacket(Join, id, byte(m), cookie, key), rc.LocalAddr().(*net.UDPAddr))
			buf := make([]byte, 100)
			cs[m].SetReadDeadline(time.Now().Add(2 * time.Second))
			n, _, err := cs[m].ReadFromUDP(buf)
			if err != nil || n != 40 || buf[5] != typ {
				t.Fatal("no answer", typ, err)
			}
			cookie = bytes.Clone(buf[24:32])
		}
	}
	cs[0].WriteToUDP([]byte("hello"), rc.LocalAddr().(*net.UDPAddr))
	buf := make([]byte, 100)
	cs[1].SetReadDeadline(time.Now().Add(2 * time.Second))
	n, from, err := cs[1].ReadFromUDP(buf)
	if err != nil || string(buf[:n]) != "hello" || from.Port != rc.LocalAddr().(*net.UDPAddr).Port {
		t.Fatal("not relayed", err)
	}
}

func seatV1(t *testing.T, s *Server, tid []byte, i, n byte, from *net.UDPAddr) bool {
	t.Helper()
	key := SeatKey(s.secret, tid, i, n)
	p, to := s.Handle(JoinPacketV1(Join, tid, i, n, nil, key), from)
	if len(p) != 41 || to != from || p[5] != Cookie {
		return false
	}
	cookie := p[25:33]
	if !bytes.Equal(p, JoinPacketV1(Cookie, tid, i, n, cookie, key)) {
		t.Fatal("wrong cookie tag")
	}
	p, to = s.Handle(JoinPacketV1(Join, tid, i, n, cookie, key), from)
	return to == from && bytes.Equal(p, JoinPacketV1(Joined, tid, i, n, cookie, key))
}

func TestAddressedRelay(t *testing.T) {
	s := New(bytes.Repeat([]byte{9}, 32))
	clock := time.Unix(1800000000, 0)
	s.now = func() time.Time { return clock }
	a := []*net.UDPAddr{addr("192.0.2.1:9000"), addr("192.0.2.2:9000"), addr("192.0.2.3:9000"), addr("192.0.2.4:9000")}
	for i := range a {
		if !seatV1(t, s, id, byte(i), 4, a[i]) {
			t.Fatal("failed to join", i)
		}
	}
	if seatV1(t, s, id, 1, 3, a[1]) || seatV1(t, s, []byte("01234567abcdefgh"), 0, 4, a[0]) || seatV1(t, s, id, 2, 4, a[1]) || s.Matches() != 1 {
		t.Fatal("ambiguous seat")
	}
	if p, _ := s.Handle(JoinPacketV1(Join, id, 2, 4, nil, SeatKey(s.secret, id, 1, 4)), a[1]); p != nil {
		t.Fatal("wrong seat key")
	}
	pkt := make([]byte, 34)
	copy(pkt, "OMC1")
	copy(pkt[8:], id[:8])
	for src, from := range a {
		for dst, want := range a {
			pkt[24], pkt[25] = byte(src), byte(dst)
			p, to := s.Handle(pkt, from)
			if src == dst {
				if p != nil {
					t.Fatal("loopback")
				}
			} else if to != want || !bytes.Equal(p, pkt) {
				t.Fatal("wrong destination", src, dst)
			}
		}
	}
	pkt[24], pkt[25] = 2, 3
	for _, bad := range [][]byte{pkt, pkt[:33], append([]byte("OMC0"), pkt[4:]...), append(bytes.Clone(pkt[:24]), 1, 4, 0, 0, 0, 0, 0, 0, 0, 0)} {
		if p, _ := s.Handle(bad, a[1]); p != nil {
			t.Fatal("invalid source, destination or packet")
		}
	}
	other := []byte("different prefix")
	if !seatV1(t, s, other, 2, 3, a[2]) {
		t.Fatal("independent reservation")
	}
	moved := addr("192.0.2.99:9111")
	if !seatV1(t, s, id, 3, 4, moved) {
		t.Fatal("move")
	}
	clock = clock.Add(time.Second)
	for i := 0; i < PerSecond; i++ {
		if _, to := s.Handle(pkt, a[2]); to != moved {
			t.Fatal("seat move or rate", i)
		}
	}
	if p, _ := s.Handle(pkt, a[2]); p != nil {
		t.Fatal("seat rate")
	}
	pkt[24] = 1
	if _, to := s.Handle(pkt, a[1]); to != moved {
		t.Fatal("other seat throttled")
	}
	clock = clock.Add(Idle + time.Second)
	s.Sweep()
	if s.Matches() != 0 || len(s.byAddr) != 0 {
		t.Fatal("stale routes")
	}
}
