// SPDX-License-Identifier: MIT OR Apache-2.0
package poolhost

import (
	"bytes"
	"crypto/ed25519"
	"crypto/sha256"
	"encoding/base64"
	"encoding/json"
	"fmt"
	"net/http"
	"net/http/httptest"
	"path/filepath"
	"slices"
	"testing"
	"time"

	"github.com/yougame-co/omc/matchmaker/mm"
)

type pool struct {
	t       *testing.T
	h       *host
	ms      int64
	signers map[string]ed25519.PrivateKey
}

func newPool(t *testing.T, n int) *pool {
	p := &pool{t: t, signers: map[string]ed25519.PrivateKey{}}
	h := &host{path: filepath.Join(t.TempDir(), "pool"), now: func() int64 { return p.ms },
		owners: map[string]string{}, keys: map[string]ed25519.PublicKey{}}
	p.h = h
	// Synthetic seats. B is closest in rating, C is in A's region.
	// In fours D and E are desirable to both proposers.
	for i, m := range []string{"anchor", "go", "rooms", "fourth", "fifth"}[:n+1] {
		id := string(rune('A' + i))
		h.owners[id] = m
		pub, priv, err := ed25519.GenerateKey(nil)
		if err != nil {
			t.Fatal(err)
		}
		h.keys[m], p.signers[m] = pub, priv
		region := "east"
		if id == "B" {
			region = "west"
		}
		hash := sha256.Sum256(wire(mm.Declaration{Version: 1, Game: m, Modes: []mm.Mode{{ID: "open", Players: n}}}))
		e := entry{ID: id, Owner: m, Declaration: fmt.Sprintf("%x", hash), Region: region,
			Rating: []int64{1000, 1010, 1200, 1001, 1002}[i], Seq: 1, Until: leaseMS}
		p.post("/entries", m, e, 200)
	}
	return p
}

func (p *pool) restart() {
	h := p.h
	p.h = &host{path: h.path, now: h.now, owners: h.owners, keys: h.keys}
}

func (p *pool) request(route, by string, body any) *http.Request {
	r := httptest.NewRequest("POST", route, bytes.NewReader(wire(body)))
	r.Header.Set("Member", by)
	sig := ed25519.Sign(p.signers[by], signed(route, by, body))
	r.Header.Set("Signature", base64.StdEncoding.EncodeToString(sig))
	return r
}

func send(h *host, r *http.Request) *httptest.ResponseRecorder {
	w := httptest.NewRecorder()
	h.ServeHTTP(w, r)
	return w
}

func (p *pool) check(r *http.Request, w *httptest.ResponseRecorder, code int, out any) {
	p.t.Helper()
	if w.Code != code {
		p.t.Fatalf("t=%d %s got %d, want %d", p.ms, r.URL.Path, w.Code, code)
	}
	if out != nil {
		if err := json.Unmarshal(w.Body.Bytes(), out); err != nil {
			p.t.Fatal(err)
		}
	}
}

func (p *pool) post(route, by string, body any, code int) {
	p.t.Helper()
	r := p.request(route, by, body)
	p.check(r, send(p.h, r), code, nil)
}

func (p *pool) listing() map[string]entry {
	r := httptest.NewRequest("GET", "/entries", nil)
	var free map[string]entry
	p.check(r, send(p.h, r), 200, &free)
	return free
}

func (p *pool) recover(id string) claim {
	r := httptest.NewRequest("GET", "/claims/"+id, nil)
	var c claim
	p.check(r, send(p.h, r), 200, &c)
	return c
}

// Each client reads the listing itself. Only the Go client uses mm.Form.
func (p *pool) goOffer(n int, id string) offer {
	free := p.listing()
	mode := &mm.Mode{Players: n, Matching: mm.Matching{Prefer: []string{"rating"}}}
	var seekers []*mm.Seeker
	for _, e := range free {
		since := int64(1)
		if e.ID == "A" {
			since = 0
		}
		seekers = append(seekers, &mm.Seeker{Pool: "open", Seats: 1, Mode: mode, Build: e.ID,
			Since: time.UnixMilli(since), Rating: float64(e.Rating), Region: e.Region})
	}
	o := offer{ID: id, Member: "go", Until: p.ms + holdMS}
	for _, s := range mm.Form(seekers, time.UnixMilli(p.ms))[0] {
		o.Roster = append(o.Roster, free[s.Build])
	}
	return o
}

// Rooms stand-in for these compatible seats: take A's region first.
func (p *pool) roomsOffer(n int, id string) offer {
	free := p.listing()
	a := free["A"]
	o := offer{ID: id, Member: "rooms", Roster: []entry{a}, Until: p.ms + holdMS}
	for _, e := range free {
		if e.ID != a.ID && e.Region == a.Region {
			o.Roster = append(o.Roster, e)
		}
	}
	slices.SortFunc(o.Roster[1:], func(a, b entry) int { return int(a.Rating - b.Rating) })
	if len(o.Roster) != n {
		p.t.Fatal("unexpected region lineup")
	}
	return o
}

// An owner sees competing offers directly from the clients. Only A has
// a preference here. No owner may sign another yes on a local timeout.
type owner struct {
	pending string
	started string
	starts  int
}

func (o *owner) reconcile(p *pool) {
	if o.pending == "" {
		return
	}
	c := p.recover(o.pending)
	switch c.Status {
	case "declined", "expired", "cancelled":
		o.pending = ""
	case "committed":
		if o.started == "" {
			o.started = c.Offer.ID
			o.starts++
		} else if o.started != c.Offer.ID {
			p.t.Fatal("double start")
		}
	}
}

func (o *owner) decide(p *pool, seat entry, held offer, offers []offer) vote {
	o.reconcile(p)
	yes := o.pending == "" || o.pending == held.ID
	if seat.ID == "A" {
		local := func(v offer) int {
			count := 0
			for _, e := range v.Roster {
				if e.Region == seat.Region {
					count++
				}
			}
			return count
		}
		for _, other := range offers {
			if local(other) > local(held) {
				yes = false
			}
		}
	}
	if yes {
		o.pending = held.ID
	}
	return vote{held, seat.ID, yes}
}
