// The whole experiment, including this HTTP handler, is test-only. One host
// process, one pool, one pre-registered opaque search ID per physical seat.
// SPDX-License-Identifier: MIT OR Apache-2.0
package poolhost

import (
	"crypto/ed25519"
	"encoding/base64"
	"encoding/json"
	"errors"
	"net/http"
	"os"
	"slices"
	"strings"
	"sync"
)

const (
	leaseMS         = 30_000
	holdMS          = 5_000
	maxHeldSeats    = 4
	claimsPerSecond = 12
)

type entry struct {
	ID, Owner, Declaration, Region string
	Rating, Seq, Until             int64
	Withdraw                       bool
}

// Roster contains the exact listing versions, including every declaration
// hash. The proposer supplies the order. The host only checks membership.
type offer struct {
	ID, Member string
	Roster     []entry
	Until      int64
}

type vote struct {
	Offer offer
	Seat  string
	Yes   bool
}

type claim struct {
	Offer  offer
	Status string
	Votes  map[string][]byte // unanimous signatures are the proof of commit
}

type state struct {
	Entries map[string]entry
	Claims  map[string]*claim
}

// Holds and consumed seats are derived from the same durable decision. There
// is no separate lock table to partly update, leak or rebuild after a crash.
func (s *state) occupying(id string) *claim {
	for _, c := range s.Claims {
		if c.Status == "held" || c.Status == "committed" {
			for _, e := range c.Offer.Roster {
				if e.ID == id {
					return c
				}
			}
		}
	}
	return nil
}

type host struct {
	mu     sync.Mutex
	path   string
	now    func() int64
	owners map[string]string // authorized seat -> member, fixed for this pool
	keys   map[string]ed25519.PublicKey
	rates  map[string]window
	cut    func(string) // process crash injection, nil in normal operation
}

type window struct {
	second int64
	count  int
}

func wire(v any) []byte {
	b, err := json.Marshal(v)
	if err != nil {
		panic(err)
	} // only concrete JSON types below
	return b
}

func signed(route, member string, body any) []byte {
	return wire([]any{"pool-proof-1", route, member, body})
}

func (h *host) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	h.mu.Lock()
	defer h.mu.Unlock()
	// Read the last committed snapshot even on retry after an I/O error.
	s := state{make(map[string]entry), make(map[string]*claim)}
	b, err := os.ReadFile(h.path)
	if !errors.Is(err, os.ErrNotExist) && (err != nil || json.Unmarshal(b, &s) != nil) {
		w.WriteHeader(500)
		return
	}
	now := h.now()
	expired := false
	for _, c := range s.Claims {
		if c.Status == "held" && c.Offer.Until <= now {
			c.Status = "expired"
			expired = true
		}
	}
	result, code, changed := h.handle(&s, r, now)
	if (expired || changed) && h.save(&s) != nil {
		w.WriteHeader(500)
		return
	}
	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(code)
	w.Write(wire(result))
}

// Sync and replace in the same directory before acknowledging. A process
// killed before rename leaves only an ignored staging file.
func (h *host) save(s *state) error {
	tmp := h.path + ".next"
	f, err := os.OpenFile(tmp, os.O_CREATE|os.O_TRUNC|os.O_WRONLY, 0600)
	if err != nil {
		return err
	}
	_, err = f.Write(wire(s))
	if err == nil {
		err = f.Sync()
	}
	if closeErr := f.Close(); err == nil {
		err = closeErr
	}
	if err != nil {
		return err
	}
	if h.cut != nil {
		h.cut("before")
	}
	if err = os.Rename(tmp, h.path); err != nil {
		return err
	}
	if h.cut != nil {
		h.cut("after")
	}
	return nil
}

func (h *host) handle(s *state, r *http.Request, now int64) (any, int, bool) {
	path := r.URL.Path
	if r.Method == "GET" {
		if path == "/entries" {
			free := map[string]entry{}
			for id, e := range s.Entries {
				if !e.Withdraw && now < e.Until && s.occupying(id) == nil {
					free[id] = e
				}
			}
			return free, 200, false
		}
		if id, ok := strings.CutPrefix(path, "/claims/"); ok && s.Claims[id] != nil {
			return s.Claims[id], 200, false
		}
		return nil, 404, false
	}
	var e entry
	var p offer
	var v vote
	var cancelID string
	bodies := map[string]any{"/entries": &e, "/claims": &p, "/votes": &v, "/cancel": &cancelID}
	body := bodies[path]
	if r.Method != "POST" || body == nil || json.NewDecoder(r.Body).Decode(body) != nil {
		return nil, 400, false
	}
	by := r.Header.Get("Member")
	sig, err := base64.StdEncoding.DecodeString(r.Header.Get("Signature"))
	if key := h.keys[by]; err != nil || len(key) != ed25519.PublicKeySize || !ed25519.Verify(key, signed(path, by, body), sig) {
		return nil, 403, false
	}
	switch path {
	case "/entries":
		if e.ID == "" || e.Owner != by || h.owners[e.ID] != by || e.Declaration == "" {
			return nil, 403, false
		}
		old := s.Entries[e.ID]
		if e == old {
			return e, 200, false
		}
		if e.Seq <= old.Seq || old.Withdraw || e.Until <= now || e.Until > now+leaseMS {
			return nil, 409, false
		}
		if c := s.occupying(e.ID); c != nil {
			if c.Status == "committed" || !e.Withdraw {
				return nil, 409, false
			}
			c.Status = "cancelled"
		}
		s.Entries[e.ID] = e
		return e, 200, true
	case "/claims":
		if by != p.Member || p.ID == "" {
			return nil, 403, false
		}
		if c := s.Claims[p.ID]; c != nil {
			if !same(c.Offer, p) {
				return nil, 409, false
			}
			return c, 200, false // never extend, re-open or charge a retry
		}
		if h.rates == nil {
			h.rates = map[string]window{}
		}
		rate := h.rates[by]
		if rate.second != now/1000 {
			rate = window{second: now / 1000}
		}
		if rate.count >= claimsPerSecond {
			return nil, 429, false
		}
		rate.count++
		h.rates[by] = rate
		if len(p.Roster) < 2 || p.Until <= now || p.Until > now+holdMS {
			return nil, 400, false
		}
		held := len(p.Roster)
		for _, c := range s.Claims {
			if c.Status == "held" && c.Offer.Member == by {
				held += len(c.Offer.Roster)
			}
		}
		if held > maxHeldSeats {
			return nil, 429, false
		}
		seen := map[string]bool{}
		own := false
		for _, seat := range p.Roster {
			if seen[seat.ID] || seat.Withdraw || seat.Until < p.Until || s.Entries[seat.ID] != seat || s.occupying(seat.ID) != nil {
				return nil, 409, false
			}
			seen[seat.ID] = true
			own = own || seat.Owner == by
		}
		if !own {
			return nil, 403, false
		} // reciprocity: the drawing seat is listed too
		c := &claim{p, "held", map[string][]byte{}}
		s.Claims[p.ID] = c
		return c, 200, true
	case "/cancel":
		c := s.Claims[cancelID]
		if c == nil || c.Offer.Member != by {
			return nil, 403, false
		}
		if c.Status != "held" {
			return c, 200, false
		}
		c.Status = "cancelled"
		return c, 200, true
	default: // /votes
		c := s.Claims[v.Offer.ID]
		if c == nil || !same(c.Offer, v.Offer) || !slices.ContainsFunc(c.Offer.Roster, func(e entry) bool { return e.ID == v.Seat && e.Owner == by }) {
			return nil, 403, false
		}
		if c.Status != "held" || c.Votes[v.Seat] != nil {
			return c, 200, false
		}
		if !v.Yes {
			c.Status = "declined"
		} else {
			c.Votes[v.Seat] = sig
			if len(c.Votes) == len(c.Offer.Roster) {
				c.Status = "committed"
			}
		}
		return c, 200, true
	}
}

func same(a, b offer) bool {
	return a.ID == b.ID && a.Member == b.Member && a.Until == b.Until && slices.Equal(a.Roster, b.Roster)
}
