import io
import socket
import tempfile
import unittest
from pathlib import Path
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack

from run_mesh import compare, scripted_pad, verify
from run_pair import result
from vclock_relay import (DONE, HEADER, HELLO, READY, SIZE, Link, read_batch, read_submission,
                          serve, write_batch)


class RelayTests(unittest.TestCase):
    def test_only_complete_results_count(self):
        success = b"omc: virtual result: 240 equal through frame 7290"
        self.assertEqual(result(success), (240, 7290))
        for bad in (b"", b"omc: incomplete virtual result: 239 of 240 equal", success * 2,
                    b"omc: virtual result: 0 equal through frame 0"):
            with self.assertRaises(RuntimeError):
                result(bad)

    def test_adapter_echo_of_console_result(self):
        line = (b"44:03:752 Core/Omc/Live.cpp:1276 N[ROLLBACK]: "
                b"omc: virtual result: 240 equal through frame 7290")
        self.assertEqual(result(line + b"\nother output\n" + line + b"\n"), (240, 7290))
        for other in (line.replace(b"752", b"753"), line.replace(b"240", b"239"),
                      b"omc: incomplete virtual result: 239 of 240 equal"):
            with self.assertRaises(RuntimeError):
                result(line + b"\n" + other)

    def test_forwarding_and_fifo(self):
        link = Link(delay=2)
        self.assertEqual(link.exchange([[b"z", b"a"], [b"b"]]), [[], []])
        self.assertEqual(link.exchange([[], []]), [[b"b"], [b"z", b"a"]])
        self.assertEqual(link.exchange([[], []]), [[], []])
        self.assertEqual(Link().exchange([[b"a"], []]), [[], [b"a"]])

    def test_mesh_routes_and_boundaries(self):
        for n in (2, 3, 4):
            link = Link(mesh=n)
            sends = [[bytes([j, i, j]) for j in range(n) if j != i] for i in range(n)]
            expected = [[bytes([i, i, j]) for i in range(n) if j != i] for j in range(n)]
            self.assertEqual(link.exchange(sends), expected)
            with self.assertRaises(ValueError):
                link.exchange(sends[:-1])
            for bad in (b"", b"X", bytes([0, 1]), bytes([n, 2]), bytes([1]) * 1202):
                with self.assertRaises(ValueError):
                    link.exchange([[bad]] + [[] for _ in range(n - 1)])

    def test_mesh_waits_for_every_seat(self):
        with ThreadPoolExecutor(1) as worker, ExitStack() as stack:
            listener = stack.enter_context(socket.socket())
            listener.bind(("127.0.0.1", 0))
            listener.listen(4)
            future = worker.submit(serve, listener, Link(mesh=4), None, 5)
            streams = {}
            for i in (3, 0, 2, 1):
                conn = stack.enter_context(socket.create_connection(listener.getsockname(), 5))
                conn.sendall(HELLO.pack(i, 60000, 1001))
                streams[i] = stack.enter_context(conn.makefile("rwb"))
            for tick, common in enumerate((0, READY, READY | DONE)):
                for seat, stream in streams.items():
                    flags = (0, READY, READY | DONE)[tick] if seat == 3 else READY | DONE
                    write_batch(stream, tick, [bytes([(seat + 1) % 4, tick])], flags)
                for seat, stream in streams.items():
                    self.assertEqual(read_submission(stream, tick + 1),
                                     ([bytes([(seat - 1) % 4, tick])], common))
            future.result()

    def test_loss(self):
        link = Link(loss_ppm=1_000_000)
        for _ in range(20):
            self.assertEqual(link.exchange([[b"a"], [b"b"]]), [[], []])

    def test_jitter(self):
        link = Link(delay=5, jitter=2, seed=34)
        ages = set()
        for tick in range(100):
            inbound = link.exchange([[bytes([tick])], []])
            ages.update(link.tick - packet[0] for packet in inbound[1])
        self.assertEqual(ages, {3, 4, 5, 6, 7})

    def test_bad_batches(self):
        for data in (HEADER.pack(1, 0), HEADER.pack(0, 4097),
                     HEADER.pack(0, 1) + SIZE.pack(65536)):
            with self.assertRaises(ValueError):
                read_batch(io.BytesIO(data), 0)
        with self.assertRaises(EOFError):
            read_batch(io.BytesIO(HEADER.pack(0, 1) + SIZE.pack(2) + b"x"), 0)

    def test_mismatched_rates(self):
        with ThreadPoolExecutor(1) as worker, ExitStack() as stack:
            listener = stack.enter_context(socket.socket())
            listener.bind(("127.0.0.1", 0))
            listener.listen(2)
            link = Link()
            result = worker.submit(serve, listener, link, 1, 5)
            for seat in range(2):
                conn = stack.enter_context(socket.create_connection(listener.getsockname(), 5))
                conn.sendall(HELLO.pack(seat, 60 + seat, 1))
            with self.assertRaisesRegex(ValueError, "mismatched"):
                result.result()
            self.assertEqual(link.tick, 0)

    def test_independent_of_socket_order(self):
        def run(order):
            with ThreadPoolExecutor(1) as worker, ExitStack() as stack:
                listener = stack.enter_context(socket.socket())
                listener.bind(("127.0.0.1", 0))
                listener.listen(2)
                link = Link(delay=3, jitter=2, loss_ppm=250_000, seed=4)
                result = worker.submit(serve, listener, link, 128, 5)
                streams = [None, None]
                for seat in order:
                    conn = stack.enter_context(socket.create_connection(listener.getsockname(), 5))
                    conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                    conn.sendall(HELLO.pack(seat, 60, 1))
                    streams[seat] = stack.enter_context(conn.makefile("rwb"))
                log = []
                for tick in range(128):
                    for seat in order:
                        write_batch(streams[seat], tick, [bytes([seat, tick])])
                    for seat in range(2):
                        packets = read_batch(streams[seat], tick + 1)
                        for source, sent in packets:
                            self.assertEqual(source, 1 - seat)
                            self.assertTrue(1 <= tick + 1 - sent <= 5)
                            log.append((seat, sent, tick + 1))
                result.result()
                self.assertEqual(link.tick, 128)
                self.assertTrue(0 < len(log) < 240)
                return log

        self.assertEqual(run([0, 1]), run([1, 0]))


class ScriptTests(unittest.TestCase):
    def test_require_all_signers_frames_and_receipts(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for seat in range(3):
                path = root / f"seat{seat}.txt"
                report = (f"result {seat} 120 1\nfixture vclock 1\nsigned 0 1\nsigned 1 1\nsigned 2 1\n"
                          "l1 120 0123456789abcdef\n")
                path.write_text(report)
                receipt = path.with_suffix(".txt.receipt")
                receipt.write_bytes(b"same")
            verify(root, 3, 120)
            for bad in (report.replace("signed 1 1", "signed 1 0"), report[:-5],
                        report.replace("fixture vclock 1", "fixture vclock 2"),
                        report.replace("abcdef", "000000"), report + "desync\n"):
                path.write_text(bad)
                with self.assertRaises(ValueError):
                    verify(root, 3, 120)
            path.write_text(report)
            receipt.write_bytes(b"different")
            with self.assertRaises(ValueError):
                verify(root, 3, 120)
            path.unlink()
            with self.assertRaises(FileNotFoundError):
                verify(root, 3, 120)
        with self.assertRaisesRegex(ValueError, "121"):
            compare(["a", "b", "c"], ["a", "d", "c"], "protocols")


class PartitionTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.paths = [self.root / f"seat{i}.txt" for i in range(3)]
        # Seat 0 timed out peer 2. Seat 1 received the propagated void from 0.
        # The isolated peer finalized a shorter prefix before timing out.
        for seat, peer, link, end in ((0, 2, 3, 152), (1, 0, 1, 151), (2, 1, 3, 149)):
            reason = "timeout" if link == 3 else "drop"
            rows = [f"void {seat} {150 if seat == 2 else 0} {end} {peer} {link}",
                    'yg {"matchVoid":{"reason":"' + reason + '","frame":156,"room":"vclock","rev":1}}',
                    'yg {"match":0}']
            for frame in range(120, end + 1):
                pads = "".join(scripted_pad(17, port, frame) for port in range(4))
                checkpoint = f" {frame:016x}" if frame % 30 == 0 else ""
                rows.append(f"l1 {frame} {frame:016x} {pads}{checkpoint}")
            self.paths[seat].write_text("\n".join(rows) + "\n")

    def verify(self):
        verify(self.root, 3, 360, drop=(2, 150), ports=4, seed=17)

    def reject(self, seat, old, new, error):
        path = self.paths[seat]
        report = path.read_text()
        self.assertIn(old, report)
        path.write_text(report.replace(old, new, 1))
        with self.assertRaisesRegex(ValueError, error):
            self.verify()
        path.write_text(report)

    def test_partition_requires_one_real_void_per_machine(self):
        self.verify()
        event = self.paths[2].read_text()
        for bad in ("", event * 2, event.replace("timeout", "desync"),
                    event.replace('"frame":156', '"frame":145'), event.replace("2 150", "2 0")):
            self.paths[2].write_text(bad)
            with self.assertRaises(ValueError):
                self.verify()
        self.paths[2].write_text(event)
        self.paths[2].with_suffix(".txt.receipt").write_bytes(b"unexpected")
        with self.assertRaisesRegex(ValueError, "receipt"):
            self.verify()

    def test_earlier_disagreement(self):
        self.reject(2, "l1 121 0", "l1 121 a", "mismatch at frame 121")
        self.reject(0, "l1 151 0", "l1 151 a", "mismatch at frame 151")

    def test_script_and_checkpoint_coverage(self):
        self.reject(0, "l1 152 0000000000000098 00", "l1 152 0000000000000098 ff", "invalid inputs")
        self.reject(0, " 0000000000000096\n", " 0000000000000097\n", "checkpoint")
        self.reject(0, "152 2 3", "153 2 3", "incomplete finalized trace")
        self.reject(0, "152 2 3", "120 2 3", "confirmed frame")

    def test_fixture_identity(self):
        self.reject(1, '"rev":1', '"rev":2', "revision")
        self.reject(1, '"room":"vclock"', '"room":"other1"', "room")

    def test_culprit_and_link_evidence(self):
        self.reject(0, "152 2 3", "152", "culprit")
        self.reject(0, "152 2 3", "152 255 0", "culprit")
        self.reject(0, "152 2 3", "152 1 3", "unrelated void")
        self.reject(2, "149 1 3", "149 1 1", "isolated machine")
        self.reject(2, "timeout", "drop", "isolated machine")
        self.reject(0, '152 2 3\nyg {"matchVoid":{"reason":"timeout"',
                    '152 1 1\nyg {"matchVoid":{"reason":"drop"', "no survivor")


if __name__ == "__main__":
    unittest.main()
