import io
import socket
import unittest
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack

from run_pair import result
from vclock_relay import HEADER, HELLO, SIZE, Link, read_batch, serve, write_batch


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


if __name__ == "__main__":
    unittest.main()
