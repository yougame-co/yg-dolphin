package main

import (
	"encoding/binary"
	"net"
	"testing"
)

func TestStunAnswer(t *testing.T) {
	srv := &net.UDPAddr{IP: net.IPv4(198, 51, 100, 1), Port: 3478}
	other := &net.UDPAddr{IP: net.IPv4(198, 51, 100, 2), Port: 3478}
	stunDone, stunArmed, stunTo = false, false, srv
	// before any request: an all-zero id must not pass as ours
	z := make([]byte, 32)
	binary.BigEndian.PutUint16(z, 0x0101)
	binary.BigEndian.PutUint16(z[2:], 12)
	binary.BigEndian.PutUint32(z[4:], stunMagic)
	copy(z[20:], []byte{0, 0x20, 0, 8, 0, 1, 0, 1, 1, 2, 3, 4})
	if _, ok := stunAnswer(z, srv); ok {
		t.Fatal("answer accepted with no request out")
	}
	stunArmed = true
	copy(stunTx[:], "abcdefghijkl")
	b := make([]byte, 20, 64)
	binary.BigEndian.PutUint16(b, 0x0101)
	binary.BigEndian.PutUint32(b[4:], stunMagic)
	copy(b[8:], stunTx[:])
	// a SOFTWARE attribute of odd length (padded), then XOR-MAPPED-ADDRESS for 203.0.113.7:51000
	b = append(b, 0x80, 0x22, 0, 3, 'x', 'y', 'z', 0)
	x := make([]byte, 12)
	binary.BigEndian.PutUint16(x, 0x0020)
	binary.BigEndian.PutUint16(x[2:], 8)
	x[5] = 0x01
	binary.BigEndian.PutUint16(x[6:], 51000^(stunMagic>>16))
	binary.BigEndian.PutUint32(x[8:], (203<<24|0<<16|113<<8|7)^stunMagic)
	b = append(b, x...)
	binary.BigEndian.PutUint16(b[2:], uint16(len(b)-20))
	if _, ok := stunAnswer(b, other); ok {
		t.Fatal("answer from another address accepted")
	}
	a, ok := stunAnswer(b, srv)
	if !ok || a != [6]byte{203, 0, 113, 7, 51000 >> 8, 51000 & 0xff} {
		t.Fatalf("got %v %v", a, ok)
	}
	if _, ok := stunAnswer(b, srv); ok {
		t.Fatal("second answer accepted")
	}
	stunDone = false
	b[10] ^= 1 // someone else's transaction
	if _, ok := stunAnswer(b, srv); ok {
		t.Fatal("wrong transaction accepted")
	}
	if _, ok := stunAnswer(b[:30], srv); ok {
		t.Fatal("short packet accepted")
	}
}
