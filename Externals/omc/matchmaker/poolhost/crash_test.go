// SPDX-License-Identifier: MIT OR Apache-2.0
package poolhost

import (
	"bytes"
	"crypto/ed25519"
	"encoding/json"
	"fmt"
	"net/http/httptest"
	"os"
	"os/exec"
	"testing"
)

// The child receives just one signed HTTP request and public verification
// material over a pipe. Only it touches the snapshot during the interrupted
// transaction. Kill that process at the actual storage boundary.
type transaction struct {
	Path, At, Route, Member, Signature string
	Key                                ed25519.PublicKey
	Body                               json.RawMessage
}

func TestHostProcess(t *testing.T) {
	if os.Args[len(os.Args)-1] != "pool-child" {
		t.Skip("subprocess only")
	}
	var tx transaction
	if err := json.NewDecoder(os.Stdin).Decode(&tx); err != nil {
		t.Fatal(err)
	}
	h := &host{path: tx.Path, now: func() int64 { return 0 }, keys: map[string]ed25519.PublicKey{tx.Member: tx.Key}}
	h.cut = func(at string) {
		if at != tx.At {
			return
		}
		self, err := os.FindProcess(os.Getpid())
		if err != nil {
			t.Fatal(err)
		}
		fmt.Println("kill at " + at)
		if err = self.Kill(); err != nil {
			t.Fatal(err)
		}
	}
	r := httptest.NewRequest("POST", tx.Route, bytes.NewReader(tx.Body))
	r.Header.Set("Member", tx.Member)
	r.Header.Set("Signature", tx.Signature)
	t.Fatalf("unexpected response %d", send(h, r).Code)
}

func (p *pool) killAt(at, route, by string, body any) {
	req := p.request(route, by, body)
	tx := transaction{p.h.path, at, route, by, req.Header.Get("Signature"), p.h.keys[by], wire(body)}
	cmd := exec.Command(os.Args[0], "-test.run=^TestHostProcess$", "--", "pool-child")
	cmd.Stdin = bytes.NewReader(wire(tx))
	out, err := cmd.CombinedOutput()
	if err == nil || string(bytes.TrimSpace(out)) != "kill at "+at {
		p.t.Fatalf("missing crash at %s: %v %s", at, err, out)
	}
	p.restart()
}

func TestHostKill(t *testing.T) {
	for _, n := range []int{2, 4} {
		for _, route := range []string{"/claims", "/votes"} {
			for _, at := range []string{"before", "after"} {
				t.Run(fmt.Sprintf("N%d%s/%s", n, route, at), func(t *testing.T) {
					p := newPool(t, n)
					first := p.roomsOffer(n, "winner")
					other := p.goOffer(n, "other")
					if route == "/claims" {
						p.killAt(at, route, first.Member, first)
						r := httptest.NewRequest("GET", "/claims/"+first.ID, nil)
						want := 200
						if at == "before" {
							want = 404
						}
						p.check(r, send(p.h, r), want, nil)
					}
					p.post("/claims", first.Member, first, 200)
					p.post("/claims", other.Member, other, 409)
					for i, e := range first.Roster {
						v := vote{first, e.ID, true}
						if route == "/votes" && i == n-1 {
							p.killAt(at, route, e.Owner, v)
							if at == "after" {
								p.ms = holdMS + 1
							}
							c := p.recover(first.ID)
							if at == "before" && (c.Status != "held" || len(c.Votes) != n-1) {
								t.Fatal("partial commit")
							}
							if at == "after" && c.Status != "committed" {
								t.Fatal("lost commit")
							}
						}
						p.post("/votes", e.Owner, v, 200)
					}
					before := p.recover(first.ID)
					p.ms = holdMS + 1
					p.restart()
					other.Until = p.ms + holdMS
					p.post("/claims", other.Member, other, 409)
					if before.Status != "committed" || !bytes.Equal(wire(before), wire(p.recover(first.ID))) || len(p.listing()) != 1 {
						t.Fatal("decision lost on reboot")
					}
				})
			}
		}
	}
}
