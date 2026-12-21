// Portable OMC1 receipts (docs/OMC1.md §§2,6).
// SPDX-License-Identifier: MIT OR Apache-2.0
package omcfmt

import (
	"bytes"
	"crypto/ed25519"
	"crypto/sha256"
	"errors"
)

// Attempt contains evidence from the saved commit, never from the submitting player.
// A nil digest skips the external offer comparison. Groups use sorted raw fingerprints.
type Attempt struct {
	Issuer string
	KeyID  []byte
	Digest *[32]byte
	Group  [][32]byte
}

type Signer struct {
	Session, Nonce, Fingerprint, Signature []byte
}

type ResultRow struct {
	Port, Peer, Seat, Team, Placement, Stocks byte
	DamageBits                                uint32
}

type MatchV4 struct {
	Ticket                    *Ticket
	Commit, Setup, RosterHash [32]byte
	Policy                    [4]byte
	Masks                     []byte
	Rows                      []ResultRow
	Signers                   []Signer
	Vouchers                  []Field // port in Key. Untrusted until CheckVoucher succeeds.
}

// WriteCommitTicket binds the issuer's immutable offer digest and policy to
// the exact, port-ordered roster. OMC0 keeps its original signature domain.
func WriteCommitTicket(t *Ticket, roster []byte, policy [4]byte, digest [32]byte, key ed25519.PrivateKey) ([]byte, error) {
	var m MatchV4
	if err := m.roster(roster, t.Mode); err != nil {
		return nil, err
	}
	if policy[0] != 0 || policy[1] > 1 || policy[2] > 1 || policy[3] > 1 || policy[1] != 0 && policy[2] != 0 {
		return nil, errors.New("policy")
	}
	if len(t.Seats) != len(m.Rows) {
		return nil, errors.New("ticket_lineup")
	}
	seen := map[[32]byte]bool{}
	for i, seat := range t.Seats {
		o := m.Rows[i]
		if o.Peer != seat.Machine || o.Seat != seat.Seat || o.Team != seat.Team || len(seat.Player) != 32 {
			return nil, errors.New("ticket_lineup")
		}
		if seen[[32]byte(seat.Player)] {
			return nil, errors.New("duplicate_player")
		}
		seen[[32]byte(seat.Player)] = true
	}
	b := Put(ticketFields(t), 7, roster)
	b = Put(b, 8, policy[:])
	b = Put(b, 9, digest[:])
	return Put(b, 15, Sign(key, "omc1 ticket", b)), nil
}

// Exact field counts matter even for an object signed by every peer.
type fieldsV4 [17][][]byte

func splitV4(b []byte, required []int, repeated uint64, optional int) (fieldsV4, bool) {
	var out fieldsV4
	fs, ok := Fields(b, repeated)
	if !ok {
		return out, false
	}
	for _, f := range fs {
		if f.Key >= len(out) || f.Key != optional && (f.Key >= len(required) || required[f.Key] == 0) {
			return out, false
		}
		if f.Key < len(required) && required[f.Key] > 0 && len(f.V) != required[f.Key] {
			return out, false
		}
		out[f.Key] = append(out[f.Key], f.V)
	}
	for i, n := range required {
		if n != 0 && len(out[i]) == 0 {
			return out, false
		}
	}
	return out, true
}
func (f fieldsV4) val(k int) []byte { return f[k][0] }

func (m *MatchV4) roster(r []byte, mode string) error {
	if len(r) < 2 {
		return errors.New("roster")
	}
	n, ports := int(r[0]), int(r[1])
	if n < 2 || n > 4 || ports < n || ports > 8 || len(r) != 2+n+4*ports {
		return errors.New("roster")
	}
	m.Masks = r[2 : 2+n]
	m.RosterHash = sha256.Sum256(r)
	var counts, masks [4]byte
	teams := 0
	for p := r[2+n:]; len(p) > 0; p = p[4:] {
		port, peer, seat, team := p[0], p[1], p[2], p[3]
		if port >= 8 || int(peer) >= n || seat != counts[peer] || len(m.Rows) > 0 && port <= m.Rows[len(m.Rows)-1].Port {
			return errors.New("roster")
		}
		masks[peer] |= 1 << port
		counts[peer]++
		if team != 255 {
			teams++
		}
		m.Rows = append(m.Rows, ResultRow{Port: port, Peer: peer, Seat: seat, Team: team})
	}
	for i, mask := range m.Masks {
		if mask == 0 || masks[i] != mask {
			return errors.New("roster")
		}
	}
	if mode == "teams" && teams != ports || mode == "ffa" && teams != 0 || mode == "1v1" && (teams != 0 || ports != 2) {
		return errors.New("mode")
	}
	return nil
}

func (m *MatchV4) result(b []byte) error {
	if len(b) != 53+10*len(m.Rows) || int(b[52]) != len(m.Rows) {
		return errors.New("result_coverage")
	}
	places := map[byte]byte{}
	for i := range m.Rows {
		q := &m.Rows[i]
		data := b[53+10*i:]
		if !bytes.Equal(data[:4], []byte{q.Port, q.Peer, q.Seat, q.Team}) {
			return errors.New("result_coverage")
		}
		q.Placement, q.Stocks, q.DamageBits = data[4], data[5], be.Uint32(data[6:])
		if q.Placement < 1 || int(q.Placement) > len(m.Rows) {
			return errors.New("placement")
		}
		if q.Team != 255 {
			if prior := places[q.Team]; prior != 0 && prior != q.Placement {
				return errors.New("team_placement")
			}
			places[q.Team] = q.Placement
		}
	}
	return nil
}

func (m *MatchV4) peers(a fieldsV4, group [][32]byte) error {
	if len(a[11]) != len(m.Masks) {
		return errors.New("peer_count")
	}
	members := map[[32]byte]bool{}
	if len(a[13]) > 0 {
		if len(group) == 0 || len(group) > 24 {
			return errors.New("group")
		}
		h := sha256.New()
		for i, fp := range group {
			if i > 0 && bytes.Compare(group[i-1][:], fp[:]) >= 0 {
				return errors.New("group")
			}
			h.Write(fp[:])
			members[fp] = true
		}
		if !bytes.Equal(a.val(13), h.Sum(nil)) {
			return errors.New("group")
		}
	} else if len(group) != 0 {
		return errors.New("group")
	}
	sessions := map[[32]byte]bool{}
	for i, p := range a[11] {
		if int(p[0]) != i {
			return errors.New("peer_order")
		}
		peer := Signer{Session: p[1:33], Nonce: p[33:49], Fingerprint: p[49:]}
		if sessions[[32]byte(peer.Session)] {
			return errors.New("duplicate_session")
		}
		sessions[[32]byte(peer.Session)] = true
		if len(members) > 0 && !members[[32]byte(peer.Fingerprint)] ||
			len(members) == 0 && i > 0 && !bytes.Equal(peer.Fingerprint, m.Signers[0].Fingerprint) {
			return errors.New("group")
		}
		m.Signers = append(m.Signers, peer)
	}
	return nil
}

func (m *MatchV4) ticket(r *Receipt, a fieldsV4, key []byte, expected Attempt) error {
	if len(r.Ticket) > 16384 {
		return errors.New("ticket")
	}
	fields, ok := splitV4(r.Ticket, []int{0, -1, 8, 16, -1, 35, 8, -1, 4, 32, 0, 0, 0, 0, 0, 64}, 1<<5, 0)
	if !ok {
		return errors.New("ticket")
	}
	t, ok := ReadTicket(r.Ticket)
	if !ok || len(t.Seats) != len(m.Rows) {
		return errors.New("ticket")
	}
	if expected.Issuer != "" && expected.Issuer != t.Matchmaker || expected.KeyID != nil && !bytes.Equal(t.KeyID[:], expected.KeyID) ||
		!sealed("omc1 ticket", r.Ticket, key) {
		return errors.New("untrusted_issuer")
	}
	if t.NotAfter < r.Start || t.Profile != r.Profile || t.Mode != r.Mode || !bytes.Equal(t.Fingerprint[:], r.Fingerprint) ||
		!bytes.Equal(fields.val(7), a.val(4)) || !bytes.Equal(fields.val(8), a.val(5)) ||
		sha256.Sum256(r.Ticket) != [32]byte(a.val(6)) {
		return errors.New("ticket_mismatch")
	}
	m.Ticket = t
	m.Commit = [32]byte(fields.val(9))
	if expected.Digest != nil && *expected.Digest != m.Commit {
		return errors.New("commit")
	}
	players := map[[32]byte]bool{}
	for i, s := range t.Seats {
		row := m.Rows[i]
		if s.Machine != row.Peer || s.Seat != row.Seat || s.Team != row.Team {
			return errors.New("ticket_lineup")
		}
		if players[[32]byte(s.Player)] {
			return errors.New("duplicate_player")
		}
		players[[32]byte(s.Player)] = true
		r.Ports = append(r.Ports, Port{row.Port, row.Peer, s.Player})
	}
	return nil
}

// ReadReceiptV4 verifies a complete signature set, including the trusted issuer at
// the signed start. Account attribution and final scoring are separate decisions.
func ReadReceiptV4(all, key []byte, expected Attempt) (*Receipt, error) {
	f, ok := splitV4(all, []int{0, -1, -1, 73, -1, 65}, 1<<3|1<<5|1<<16, 16)
	if !ok {
		return nil, errReceipt
	}
	a, ok := splitV4(f.val(1), []int{0, 1, -1, -1, -1, 4, 32, 32, 32, 8, 8, 81, 1}, 1<<11, 13)
	if !ok || a.val(1)[0] != 2 {
		return nil, errReceipt
	}
	profile, pOK := text(a.val(2), 63)
	mode, mOK := text(a.val(3), 63)
	if !pOK || !mOK || be.Uint64(a.val(9)) == 0 {
		return nil, errReceipt
	}
	p := [4]byte(a.val(5))
	if p[0] != 0 || p[1] > 1 || p[2] > 1 || p[3] > 1 {
		return nil, errors.New("policy")
	}
	if p[1] != 0 && p[2] != 0 {
		return nil, errors.New("friends_ranked")
	}
	m := &MatchV4{Policy: p, Setup: [32]byte(a.val(8))}
	if err := m.roster(a.val(4), mode); err != nil {
		return nil, err
	}
	if err := m.result(f.val(2)); err != nil {
		return nil, err
	}
	if err := m.peers(a, expected.Group); err != nil {
		return nil, err
	}
	part := sha256.Sum256(f.val(1))
	r := &Receipt{Kind: Complete, Match: [16]byte(part[:16]), Profile: profile, Mode: mode, Fingerprint: m.Signers[0].Fingerprint,
		Start: be.Uint64(a.val(9)), InTime: true, Ticket: f.val(4), Result: f.val(2), FinalFrame: be.Uint32(f.val(2)), V4: m}
	if err := m.ticket(r, a, key, expected); err != nil {
		return nil, err
	}
	if len(f[3]) != len(m.Rows) {
		return nil, errors.New("delegation_count")
	}
	for i, d := range f[3] {
		row := m.Rows[i]
		if d[0] != row.Port {
			return nil, errors.New("delegation_order")
		}
		until := be.Uint64(d[1:])
		if until < r.Start || until-r.Start > 86400 {
			return nil, errors.New("expired_delegation")
		}
		if !SeatCheck(r.Ports[i].Player, profile, m.Signers[row.Peer].Session, row.Seat, until, r.Start, d[9:]) {
			return nil, errors.New("delegation")
		}
	}
	for i, s := range f[5] {
		if int(s[0]) >= len(m.Signers) {
			return nil, errors.New("peer_signature_order")
		}
		if r.SignedBy&(1<<s[0]) != 0 {
			return nil, errors.New("duplicate_peer")
		}
		if int(s[0]) != i {
			return nil, errors.New("peer_signature_order")
		}
		peer := &m.Signers[i]
		if !signedState(peer.Session, "omc1 result", part, r.Result, s[1:]) {
			return nil, errors.New("signature")
		}
		peer.Signature = s[1:]
		r.SignedBy |= 1 << i
	}
	if !signaturesCover(len(m.Signers), r.SignedBy, 0) {
		return nil, errors.New("missing_peer_signature")
	}
	end := len(all)
	for i, v := range f[16] {
		if len(v) < 2 {
			return nil, errors.New("voucher")
		}
		if i > 0 {
			switch bytes.Compare(f[16][i-1], v) {
			case 0:
				return nil, errors.New("duplicate_voucher")
			case 1:
				return nil, errors.New("voucher_order")
			}
		}
		found := false
		for _, row := range m.Rows {
			if row.Port == v[0] {
				found = true
				break
			}
		}
		if !found {
			return nil, errors.New("voucher_port")
		}
		m.Vouchers = append(m.Vouchers, Field{int(v[0]), v[1:]})
		end -= 5 + len(v)
	}
	r.ID = sha256.Sum256(all[:end])
	return r, nil
}

// CheckVoucher binds an optional claim to a particular account and occupied port.
// Never infer the trusted account, service or key from the uploaded claim itself.
func (r *Receipt) CheckVoucher(index int, issuer, subject string, keyID, key []byte) bool {
	if r.V4 == nil || index < 0 || index >= len(r.V4.Vouchers) {
		return false
	}
	v := r.V4.Vouchers[index]
	fs, ok := splitV4(v.V, []int{0, -1, 8, 32, -1, -1, 8, 8, 0, 0, 0, 0, 0, 0, 0, 64}, 0, 0)
	if !ok || !sealed("omc vouch1", v.V, key) {
		return false
	}
	host, ok1 := text(fs.val(1), 64)
	user, ok2 := text(fs.val(4), 64)
	from, until := be.Uint64(fs.val(6)), be.Uint64(fs.val(7))
	if !ok1 || !ok2 || host != issuer || user != subject || !bytes.Equal(fs.val(2), keyID) ||
		string(fs.val(5)) != r.Profile || from > r.Start || until < r.Start || until-from > 30*86400 {
		return false
	}
	for _, p := range r.Ports {
		if int(p.Port) == v.Key {
			return bytes.Equal(p.Player, fs.val(3))
		}
	}
	return false
}

// ReadSignedReceipt keeps the legacy reader independent of OMC1 issuer trust.
func ReadSignedReceipt(b, issuer []byte) (*Receipt, error) {
	if len(b) >= 11 && b[0] == 1 && bytes.Equal(b[5:11], []byte{1, 0, 0, 0, 1, 2}) {
		return ReadReceiptV4(b, issuer, Attempt{})
	}
	return ReadReceipt(b)
}
