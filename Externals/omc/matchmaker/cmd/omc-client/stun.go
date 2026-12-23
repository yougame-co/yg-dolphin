package main

// One STUN binding request (RFC 8489) from the game's UDP port, so a computer on YouGame's queue alone, with no
// matchmaker probe, can still tell the other side the public address its NAT maps the game port to. The answer
// goes into seenPublic, which the YouGame room hello already sends. -stun "" turns it off.

import (
	"crypto/rand"
	"encoding/binary"
	"log"
	"net"
	"sync"
	"time"
)

var stunServer string // -stun

const stunMagic = 0x2112A442

var (
	stunMu    sync.Mutex
	stunTx    [12]byte
	stunTo    *net.UDPAddr // the server asked; answers from anywhere else are ignored
	stunArmed bool         // a request is out: before that, no packet is an answer (not even one with a zero id)
	stunDone  bool
)

// stunAsk sends the binding request a few times from uc until stunAnswer has read the answer.
func stunAsk(uc *net.UDPConn) {
	to, err := net.ResolveUDPAddr("udp4", stunServer)
	if err != nil {
		log.Printf("stun: %v", err)
		return
	}
	stunMu.Lock()
	if _, err := rand.Read(stunTx[:]); err != nil {
		stunMu.Unlock()
		log.Printf("stun: %v", err)
		return
	}
	stunTo, stunArmed = to, true
	pkt := make([]byte, 20)
	binary.BigEndian.PutUint16(pkt[0:], 0x0001) // binding request, no attributes
	binary.BigEndian.PutUint32(pkt[4:], stunMagic)
	copy(pkt[8:], stunTx[:])
	stunMu.Unlock()
	for i := 0; i < 6; i++ {
		stunMu.Lock()
		done := stunDone
		stunMu.Unlock()
		if done {
			return
		}
		uc.WriteToUDP(pkt, to)
		time.Sleep(400 * time.Millisecond)
	}
	log.Printf("stun: no answer from %s", stunServer)
}

// stunAnswer reads a binding success answer to our request, from the server we asked: the mapped address
// (XOR-MAPPED-ADDRESS, else MAPPED-ADDRESS), IPv4 only.
func stunAnswer(b []byte, from *net.UDPAddr) ([6]byte, bool) {
	var a [6]byte
	if len(b) < 20 || binary.BigEndian.Uint16(b) != 0x0101 || binary.BigEndian.Uint32(b[4:]) != stunMagic {
		return a, false
	}
	stunMu.Lock()
	defer stunMu.Unlock()
	if !stunArmed || stunDone || from == nil || !from.IP.Equal(stunTo.IP) || from.Port != stunTo.Port ||
		string(b[8:20]) != string(stunTx[:]) {
		return a, false
	}
	n := int(binary.BigEndian.Uint16(b[2:]))
	if 20+n > len(b) {
		return a, false
	}
	found := false
	for p := b[20 : 20+n]; len(p) >= 4; {
		t, l := binary.BigEndian.Uint16(p), int(binary.BigEndian.Uint16(p[2:]))
		if 4+l > len(p) {
			break
		}
		v := p[4 : 4+l]
		if l >= 8 && v[1] == 0x01 && (t == 0x0020 || (t == 0x0001 && !found)) {
			copy(a[4:], v[2:4])
			copy(a[:4], v[4:8])
			if t == 0x0020 {
				binary.BigEndian.PutUint16(a[4:], binary.BigEndian.Uint16(a[4:])^(stunMagic>>16))
				binary.BigEndian.PutUint32(a[:4], binary.BigEndian.Uint32(a[:4])^stunMagic)
			}
			found = true
			if t == 0x0020 {
				break
			}
		}
		next := 4 + (l+3)&^3
		if next > len(p) {
			break
		}
		p = p[next:]
	}
	if found {
		stunDone = true
	}
	return a, found
}

// addSeen keeps one copy of each public address.
func addSeen(a [6]byte) {
	seenMu.Lock()
	defer seenMu.Unlock()
	for _, s := range seenPublic {
		if s == a {
			return
		}
	}
	seenPublic = append(seenPublic, a)
}
