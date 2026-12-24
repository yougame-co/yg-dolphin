// SPDX-License-Identifier: MIT OR Apache-2.0
package poolhost

import (
	"fmt"
	"net/http/httptest"
	"slices"
	"testing"
)

// Complement the reproducible virtual schedules with simultaneous POSTs.
func TestSimultaneous(t *testing.T) {
	for _, n := range []int{2, 4} {
		p := newPool(t, n)
		proposals := []offer{p.goOffer(n, "rating"), p.roomsOffer(n, "region")}
		start := make(chan struct{})
		results := make(chan int, 2)
		for _, o := range proposals {
			go func() {
				req := p.request("/claims", o.Member, o)
				<-start
				results <- send(p.h, req).Code
			}()
		}
		close(start)
		a, b := <-results, <-results
		if !(a == 200 && b == 409 || a == 409 && b == 200) || len(p.listing()) != 1 {
			t.Fatalf("N%d: %d %d", n, a, b)
		}
		p.ms = holdMS
		p.restart()
		if len(p.listing()) != n+1 {
			t.Fatal("stuck hold")
		}
	}
}

func TestEntriesAndWithdrawal(t *testing.T) {
	p := newPool(t, 2)
	original := p.listing()["A"]
	p.ms = 10000
	fresh := original
	fresh.Seq++
	fresh.Until += p.ms
	req := p.request("/entries", "rooms", fresh)
	req.Header.Set("Member", fresh.Owner)
	p.check(req, send(p.h, req), 403, nil)
	p.post("/entries", fresh.Owner, fresh, 200)
	p.post("/entries", fresh.Owner, original, 409)
	held := p.goOffer(2, "held")
	p.post("/claims", "go", held, 200)
	fresh.Seq++
	fresh.Withdraw = true
	p.post("/entries", fresh.Owner, fresh, 200)
	p.restart()
	if p.recover(held.ID).Status != "cancelled" || len(p.listing()) != 2 {
		t.Fatal("withdraw did not release peers")
	}
	p.post("/entries", fresh.Owner, original, 409)
	p.post("/claims", "rooms", offer{"gone", "rooms", []entry{original, p.listing()["C"]}, p.ms + holdMS}, 409)
	p.ms = leaseMS
	if len(p.listing()) != 0 {
		t.Fatal("expired listing")
	}
}

func TestBindingAndFallback(t *testing.T) {
	p := newPool(t, 2)
	e := p.listing()["C"]
	e.Withdraw = true
	e.Seq++
	p.post("/entries", e.Owner, e, 200)
	o := p.goOffer(2, "only")
	p.post("/claims", "go", o, 200)
	p.post("/votes", "go", vote{o, "A", true}, 403)
	bad := o
	bad.Roster = slices.Clone(o.Roster)
	bad.Roster[1].Declaration = "different"
	p.post("/claims", "go", bad, 409)
	p.post("/votes", "anchor", vote{bad, "A", true}, 403)
	p.post("/votes", "anchor", vote{o, "A", true}, 200)
	p.post("/cancel", "rooms", o.ID, 403)
	p.post("/cancel", "go", o.ID, 200)
	p.post("/votes", "go", vote{o, "B", true}, 200)
	if len(p.listing()) != 2 || p.recover(o.ID).Status != "cancelled" {
		t.Fatal("late vote after cancel")
	}
	next := p.goOffer(2, "next")
	p.post("/claims", "go", next, 200)
	// A previous signature cannot be moved to a new ID, even for the same roster.
	req := p.request("/votes", "anchor", vote{next, "A", true})
	req.Header.Set("Signature", p.request("/votes", "anchor", vote{o, "A", true}).Header.Get("Signature"))
	p.check(req, send(p.h, req), 403, nil)
	for _, seat := range next.Roster {
		voter := owner{}
		v := voter.decide(p, seat, next, []offer{next})
		p.post("/votes", seat.Owner, v, 200)
	}
	if p.recover(next.ID).Status != "committed" || p.ms != 0 {
		t.Fatal("no immediate fallback")
	}
}

func TestReciprocityAndLimits(t *testing.T) {
	p := newPool(t, 4)
	free := p.listing()
	makeOffer := func(id string, ids string) offer {
		o := offer{ID: id, Member: "go", Until: holdMS}
		for _, ch := range ids {
			o.Roster = append(o.Roster, free[string(ch)])
		}
		return o
	}
	p.post("/claims", "go", makeOffer("outsider", "AC"), 403)
	p.post("/claims", "go", makeOffer("duplicate", "BB"), 409)
	// Another registered Go seat, initially unlisted.
	f := free["B"]
	f.ID = "F"
	free["F"] = f
	p.h.owners["F"] = "go"
	p.post("/claims", "go", makeOffer("missing", "AF"), 409)
	p.post("/entries", "go", f, 200)
	p.post("/claims", "go", makeOffer("one", "ABCD"), 200)
	p.restart()
	p.post("/claims", "go", makeOffer("two", "EF"), 429)
	p.post("/cancel", "go", "one", 200)
	for i := 1; i < claimsPerSecond; i++ {
		p.post("/claims", "go", makeOffer(fmt.Sprint(i), "AC"), 403)
	}
	p.post("/claims", "go", makeOffer("two", "EF"), 429)
	p.ms = 1000
	p.post("/claims", "go", makeOffer("two", "EF"), 200)
	req := httptest.NewRequest("GET", "/claims/missing", nil)
	p.check(req, send(p.h, req), 404, nil)
}

// On owner restart the only local fact that survives is which decision
// to fetch. The very same timeout can conceal either outcome.
func TestRecoverBeforeReuse(t *testing.T) {
	for _, commit := range []bool{false, true} {
		t.Run(fmt.Sprintf("commit=%t", commit), func(t *testing.T) {
			p := newPool(t, 2)
			a := p.listing()["A"]
			first, other := p.roomsOffer(2, "first"), p.goOffer(2, "other")
			p.post("/claims", first.Member, first, 200)
			voter := owner{}
			yes := voter.decide(p, a, first, []offer{first, other})
			savedID := voter.pending
			p.post("/votes", a.Owner, yes, 200)
			if commit {
				p.post("/votes", "rooms", vote{first, "C", true}, 200)
			}

			p.ms = first.Until + 1
			p.restart()
			restored := owner{pending: savedID}
			other.Until = p.ms + holdMS
			retry := restored.decide(p, a, other, []offer{other})
			if retry.Yes == commit {
				t.Fatal("reused a committed seat or kept an expired hold")
			}
			if commit {
				p.post("/claims", other.Member, other, 409)
				restored.reconcile(p)
				if restored.started != first.ID || restored.starts != 1 {
					t.Fatal("missed or duplicated start")
				}
			} else {
				p.post("/claims", other.Member, other, 200)
				p.post("/votes", a.Owner, retry, 200)
			}
		})
	}
}
