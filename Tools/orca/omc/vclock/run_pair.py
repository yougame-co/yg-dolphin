#!/usr/bin/env python3
"""Run a recorded Orca correctness pair using the existing POSIX adapter and a local relay."""

import argparse
import os
import re
import signal
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
RESULT = re.compile(rb"omc: virtual result: ([0-9]+) equal through frame ([0-9]+)")


def result(log):
    # On Linux the console can print the same timestamped line that adapter.sh
    # echoes from dolphin.log. Only collapse an exact copy of that event.
    lines = [line for line in log.splitlines() if b"omc: virtual result:" in line]
    if len(lines) == 2 and lines[0] == lines[1] and re.match(rb"\d+:\d+:\d+ ", lines[0]):
        lines.pop()
    matches = RESULT.findall(lines[0]) if len(lines) == 1 else []
    if (len(matches) != 1 or int(matches[0][0]) == 0 or
            b"omc: incomplete virtual result:" in log):
        raise RuntimeError("missing or incomplete virtual result")
    return tuple(map(int, matches[0]))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("record", type=Path)
    parser.add_argument("out", type=Path, help="new directory for both records and adapter logs")
    parser.add_argument("--ports", type=int, nargs=2, default=(0, 1), help="recorded pad ports")
    parser.add_argument("--delay", type=int, default=3, help="one-way frames")
    parser.add_argument("--jitter", type=int, default=0, help="uniform +/- frames")
    parser.add_argument("--loss-ppm", type=int, default=0)
    parser.add_argument("--seed", type=int, default=0)
    parser.add_argument("--timeout", type=int, default=840, help="wall-clock watchdog seconds")
    args = parser.parse_args()
    if not args.record.is_file() or len(set(args.ports)) != 2 or not all(0 <= p < 4 for p in args.ports):
        parser.error("provide a record and two distinct pad ports in 0..3")
    args.out.mkdir(parents=True)
    relay = subprocess.Popen(
        [sys.executable, "-B", HERE / "vclock_relay.py", "--delay", str(args.delay),
         "--jitter", str(args.jitter), "--loss-ppm", str(args.loss_ppm), "--seed", str(args.seed),
         "--timeout", "120"], stdout=subprocess.PIPE, text=True)
    clients = []
    try:
        port = relay.stdout.readline().strip()
        if not port.isdigit():
            raise RuntimeError("relay failed to start")
        start = time.monotonic()
        for role, pad in zip(("host", "join"), args.ports):
            with (args.out / (role + ".log")).open("wb") as log:
                clients.append(subprocess.Popen(
                    ["env", "YG_VCLOCK=1", "YG_VCLOCK_PORT=" + port, "OMC_VIDEO=Null",
                     "bash", HERE.parent / "adapter.sh", role, "virtual", args.record,
                     str(pad), args.out / (role + ".omr")],
                    stdout=log, stderr=subprocess.STDOUT, start_new_session=True))
        for process in [*clients, relay]:
            if process.wait(timeout=max(0, start + args.timeout - time.monotonic())):
                raise RuntimeError("pair failed, see adapter logs")
        elapsed = time.monotonic() - start
        host, guest = (result((args.out / name).read_bytes()) for name in ("host.log", "join.log"))
        if host != guest:
            raise RuntimeError("seats reported different checkpoint coverage")
        print(f"Both seats agreed on {host[0]} checkpoints through frame {host[1]} in {elapsed:.2f} s")
    finally:
        for process in clients:
            if process.poll() is None:
                os.killpg(process.pid, signal.SIGTERM)
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    os.killpg(process.pid, signal.SIGKILL)
                    process.wait()
        if relay.poll() is None:
            relay.terminate()
        relay.wait()


if __name__ == "__main__":
    main()
