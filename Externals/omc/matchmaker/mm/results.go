package mm

import (
	"bufio"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"io"
	"net/http"
	"os"
	"sort"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/yougame-co/omc/matchmaker/omcfmt"
)

// Results is an append-only log of signed receipts (IDENTITY-RECEIPT.md section 6). It accepts by signature,
// not by sender, and keys entries so no claim can take another's place:
//   - complete: one per (match id, in time or not);
//   - one-sided, unfinished, void: every distinct receipt id is kept, so each side's claim stands.
type Results struct {
	mu       sync.Mutex
	entries  []*Held
	byID     map[[32]byte]*Held
	complete map[string]*Held
	file     *os.File
	ourKey   []byte
}

type Held struct {
	N        int
	R        *omcfmt.Receipt
	Bytes    []byte
	Received time.Time
}

func NewResults(path string, ourKey []byte) (*Results, error) {
	l := &Results{byID: map[[32]byte]*Held{}, complete: map[string]*Held{}, ourKey: ourKey}
	if path == "" {
		return l, nil
	}
	if f, err := os.Open(path); err == nil {
		s := bufio.NewScanner(f)
		s.Buffer(nil, 1<<20)
		for s.Scan() {
			var row struct {
				Receipt  []byte
				Received time.Time
			}
			if json.Unmarshal(s.Bytes(), &row) == nil {
				l.add(row.Receipt, row.Received)
			}
		}
		f.Close()
	}
	f, err := os.OpenFile(path, os.O_APPEND|os.O_CREATE|os.O_WRONLY, 0o600)
	l.file = f
	return l, err
}

// add returns the entry that holds this receipt (new or old), and whether it is new.
func (l *Results) add(b []byte, at time.Time) (*Held, bool, error) {
	r, err := omcfmt.ReadSignedReceipt(b, l.ourKey)
	if err != nil {
		return nil, false, err
	}
	if h := l.byID[r.ID]; h != nil {
		return h, false, nil
	}
	ck := string(r.Match[:]) + strconv.FormatBool(r.InTime)
	if r.Kind == omcfmt.Complete && l.complete[ck] != nil {
		return l.complete[ck], false, nil
	}
	h := &Held{N: len(l.entries) + 1, R: r, Bytes: b, Received: at}
	l.entries = append(l.entries, h)
	l.byID[r.ID] = h
	if r.Kind == omcfmt.Complete {
		l.complete[ck] = h
	}
	return h, true, nil
}

func (l *Results) Post(b []byte) (*Held, bool, error) {
	l.mu.Lock()
	defer l.mu.Unlock()
	h, isNew, err := l.add(b, time.Now().UTC())
	if isNew && l.file != nil {
		row, _ := json.Marshal(map[string]any{"receipt": b, "received": h.Received})
		l.file.Write(append(row, '\n'))
	}
	return h, isNew, err
}

func (l *Results) view(h *Held) map[string]any {
	r := h.R
	var ports []map[string]any
	for _, p := range r.Ports {
		ports = append(ports, map[string]any{"port": p.Port, "machine": p.Machine, "player": hex.EncodeToString(p.Player)})
	}
	v := map[string]any{
		"n": h.N, "id": hex.EncodeToString(r.ID[:]), "kind": r.Kind.String(), "match": hex.EncodeToString(r.Match[:]),
		"game": r.Profile, "mode": r.Mode, "fingerprint": hex.EncodeToString(r.Fingerprint), "start": r.Start,
		"in_time": r.InTime, "ports": ports, "signed_by": r.SignedBy, "last": r.Last,
		"ticket": r.Ticket != nil, "ticket_ours": r.TicketMatches(l.ourKey),
		"received": h.Received.Format(time.RFC3339), "receipt": base64.StdEncoding.EncodeToString(h.Bytes),
	}
	if m := r.V4; m != nil {
		delete(v, "last") // OMC1 has no fallback checkpoints
		v["wire"] = "OMC1"
		v["peers"] = len(m.Signers)
		v["friends"] = m.Policy[2] != 0
		v["queue"] = m.Policy[1]
		v["share_replay"] = m.Policy[3] != 0
		for i, row := range m.Rows {
			ports[i]["seat"] = row.Seat
			ports[i]["team"] = row.Team
			ports[i]["placement"] = row.Placement
		}
		// Account vouchers are private and outside the receipt ID.
		end := len(h.Bytes)
		for _, voucher := range m.Vouchers {
			end -= 6 + len(voucher.V)
		}
		v["receipt"] = base64.StdEncoding.EncodeToString(h.Bytes[:end])
	}
	return v
}

// ForMatch orders everything held for one match: complete first (in time first); then each signer's best
// one-sided claim (in time, then latest checkpoint) and the rest; then unfinished, latest checkpoint first;
// void last. Nothing is hidden. disagree: the claims held do not all say the same thing.
func ForMatch(hs []*Held) (ordered []*Held, disagree bool) {
	rank := func(h *Held) int {
		switch h.R.Kind {
		case omcfmt.Complete:
			return 0
		case omcfmt.OneSided:
			return 1
		case omcfmt.Unfinished:
			return 2
		}
		return 3
	}
	last := func(h *Held) uint32 {
		var frame uint32
		for _, f := range h.R.Last {
			frame = max(frame, f)
		}
		return frame
	}
	ordered = append(ordered, hs...)
	sort.SliceStable(ordered, func(i, j int) bool {
		a, b := ordered[i], ordered[j]
		if rank(a) != rank(b) {
			return rank(a) < rank(b)
		}
		if a.R.Kind == omcfmt.OneSided && a.R.SignedBy != b.R.SignedBy {
			return a.R.SignedBy < b.R.SignedBy
		}
		if a.R.InTime != b.R.InTime {
			return a.R.InTime
		}
		return last(a) > last(b)
	})
	results := map[string]bool{}
	for _, h := range hs {
		if h.R.Kind == omcfmt.Void {
			disagree = true
		}
		if h.R.V4 != nil {
			results[string(h.R.Result)] = true // OMC1 requires byte-for-byte agreement on B
		} else if h.R.Result != nil {
			results[string(h.R.Result[44:])] = true // placements; frames may differ between honest claims
		}
	}
	return ordered, disagree || len(results) > 1
}

func (l *Results) ServeHTTP(w http.ResponseWriter, q *http.Request) {
	path := strings.TrimPrefix(q.URL.Path, "/results")
	if q.Method == http.MethodPost && path == "/receipts" {
		b, err := io.ReadAll(io.LimitReader(q.Body, 32<<10+1))
		if err != nil || len(b) > 32<<10 {
			writeJSON(w, 413, map[string]any{"error": "a receipt is 32 KB at most"})
			return
		}
		h, isNew, err := l.Post(b)
		if err != nil {
			writeJSON(w, 400, map[string]any{"error": err.Error()})
			return
		}
		l.mu.Lock()
		v := l.view(h)
		l.mu.Unlock()
		v["new"] = isNew
		writeJSON(w, map[bool]int{true: 201, false: 200}[isNew], v)
		return
	}
	if q.Method != http.MethodGet {
		writeJSON(w, 405, map[string]any{"error": "GET or POST"})
		return
	}
	l.mu.Lock()
	defer l.mu.Unlock()
	if id, ok := strings.CutPrefix(path, "/receipts/"); ok {
		var k [32]byte
		if b, err := hex.DecodeString(id); err == nil && len(b) == 32 && l.byID[[32]byte(b)] != nil {
			copy(k[:], b)
			writeJSON(w, 200, l.view(l.byID[k]))
		} else {
			writeJSON(w, 404, map[string]any{"error": "no such receipt"})
		}
		return
	}
	v := q.URL.Query()
	var pick []*Held
	switch path {
	case "/log":
		after, _ := strconv.Atoi(v.Get("after"))
		if after < len(l.entries) {
			pick = l.entries[max(after, 0):]
		}
	case "/receipts":
		for _, h := range l.entries {
			r := h.R
			ok := true
			if m := v.Get("match"); m != "" {
				ok = ok && hex.EncodeToString(r.Match[:]) == strings.ToLower(m)
			}
			if g := v.Get("game"); g != "" {
				ok = ok && r.Profile == g && (v.Get("mode") == "" || r.Mode == v.Get("mode"))
			}
			if p := strings.ToLower(v.Get("player")); p != "" {
				found := false
				for _, port := range r.Ports {
					found = found || hex.EncodeToString(port.Player) == p
				}
				ok = ok && found
			}
			if ok {
				pick = append(pick, h)
			}
		}
	default:
		writeJSON(w, 404, map[string]any{"error": "not found"})
		return
	}
	out := map[string]any{}
	if v.Get("match") != "" {
		var disagree bool
		pick, disagree = ForMatch(pick)
		out["disagree"] = disagree
	}
	list := []map[string]any{}
	for _, h := range pick {
		list = append(list, l.view(h))
	}
	out["entries"] = list
	writeJSON(w, 200, out)
}

func writeJSON(w http.ResponseWriter, code int, v any) {
	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(code)
	json.NewEncoder(w).Encode(v)
}
