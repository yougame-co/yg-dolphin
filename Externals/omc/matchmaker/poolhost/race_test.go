// SPDX-License-Identifier: MIT OR Apache-2.0
package poolhost

import (
	"bytes"
	"crypto/ed25519"
	"encoding/json"
	"fmt"
	"math/rand"
	"slices"
	"testing"
)

type counts struct {
	goFirst, roomsFirst, dropped, duplicates, retries, expired, declined, matched int
}

type delivery struct {
	at   int
	by   string
	body any
}

// One virtual network flight. Senders retry an unacknowledged request with
// exactly the same body. Copies can arrive in either order.
func (c *counts) schedule(r *rand.Rand, flight []delivery, by string, body any) []delivery {
	msg := delivery{r.Intn(200), by, body}
	if r.Intn(4) == 0 {
		c.dropped++
		c.retries++
		msg.at += 200
	}
	flight = append(flight, msg)
	if r.Intn(3) == 0 {
		c.duplicates++
		msg.at = r.Intn(450)
		flight = append(flight, msg)
	}
	return flight
}

func (p *pool) deliver(route string, flight []delivery, receive func(int, claim)) {
	slices.SortStableFunc(flight, func(a, b delivery) int { return a.at - b.at })
	start := p.ms
	for _, d := range flight {
		p.ms = start + int64(d.at)
		req := p.request(route, d.by, d.body)
		w := send(p.h, req)
		var got claim
		if err := json.Unmarshal(w.Body.Bytes(), &got); err != nil {
			p.t.Fatal(err)
		}
		receive(w.Code, got)
	}
}

// Audit independently from the decisions the clients saw. Recheck all
// acknowledged holds by ID and every owner's signature after restart.
func (p *pool) audit(known map[string]claim, owners map[string]*owner, n int) bool {
	committed := map[string]string{}
	matches := 0
	for id, prior := range known {
		c := p.recover(id)
		if !same(c.Offer, prior.Offer) {
			p.t.Fatal("claim changed")
		}
		if c.Status == "held" {
			p.t.Fatalf("stuck hold %s", id)
		}
		if prior.Status == "committed" && !bytes.Equal(wire(c), wire(prior)) {
			p.t.Fatalf("lost commit %s", id)
		}
		if c.Status != "committed" {
			continue
		}
		matches++
		if len(c.Offer.Roster) != n || len(c.Votes) != n {
			p.t.Fatal("incomplete commit")
		}
		for _, e := range c.Offer.Roster {
			if prev := committed[e.ID]; prev != "" {
				p.t.Fatalf("double commit %s in %s and %s", e.ID, prev, id)
			}
			committed[e.ID] = id
			msg := signed("/votes", e.Owner, vote{c.Offer, e.ID, true})
			if !ed25519.Verify(p.h.keys[e.Owner], msg, c.Votes[e.ID]) {
				p.t.Fatal("unbound vote", e.ID)
			}
		}
	}
	free := p.listing()
	for id, o := range owners {
		o.reconcile(p)
		o.reconcile(p) // replay the recovered decision
		if committed[id] != "" {
			if free[id].ID != "" || o.started != committed[id] || o.starts != 1 {
				p.t.Fatal("bad start or reuse", id)
			}
		} else if free[id].ID != id || o.pending != "" || o.starts != 0 {
			p.t.Fatal("stuck or reused seat", id)
		}
	}
	if matches > 1 {
		p.t.Fatal("multiple matches")
	}
	return committed["A"] != ""
}

func race(t *testing.T, n int, seed int64, c *counts) {
	p := newPool(t, n)
	rng := rand.New(rand.NewSource(seed))
	owners := map[string]*owner{}
	initial := p.listing()
	for id := range initial {
		owners[id] = &owner{}
	}
	known := map[string]claim{}
	goDeclined := false
	for round := 0; round < 5; round++ {
		offers := []offer{p.roomsOffer(n, fmt.Sprintf("rooms-%d", round))}
		if !goDeclined {
			offers = append(offers, p.goOffer(n, fmt.Sprintf("go-%d", round)))
		}
		var requests []delivery
		for _, v := range offers {
			requests = c.schedule(rng, requests, v.Member, v)
		}
		var held offer
		p.deliver("/claims", requests, func(code int, got claim) {
			if code == 409 && held.ID != "" {
				return
			}
			if code != 200 || got.Status != "held" || held.ID != "" && !same(held, got.Offer) {
				t.Fatalf("overlapping grants or invalid claim response %d %s", code, got.Status)
			}
			held = got.Offer
			known[held.ID] = got
		})
		if round == 0 {
			if held.Member == "go" {
				c.goFirst++
			} else {
				c.roomsFirst++
			}
		}
		p.restart()
		if got := p.recover(held.ID); got.Status != "held" || !same(got.Offer, held) {
			t.Fatal("lost hold")
		}
		if len(p.listing()) != 1 {
			t.Fatal("partial hold")
		}

		var votes []delivery
		var originals []vote
		// Sometimes lose a whole vote (including retries) in the first
		// two rounds. The only way out of a silent hold is expiry.
		silent := -1
		if round < 2 && rng.Intn(4) == 0 {
			silent = rng.Intn(n)
		}
		for i, e := range held.Roster {
			v := owners[e.ID].decide(p, e, held, offers)
			originals = append(originals, v)
			if i == silent {
				c.dropped++
				continue
			}
			votes = c.schedule(rng, votes, e.Owner, v)
		}
		// The observer records the reply. Owners see no reply at all,
		// even if the final vote committed the match.
		p.deliver("/votes", votes, func(code int, got claim) {
			if code != 200 {
				t.Fatalf("vote returned %d", code)
			}
			if known[held.ID].Status == "committed" && got.Status != "committed" {
				t.Fatal("lost commit on duplicate")
			}
			known[held.ID] = got
		})
		p.ms = held.Until + 1
		p.restart()
		recovered := p.recover(held.ID)
		switch recovered.Status {
		case "expired":
			c.expired++
		case "declined":
			c.declined++
			goDeclined = held.Member == "go"
		case "committed":
			if held.Member != "rooms" || silent >= 0 {
				t.Fatal("owner choice or missing vote ignored")
			}
		default:
			t.Fatal("stuck hold", held.ID)
		}
		// Delayed requests cannot resurrect a timed-out or declined
		// claim, issue another decision, or refresh its original lease.
		p.post("/claims", held.Member, held, 200)
		for i, e := range held.Roster {
			p.post("/votes", e.Owner, originals[i], 200)
		}
		if !bytes.Equal(wire(recovered), wire(p.recover(held.ID))) {
			t.Fatal("retry changed decision")
		}
		if p.audit(known, owners, n) {
			if p.listing()["B"] != initial["B"] {
				t.Fatal("losing seat lost its wait")
			}
			other := offer{ID: "reuse", Member: "go", Roster: []entry{initial["B"], initial["A"]}, Until: p.ms + holdMS}
			p.post("/claims", "go", other, 409)
			c.matched++
			return
		}
		c.retries++
	}
	t.Fatal("no match after network recovered")
}

func TestPoolRace(t *testing.T) {
	for _, n := range []int{2, 4} {
		t.Run(fmt.Sprintf("N%d", n), func(t *testing.T) {
			results := make([]counts, 1000)
			t.Cleanup(func() {
				var c counts
				for _, r := range results {
					c.matched += r.matched
					c.goFirst += r.goFirst
					c.roomsFirst += r.roomsFirst
					c.dropped += r.dropped
					c.duplicates += r.duplicates
					c.retries += r.retries
					c.expired += r.expired
					c.declined += r.declined
				}
				t.Logf("N=%d matched=%d first_go=%d first_rooms=%d dropped=%d duplicated=%d retries=%d expired=%d declined=%d",
					n, c.matched, c.goFirst, c.roomsFirst, c.dropped, c.duplicates, c.retries, c.expired, c.declined)
			})
			for i := range results {
				t.Run(fmt.Sprintf("seed%d", i+1), func(t *testing.T) {
					t.Parallel()
					race(t, n, int64(i+1), &results[i])
				})
			}
		})
	}
}
