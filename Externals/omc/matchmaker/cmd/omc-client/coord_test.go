package main

import (
	"fmt"
	"strings"
	"testing"
)

func fakes(names ...string) (*Coord, map[string]*Queue, *[]string) {
	var sent []string
	c := &Coord{}
	qs := map[string]*Queue{}
	for _, n := range names {
		q := &Queue{Name: n}
		q.Send = func(m map[string]any) { sent = append(sent, fmt.Sprintf("%s:%s", q.Name, m["type"])) }
		qs[n] = q
		c.Qs = append(c.Qs, q)
	}
	return c, qs, &sent
}

func expect(t *testing.T, sent *[]string, want string) {
	t.Helper()
	if got := strings.Join(*sent, " "); got != want {
		t.Fatalf("sent %q, want %q", got, want)
	}
	*sent = nil
}

func TestRejectPlainSignalling(t *testing.T) {
	if _, err := dialSignalling(t.Context(), "ws://127.0.0.1:1/socket", nil); err == nil || !strings.Contains(err.Error(), "require WSS") {
		t.Fatal("expected a WSS requirement before dialing")
	}
}

func TestEngineMismatchText(t *testing.T) {
	const player = "the other player is on a different engine release"
	if got := privateCodeText["engine_release"]; got != player {
		t.Fatalf("player saw %q", got)
	}
	if got := logReason(player); !strings.Contains(got, "bump netplay_key with an engine release that can't play the previous one") {
		t.Fatalf("missing guidance in %q", got)
	}
	if got := logReason("expired"); got != "expired" {
		t.Fatalf("unrelated reason changed to %q", got)
	}
}

func TestQueueKeys(t *testing.T) {
	oldProfile, oldRelease := profile, engineRelease
	defer func() { profile, engineRelease = oldProfile, oldRelease }()
	profile, engineRelease = "toy", ""
	if pool := queuePool("1v1", pickFingerprint("")); pool["fingerprint"] != strings.Repeat("00", 32) || pool["engine_release"] != nil {
		t.Fatal(pool)
	}
	engineRelease = "net-1"
	fp := pickFingerprint(strings.Repeat("AB", 32))
	if pool := queuePool("1v1", fp); pool["fingerprint"] != strings.Repeat("ab", 32) || pool["engine_release"] != "net-1" {
		t.Fatal(pool)
	}
}

func TestPauseResumeLeave(t *testing.T) {
	c, q, sent := fakes("a", "b", "c")
	c.Handle(q["a"], map[string]any{"type": "proposal", "proposal": "p1"})
	expect(t, sent, "b:pause c:pause a:accept")
	c.Handle(q["c"], map[string]any{"type": "proposal", "proposal": "p2"}) // raced past its pause
	expect(t, sent, "c:decline")
	c.Handle(q["a"], map[string]any{"type": "cancelled", "proposal": "p1", "reason": "timeout"}) // fell through, a kept its place
	expect(t, sent, "b:resume c:resume")
	if q["a"].Dead || c.Active != nil {
		t.Fatal("a should still be queued and nothing active")
	}
	c.Handle(q["b"], map[string]any{"type": "proposal", "proposal": "p3"})
	expect(t, sent, "a:pause c:pause b:accept")
	if g := c.Handle(q["b"], map[string]any{"type": "go"}); g == nil {
		t.Fatal("no go")
	}
	expect(t, sent, "a:cancel c:cancel")
	if !q["a"].Dead || !q["c"].Dead || c.Done != q["b"] {
		t.Fatal("others should be left")
	}
	c.Handle(q["a"], map[string]any{"type": "proposal", "proposal": "late"})
	expect(t, sent, "a:decline")
}

func TestRemovedAndClosed(t *testing.T) {
	c, q, sent := fakes("a", "b")
	c.Handle(q["a"], map[string]any{"type": "proposal", "proposal": "p1"})
	expect(t, sent, "b:pause a:accept")
	c.Closed(q["a"]) // YouGame closes 4002 on an accept timeout
	expect(t, sent, "b:resume")
	c.Handle(q["b"], map[string]any{"type": "cancelled", "queue": "x", "reason": "cancelled"})
	if !c.AllDead() {
		t.Fatal("both gone")
	}
}

func TestYouGameNames(t *testing.T) {
	m := normalize(map[string]any{"t": "paused", "paused": true}, true)
	if m["type"] != "waiting" {
		t.Fatal(m)
	}
	g := normalize(map[string]any{"type": "go", "ticket": "site", "signedTicket": "omc", "slot": 1.0}, true)
	if g["ticket"] != "omc" || g["site_ticket"] != "site" || g["machine"] != 1.0 {
		t.Fatal(g)
	}
	if closedAs(4001, "") != "declined" || closedAs(1000, "status = StatusNormalClosure and reason = \"matched\"") != "matched" {
		t.Fatal("close codes")
	}
}

func TestSelectMode(t *testing.T) {
	decl := []byte(`{"modes":[{"id":"arena","players":3},{"id":"pairs","players":4}]}`)
	for _, tc := range []struct {
		requested string
		decl      []byte
		want      string
	}{
		{"", decl, "arena"}, {"pairs", decl, "pairs"}, {"", nil, "1v1"},
		{"", []byte(`{"modes":[{"id":"1v1","players":2}]}`), "1v1"},
	} {
		if got, err := selectMode(tc.requested, tc.decl); err != nil || got != tc.want {
			t.Fatalf("got %q, %v, want %q", got, err, tc.want)
		}
	}
	if _, err := selectMode("", []byte(`{"modes":[]}`)); err == nil {
		t.Fatal("empty declaration silently queued singles")
	}
}
