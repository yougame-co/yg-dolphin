// SPDX-License-Identifier: MIT OR Apache-2.0
package omcfmt

import (
	"bytes"
	"crypto/sha256"
	"encoding/hex"
	"os"
	"strings"
	"testing"
)

func TestOMC1(t *testing.T) {
	for name, owners := range map[string]string{"1+1": "01", "2+1": "010", "2+2": "0101", "2+1+1": "0120", "4x1": "0123"} {
		t.Run(name, func(t *testing.T) {
			data, err := os.ReadFile("../../vectors/omc1/" + name + ".txt")
			if err != nil {
				t.Fatal(err)
			}
			fields := map[string][]byte{}
			for _, line := range strings.Split(strings.TrimSpace(string(data)), "\n") {
				label, value, _ := strings.Cut(line, " ")
				fields[label], err = hex.DecodeString(value)
				if err != nil {
					t.Fatal(err)
				}
			}
			digest := sha256.Sum256([]byte(name))
			r, err := ReadReceiptV4(fields["COMPLETE"], pub(90), Attempt{Issuer: "pool.example", KeyID: pub(90)[:8], Digest: &digest})
			if err != nil {
				t.Fatal(err)
			}
			if !bytes.Equal(r.ID[:], fields["RECEIPT_ID"]) || !bytes.Equal(r.Ticket, fields["TICKET"]) ||
				!r.TicketMatches(pub(90)) || len(r.Ports) != len(owners) || r.SignedBy != (1<<len(r.V4.Masks))-1 {
				t.Fatal("wrong receipt")
			}
			roster := append([]byte{byte(len(r.V4.Masks)), byte(len(owners))}, r.V4.Masks...)
			for _, row := range r.V4.Rows {
				roster = append(roster, row.Port, row.Peer, row.Seat, row.Team)
			}
			ticket, err := WriteCommitTicket(r.V4.Ticket, roster, r.V4.Policy, digest, seed(90))
			if err != nil || !bytes.Equal(ticket, r.Ticket) {
				t.Fatal("commit ticket", err)
			}
			for i, p := range r.Ports {
				if p.Machine != owners[i]-'0' || !bytes.Equal(p.Player, pub(10+p.Port)) {
					t.Fatal("owner or delegation")
				}
			}
			if name == "1+1" {
				testGroup(t, fields["COMPLETE"], [32]byte(r.Fingerprint))
			}
			for i, s := range r.V4.Signers {
				if !bytes.Equal(s.Session, pub(40+byte(i))) {
					t.Fatal("signer")
				}
			}
		})
	}
}

func TestOMC1Room(t *testing.T) {
	data, err := os.ReadFile("../../vectors/omc1/receipt-cases.txt")
	if err != nil {
		t.Fatal(err)
	}
	offers := map[string][32]byte{}
	accepted, rejected := 0, 0
	key := pub(91)
	for _, line := range strings.Split(strings.TrimSpace(string(data)), "\n") {
		w := strings.Fields(line)
		b, err := hex.DecodeString(w[2])
		if err != nil {
			t.Fatal(err)
		}
		if w[0] == "OFFER" {
			offers[w[1]] = sha256.Sum256(b)
			continue
		}
		digest := offers["private_room"]
		if w[1] == "friends_ranked" {
			digest = offers[w[1]]
		}
		attempt := Attempt{Issuer: "rooms.example", KeyID: key[:8], Digest: &digest}
		r, err := ReadReceiptV4(b, key, attempt)
		if w[0] != "ACCEPT" {
			reason := w[1]
			if reason == "wrong_signature_domain" {
				reason = "signature"
			}
			if err == nil || err.Error() != reason {
				t.Fatalf("%s: got %v", w[1], err)
			}
			rejected++
			continue
		}
		accepted++
		if err != nil || r.SignedBy != 15 || r.V4.Policy != [4]byte{0, 0, 1, 0} || len(r.V4.Vouchers) != 2 {
			t.Fatalf("room: %v", err)
		}
		for i, subject := range []string{"seat-a", "seat-b"} {
			if !r.CheckVoucher(i, attempt.Issuer, subject, key[:8], key) || r.CheckVoucher(i, attempt.Issuer, "wrong", key[:8], key) {
				t.Fatal("attribution")
			}
		}
		if _, err := ReadReceiptV4(b, pub(90), attempt); err == nil {
			t.Fatal("issuer")
		}
		digest[0] ^= 1
		if _, err := ReadReceiptV4(b, key, attempt); err == nil {
			t.Fatal("offer")
		}
	}
	if accepted != 1 || rejected != 10 {
		t.Fatalf("%d accepted %d rejected", accepted, rejected)
	}
}

func testGroup(t *testing.T, data []byte, fp [32]byte) {
	t.Helper()
	fs, ok := Fields(data, 1<<3|1<<5)
	if !ok {
		t.Fatal("fixture fields")
	}
	hash := sha256.Sum256(fp[:])
	var receipt, message []byte
	for _, f := range fs {
		switch f.Key {
		case 1:
			f.V = Put(bytes.Clone(f.V), 13, hash[:])
			a := sha256.Sum256(f.V)
			message = a[:]
		case 2:
			message = append(message, f.V...)
		case 5:
			f.V = append([]byte{f.V[0]}, Sign(seed(40+f.V[0]), "omc1 result", message)...)
		}
		receipt = Put(receipt, f.Key, f.V)
	}
	if _, err := ReadReceiptV4(receipt, pub(90), Attempt{Group: [][32]byte{fp}}); err != nil {
		t.Fatal(err)
	}
	for _, group := range [][][32]byte{nil, {hash}, {fp, fp}} {
		if _, err := ReadReceiptV4(receipt, pub(90), Attempt{Group: group}); err == nil || err.Error() != "group" {
			t.Fatal("group evidence", err)
		}
	}
}
