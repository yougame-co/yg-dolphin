package mm

import (
	"bytes"
	"crypto/ed25519"
	"encoding/base64"
	"encoding/hex"
	"os"
	"strings"
	"testing"
)

func TestOMC1Log(t *testing.T) {
	data, err := os.ReadFile("../../vectors/omc1/receipt-cases.txt")
	if err != nil {
		t.Fatal(err)
	}
	key := ed25519.NewKeyFromSeed(bytes.Repeat([]byte{91}, 32)).Public().(ed25519.PublicKey)
	l, err := NewResults("", key)
	if err != nil {
		t.Fatal(err)
	}
	for _, line := range strings.Split(strings.TrimSpace(string(data)), "\n") {
		w := strings.Fields(line)
		if w[0] == "OFFER" {
			continue
		}
		b, err := hex.DecodeString(w[2])
		if err != nil {
			t.Fatal(err)
		}
		h, fresh, err := l.Post(b)
		if w[0] != "ACCEPT" {
			if err == nil || h != nil || fresh {
				t.Fatal(w[1])
			}
			continue
		}
		if err != nil || !fresh {
			t.Fatal(err)
		}
		v := l.view(h)
		if v["friends"] != true || v["share_replay"] != false || v["signed_by"] != 15 || v["ticket_ours"] != true {
			t.Fatal("room metadata")
		}
		stripped, err := base64.StdEncoding.DecodeString(v["receipt"].(string))
		if err != nil || len(stripped) >= len(b) {
			t.Fatal("voucher disclosure")
		}
		if old, fresh, err := l.Post(stripped); err != nil || fresh || old != h {
			t.Fatal("receipt ID changed")
		}
	}
	if len(l.entries) != 1 {
		t.Fatal("invalid log entries")
	}
}
