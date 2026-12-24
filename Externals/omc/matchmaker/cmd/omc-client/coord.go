package main

import "strings"

// Queue is one matchmaker this computer is queued at.
type Queue struct {
	Name    string
	URL     string // the socket URL (holds a ticket: never logged)
	Results string // issuer.json's results URL: where the game sends its signed receipts
	YG      bool   // YouGame's socket: site-ticket auth, its own frame names (see normalize)
	Send    func(m map[string]any)
	Dead    bool
}

// normalize maps a frame to the reference names. The mapping table for YouGame's socket (PR 4573/4575):
//
//	t                       -> type (older frames)
//	searching               -> waiting
//	paused {paused}         -> waiting {paused}
//	proposal id             -> proposal
//	go signedTicket (OMC)   -> ticket; YouGame's own room ticket -> site_ticket
func normalize(m map[string]any, yg bool) map[string]any {
	if m["type"] == nil && m["t"] != nil {
		m["type"] = m["t"]
	}
	switch m["type"] {
	case "searching":
		m["type"] = "waiting"
	case "paused":
		m["type"] = "waiting"
	}
	if m["proposal"] == nil && m["id"] != nil && m["type"] == "proposal" {
		m["proposal"] = m["id"]
	}
	if yg && m["type"] == "go" {
		m["site_ticket"] = m["ticket"]
		m["ticket"] = m["signedTicket"]
		if m["host"] == nil {
			m["host"] = 0.0
		}
		if m["machine"] == nil && m["slot"] != nil {
			m["machine"] = m["slot"]
		}
	}
	return m
}

// closedAs is what a socket closing means. YouGame closes 4001 (we declined), 4002 (accept timed out), 1000
// "didnt-start" or "matched". The reference matchmaker closes 1000 "didnt-start" or "matched" too.
func closedAs(code int, reason string) string {
	switch {
	case code == 4001:
		return "declined"
	case code == 4002:
		return "timeout"
	case code == 4003:
		return "auth"
	case strings.Contains(reason, "matched"):
		return "matched"
	}
	return "closed"
}

// Coord is the client's rule for several queues: a proposal from one pauses the others; go leaves them;
// a proposal that falls through resumes them. A second proposal while one is being accepted is declined.
type Coord struct {
	Qs     []*Queue
	Active *Queue // whose proposal we accepted
	Done   *Queue // whose go we got
	Accept func(q *Queue, proposal string) map[string]any
}

func (c *Coord) others(q *Queue, typ string) {
	for _, o := range c.Qs {
		if o != q && !o.Dead {
			o.Send(map[string]any{"type": typ})
		}
	}
}

// Handle takes one frame from q; it returns the go when one arrives.
func (c *Coord) Handle(q *Queue, m map[string]any) map[string]any {
	switch m["type"] {
	case "proposal":
		p, _ := m["proposal"].(string)
		if c.Done != nil || (c.Active != nil && c.Active != q) {
			q.Send(map[string]any{"type": "decline", "proposal": p})
			return nil
		}
		c.Active = q
		c.others(q, "pause")
		a := map[string]any{"type": "accept", "proposal": p}
		if c.Accept != nil {
			a = c.Accept(q, p)
		}
		q.Send(a)
	case "cancelled":
		if m["proposal"] == nil && m["queue"] != nil { // removed from that queue
			q.Dead = true
		}
		if q == c.Active && c.Done == nil {
			c.Active = nil
			c.others(q, "resume")
		}
	case "go":
		if c.Done == nil {
			c.Done, c.Active = q, q
			c.others(q, "cancel")
			for _, o := range c.Qs {
				if o != q {
					o.Dead = true
				}
			}
			return m
		}
	}
	return nil
}

// Closed: q's socket is gone for good.
func (c *Coord) Closed(q *Queue) {
	q.Dead = true
	if q == c.Active && c.Done == nil {
		c.Active = nil
		c.others(q, "resume")
	}
}

func (c *Coord) AllDead() bool {
	for _, q := range c.Qs {
		if !q.Dead {
			return false
		}
	}
	return true
}
