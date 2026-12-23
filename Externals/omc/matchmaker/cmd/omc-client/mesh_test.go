// SPDX-License-Identifier: MIT OR Apache-2.0
package main

import (
	"bytes"
	"crypto/ed25519"
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"fmt"
	"net"
	"os"
	"strings"
	"testing"
	"time"

	"github.com/yougame-co/omc/matchmaker/omcfmt"
	"github.com/yougame-co/omc/relay"
)

func fixtureKey(b byte) ed25519.PrivateKey {
	return ed25519.NewKeyFromSeed(bytes.Repeat([]byte{b}, 32))
}

func TestEngineCaps(t *testing.T) {
	for _, s := range []string{"", "name:omc1", "omc1", "omc1:256", "omc1:-1", "omc1:01"} {
		if supportsMesh([]string{s}) {
			t.Fatal("invalid capability", s)
		}
	}
	if !supportsMesh([]string{"unrelated", "omc1:0"}) || supportsMesh([]string{"omc1:0", "omc1:1"}) {
		t.Fatal("capability selection")
	}
}

func TestMeshGrants(t *testing.T) {
	op, om, osz, oi, orelay := profile, mode, localSeats, seat, relayOnly
	defer func() { profile, mode, localSeats, seat, relayOnly = op, om, osz, oi, orelay }()
	for _, name := range []string{"1+1", "2+1", "2+2", "2+1+1", "4x1"} {
		trace, err := os.ReadFile("../../../vectors/omc1/" + name + ".txt")
		if err != nil {
			t.Fatal(err)
		}
		first, _, _ := strings.Cut(string(trace), "\n")
		raw, err := hex.DecodeString(strings.TrimPrefix(first, "TICKET "))
		ticket, ok := omcfmt.ReadTicket(raw)
		if err != nil || !ok || !meshTicket(raw) {
			t.Fatal(name)
		}
		mode, profile = ticket.Mode, ticket.Profile
		digest := sha256.Sum256([]byte(name))
		issuer := fixtureKey(90).Public().(ed25519.PublicKey)
		var players [4][]ed25519.PrivateKey
		n := 0
		for port, row := range ticket.Seats {
			players[row.Machine] = append(players[row.Machine], fixtureKey(10+byte(port)))
			n = max(n, int(row.Machine)+1)
		}
		for me := 0; me < n; me++ {
			localSeats = len(players[me])
			seat = handedSeats(players[me], ticket.NotAfter)
			id, _ := hex.DecodeString(seat)
			session := ed25519.NewKeyFromSeed(id[:32]).Public().(ed25519.PublicKey)
			for i := range players[me] {
				row := id[32+104*i:][:104]
				if !omcfmt.SeatCheck(row[:32], profile, session, byte(i), binary.BigEndian.Uint64(row[32:]), 1800000000, row[40:]) {
					t.Fatal("delegation", i)
				}
			}
			var pairs, conns []any
			for i := n - 1; i >= 0; i-- {
				if i == me {
					continue
				}
				pairs = append(pairs, map[string]any{"machine": float64(i), "secret": b64.EncodeToString(bytes.Repeat([]byte{byte(i + 1)}, 32))})
				for j := 0; j < 4; j++ {
					conns = append(conns, map[string]any{"kind": "direct", "machine": float64(i), "address": fmt.Sprintf("192.0.2.%d:%d", i+1, 5000+j)})
				}
			}
			conns = append(conns, map[string]any{"kind": "relay", "address": "192.0.2.100:9111", "key": b64.EncodeToString(bytes.Repeat([]byte{7}, 32))})
			g := map[string]any{"wire": "OMC1", "machine": float64(me), "host": 0.0, "pairs": pairs, "connect": conns, "commit_digest": b64.EncodeToString(digest[:])}
			m, err := readMesh(g, raw, issuer, 1800000000)
			if err != nil {
				t.Fatal(name, me, err)
			}
			for _, only := range []bool{false, true} {
				relayOnly = only
				enc, err := m.encode()
				if err != nil {
					t.Fatal(err)
				}
				b, _ := hex.DecodeString(enc)
				if string(b[:4]) != "OML1" || int(b[4]) != me || int(b[5]) != n || !bytes.Equal(b[8:40], issuer) || !bytes.Equal(b[40:72], digest[:]) {
					t.Fatal("handoff header")
				}
				b = b[72:]
				for i := 0; i < n; i++ {
					if i == me {
						continue
					}
					count := 4
					if only {
						count = 0
					}
					if int(b[0]) != i || int(b[1]) != i+1 || int(b[33]) != count || b[34+count*6] != 1 {
						t.Fatal("per-pair route")
					}
					for j := 0; j < count; j++ {
						if int(b[37+j*6]) != i+1 {
							t.Fatal("flattened candidate")
						}
					}
					b = b[35+count*6+38:]
				}
				if len(b) != 0 {
					t.Fatal("trailing route")
				}
			}
			if _, err = readMesh(g, raw, issuer, ticket.NotAfter+1); err == nil {
				t.Fatal("expired ticket")
			}
			pairs[0].(map[string]any)["machine"] = float64(me)
			if _, err = readMesh(g, raw, issuer, 1800000000); err == nil {
				t.Fatal("self pair")
			}
		}
	}
}

// A loopback TURN server stand-in observes real Send indications. Inject
// Data indications at the callback boundary to check the inverse mapping.
func TestMeshTURN(t *testing.T) {
	open := func() *net.UDPConn {
		c, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
		if err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() { c.Close() })
		return c
	}
	game, server, client := open(), open(), open()
	tc := &turnClient{c: client, srv: server.LocalAddr().(*net.UDPAddr), done: make(chan struct{})}
	defer tc.close()
	m := &meshGrant{id: bytes.Repeat([]byte{1}, 16), local: 2, peers: make([]meshPeer, 4)}
	targets := map[int][]*net.UDPAddr{}
	for _, i := range []int{0, 1, 3} {
		targets[i] = []*net.UDPAddr{{IP: net.IPv4(192, 0, 2, byte(i+1)), Port: 7000 + i}}
	}
	if err := m.startTurn(tc, targets); err != nil {
		t.Fatal(err)
	}
	to := net.UDPAddrFromAddrPort(m.peers[0].relay)
	read := func(c *net.UDPConn) []byte {
		b := make([]byte, 2048)
		c.SetReadDeadline(time.Now().Add(2 * time.Second))
		n, _, err := c.ReadFromUDP(b)
		if err != nil {
			t.Fatal(err)
		}
		return b[:n]
	}
	var cookie []byte
	for _, typ := range []byte{relay.Cookie, relay.Joined} {
		game.WriteToUDP(relay.JoinPacketV1(relay.Join, m.id, 2, 4, cookie, m.peers[0].key), to)
		b := read(game)
		if len(b) != 41 || b[5] != typ {
			t.Fatal("join")
		}
		cookie = b[25:33]
	}
	for _, i := range []int{3, 0, 1} {
		packet := make([]byte, 34)
		copy(packet, "OMC1")
		copy(packet[8:16], m.id)
		packet[24], packet[25] = 2, byte(i)
		game.WriteToUDP(packet, to)
		msg, ok := stunParse(read(server))
		if !ok || !bytes.Equal(msg.attrs[aData], packet) || unxorAddr(msg.attrs[aPeer]).String() != targets[i][0].String() {
			t.Fatal("wrong TURN target")
		}
		packet[24], packet[25] = byte(i), 2
		packet[5] = 99
		tc.onData(packet, server.LocalAddr().(*net.UDPAddr))
		packet[5] = 33
		tc.onData(packet, targets[i][0])
		if !bytes.Equal(read(game), packet) {
			t.Fatal("wrong TURN source")
		}
	}
}
