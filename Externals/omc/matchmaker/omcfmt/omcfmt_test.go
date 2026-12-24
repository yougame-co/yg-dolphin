package omcfmt

import (
	"bufio"
	"bytes"
	"crypto/ed25519"
	"encoding/hex"
	"os"
	"strings"
	"testing"
)

func seed(b byte) ed25519.PrivateKey { return ed25519.NewKeyFromSeed(bytes.Repeat([]byte{b}, 32)) }
func pub(b byte) []byte              { return seed(b).Public().(ed25519.PublicKey) }

type vector struct {
	name, kind, id, match string
	bytes                 []byte
}

func vectors(t *testing.T) []vector {
	f, err := os.Open("../../vectors/receipts.txt")
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	var out []vector
	s := bufio.NewScanner(f)
	s.Buffer(nil, 1<<20)
	for s.Scan() {
		w := strings.Fields(s.Text())
		if len(w) != 5 || strings.HasPrefix(w[0], "#") {
			continue
		}
		b, _ := hex.DecodeString(w[4])
		out = append(out, vector{w[0], w[1], w[2], w[3], b})
	}
	return out
}

// The ticket we write is the library's, byte for byte (Ed25519 is deterministic).
func TestTicketVector(t *testing.T) {
	for _, v := range vectors(t) {
		if v.name != "ticket" {
			continue
		}
		tk, ok := TicketCheck(v.bytes, pub(9), 0)
		if !ok {
			t.Fatal("vector ticket refused")
		}
		if again := WriteTicket(tk, seed(9)); !bytes.Equal(again, v.bytes) {
			t.Fatalf("ticket differs:\n%x\n%x", again, v.bytes)
		}
		if !bytes.Equal(tk.Seats[0].Player, pub(1)) || !bytes.Equal(tk.Seats[1].Player, pub(2)) {
			t.Fatal("seat keys")
		}
		if _, ok := TicketCheck(v.bytes, pub(8), 0); ok {
			t.Fatal("ticket accepted under another key")
		}
		bad := append([]byte{}, v.bytes...)
		bad[20] ^= 1
		if _, ok := TicketCheck(bad, pub(9), 0); ok {
			t.Fatal("changed ticket accepted")
		}
		return
	}
	t.Fatal("no ticket vector")
}

func TestReceiptVectors(t *testing.T) {
	n := 0
	for _, v := range vectors(t) {
		if v.name == "voucher" || v.name == "ticket" {
			continue
		}
		n++
		r, err := ReadReceipt(v.bytes)
		if v.kind == "refused" {
			if err == nil {
				t.Errorf("%s: accepted", v.name)
			}
			continue
		}
		if err != nil {
			t.Errorf("%s: %v", v.name, err)
			continue
		}
		if r.Kind.String() != v.kind || hex.EncodeToString(r.ID[:]) != v.id || hex.EncodeToString(r.Match[:]) != v.match {
			t.Errorf("%s: got %s %x %x", v.name, r.Kind, r.ID, r.Match)
		}
		if r.Ticket != nil && !r.TicketMatches(pub(9)) {
			t.Errorf("%s: its ticket should match", v.name)
		}
	}
	if n < 7 {
		t.Fatalf("only %d receipt vectors", n)
	}
}

func TestWeakAndStrict(t *testing.T) {
	msg := []byte("hello")
	sig := Sign(seed(3), "omc x", msg)
	if !Verify(pub(3), "omc x", msg, sig) || Verify(pub(3), "omc y", msg, sig) {
		t.Fatal("plain verify")
	}
	ident := make([]byte, 32)
	ident[0] = 1 // the neutral point
	if Verify(ident, "omc x", msg, sig) {
		t.Fatal("neutral key accepted")
	}
	big := append([]byte{}, sig...)
	big[63] |= 0xF0 // S >= L
	if Verify(pub(3), "omc x", msg, big) {
		t.Fatal("S >= L accepted")
	}
}

func TestJoinCode(t *testing.T) {
	secret := []byte("0123456789")
	code := EncodeCode(secret, [][6]byte{{100, 98, 44, 48, 0x1c, 0xe8}})
	s, a, ok := DecodeCode(strings.ToLower(code))
	if !ok || !bytes.Equal(s, secret) || len(a) != 1 || a[0][4] != 0x1c {
		t.Fatalf("round trip %q", code)
	}
	if _, _, ok := DecodeCode(code[:len(code)-1] + "Z"); ok && code[len(code)-1] != 'Z' {
		t.Fatal("bad check byte accepted")
	}
}

func TestPrivateCode(t *testing.T) {
	for _, rv := range []string{"", "http://mm.example:8443", "https://mm.example/omc", "http://10.0.0.5:8443/mm"} {
		id := NewPrivateID()
		code := PrivateCode(id, rv)
		if _, _, lan := DecodeCode(code); lan {
			t.Fatalf("%q reads as a join code", code)
		}
		got, at, ok := ParsePrivateCode(strings.ToLower(strings.ReplaceAll(code, "-", " ")))
		if rv == "" && strings.Contains(code, "@") || !ok || got != id || at != rv {
			t.Fatalf("round trip %q: %q %q %v", code, got, at, ok)
		}
		bad := []byte(id)
		// The five-bit checksum can collide after a payload edit. Change the check digit itself.
		last := len(bad) - 1
		bad[last] = map[bool]byte{true: '1', false: '0'}[bad[last] == '0']
		if _, _, ok := ParsePrivateCode(string(bad)); ok {
			t.Fatal("bad check digit accepted")
		}
	}
	if _, at, ok := ParsePrivateCode(PrivateCode(NewPrivateID(), "HTTP://mm.example:1/")); !ok || at != "http://mm.example:1" {
		t.Fatalf("upper-case scheme: %q %v", at, ok)
	}
	for _, c := range []string{"", "ABCD", "ABCD-EFGH-JKMN@", "ABCD-EFGH-JKMN@a b", "ABCD-EFGH-JKMN@x/y"} {
		if _, _, ok := ParsePrivateCode(c); ok {
			t.Fatalf("%q accepted", c)
		}
	}
}

func TestProbe(t *testing.T) {
	key := []byte("0123456789abcdef")
	p := Probe("q1", key, [][6]byte{{10, 0, 0, 2, 0x1f, 0x90}})
	if q, ok := ProbeQueue(p); !ok || q != "q1" {
		t.Fatal("queue")
	}
	if priv, ok := ReadProbe(p, key); !ok || len(priv) != 1 {
		t.Fatal("probe refused")
	}
	if _, ok := ReadProbe(p, []byte("another key 0123")); ok {
		t.Fatal("probe under the wrong key")
	}
	s := Seen("q1", key, [6]byte{1, 2, 3, 4, 5, 6})
	if a, ok := ReadSeen(s, "q1", key); !ok || a[3] != 4 {
		t.Fatal("seen")
	}
}
