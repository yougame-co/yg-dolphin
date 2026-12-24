"""Read the frozen traces independently, using libomc for strict Ed25519 and ABI v4."""
# SPDX-License-Identifier: MIT OR Apache-2.0
import ctypes as C
import hashlib
from pathlib import Path
import unittest

import toy2 as t
import omc1

VECTORS = Path(__file__).resolve().parents[2] / "vectors" / "omc1"


def sha(data):
    return hashlib.sha256(data).digest()


def fields(data):
    out = {}
    while data:
        length = int.from_bytes(data[1:5], "big")
        if len(data) < length + 5:
            raise ValueError("field")
        out.setdefault(data[0], []).append(data[5:5+length])
        data = data[5+length:]
    return out


class ReceiptTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.lib = t.library()

    def public(self, n):
        key = t.Key()
        self.lib.omc_key_load(C.byref(key), bytes([n])*32)
        return bytes(key.id)

    def verify(self, key, purpose, body, sig):
        self.assertEqual(len(sig), 64)
        self.assertEqual(0, self.lib.omc_verify(key, purpose, body, len(body), sig))

    def test_nested_sizes(self):
        config = t.ConfigV4()
        self.assertEqual(config.struct_size, C.sizeof(t.ConfigV4))
        self.assertEqual(config.roster.struct_size, C.sizeof(omc1.Roster))

    def test_traces(self):
        issuer = self.public(90)
        for name, owners in (("1+1", "01"), ("2+1", "010"), ("2+2", "0101"),
                             ("2+1+1", "0120"), ("4x1", "0123")):
            with self.subTest(name=name):
                trace = [(k, bytes.fromhex(v)) for k, v in
                         (line.split() for line in (VECTORS / (name + ".txt")).read_text().splitlines())]
                data = dict(trace)
                raw = data["COMPLETE"]
                r = omc1.read_receipt(self.lib, raw, issuer, name.encode(), b"pool.example", issuer[:8])
                f = fields(raw)
                a, b = f[1][0], f[2][0]
                self.assertEqual(bytes(r.id), sha(raw))
                self.assertEqual(bytes(r.id), data["RECEIPT_ID"])
                self.assertEqual(bytes(r.match_id), sha(a)[:16])
                self.assertEqual(bytes(r.ticket_hash), sha(data["TICKET"]))
                self.assertEqual(r.roster.n_peers, len(set(owners)))
                self.assertEqual(r.roster.n_ports, len(owners))
                for i, peer in enumerate(owners):
                    row = r.result.ports[i]
                    self.assertEqual(row.owner.peer_id, int(peer))
                    self.assertEqual(row.owner.local_seat, owners[:i].count(peer))
                    self.assertEqual(bytes(r.players[i]), self.public(10+i))
                for i in range(r.roster.n_peers):
                    self.verify(self.public(40+i), b"omc1 result", sha(a)+b, bytes(r.signers[i].signature))
                for k, packet in trace:
                    if k in ("HASH", "RECEIPT"):
                        parts = fields(packet[30:-8])
                        peer = self.public(40+packet[24])
                        if k == "HASH":
                            self.verify(peer, b"omc1 hash", sha(a)+parts[1][0], parts[16][0])
                        else:
                            self.assertEqual((parts[1][0], parts[2][0]), (sha(a), sha(b)))
                            self.verify(peer, b"omc1 result", sha(a)+b, parts[16][0])
                with self.assertRaisesRegex(ValueError, "commit"):
                    omc1.read_receipt(self.lib, raw, issuer, b"changed", b"pool.example", issuer[:8])

    def test_private_room(self):
        issuer = self.public(91)
        offers = {}
        accepted = rejected = 0
        for line in (VECTORS / "receipt-cases.txt").read_text().splitlines():
            kind, name, raw = line.split()
            data = bytes.fromhex(raw)
            if kind == "OFFER":
                offers[name] = data
                continue
            with self.subTest(name=name):
                args = (self.lib, data, issuer, offers.get(name, offers["private_room"]), b"rooms.example", issuer[:8])
                r = t.ReceiptV4()
                rc = self.lib.omc_receipt_read_v4(C.byref(r), data, len(data), issuer)
                if kind != "ACCEPT":
                    self.assertEqual(rc, -1)
                    reason = "signature" if name == "wrong_signature_domain" else name
                    with self.assertRaisesRegex(ValueError, "^" + reason + "$"):
                        omc1.read_receipt(*args)
                    rejected += 1
                    continue
                self.assertEqual(rc, 0)
                r = omc1.read_receipt(*args)
                self.assertEqual(bytes(r.roster.policy), bytes([0, 0, 1, 0]))
                vouchers = fields(data)[16]
                self.assertEqual(len(vouchers), 2)
                self.assertEqual(bytes(r.id), sha(data[:-sum(len(v)+5 for v in vouchers)]))
                start = int.from_bytes(fields(fields(data)[1][0])[9][0], "big")
                for i, v in enumerate(vouchers):
                    self.assertEqual(v[0], i)
                    f = fields(v[1:])
                    self.verify(issuer, b"omc vouch1", v[1:-69], f[15][0])
                    self.assertEqual([f[k][0] for k in range(1, 6)],
                                     [b"rooms.example", issuer[:8], bytes(r.players[i]), (b"seat-a", b"seat-b")[i], r.profile])
                    self.assertLessEqual(int.from_bytes(f[6][0], "big"), start)
                    self.assertGreaterEqual(int.from_bytes(f[7][0], "big"), start)
                accepted += 1
        self.assertEqual((accepted, rejected), (1, 10))


if __name__ == "__main__":
    unittest.main()
