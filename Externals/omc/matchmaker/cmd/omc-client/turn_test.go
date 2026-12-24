package main

import (
	"bytes"
	"fmt"
	"net"
	"os"
	"os/exec"
	"testing"
	"time"

	"github.com/yougame-co/omc/relay"
)

func TestTurnURL(t *testing.T) {
	for in, want := range map[string]string{
		"turn:turn.cloudflare.com:3478?transport=udp": "turn.cloudflare.com:3478",
		"turn:turn.cloudflare.com":                    "turn.cloudflare.com:3478",
		"turn:turn.cloudflare.com:80?transport=tcp":   "",
		"turns:turn.cloudflare.com:443":               "",
	} {
		if got := turnUDP(in); got != want {
			t.Errorf("%s: %q, want %q", in, got, want)
		}
	}
	g := map[string]any{"connect": []any{map[string]any{"kind": "direct", "address": "1.2.3.4:5"},
		map[string]any{"kind": "turn", "urls": []any{"turns:x:443", "turn:x:3478?transport=udp"}, "username": "u", "credential": "p"}}}
	if e := turnEntryOf(g); e == nil || len(e.urls) != 1 || e.user != "u" {
		t.Fatalf("turn entry: %+v", e)
	}
	if turnEntryOf(map[string]any{"connect": []any{map[string]any{"kind": "turn", "urls": []any{"turn:x"}}}}) != nil {
		t.Fatal("an entry with no login is not usable")
	}
}

// TestTurnBridge runs a match's packets game → local relay → TURN → peer and back, against a local coturn.
func TestTurnBridge(t *testing.T) {
	bin, err := exec.LookPath("turnserver")
	if err != nil {
		t.Skip("no turnserver (coturn) on PATH")
	}
	port := 34780 + os.Getpid()%200
	srv := exec.Command(bin, "-n", "--listening-ip=127.0.0.1", fmt.Sprintf("--listening-port=%d", port),
		"--relay-ip=127.0.0.1", "--allow-loopback-peers", "--lt-cred-mech", "--user=omc:test-pass", "--realm=omc.test",
		"--no-tls", "--min-port=49200", "--max-port=49400", "--log-file=stdout")
	if err := srv.Start(); err != nil {
		t.Fatal(err)
	}
	defer srv.Process.Kill()
	time.Sleep(500 * time.Millisecond)
	turnPermitLocal = true
	defer func() { turnPermitLocal = false }()

	tc, err := turnAllocate(&turnEntry{urls: []string{fmt.Sprintf("turn:127.0.0.1:%d?transport=udp", port)}, user: "omc", pass: "test-pass"})
	if err != nil {
		t.Fatalf("allocate: %v", err)
	}
	defer tc.close()
	if _, err := turnAllocate(&turnEntry{urls: []string{fmt.Sprintf("turn:127.0.0.1:%d", port)}, user: "omc", pass: "wrong"}); err == nil {
		t.Fatal("a wrong password allocated")
	}

	peer, _ := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
	defer peer.Close()
	tc.permit([]net.IP{net.IPv4(127, 0, 0, 1)})
	tid := []byte("ticket-id-0123456")
	addr, keyHex, err := startTurnBridge(tc, tid, 0, []string{peer.LocalAddr().String()})
	if err != nil {
		t.Fatal(err)
	}
	var key []byte
	fmt.Sscanf(keyHex, "%x", &key)
	ra, _ := net.ResolveUDPAddr("udp4", addr)
	game, _ := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
	defer game.Close()
	read := func(c *net.UDPConn) ([]byte, *net.UDPAddr) {
		c.SetReadDeadline(time.Now().Add(3 * time.Second))
		b := make([]byte, 2048)
		n, from, err := c.ReadFromUDP(b)
		if err != nil {
			t.Fatalf("read: %v", err)
		}
		return b[:n], from
	}
	// the game joins the local relay as libomc does: join, cookie, join with it, joined
	game.WriteToUDP(relay.JoinPacket(relay.Join, tid, 0, nil, key), ra)
	c, _ := read(game)
	if len(c) < 6 || c[5] != relay.Cookie {
		t.Fatalf("want a cookie, got %x", c)
	}
	game.WriteToUDP(relay.JoinPacket(relay.Join, tid, 0, c[8+len(tid):16+len(tid)], key), ra)
	if j, _ := read(game); len(j) < 6 || j[5] != relay.Joined {
		t.Fatalf("want joined, got %x", j)
	}
	game.WriteToUDP([]byte("OMC0 to the peer"), ra)
	got, from := read(peer)
	if !bytes.Equal(got, []byte("OMC0 to the peer")) || !from.IP.Equal(tc.relayed.IP) || from.Port != tc.relayed.Port {
		t.Fatalf("peer got %q from %v (relayed %v)", got, from, tc.relayed)
	}
	peer.WriteToUDP([]byte("OMC0 back to the game"), tc.relayed)
	if got, _ := read(game); !bytes.Equal(got, []byte("OMC0 back to the game")) {
		t.Fatalf("game got %q", got)
	}
}
