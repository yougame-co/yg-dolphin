"""Parallel real-time BO sync legs. Run under the non-interactive Windows fleet account."""
import argparse
import concurrent.futures
import hashlib
import ipaddress
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import threading
import time

from crc import Checks
from seats import Seat


def isolated(args, seconds):
    if os.name != "nt":
        return False
    check = Path(__file__).with_name("check.ps1")
    return subprocess.run(["powershell.exe", "-NoProfile", "-NonInteractive", "-File",
                           str(check), args.server, str(seconds)], timeout=20,
                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0


def verify(exe, expected):
    data = exe.read_bytes()
    if ("LIVE" in exe.name.upper() or b"ORCA_BO_LIVE_TRANSPORT" in data or
            hashlib.sha256(data).hexdigest() != expected.lower()):
        raise ValueError("missing non-live build or wrong binary hash")


def relay(pair):
    from ppharness.netsim import NetProfile, NetSim

    class Observed(NetSim):
        def _ingest(self, direction, sess, data, now):
            pair.crc.add(direction, data)
            super()._ingest(direction, sess, data, now)

    rtt, jitter, loss = pair.args.netsim
    profile = NetProfile.from_rtt(rtt, jitter, loss=loss / 100)
    a, b = pair.ports.values()
    return Observed(("127.0.0.1", b), (pair.alias["B"], b), profile, seed=pair.folder.name,
                    upstream_bind=(pair.alias["A"], a), client=("127.0.0.1", a))


class Pair:
    def __init__(self, args, index, long=False):
        self.args = args
        self.seconds = args.long if long else 90
        self.folder = args.output / ("long" if long else f"pair{index + 1}")
        self.ports = {"A": args.port + index * 2, "B": args.port + index * 2 + 1}
        self.alias = {"A": "127.0.0.2", "B": "127.0.0.3"}
        self.prefix = ("or", "st", "sp", "p4")[index]
        self.crc = Checks()

    def login(self, label):
        return self.args.kit / "standin" / (self.prefix + label.lower() + ".user.json")

    def play(self, stop):
        self.folder.mkdir()
        # Fail before the first launch if another seat already has a port, especially the
        # stock harness TCP port where scripted input will go.
        for port in self.ports.values():
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
                probe.bind(("0.0.0.0", port))
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", self.ports["B"] + 100))
        self.tape = json.loads((self.args.kit / "B-tape.json").read_text(encoding="ascii"))
        started = None
        deadline = time.monotonic() + self.seconds + 150
        seats = []
        try:
            with relay(self):
                for label in ("A", "B"):
                    if stop.is_set():
                        raise RuntimeError("isolation-lost")
                    seat = Seat(self, label)
                    seats.append(seat)
                    seat.launch()
                a, b = seats
                while time.monotonic() < deadline and not stop.wait(.2):
                    a.tick(a)
                    b.tick(a)
                    if self.crc.conflict or self.crc.first_bad is not None:
                        raise RuntimeError("crc-mismatch")
                    if not (a.selected and a.running and b.running and a.handed and b.handed):
                        continue
                    if started is None:
                        started = time.monotonic()
                    if time.monotonic() - started >= self.seconds:
                        return
                raise RuntimeError("isolation-lost" if stop.is_set() else "timeout")
        finally:
            try:
                try:
                    if len(seats) == 2:
                        seats[1].close()
                finally:
                    if seats:
                        seats[0].close()
            finally:
                for label in ("A", "B"):
                    if (self.folder / label).exists():
                        shutil.rmtree(self.folder / label)

    def run(self, stop):
        reason = ""
        try:
            self.play(stop)
        except RuntimeError as exc:
            reason = str(exc) if str(exc) in {
                "isolation-lost", "crc-mismatch", "timeout", "seat-exited",
                "orca-ended", "stock-ended", "stock-desync"} else "runner-error"
        except Exception as exc:
            reason = type(exc).__name__
        equal, total, contiguous = self.crc.result()
        if not reason and (self.crc.conflict or equal != total or total != contiguous
                           or contiguous < 50 * self.seconds):
            reason = "crc-mismatch-or-incomplete"
        line = (f"{'FAIL' if reason else 'PASS'} {self.folder.name} {self.seconds}s "
                f"CRC {equal}/{total} contiguous={contiguous} {reason}").rstrip()
        print(line, flush=True)
        if self.folder.is_dir():
            (self.folder / "result.txt").write_text(line + "\n", encoding="ascii")
            # No addresses, identities or gameplay payloads leave the worker.
            (self.folder / "checkpoints.json").write_text(json.dumps(self.crc.by_direction))
        return not reason


def batch(args):
    short = [Pair(args, index) for index in range(args.pairs)]
    long = Pair(args, 0, long=True)
    budget = 90 + args.long + 360
    if not isolated(args, budget):
        raise SystemExit("No isolated non-interactive fleet session with sufficient net-cut time")
    verify(args.engine, args.engine_sha)
    verify(args.kit / "stock253" / "Dolphin.exe", args.stock_sha)
    files = [args.disc, args.kit / "sd.raw", args.kit / "Project+ Netplay Launcher.dol",
             args.kit / "A-pad.txt", args.kit / "B-tape.json", args.kit / "nsim/ppharness/netsim.py"]
    files.extend(p.login(label) for p in short for label in ("A", "B"))
    if not all(path.is_file() for path in files):
        raise SystemExit("incomplete test kit or stand-in roster")
    sys.path.insert(0, str(args.kit / "nsim"))
    args.output.mkdir(parents=True)
    stop = threading.Event()
    until = time.monotonic() + budget

    def watch():
        while not stop.wait(15):
            try:
                if time.monotonic() < until and isolated(args, 30):
                    continue
            except Exception:
                pass
            stop.set()

    watcher = threading.Thread(target=watch, daemon=True)
    watcher.start()
    try:
        with concurrent.futures.ThreadPoolExecutor(args.pairs) as pool:
            results = list(pool.map(lambda pair: pair.run(stop), short))
        if stop.is_set() or not isolated(args, args.long + 180):
            raise SystemExit("isolation expired before long leg")
        return long.run(stop) and all(results)
    finally:
        stop.set()
        watcher.join()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("kit", "engine", "disc", "output"):
        parser.add_argument("--" + name, type=lambda s: Path(s).resolve(), required=True)
    parser.add_argument("--engine-sha", required=True)
    parser.add_argument("--stock-sha", required=True)
    parser.add_argument("--server", required=True)
    parser.add_argument("--pairs", type=int, choices=(3, 4), default=3)
    parser.add_argument("--port", type=int, default=47521)
    parser.add_argument("--long", type=int, default=135)
    parser.add_argument("--netsim", type=float, nargs=3, default=(60, 8, 0),
                        metavar=("RTT_MS", "JITTER_MS", "LOSS_PERCENT"))
    args = parser.parse_args()
    if ipaddress.ip_address(args.server) not in ipaddress.ip_network("100.64.0.0/10"):
        parser.error("use the isolated stand-in IPv4 address")
    if not (1024 <= args.port <= 65427 and 120 <= args.long <= 900):
        parser.error("invalid ports or long-leg duration")
    if not all(0 <= n <= limit for n, limit in zip(args.netsim, (2000, 1000, 100))):
        parser.error("invalid netsim arguments")
    sys.exit(0 if batch(args) else 1)


if __name__ == "__main__":
    main()
