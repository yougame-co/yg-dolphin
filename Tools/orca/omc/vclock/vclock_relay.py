#!/usr/bin/env python3
"""Loopback-only, 2-4 seat virtual link. One framed packet batch per seat per tick."""

import argparse
import functools
import heapq
import operator
import random
import socket
import struct
import sys
import time
from contextlib import ExitStack

# All integers use network byte order. Each client identifies itself with a seat
# (zero based) and rational tick rate. Then exchange [tick:u64, count:u32, (size:u32, bytes)*].
HELLO = struct.Struct("!BII")
HEADER = struct.Struct("!QI")
SIZE = struct.Struct("!I")
READY = 1 << 30  # all countdowns must finish before the first input
DONE = 1 << 31  # high bit of count. Reply DONE only when all seats have drained.
MAX_PACKETS = 4096
MAX_BYTES = 4 * 1024 * 1024


class Link:
    def __init__(self, delay=0, jitter=0, loss_ppm=0, seed=0, mesh=None):
        if delay < 0 or jitter < 0 or not 0 <= loss_ppm <= 1_000_000:
            raise ValueError("invalid delay, jitter or loss")
        self.delay = delay
        self.jitter = jitter
        self.loss_ppm = loss_ppm
        self.rng = random.Random(seed)
        if mesh is not None and mesh not in (2, 3, 4):
            raise ValueError("mesh needs 2-4 machines")
        self.mesh = mesh
        self.pending = [[] for _ in range(mesh or 2)]
        self.tick = 0
        self.sequence = 0

    def exchange(self, outbound):
        """Consume all sends for tick t, then return packets due at t+1."""
        if len(outbound) != len(self.pending):
            raise ValueError("all seats must submit a batch")
        for seat, packets in enumerate(outbound):
            for payload in packets:
                destination = 1 - seat
                if self.mesh:
                    # The envelope names the destination on send and the source
                    # socket index on delivery. Keep the OMC1 datagram opaque.
                    if (not 2 <= len(payload) <= 1201 or payload[0] >= self.mesh or
                            payload[0] == seat):
                        raise ValueError("invalid mesh route or datagram")
                    destination = payload[0]
                    payload = bytes([seat]) + payload[1:]
                if self.rng.randrange(1_000_000) < self.loss_ppm:
                    continue
                delta = self.delay + self.rng.randint(-self.jitter, self.jitter)
                # Even a zero-delay datagram is visible at the next poll.
                due = self.tick + max(1, delta)
                self.sequence += 1
                heapq.heappush(self.pending[destination], (due, self.sequence, payload))
        self.tick += 1
        inbound = [[] for _ in self.pending]
        for seat, queue in enumerate(self.pending):
            while queue and queue[0][0] <= self.tick:
                inbound[seat].append(heapq.heappop(queue)[2])
        return inbound


def read_exact(stream, size):
    data = stream.read(size)
    if len(data) != size:
        raise EOFError("seat disconnected during exchange")
    return data


def read_submission(stream, expected):
    tick, count = HEADER.unpack(read_exact(stream, HEADER.size))
    flags = count & (READY | DONE)
    count &= ~(READY | DONE)
    if tick != expected or count > MAX_PACKETS:
        raise ValueError(f"bad batch at tick {expected}: tick={tick} count={count}")
    packets = []
    total = 0
    for _ in range(count):
        size, = SIZE.unpack(read_exact(stream, SIZE.size))
        total += size
        if size > 65535 or total > MAX_BYTES:
            raise ValueError("oversized packet batch")
        packets.append(read_exact(stream, size))
    return packets, flags


def read_batch(stream, expected):
    return read_submission(stream, expected)[0]


def write_batch(stream, tick, packets, flags=0):
    if len(packets) > MAX_PACKETS or sum(map(len, packets)) > MAX_BYTES:
        raise ValueError("oversized delivery batch")
    stream.write(HEADER.pack(tick, len(packets) | flags))
    for packet in packets:
        stream.write(SIZE.pack(len(packet)))
        stream.write(packet)
    stream.flush()


def serve(listener, link, ticks, timeout):
    with ExitStack() as stack:
        seats = [None] * len(link.pending)
        listener.settimeout(timeout)
        rate = None
        for _ in seats:
            conn, _ = listener.accept()
            stack.enter_context(conn)
            conn.settimeout(timeout)
            conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            stream = stack.enter_context(conn.makefile("rwb"))
            seat, ticks_per_period, seconds = HELLO.unpack(read_exact(stream, HELLO.size))
            if not ticks_per_period or not seconds or rate not in (None, (ticks_per_period, seconds)):
                raise ValueError("invalid or mismatched seat rates")
            rate = (ticks_per_period, seconds)
            if seat >= len(seats) or seats[seat] is not None:
                raise ValueError("invalid or duplicate seat")
            seats[seat] = stream
        ready_ticks = delivery_ns = 0
        while ticks is None or link.tick < ticks:
            batches, flags = zip(*(read_submission(stream, link.tick) for stream in seats))
            common = functools.reduce(operator.and_, flags)
            # Measure delivery after all submissions so a late seat cannot inflate relay cost.
            if not link.mesh and common & READY:
                if not ready_ticks:
                    cpu_start = time.process_time_ns()
                start = time.perf_counter_ns()
            deliveries = link.exchange(batches)
            for stream, packets in zip(seats, deliveries):
                write_batch(stream, link.tick, packets, common)
            if not link.mesh and common & READY:
                delivery_ns += time.perf_counter_ns() - start
                ready_ticks += 1
            if common & DONE:
                if ready_ticks:
                    cpu_ns = time.process_time_ns() - cpu_start
                    print(f"Relay: {ready_ticks} ready exchanges, "
                          f"{delivery_ns / ready_ticks / 1000:.2f} us delivery, "
                          f"{cpu_ns / ready_ticks / 1000:.2f} us CPU per exchange", file=sys.stderr)
                return


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mesh", type=int, choices=(2, 3, 4), help="addressed OMC1 machines")
    parser.add_argument("--port", type=int, default=0)
    parser.add_argument("--ticks", type=int, help="fixed test length (default: until all seats finish)")
    parser.add_argument("--delay", type=int, default=0, help="one-way ticks")
    parser.add_argument("--jitter", type=int, default=0, help="uniform +/- ticks")
    parser.add_argument("--loss-ppm", type=int, default=0)
    parser.add_argument("--seed", type=int, default=0)
    parser.add_argument("--timeout", type=float, default=30, help="wall-clock watchdog seconds")
    args = parser.parse_args()
    if (args.ticks is not None and args.ticks < 1) or args.timeout <= 0:
        parser.error("ticks and timeout must be positive")
    link = Link(args.delay, args.jitter, args.loss_ppm, args.seed, args.mesh)
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", args.port))
        listener.listen(len(link.pending))
        print(listener.getsockname()[1], flush=True)
        serve(listener, link, args.ticks, args.timeout)


if __name__ == "__main__":
    main()
