// Package mm is the reference matchmaker of the open matchmaker protocol (draft 5, sections 2, 3 and 6):
// one region, an in-memory queue, tickets signed with its own key, and a small results log.
// SPDX-License-Identifier: MIT OR Apache-2.0
package mm

import (
	"fmt"
	"math"
	"sort"
	"time"
)

// Declaration is a game's, registered with the matchmaker by its developer (never taken from a request).
type Declaration struct {
	Version int    `json:"omc_declaration"`
	Game    string `json:"game"`
	Modes   []Mode `json:"modes"`
}

type Mode struct {
	ID               string   `json:"id"`
	Players          int      `json:"players"`
	Teams            int      `json:"teams"`
	SeatsPerComputer int      `json:"seatsPerComputer"`
	Matching         Matching `json:"matching"`
}

type Matching struct {
	Prefer       []string        `json:"prefer"`
	MaxGap       *float64        `json:"maxGap"`
	Window       float64         `json:"window"`
	Widen        float64         `json:"widen"` // window grows by this much per minute waited; it only ranks
	Require      map[string]any  `json:"require"`
	Attributes   map[string]Attr `json:"attributes"`
	PlayerMaySet []string        `json:"playerMaySet"`
}

type Attr struct {
	Type     string  `json:"type"`     // number, text, set
	Match    string  `json:"match"`    // same, close, overlap, different
	Strength string  `json:"strength"` // require or prefer
	Within   float64 `json:"within"`   // for "close": how far apart still counts as the same
}

// DefaultMode leaves the count open until the queue knows the computers' seats.
func DefaultMode(id string) *Mode { return &Mode{ID: id} }

// ReadTicket accepts at most eight repeated seat fields.
const maxTicketSeats = 8

func (d *Declaration) Mode(id string) *Mode {
	for i := range d.Modes {
		if d.Modes[i].ID == id {
			return &d.Modes[i]
		}
	}
	return nil
}

// Seeker is what the rules look at in a queue entry.
type Seeker struct {
	Pool          string // game, fingerprint, mode, channel: two pools never meet (rule 4)
	EngineRelease string // independent of Build and gameplay; empty matches only empty
	// Private: the channel is "private:<id>", a match the players set up with a code. Everyone in it may meet:
	// no rating, build or attribute limits (they chose each other).
	Private bool
	Since   time.Time
	Seats   int
	Mode    *Mode // from the declaration this entry's build registered
	Rating  float64
	Region  string
	Build   string
	Attrs   map[string]any
}

func (s *Seeker) window(now time.Time) float64 {
	return s.Mode.Matching.Window + s.Mode.Matching.Widen*now.Sub(s.Since).Minutes()
}

func truthy(v any) bool {
	switch x := v.(type) {
	case nil:
		return false
	case bool:
		return x
	case string:
		return x != "" && x != "any"
	}
	return true
}

func num(v any) (float64, bool) { f, ok := v.(float64); return f, ok }

func set(v any) map[string]bool {
	m := map[string]bool{}
	if l, ok := v.([]any); ok {
		for _, x := range l {
			m[fmt.Sprint(x)] = true
		}
	}
	return m
}

// compare says how far apart two values are under a rule: 0 means the rule holds.
func compare(a, b any, rule string) float64 {
	if a == nil || b == nil {
		return math.Inf(1)
	}
	switch rule {
	case "close":
		x, ok1 := num(a)
		y, ok2 := num(b)
		if !ok1 || !ok2 {
			return math.Inf(1)
		}
		return math.Abs(x - y)
	case "overlap":
		sa, sb := set(a), set(b)
		for k := range sa {
			if sb[k] {
				return 0
			}
		}
		return 1
	case "different":
		if fmt.Sprint(a) != fmt.Sprint(b) {
			return 0
		}
		return 1
	}
	if fmt.Sprint(a) == fmt.Sprint(b) {
		return 0
	}
	return 1
}

// Allowed is rule 2: a pairing is offered only when every limit of BOTH sides holds.
func Allowed(a, b *Seeker) bool {
	if a.Pool != b.Pool || a.EngineRelease != b.EngineRelease {
		return false // rule 4
	}
	if a.Private {
		return true
	}
	for _, x := range []*Seeker{a, b} {
		m := x.Mode.Matching
		if m.MaxGap != nil && math.Abs(a.Rating-b.Rating) > *m.MaxGap {
			return false
		}
		if truthy(m.Require["build"]) && a.Build != b.Build {
			return false
		}
		if truthy(m.Require["region"]) && a.Region != b.Region {
			return false
		}
		for name, at := range m.Attributes {
			if at.Strength == "require" {
				if d := compare(a.Attrs[name], b.Attrs[name], at.Match); d == 0 || at.Match == "close" && d <= at.Within {
					continue
				}
				return false
			}
		}
	}
	return true
}

// Score is rule 3: how c ranks for the anchor, by the anchor's priorities, most important first. It never
// refuses anyone.
func Score(anchor, c *Seeker, now time.Time) []float64 {
	var out []float64
	m := anchor.Mode.Matching
	names := append([]string{}, m.Prefer...)
	for n, at := range m.Attributes { // prefer-strength attributes rank after the listed ones
		if at.Strength == "prefer" && !contains(names, n) {
			names = append(names, n)
		}
	}
	sort.Strings(names[len(m.Prefer):])
	for _, p := range names {
		var d float64
		switch p {
		case "rating":
			gap := math.Abs(anchor.Rating - c.Rating)
			if gap > math.Max(anchor.window(now), c.window(now)) { // within either window counts as equal
				d = gap
			}
		case "region":
			d = compare(anchor.Region, c.Region, "same")
		case "build":
			d = compare(anchor.Build, c.Build, "same")
		case "speed": // no ping measurements in the reference matchmaker
		default:
			if at, ok := m.Attributes[p]; ok {
				if d = compare(anchor.Attrs[p], c.Attrs[p], at.Match); at.Match == "close" && d <= at.Within {
					d = 0
				}
			}
		}
		out = append(out, d)
	}
	return out
}

func contains(l []string, s string) bool {
	for _, x := range l {
		if x == s {
			return true
		}
	}
	return false
}

func less(a, b []float64) bool {
	for i := range a {
		if a[i] != b[i] {
			return a[i] < b[i]
		}
	}
	return false
}

// Form picks the matches to propose among the seekers waiting now. Rule 1: nobody is held back for a
// better match later, and nothing here looks at a clock except to rank. The longest waiter anchors; when
// no full lineup exists with it, the next one tries, and it keeps its place.
func Form(waiting []*Seeker, now time.Time) [][]*Seeker {
	ws := append([]*Seeker{}, waiting...)
	sort.SliceStable(ws, func(i, j int) bool { return ws[i].Since.Before(ws[j].Since) })
	used := map[*Seeker]bool{}
	var out [][]*Seeker
	for _, a := range ws {
		if used[a] {
			continue
		}
		need := a.Mode.Players
		var cands []*Seeker
		for _, c := range ws {
			if c != a && !used[c] && Allowed(a, c) {
				cands = append(cands, c)
			}
		}
		sort.SliceStable(cands, func(i, j int) bool { return less(Score(a, cands[i], now), Score(a, cands[j], now)) })
		// A declaration can come from any compatible entry. Two undeclared
		// singles must not pair early when another build declares three.
		if need == 0 {
			for _, c := range cands {
				if c.Mode.Players >= a.Seats+c.Seats && c.Mode.Players <= maxTicketSeats {
					need = c.Mode.Players
					break
				}
			}
		}
		group, seats := []*Seeker{a}, a.Seats
		for _, c := range cands {
			if c.Mode.Players != 0 && c.Mode.Players != need {
				continue
			}
			if seats+c.Seats > maxTicketSeats || need != 0 && seats+c.Seats > need {
				continue
			}
			ok := true
			for _, g := range group[1:] {
				ok = ok && Allowed(g, c)
			}
			if ok {
				group, seats = append(group, c), seats+c.Seats
				if need == 0 { // no declaration: take the two computers' actual seat lists
					need = seats
				}
			}
			if seats == need {
				break
			}
		}
		if seats == need && len(group) > 1 {
			for _, g := range group {
				used[g] = true
			}
			out = append(out, group)
		}
	}
	return out
}
