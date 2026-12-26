"""Offline checks of the comparison and concurrency logic. Starts no game."""
import contextlib
import io
from pathlib import Path
import struct
import tempfile
import threading
import unittest
from unittest.mock import patch
from types import SimpleNamespace

import run
from crc import Checks, health


def packet(f, value=0):
    return b"G" + struct.pack("<BHBiI", 6, 17, 3, f, value)


class TestLegs(unittest.TestCase):
    def test_wire(self):
        msg = packet(5, 0xfedcba98)
        other = b"\x03\x00\x00\x01" + bytes(5)
        bundle = b"B\x09\x00" + other + b"\x0c\x00" + msg[1:]
        for data in (msg, bundle):
            self.assertEqual(list(health(data)), [(5, 0xfedcba98)])
            self.assertEqual(list(health(data[:-1])), [])
        self.assertEqual(list(health(bundle + b"\xff")), [])

    def test_holes_duplicates_and_conflicts(self):
        c = Checks()
        for direction in ("up", "down"):
            for f in (2, 2, 0):
                c.add(direction, packet(f))
        self.assertEqual(c.result(), (2, 2, 1))
        c.add("down", packet(1))
        c.add("up", packet(1, 1))
        self.assertEqual(c.first_bad, 1)
        self.assertEqual(c.result(), (2, 3, 3))
        c.add("up", packet(1, 0))
        self.assertTrue(c.conflict)

    def test_parallel_and_long(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            args = SimpleNamespace(output=root / "run", port=47521, kit=root, pairs=3,
                                   long=135, disc=root, engine=root, engine_sha="", stock_sha="")
            barrier = threading.Barrier(3, timeout=10)
            ports, logins, completed = set(), set(), []

            def fake_play(pair, stop):
                pair.folder.mkdir()
                if pair.seconds == 90:
                    ports.update(pair.ports.values())
                    logins.update(pair.login(k) for k in pair.ports)
                    barrier.wait()
                else:
                    self.assertEqual(len(completed), 3)
                for f in range(60 * pair.seconds):
                    pair.crc.add("up", packet(f))
                    pair.crc.add("down", packet(f))
                completed.append(pair.folder)

            out = io.StringIO()
            with patch.object(run, "isolated", return_value=True), patch.object(run, "verify"), \
                    patch.object(Path, "is_file", return_value=True), patch.object(run.Pair, "play", fake_play), \
                    patch.object(run.sys, "path", run.sys.path.copy()), contextlib.redirect_stdout(out):
                self.assertTrue(run.batch(args))
            self.assertEqual(len(ports), 6)
            self.assertEqual(len(logins), 6)
            lines = out.getvalue().splitlines()
            self.assertEqual(len(lines), 4)
            self.assertTrue(all(s.startswith("PASS ") for s in lines))
            self.assertIn("8100/8100", lines[-1])


if __name__ == "__main__":
    unittest.main()
