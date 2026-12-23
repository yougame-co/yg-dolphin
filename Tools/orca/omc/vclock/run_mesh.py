#!/usr/bin/env python3
"""Run scripted P+ machines on a local virtual clock and verify their terminal evidence."""

import argparse
import hashlib
import json
import os
import re
import signal
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
OWNERS = {"1+1": "01", "2+2": "0011", "2+1+1": "0012", "4x1": "0123"}
FIRST, EVERY = 120, 30
MAX_PREDICTION = 7  # Live.cpp
LINK_UP, LINK_SLOW, LINK_DOWN = 1, 2, 3  # omc1.h


def scripted_pad(seed, port, frame):
    """Reproduce VirtualScript::Input independently in the 64-byte gfPadStatus layout."""
    x = (seed ^ (0x9e3779b9 * (port + 1)) ^ (0x85ebca6b * (frame // 12))) & 0xffffffff
    x = ((x ^ (x >> 16)) * 0x7feb352d) & 0xffffffff
    x = ((x ^ (x >> 15)) * 0x846ca68b) & 0xffffffff
    x ^= x >> 16
    pad = bytearray(64)
    pad[0x30] = 0 if x & 2 else (88 if x & 1 else -88) & 0xff
    pad[0x31] = (-68 & 0xff) if x & 12 == 4 else 0
    if frame % 12 < 3:
        button = (0x100, 0x100, 0x200, 0x400, 0x10, 0x40, 0, 0)[(x >> 4) & 7]
        pad[2:4] = pad[6:8] = button.to_bytes(2, "big")
        if button == 0x40:
            pad[0x34] = 255
    return pad.hex()


def verify_void(rows, seat, machines, last, drop, ports, seed):
    isolated, cut = drop
    header = re.fullmatch(fr"void {seat} {cut if seat == isolated else 0} (\d+) (\d+) (\d+)",
                          rows[0]) if rows else None
    if (not header or len(rows) < 4 or not rows[1].startswith('yg {"matchVoid":') or
            rows[2] != 'yg {"match":0}'):
        raise ValueError(f"seat {seat} missing void, culprit or finalized trace")
    end, peer, link = map(int, header.groups())
    signal = json.loads(rows[1][3:])
    if set(signal) != {"matchVoid"}:
        raise ValueError(f"seat {seat} expected exactly one matchVoid")
    event = signal["matchVoid"]
    if (not isinstance(event, dict) or event.get("room") != "vclock" or
            type(event.get("rev")) is not int or event["rev"] != 1):
        raise ValueError(f"seat {seat} wrong fixture room or revision")
    # The terminal cursor is the next frame, at most one prediction window
    # beyond the first unconfirmed input. A shorter trace would hide evidence.
    cursor = event.get("frame")
    if (type(cursor) is not int or cursor < cut or not FIRST <= end <= last or
            not 0 <= cursor - (end + 1) <= MAX_PREDICTION):
        raise ValueError(f"seat {seat} invalid void or confirmed frame")
    if peer >= machines or peer == seat:
        raise ValueError(f"seat {seat} invalid culprit")
    # OMC_LINK_DOWN is a local timeout. Other survivors can receive the
    # propagated void over an UP or SLOW link from a fellow survivor.
    timeout = event.get("reason") == "timeout" and link == LINK_DOWN
    propagated = event.get("reason") == "drop" and link in (LINK_UP, LINK_SLOW)
    if seat == isolated:
        if not timeout:
            raise ValueError("isolated machine did not time out")
    elif not (timeout and peer == isolated or propagated and peer != isolated):
        raise ValueError(f"seat {seat} unrelated void")

    if len(rows) - 3 != end - FIRST + 1:
        raise ValueError(f"seat {seat} incomplete finalized trace")
    trace = []
    for frame, row in enumerate(rows[3:], FIRST):
        pads = "".join(scripted_pad(seed, port, frame) for port in range(ports))
        fields = row.split(" ")
        digest = fields[2] if len(fields) >= 3 else ""
        expected = ["l1", str(frame), digest, pads]
        if frame % EVERY == 0:
            expected.append(digest)
        if fields != expected or not re.fullmatch("[0-9a-f]{16}", digest):
            raise ValueError(f"seat {seat} invalid inputs, L1 or checkpoint at frame {frame}")
        trace.append(digest)
    return trace, timeout


def verify(out, machines, last, mesh=True, drop=None, *, ports=2, seed=0):
    """Require one complete report per socket, including every signed stream."""
    reference = receipt = None
    detectors = []
    common_end = last
    checks = (last - FIRST) // EVERY + 1
    for seat in range(machines):
        path = out / f"seat{seat}.txt"
        rows = path.read_text().splitlines()
        proof = path.with_suffix(".txt.receipt")
        if drop:
            if proof.exists():
                raise ValueError(f"seat {seat} received a receipt on void")
            trace, timeout = verify_void(rows, seat, machines, last, drop, ports, seed)
            if seat != drop[0] and timeout:
                detectors.append(seat)
            common_end = min(common_end, FIRST + len(trace) - 1)
            # Keep the longest trace so even two longer survivors must agree
            # past a shorter peer's frontier.
            if reference is not None:
                common = min(len(reference), len(trace))
                compare(reference[:common], trace[:common], f"seat {seat}")
            if reference is None or len(trace) > len(reference):
                reference = trace
            continue
        header = [f"result {seat} {last} {checks}", "fixture vclock 1"]
        if mesh:
            header += [f"signed {i} {checks}" for i in range(machines)]
            raw = proof.read_bytes()
            if not raw or (receipt is not None and raw != receipt):
                raise ValueError(f"seat {seat} missing or unequal verified receipt")
            receipt = raw
        trace = rows[len(header):]
        if rows[:len(header)] != header or len(trace) != last - FIRST + 1:
            raise ValueError(f"seat {seat} incomplete frame or checkpoint coverage")
        for frame, row in enumerate(trace, FIRST):
            if not re.fullmatch(fr"l1 {frame} [0-9a-f]{{16}}", row):
                raise ValueError(f"seat {seat} missing L1 at frame {frame}")
        if reference is not None:
            compare(reference, trace, f"seat {seat}")
        reference = trace
    if drop:
        if not detectors:
            raise ValueError(f"no survivor timed out peer {drop[0]}")
        print(f"OMC1 partition {drop[0]}@{drop[1]}: one matchVoid on each of {machines} machines, "
              f"detected by {detectors}, equal frames {FIRST}..{common_end}")
    else:
        agreement = f", identical verified receipt {hashlib.sha256(receipt).hexdigest()}" if mesh else ""
        print(f"OMC{int(mesh)}: {machines} machines, frames {FIRST}..{last}, "
              f"{checks} equal checkpoints per peer{agreement}")
    return reference


def compare(expected, actual, label):
    if len(expected) != len(actual):
        raise ValueError(f"{label} incomplete trace")
    for frame, (left, right) in enumerate(zip(expected, actual), FIRST):
        if left != right:
            raise ValueError(f"{label} L1 mismatch at frame {frame}: {left} vs {right}")


def run(args, mesh):
    wire = f"OMC{int(mesh)}"
    owners = OWNERS[args.lineup]
    machines = len(set(owners))
    out = args.out / wire
    out.mkdir()
    command = [sys.executable, "-B", HERE / "vclock_relay.py", "--delay", str(args.delay),
               "--jitter", str(args.jitter), "--loss-ppm", str(args.loss_ppm),
               "--seed", str(args.seed), "--timeout", "120"]
    if mesh:
        command += ["--mesh", str(machines)]
    with (out / "relay.log").open("wb") as log:
        relay = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=log, text=True)
    clients = []
    try:
        port = relay.stdout.readline().strip()
        if not port.isdigit():
            raise RuntimeError("relay failed to start")
        deadline = time.monotonic() + args.timeout
        for seat in range(machines):
            cut = args.drop[1] if args.drop and args.drop[0] == seat else 0
            with (out / f"seat{seat}.log").open("wb") as log:
                clients.append(subprocess.Popen(
                    ["env", "OMC_VIDEO=Null", "YG_VCLOCK_PORT=" + port, "bash",
                     HERE.parent / "adapter.sh", "script", wire, str(seat), out / f"seat{seat}.txt",
                     owners, str(args.seed), str(args.last_frame), str(cut)],
                    stdout=log, stderr=subprocess.STDOUT, start_new_session=True))
        pending = [relay, *clients]
        while pending:
            for child in pending.copy():
                if child.poll() is not None:
                    if child.returncode:
                        raise RuntimeError(f"{wire} child exited {child.returncode}, see {out}")
                    pending.remove(child)
            if pending:
                if time.monotonic() >= deadline:
                    raise TimeoutError(f"{wire} watchdog expired, see {out}")
                time.sleep(0.2)
        return verify(out, machines, args.last_frame, mesh, args.drop,
                      ports=len(owners), seed=args.seed)
    finally:
        if relay.poll() is None:
            relay.terminate()
        relay.wait()
        for client in clients:
            if client.poll() is None:
                os.killpg(client.pid, signal.SIGTERM)
                try:
                    client.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    os.killpg(client.pid, signal.SIGKILL)
                    client.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path, help="new output directory")
    parser.add_argument("--lineup", choices=OWNERS, default="1+1")
    parser.add_argument("--delay", type=int, default=3)
    parser.add_argument("--jitter", type=int, default=0)
    parser.add_argument("--loss-ppm", type=int, default=0)
    parser.add_argument("--seed", type=int, default=0)
    parser.add_argument("--last-frame", type=int, default=360, help="inclusive P+ checkpoint")
    parser.add_argument("--timeout", type=int, default=840, help="watchdog seconds per protocol")
    parser.add_argument("--compare-omc0", action="store_true")
    parser.add_argument("--drop-peer", metavar="K@FRAME", help="isolate zero-based machine K")
    args = parser.parse_args()
    if (min(args.delay, args.jitter, args.seed) < 0 or args.seed > 0xffffffff or
            not 0 <= args.loss_ppm <= 1_000_000 or args.timeout <= 0 or
            not FIRST <= args.last_frame <= 36000 or args.last_frame % EVERY):
        parser.error("invalid profile, seed, timeout or final checkpoint (120..36000 by 30)")
    if args.compare_omc0 and (args.lineup != "1+1" or args.drop_peer is not None):
        parser.error("--compare-omc0 requires uninterrupted 1+1")
    args.drop = None
    if args.drop_peer is not None:
        if not re.fullmatch(r"[0-3]@[0-9]+", args.drop_peer):
            parser.error("use --drop-peer K@FRAME")
        args.drop = tuple(map(int, args.drop_peer.split("@")))
        if (args.drop[0] >= len(set(OWNERS[args.lineup])) or
                not FIRST <= args.drop[1] < args.last_frame):
            parser.error("drop must name an active machine and a frame before the end")
    args.out.mkdir(parents=True)
    trace = run(args, True)
    if args.compare_omc0:
        compare(trace, run(args, False), "OMC0 vs OMC1")
        print(f"OMC1 and OMC0 agree on all {len(trace)} frame hashes")


if __name__ == "__main__":
    main()
