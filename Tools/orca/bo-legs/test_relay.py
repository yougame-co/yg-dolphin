"""Optional six-socket loopback test, with the fleet's unmodified netsim on PYTHONPATH."""
from contextlib import ExitStack
from pathlib import Path
import socket
from types import SimpleNamespace
import unittest

from run import Pair, relay
from test_legs import packet

try:
    import ppharness.netsim
except ModuleNotFoundError:
    ppharness = None


@unittest.skipUnless(ppharness, "put the test kit's nsim directory on PYTHONPATH")
class TestRelay(unittest.TestCase):
    def test_three_parallel_relays(self):
        args = SimpleNamespace(port=47301, output=Path("."), netsim=(2, 1, 0))
        pairs = [Pair(args, i) for i in range(3)]
        with ExitStack() as stack:
            clients = {}
            for pair in pairs:
                for label in ("A", "B"):
                    sock = stack.enter_context(socket.socket(socket.AF_INET, socket.SOCK_DGRAM))
                    sock.bind(("127.0.0.1", 0))
                    pair.ports[label] = sock.getsockname()[1]
                    sock.settimeout(3)
                    clients[pair, label] = sock
                stack.enter_context(relay(pair))
            for frame in range(50):
                for index, pair in enumerate(pairs):
                    for src, dst in (("A", "B"), ("B", "A")):
                        clients[pair, src].sendto(packet(frame, index),
                                                  (pair.alias[dst], pair.ports[dst]))
                for index, pair in enumerate(pairs):
                    for label in ("A", "B"):
                        self.assertEqual(clients[pair, label].recv(256), packet(frame, index))
            for pair in pairs:
                self.assertEqual(pair.crc.result(), (50, 50, 50))
