"""Loopback UDP netsim, optionally launching two Dolphin NoGUI test seats."""
# SPDX-License-Identifier: MIT OR Apache-2.0
import argparse
import heapq
import os
from pathlib import Path
import random
import secrets
import select
import socket
import subprocess
import time

LOCAL = "127.0.0.1"


def forward(sock, ports, base, span, finished):
    """Each source port has its own jitter stream. Ignore all other senders."""
    a, b = ports
    routes = {a: (b, random.Random(5)), b: (a, random.Random(781))}
    pending = []
    while not finished():
        now = time.monotonic_ns() // 1000
        while pending and pending[0][0] <= now:
            _, port, data = heapq.heappop(pending)
            sock.sendto(data, (LOCAL, port))
        wait = min(0.1, (pending[0][0] - now) / 1e6) if pending else 0.1
        if select.select([sock], [], [], wait)[0]:
            try:
                data, (ip, port) = sock.recvfrom(65535)
            except ConnectionResetError:  # Windows: the other seat is still booting
                continue
            if ip == LOCAL and port in routes:
                dest, rng = routes[port]
                due = time.monotonic_ns() // 1000 + base + rng.randrange(span)
                heapq.heappush(pending, (due, dest, data))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rtt", type=int, default=60, help="nominal round trip in ms")
    parser.add_argument("--jitter", type=int, default=8, help="round-trip +/- bound in ms")
    parser.add_argument("--ports", type=int, nargs=3, default=(7000, 7001, 7002),
                        metavar=("PROXY", "HOST", "GUEST"))
    parser.add_argument("--run", nargs=4, metavar=("NOGUI", "LAUNCHER", "USER_A", "USER_B"))
    parser.add_argument("--dry-run", action="store_true")
    args = parser.parse_args()
    if not 0 <= args.jitter <= args.rtt:
        parser.error("need 0 <= jitter <= rtt")
    if len(set(args.ports)) != 3 or not all(0 < p <= 65535 for p in args.ports):
        parser.error("choose three distinct UDP ports in 1..65535")
    proxy, a, b = args.ports
    base, span = (args.rtt - args.jitter) * 500, args.jitter * 1000 + 1
    route = f"{a} <-> {LOCAL}:{proxy} <-> {b}, {base}..{base + span - 1} us each way"
    commands = []
    if args.run:
        exe, launcher, *users = args.run
        if Path(users[0]).resolve() == Path(users[1]).resolve():
            parser.error("use separate user directories")
        for user in users:
            cmd = [exe, "--platform", "headless", "--user", user, "-e", launcher]
            commands.append(cmd)
    if args.dry_run:
        print(route)
        for cmd in commands:
            print(subprocess.list2cmdline(cmd))
        return

    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind((LOCAL, proxy))
        print(route, flush=True)
        if not commands:
            return forward(sock, (a, b), base, span, lambda: False)

        # A fresh local ticket keeps old journals and launcher settings out of this run.
        ticket = secrets.token_hex(16)
        keep = ("SystemRoot", "PATH", "TEMP", "TMP", "HOME", "USERPROFILE", "LOCALAPPDATA", "APPDATA")
        env = {k: os.environ[k] for k in keep if k in os.environ}
        env.update(OMC_SECRET=secrets.token_hex(16), OMC_TICKET_ID=ticket, OMC_MODE="friend",
                   OMC_PEERS=f"{LOCAL}:{proxy}", OMC_KIT_LOG="1", OMC_TWO_SEAT="1")
        logs = [Path(user) / "Online" / "Matches" / ticket / role / "match.log"
                for user, role in zip(users, ("host", "guest"))]
        children = []
        deadline = time.monotonic() + 300

        check_at = 0

        def finished():
            nonlocal check_at
            now = time.monotonic()
            if now < check_at:
                return False
            check_at = now + 0.1
            if any(p.poll() is not None for p in children):
                raise SystemExit("a seat exited before both journals were saved")
            if now >= deadline:
                raise SystemExit("timed out waiting for both journals")
            return all(log.is_file() for log in logs)

        try:
            for i, (cmd, port) in enumerate(zip(commands, (a, b))):
                child_env = dict(env, OMC_MACHINE=str(i), OMC_UDP_PORT=str(port))
                children.append(subprocess.Popen(cmd, env=child_env))
            forward(sock, (a, b), base, span, finished)
        finally:
            for child in children:
                if child.poll() is None:
                    child.terminate()
                child.wait()
        for log in logs:
            print(log)
            stats, end = log.read_text(encoding="utf-8").splitlines()[-2:]
            print(stats, end, sep="\n")
            fields = dict(item.split("=", 1) for item in (stats + " " + end).split() if "=" in item)
            if not (fields["reason"] == "result" and fields["frame0"] == "equal"
                    and fields["checks_equal"] == fields["checks_total"] == "121"
                    and fields["first_mismatch"] == "-1" and int(fields["rollbacks"]) > 0
                    and fields["record_saved"] == "1"):
                raise SystemExit("rollback check failed")


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        raise SystemExit(130)
