// Package omcfmt is a second implementation, in Go, of libomc's byte formats (docs/IDENTITY.md,
// docs/MATCHMAKER.md): field lists, strict Ed25519 checks, delegations, tickets, receipts, join codes and
// UDP probe packets. Where this and the C library differ, the C library wins.
// SPDX-License-Identifier: MIT OR Apache-2.0
package omcfmt

import (
	"bytes"
	"crypto/ed25519"
	"crypto/hmac"
	"crypto/rand"
	"crypto/sha256"
	"encoding/binary"
	"errors"
	"strings"
)

var be = binary.BigEndian

// Field is one entry of a list: key u8, length u32, value.
type Field struct {
	Key int
	V   []byte
}

func Put(b []byte, key int, v []byte) []byte {
	b = append(b, byte(key))
	b = be.AppendUint32(b, uint32(len(v)))
	return append(b, v...)
}

// Fields reads a list. ok is false unless keys ascend, only keys in `repeats` (bit n = key n) repeat, and
// nothing is left over (libomc's tidy).
func Fields(p []byte, repeats uint64) (fs []Field, ok bool) {
	last := 0
	for len(p) >= 5 {
		k, n := int(p[0]), be.Uint32(p[1:])
		if k == 0 || uint64(n) > uint64(len(p)-5) {
			break
		}
		if k < last || (k == last && (k > 63 || repeats>>k&1 == 0)) {
			return nil, false
		}
		last = k
		fs = append(fs, Field{k, p[5 : 5+int(n)]})
		p = p[5+int(n):]
	}
	return fs, len(p) == 0
}

// weak: a point where signatures mean nothing, or a second way to write one (identity.c weak()).
func weak(k []byte) bool {
	o8 := [2][]byte{
		{0x26, 0xe8, 0x95, 0x8f, 0xc2, 0xb2, 0x27, 0xb0, 0x45, 0xc3, 0xf4, 0x89, 0xf2, 0xef, 0x98, 0xf0,
			0xd5, 0xdf, 0xac, 0x05, 0xd3, 0xc6, 0x33, 0x39, 0xb1, 0x38, 0x02, 0x88, 0x6d, 0x53, 0xfc},
		{0xc7, 0x17, 0x6a, 0x70, 0x3d, 0x4d, 0xd8, 0x4f, 0xba, 0x3c, 0x0b, 0x76, 0x0d, 0x10, 0x67, 0x0f,
			0x2a, 0x20, 0x53, 0xfa, 0x2c, 0x39, 0xcc, 0xc6, 0x4e, 0xc7, 0xfd, 0x77, 0x92, 0xac, 0x03}}
	if bytes.Equal(k[:31], o8[0]) || bytes.Equal(k[:31], o8[1]) {
		return true
	}
	if !bytes.Equal(k[1:30], k[2:31]) {
		return false
	}
	top := k[31] & 127
	if k[1] != 0 {
		return k[1] == 255 && top == 127 && k[0] >= 0xEC
	}
	return top == 0 && k[0] < 2
}

// Verify checks sig by key over purpose ‖ data, strictly: S < L (Go checks), R recomputed and compared
// byte for byte (Go does), and no weak key or R.
func Verify(key []byte, purpose string, data, sig []byte) bool {
	if len(key) != 32 || len(sig) != 64 || weak(key) || weak(sig) {
		return false
	}
	return ed25519.Verify(ed25519.PublicKey(key), append([]byte(purpose), data...), sig)
}

func Sign(k ed25519.PrivateKey, purpose string, data []byte) []byte {
	return ed25519.Sign(k, append([]byte(purpose), data...))
}

func text(v []byte, max int) (string, bool) {
	if len(v) == 0 || len(v) > max {
		return "", false
	}
	for _, c := range v {
		if c < 32 || c > 126 {
			return "", false
		}
	}
	return string(v), true
}

// Delegation is what a player key signs: profile ‖ session key ‖ seat ‖ not after.
func Delegation(profile string, session []byte, seat byte, notAfter uint64) []byte {
	m := append([]byte(profile), session...)
	return be.AppendUint64(append(m, seat), notAfter)
}

// SeatCheck checks a delegation; now 0 skips the dates (omc_seat_check).
func SeatCheck(player []byte, profile string, session []byte, seat byte, notAfter, now uint64, sig []byte) bool {
	if len(profile) == 0 || len(profile) > 63 || (now != 0 && (now > notAfter || notAfter-now > 86400)) {
		return false
	}
	return Verify(player, "omc deleg1", Delegation(profile, session, seat, notAfter), sig)
}

// ---- tickets ----

type TicketSeat struct {
	Machine, Seat, Team byte
	Player              []byte
}

type Ticket struct {
	Matchmaker  string
	KeyID       [8]byte
	ID          [16]byte
	Fingerprint [32]byte
	Profile     string
	Mode        string
	Seats       []TicketSeat
	NotAfter    uint64
}

func (t *Ticket) pool() []byte {
	b := append(t.Fingerprint[:], t.Profile...)
	return append(append(b, 0), t.Mode...)
}

func ticketFields(t *Ticket) []byte {
	var b []byte
	b = Put(b, 1, []byte(t.Matchmaker))
	b = Put(b, 2, t.KeyID[:])
	b = Put(b, 3, t.ID[:])
	b = Put(b, 4, t.pool())
	for _, s := range t.Seats {
		b = Put(b, 5, append([]byte{s.Machine, s.Seat, s.Team}, s.Player...))
	}
	return Put(b, 6, be.AppendUint64(nil, t.NotAfter))
}

func WriteTicket(t *Ticket, k ed25519.PrivateKey) []byte {
	b := ticketFields(t)
	return Put(b, 15, Sign(k, "omc ticket1", b))
}

func ReadTicket(p []byte) (*Ticket, bool) {
	fs, ok := Fields(p, 1<<5)
	if !ok {
		return nil, false
	}
	t, got := &Ticket{}, 0
	for _, f := range fs {
		bad := false
		switch f.Key {
		case 1:
			t.Matchmaker, ok = text(f.V, 64)
			bad = !ok
		case 2:
			bad = len(f.V) != 8 || copy(t.KeyID[:], f.V) == 0
		case 3:
			bad = len(f.V) != 16 || copy(t.ID[:], f.V) == 0
		case 4:
			z := bytes.IndexByte(f.V[min(32, len(f.V)):], 0)
			if len(f.V) < 35 || z < 0 {
				return nil, false
			}
			copy(t.Fingerprint[:], f.V)
			var ok1, ok2 bool
			t.Profile, ok1 = text(f.V[32:32+z], 63)
			t.Mode, ok2 = text(f.V[33+z:], 63)
			bad = !ok1 || !ok2
		case 5:
			if len(f.V) != 35 || len(t.Seats) == 8 {
				return nil, false
			}
			t.Seats = append(t.Seats, TicketSeat{f.V[0], f.V[1], f.V[2], f.V[3:]})
		case 6:
			bad = len(f.V) != 8
			if !bad {
				t.NotAfter = be.Uint64(f.V)
			}
		}
		if bad {
			return nil, false
		}
		if f.Key < 7 {
			got |= 1 << f.Key
		}
	}
	return t, got == 126
}

// sealed: field 15, the last, signs everything before it.
func sealed(purpose string, p, key []byte) bool {
	n := len(p)
	return n >= 69 && p[n-69] == 15 && be.Uint32(p[n-68:]) == 64 && Verify(key, purpose, p[:n-69], p[n-64:])
}

func TicketCheck(p, key []byte, now uint64) (*Ticket, bool) {
	t, ok := ReadTicket(p)
	if !ok || now > t.NotAfter || !sealed("omc ticket1", p, key) {
		return nil, false
	}
	return t, true
}

// ---- receipts (omc_receipt_read) ----

const state = 44 // frame u32, L1 u64, inputs sha256

type Kind int

const (
	Complete Kind = iota + 1
	OneSided
	Void
	Unfinished
)

func (k Kind) String() string {
	return [...]string{"", "complete", "one-sided", "void", "unfinished"}[k]
}

type Port struct {
	Port, Machine byte
	Player        []byte
}

type Receipt struct {
	V4             *MatchV4 // nil for legacy receipts
	Kind           Kind
	ID             [32]byte
	Match          [16]byte
	Profile, Mode  string
	Fingerprint    []byte
	Start          uint64
	InTime         bool
	Ports          []Port
	SignedBy       int       // one bit per peer
	Last           [2]uint32 // checkpoint frames signed by host, guest
	Result, Ticket []byte
	FinalFrame     uint32
}

func signedState(key []byte, purpose string, part [32]byte, v, sig []byte) bool {
	return Verify(key, purpose, append(part[:], v...), sig)
}

var errReceipt = errors.New("not a valid receipt")

// ReadReceipt checks every signature in a receipt and says what kind it is.
func ReadReceipt(all []byte) (*Receipt, error) {
	r := &Receipt{}
	fs, ok := Fields(all, 1<<3|1<<16)
	if !ok || len(fs) == 0 || fs[0].Key != 1 {
		return nil, errReceipt
	}
	part := fs[0].V
	pfs, ok := Fields(part, 1<<10)
	if !ok {
		return nil, errReceipt
	}
	var keyOf [2][]byte
	var ticketHash []byte
	got := 0
	for _, f := range pfs {
		bad := false
		switch f.Key {
		case 1:
			bad = len(f.V) != 1 || f.V[0] != 1
		case 2, 4:
			s, ok := text(f.V, 63)
			bad = !ok
			if f.Key == 2 {
				r.Profile = s
			} else {
				r.Mode = s
			}
		case 3:
			bad, r.Fingerprint = len(f.V) != 32, f.V
		case 5, 6:
			bad, keyOf[f.Key-5] = len(f.V) != 32, f.V
		case 7, 8:
			bad = len(f.V) != 16
		case 9:
			bad = len(f.V) != 4
		case 10:
			n := len(r.Ports)
			if len(f.V) != 34 || n == 8 || f.V[0] >= 8 || f.V[1] > 1 || (n > 0 && f.V[0] <= r.Ports[n-1].Port) {
				return nil, errReceipt
			}
			r.Ports = append(r.Ports, Port{f.V[0], f.V[1], f.V[2:]})
		case 11:
			bad = len(f.V) != 32
		case 12:
			bad = len(f.V) != 8
			if !bad {
				r.Start = be.Uint64(f.V)
			}
		case 13:
			bad, ticketHash = len(f.V) != 32, f.V
		}
		if bad {
			return nil, errReceipt
		}
		if f.Key < 13 {
			got |= 1 << f.Key
		}
	}
	if got != 0x1FFE || bytes.Equal(keyOf[0], keyOf[1]) {
		return nil, errReceipt
	}
	r.InTime = r.Start != 0
	partHash := sha256.Sum256(part)
	copy(r.Match[:], partHash[:16])
	var result []byte
	for _, f := range fs {
		if f.Key == 2 {
			result = f.V
		}
	}
	if result != nil {
		if len(result) < state || (len(result)-state)%7 != 0 || len(result) > state+7*8 {
			return nil, errReceipt
		}
		r.Result, r.FinalFrame = result, be.Uint32(result)
	}
	var hash [2][]byte
	seen := 0
	end := 0
	for _, f := range fs {
		end += 5 + len(f.V)
		if f.Key > 8 && f.Key != 16 {
			return nil, errReceipt
		}
		if f.Key < 16 {
			r.ID = sha256.Sum256(all[:end])
		}
		switch f.Key {
		case 3:
			if len(f.V) != 73 {
				return nil, errReceipt
			}
			i := 0
			for i < len(r.Ports) && r.Ports[i].Port != f.V[0] {
				i++
			}
			if i == len(r.Ports) || seen>>i != 0 {
				return nil, errReceipt
			}
			nth := 0
			for k := 0; k < i; k++ {
				if r.Ports[k].Machine == r.Ports[i].Machine {
					nth++
				}
			}
			na := be.Uint64(f.V[1:])
			if !SeatCheck(r.Ports[i].Player, r.Profile, keyOf[r.Ports[i].Machine], byte(nth), na, 0, f.V[9:]) {
				return nil, errReceipt
			}
			if na < r.Start || na-r.Start > 86400 {
				r.InTime = false
			}
			seen |= 1 << i
		case 4:
			h := sha256.Sum256(f.V)
			if ticketHash == nil || !bytes.Equal(h[:], ticketHash) {
				return nil, errReceipt
			}
			r.Ticket = f.V
		case 5, 6:
			if result == nil || len(f.V) != 64 || !signedState(keyOf[f.Key-5], "omc result1", partHash, result, f.V) {
				return nil, errReceipt
			}
			r.SignedBy |= 1 << (f.Key - 5)
		case 7, 8:
			if len(f.V) != state+64 || !signedState(keyOf[f.Key-7], "omc hash1", partHash, f.V[:state], f.V[state:]) {
				return nil, errReceipt
			}
			hash[f.Key-7], r.Last[f.Key-7] = f.V, be.Uint32(f.V)
		}
	}
	var seat [2]int
	for i, p := range r.Ports {
		seat[p.Machine]++
		if !bytes.Equal(p.Player, make([]byte, 32)) && seen>>i&1 == 0 {
			return nil, errReceipt
		}
	}
	if seat[0] == 0 || seat[1] == 0 || (ticketHash != nil && r.Ticket == nil) {
		return nil, errReceipt
	}
	hashes := 0
	for i, checkpoint := range hash {
		if checkpoint != nil {
			hashes |= 1 << i
		}
	}
	if !signaturesCover(len(keyOf), r.SignedBy, hashes) {
		return nil, errReceipt
	}
	switch {
	case hashes == 0:
		r.Kind = Complete
	case r.SignedBy != 0 && r.Last[hashes-1] <= r.FinalFrame:
		r.Kind = OneSided
	case result != nil:
		return nil, errReceipt
	case !bytes.Equal(hash[0][:4], hash[1][:4]) || !bytes.Equal(hash[0][12:44], hash[1][12:44]):
		return nil, errReceipt
	case !bytes.Equal(hash[0][4:12], hash[1][4:12]):
		r.Kind = Void
	default:
		r.Kind = Unfinished
	}
	return r, nil
}

// Only OMC0 permits a checkpoint in place of a result signature.
func signaturesCover(peers, results, checkpoints int) bool {
	return peers >= 2 && peers <= 4 && results&checkpoints == 0 && results|checkpoints == (1<<peers)-1
}

// TicketMatches: the receipt is "the ticket's match" (docs/IDENTITY.md): the ticket checks under key and its
// profile, fingerprint, mode and seats are the receipt's.
func (r *Receipt) TicketMatches(key []byte) bool {
	if r.V4 != nil {
		return sealed("omc1 ticket", r.Ticket, key)
	}
	if r.Ticket == nil {
		return false
	}
	t, ok := ReadTicket(r.Ticket)
	if !ok || !sealed("omc ticket1", r.Ticket, key) || t.Profile != r.Profile || t.Mode != r.Mode ||
		!bytes.Equal(t.Fingerprint[:], r.Fingerprint) {
		return false
	}
	var want, have []string
	for _, p := range r.Ports {
		if !bytes.Equal(p.Player, make([]byte, 32)) {
			want = append(want, string([]byte{p.Machine})+string(p.Player))
		}
	}
	for _, s := range t.Seats {
		have = append(have, string([]byte{s.Machine})+string(s.Player))
	}
	return sameSet(want, have)
}

func sameSet(a, b []string) bool {
	if len(a) != len(b) {
		return false
	}
	m := map[string]int{}
	for _, s := range a {
		m[s]++
	}
	for _, s := range b {
		if m[s]--; m[s] < 0 {
			return false
		}
	}
	return true
}

// ---- join codes (udp.c): base32 of secret[10] ‖ (ip4 port2)* ‖ first byte of sha256(the rest) ----

const digits = "0123456789ABCDEFGHJKMNPQRSTVWXYZ"

func EncodeCode(secret []byte, addrs [][6]byte) string {
	b := append([]byte{}, secret...)
	for _, a := range addrs {
		b = append(b, a[:]...)
	}
	h := sha256.Sum256(b)
	b = append(b, h[0])
	var out strings.Builder
	acc, have := uint32(0), 0
	for _, c := range b {
		acc, have = acc<<8|uint32(c), have+8
		for have >= 5 {
			have -= 5
			out.WriteByte(digits[acc>>have&31])
		}
	}
	if have > 0 {
		out.WriteByte(digits[acc<<(5-have)&31])
	}
	return out.String()
}

// DecodeCode returns the secret and addresses of a join code, or ok false.
func DecodeCode(code string) (secret []byte, addrs [][6]byte, ok bool) {
	var b []byte
	acc, have := uint32(0), 0
	for _, c := range strings.ToUpper(code) {
		switch c {
		case ' ', '-', '\n', '\r':
			continue
		case 'O':
			c = '0'
		case 'I', 'L':
			c = '1'
		}
		i := strings.IndexRune(digits, c)
		if i < 0 {
			return nil, nil, false
		}
		acc, have = acc<<5|uint32(i), have+5
		if have >= 8 {
			have -= 8
			b = append(b, byte(acc>>have))
		}
	}
	n := len(b)
	if n < 17 || (n-11)%6 != 0 || n > 10+4*6+1+8*6 {
		return nil, nil, false
	}
	if h := sha256.Sum256(b[:n-1]); h[0] != b[n-1] {
		return nil, nil, false
	}
	for i := 10; i < n-1; i += 6 {
		addrs = append(addrs, [6]byte(b[i:i+6]))
	}
	return b[:10], addrs, true
}

// ---- private match codes (matchmaker/README.md, "Private matches") ----
// ID[@rendezvous]: ID is 11 random digits of the join-code alphabet and one check digit, shown XXXX-XXXX-XXXX;
// rendezvous is the matchmaker's host[:port] (http) or a full URL (https, or http with a path), left out for the default one. Both
// players queue at the rendezvous in the pool channel "private:" + ID, so they meet as a matched pair.

func privateCheck(id string) byte { h := sha256.Sum256([]byte(id)); return digits[h[0]&31] }

// NewPrivateID: a fresh match ID, 12 digits (55 random bits and a check digit), no dashes.
func NewPrivateID() string {
	b := make([]byte, 11)
	rand.Read(b)
	for i := range b {
		b[i] = digits[b[i]&31]
	}
	return string(b) + string(privateCheck(string(b)))
}

// PrivateCode: the code a host shows. rendezvous "" = the default one.
func PrivateCode(id, rendezvous string) string {
	c := id[:4] + "-" + id[4:8] + "-" + id[8:]
	if rendezvous = strings.TrimRight(rendezvous, "/"); rendezvous != "" {
		// a plain http host[:port] goes bare; anything else (https, a path) keeps its full URL
		if bare, ok := cutPrefixFold(rendezvous, "http://"); ok && !strings.Contains(bare, "/") {
			rendezvous = bare
		}
		c += "@" + rendezvous
	}
	return c
}

func cutPrefixFold(s, prefix string) (string, bool) {
	if len(s) >= len(prefix) && strings.EqualFold(s[:len(prefix)], prefix) {
		return s[len(prefix):], true
	}
	return s, false
}

// ParsePrivateCode returns the match ID (no dashes) and the rendezvous URL ("" = the default), or ok false.
func ParsePrivateCode(code string) (id, rendezvous string, ok bool) {
	code = strings.TrimSpace(code)
	if at := strings.IndexByte(code, '@'); at >= 0 {
		code, rendezvous = code[:at], code[at+1:]
		full := false
		for _, scheme := range []string{"https://", "http://"} {
			if rest, ok := cutPrefixFold(rendezvous, scheme); ok {
				rendezvous, full = scheme+rest, true
				break
			}
		}
		if rendezvous == "" || strings.ContainsAny(rendezvous, " \\") || (!full && strings.Contains(rendezvous, "/")) {
			return "", "", false
		}
		if !full {
			rendezvous = "http://" + rendezvous
		}
	}
	var b strings.Builder
	for _, c := range strings.ToUpper(code) {
		switch c {
		case ' ', '-':
			continue
		case 'O':
			c = '0'
		case 'I', 'L':
			c = '1'
		}
		if !strings.ContainsRune(digits, c) {
			return "", "", false
		}
		b.WriteRune(c)
	}
	id = b.String()
	if len(id) != 12 || privateCheck(id[:11]) != id[11] {
		return "", "", false
	}
	return id, rendezvous, true
}

// ---- UDP probe packets (docs/MATCHMAKER.md) ----

func probeMAC(key, b []byte) []byte {
	m := hmac.New(sha256.New, key)
	m.Write(b)
	return append(b, m.Sum(nil)[:8]...)
}

func probeHead(typ byte, queue string) []byte {
	return append([]byte{'O', 'M', 'C', 'P', 0, typ, byte(len(queue))}, queue...)
}

// Probe builds a probe (game → matchmaker) with the socket's private addresses.
func Probe(queue string, key []byte, private [][6]byte) []byte {
	b := append(probeHead(1, queue), byte(len(private)))
	for _, a := range private {
		b = append(b, a[:]...)
	}
	return probeMAC(key, b)
}

// ProbeQueue is the queue id a probe names, before its MAC is checked.
func ProbeQueue(p []byte) (string, bool) {
	if len(p) < 7+1+1+8 || string(p[:4]) != "OMCP" || p[4] != 0 || p[5] != 1 || len(p) < 7+int(p[6])+1+8 {
		return "", false
	}
	return string(p[7 : 7+p[6]]), true
}

// ReadProbe checks a probe's MAC under key and returns its private addresses.
func ReadProbe(p []byte, key []byte) ([][6]byte, bool) {
	q, ok := ProbeQueue(p)
	if !ok {
		return nil, false
	}
	at := 7 + len(q)
	n := int(p[at])
	if n > 4 || len(p) != at+1+6*n+8 || !hmac.Equal(probeMAC(key, append([]byte{}, p[:len(p)-8]...)), p) {
		return nil, false
	}
	var out [][6]byte
	for i := 0; i < n; i++ {
		out = append(out, [6]byte(p[at+1+6*i:]))
	}
	return out, true
}

func Seen(queue string, key []byte, addr [6]byte) []byte {
	return probeMAC(key, append(probeHead(2, queue), addr[:]...))
}

// ReadSeen returns the address in a seen answer for our queue under our key.
func ReadSeen(p []byte, queue string, key []byte) ([6]byte, bool) {
	h := probeHead(2, queue)
	if len(p) != len(h)+6+8 || !bytes.Equal(p[:len(h)], h) || !hmac.Equal(probeMAC(key, append([]byte{}, p[:len(p)-8]...)), p) {
		return [6]byte{}, false
	}
	return [6]byte(p[len(h):]), true
}
