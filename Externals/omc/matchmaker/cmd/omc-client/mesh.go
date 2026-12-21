// The private OMC1 handoff. Pair keys arrive on the authenticated queue only.
// No game secret or delegation ever goes into a room hello.
// SPDX-License-Identifier: MIT OR Apache-2.0
package main

import (
	"bytes"
	"context"
	"encoding/binary"
	"encoding/hex"
	"errors"
	"net/netip"
	"strconv"
	"strings"
	"time"

	"github.com/yougame-co/omc/matchmaker/omcfmt"
	"github.com/yougame-co/omc/relay"
)

type meshPeer struct {
	secret []byte
	direct []netip.AddrPort
	relay  netip.AddrPort
	key    []byte // absent for a remote TURN allocation
}
type meshGrant struct {
	id, issuer, digest []byte
	local              int
	peers              []meshPeer
}

// A launcher may only offer the major the game explicitly advertises.
func supportsMesh(caps []string) bool {
	found := false
	for _, s := range caps {
		if minor, ok := strings.CutPrefix(s, "omc1:"); ok {
			v, err := strconv.ParseUint(minor, 10, 8)
			if err != nil || strconv.FormatUint(v, 10) != minor || found {
				return false
			}
			found = true
		}
	}
	return found
}

func meshTicket(ticket []byte) bool {
	fs, _ := omcfmt.Fields(ticket, 1<<5)
	for _, f := range fs {
		if f.Key == 7 || f.Key == 5 && len(f.V) > 0 && f.V[0] > 1 {
			return true
		}
	}
	return false
}

func machineID(v any, n int) (int, bool) {
	f, ok := v.(float64)
	return int(f), ok && f >= 0 && f < float64(n) && float64(int(f)) == f
}

func meshBytes(v any) []byte {
	s, _ := v.(string)
	b, err := b64.DecodeString(s)
	if err != nil {
		return nil
	}
	return b
}

func meshAddr(v any) netip.AddrPort {
	s, _ := v.(string)
	a, err := netip.ParseAddrPort(s)
	if err != nil || !a.Addr().Is4() || a.Port() == 0 || a.Addr().IsUnspecified() {
		return netip.AddrPort{}
	}
	return a
}

func (p *meshPeer) candidate(a netip.AddrPort) {
	if !a.IsValid() || len(p.direct) == 4 {
		return
	}
	for _, old := range p.direct {
		if old == a {
			return
		}
	}
	p.direct = append(p.direct, a)
}

func readMesh(g map[string]any, ticket, issuer []byte, now uint64) (*meshGrant, error) {
	bad := errors.New("invalid OMC1 commit or private link grant")
	if len(ticket) < 69 || len(ticket) > 16384 || g["wire"] != "OMC1" || g["secret"] != nil {
		return nil, bad
	}
	t, ok := omcfmt.ReadTicket(ticket)
	if !ok || t.Profile != profile || t.Mode != mode || now > t.NotAfter {
		return nil, bad
	}
	fs, _ := omcfmt.Fields(ticket, 1<<5)
	last := fs[len(fs)-1]
	if last.Key != 15 || len(last.V) != 64 || !omcfmt.Verify(issuer, "omc1 ticket", ticket[:len(ticket)-69], last.V) {
		return nil, bad
	}
	var r, policy, digest []byte
	for _, f := range fs {
		switch f.Key {
		case 7:
			r = f.V
		case 8:
			policy = f.V
		case 9:
			digest = f.V
		default:
			if f.Key > 6 && f.Key != 15 {
				return nil, bad
			}
		}
	}
	if len(r) < 2 || len(policy) != 4 || len(digest) != 32 || !bytes.Equal(digest, meshBytes(g["commit_digest"])) {
		return nil, bad
	}
	if policy[0] != 0 || policy[1] > 1 || policy[2] > 1 || policy[3] > 1 || policy[1]+policy[2] > 1 {
		return nil, bad
	}
	n := int(r[0])
	me, ok := machineID(g["machine"], n)
	host, valid := machineID(g["host"], n)
	if !ok || !valid || host != 0 || n < 2 || n > relay.MaxPeers || len(t.Seats) != int(r[1]) || len(r) != 2+n+4*len(t.Seats) {
		return nil, bad
	}
	handed, err := hex.DecodeString(seat)
	if err != nil || len(handed) != 32+104*localSeats {
		return nil, bad
	}
	counts, masks := make([]byte, n), make([]byte, n)
	for i, row := range t.Seats {
		b := r[2+n+i*4:]
		if b[0] >= 8 || int(b[1]) >= n || i > 0 && b[0] <= r[2+n+(i-1)*4] || row.Machine != b[1] || row.Seat != counts[b[1]] || row.Seat != b[2] || row.Team != b[3] {
			return nil, bad
		}
		counts[b[1]]++
		masks[b[1]] |= 1 << b[0]
		if int(row.Machine) == me {
			k := 32 + 104*int(row.Seat)
			if k+32 > len(handed) || !bytes.Equal(row.Player, handed[k:k+32]) {
				return nil, bad
			}
		}
	}
	if !bytes.Equal(masks, r[2:2+n]) || int(counts[me]) != localSeats || bytes.IndexByte(masks, 0) >= 0 {
		return nil, bad
	}
	m := &meshGrant{id: t.ID[:], issuer: issuer, digest: digest, local: me, peers: make([]meshPeer, n)}
	pairs, _ := g["pairs"].([]any)
	if len(pairs) != n-1 {
		return nil, bad
	}
	for _, v := range pairs {
		p, _ := v.(map[string]any)
		i, ok := machineID(p["machine"], n)
		secret := meshBytes(p["secret"])
		if !ok || i == me || m.peers[i].secret != nil || len(secret) != 32 {
			return nil, bad
		}
		for _, other := range m.peers {
			if bytes.Equal(secret, other.secret) {
				return nil, bad
			}
		}
		m.peers[i].secret = secret
	}
	conns, _ := g["connect"].([]any)
	for _, v := range conns {
		c, _ := v.(map[string]any)
		if c["kind"] != "direct" && c["kind"] != "relay" {
			continue
		}
		a := meshAddr(c["address"])
		if !a.IsValid() {
			continue
		}
		i, ok := machineID(c["machine"], n)
		if c["kind"] == "direct" {
			if !ok {
				return nil, bad
			}
			if i != me {
				m.peers[i].candidate(a)
			}
		} else {
			key := meshBytes(c["key"])
			if len(key) != 32 || c["machine"] != nil && (!ok || i == me) {
				return nil, bad
			}
			for j := range m.peers {
				if j != me && (c["machine"] == nil || j == i) {
					m.peers[j].relay, m.peers[j].key = a, key
				}
			}
		}
	}
	return m, nil
}

func appendAddr(b []byte, a netip.AddrPort) []byte {
	return binary.BigEndian.AppendUint16(append(b, a.Addr().AsSlice()...), a.Port())
}

// Also read by omc_mesh_launch_read_v4 in src/ticket.c. Keep T and the
// delegated seats in the usual separate fields, never flatten peer routes.
func (m *meshGrant) encode() (string, error) {
	b := binary.BigEndian.AppendUint16([]byte{'O', 'M', 'L', '1', byte(m.local), byte(len(m.peers))}, uint16(udpPort))
	b = append(b, m.issuer...)
	b = append(b, m.digest...)
	for i, p := range m.peers {
		if i == m.local {
			continue
		}
		if relayOnly {
			p.direct = nil
		}
		if len(p.direct) == 0 && !p.relay.IsValid() {
			return "", errors.New("missing OMC1 peer route")
		}
		b = append(b, byte(i))
		b = append(b, p.secret...)
		b = append(b, byte(len(p.direct)))
		for _, a := range p.direct {
			b = appendAddr(b, a)
		}
		switch {
		case !p.relay.IsValid():
			b = append(b, 0)
		case len(p.key) == 32:
			b = append(appendAddr(append(b, 1), p.relay), p.key...)
		default:
			b = appendAddr(append(b, 2), p.relay)
		}
	}
	return hex.EncodeToString(b), nil
}

func prepareMesh(q *Queue, g map[string]any, ticket, issuer []byte) (string, error) {
	if !meshMode || !supportsMesh(engineCaps) {
		return "", errors.New("unexpected OMC1 match for this pool")
	}
	m, err := readMesh(g, ticket, issuer, uint64(time.Now().Unix()+skew))
	if err != nil {
		return "", err
	}
	if q.YG && g["room"] != nil {
		if err := m.signal(context.Background(), q, g); err != nil {
			return "", err
		}
	}
	return m.encode()
}
