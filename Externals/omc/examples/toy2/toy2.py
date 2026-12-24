#!/usr/bin/env python3
"""toy2: a second, separate build of the toy game `toy@0`, written from RULES.md, sharing no code with
the C toy (examples/toy.h). The game, its hash (XXH3-64) and the match records (.omr) are all written
here in Python. Only the network goes through libomc's public C API (ctypes), as any build's would.

  toy2 make <out.omr> [seed] [frames]                 a match between the two test bots, as a record
  toy2 replay <in.omr> <out.omr> [<in> <out> ...]     kit tests C2, C3
  toy2 join <code> <in.omr> <port> <out.omr>          kit test C4, and live matches
  toy2 host <in.omr> <out.omr> [--udp-port n] [--public a.b.c.d:port] [--code-file f]
                                                      a live match: prints CODE <join code>, plays port 0
  toy2 fp <folder> <out.txt>                          kit test C8

TOY2_BUG=1 changes the game on purpose (port 1 loses 1 hp at frame 300), to see a mismatch caught.
TOY2_LIB=<path> names the libomc shared library (default: build/ next to this file).
SPDX-License-Identifier: MIT OR Apache-2.0
"""
import ctypes as C
import hashlib
import os
import struct
import sys
import time

M32, M64 = 0xFFFFFFFF, 0xFFFFFFFFFFFFFFFF

# ---------------------------------------------------------------- XXH3-64, seed 0 (the reference algorithm)

P32_1, P32_2, P32_3 = 0x9E3779B1, 0x85EBCA77, 0xC2B2AE3D
P64_1, P64_2, P64_3 = 0x9E3779B185EBCA87, 0xC2B2AE3D27D4EB4F, 0x165667B19E3779F9
P64_4, P64_5 = 0x85EBCA77C2B2AE63, 0x27D4EB2F165667C5
MX1, MX2 = 0x165667919E3779F9, 0x9FB21C651E98DF25
SECRET = bytes.fromhex(
    "b8fe6c3923a44bbe7c01812cf721ad1cded46de9839097db7240a4a4b7b3671fcb79e64eccc0e578825ad07dccff7221"
    "b8084674f743248ee03590e6813a264c3c2852bb91c300cb88d0658b1b532ea371644897a20df94e3819ef46a9deacd8"
    "a8fa763fe39c343ff9dcbbc7c70b4f1d8a51e04bcdb45931c89f7ec9d9787364eac5ac8334d3ebc3c581a0fffa1363eb"
    "170ddd51b7f0da49d3165526 29d4689e2b16be587d47a1fc8ff8b8d17ad031ce45cb3a8f95160428afd7fbcabb4b407e".replace(" ", ""))


def _r64(b, i):
    return int.from_bytes(b[i:i + 8], "little")


def _r32(b, i):
    return int.from_bytes(b[i:i + 4], "little")


def _fold(a, b):
    p = a * b
    return (p ^ (p >> 64)) & M64


def _avalanche(h):
    h ^= h >> 37
    h = h * MX1 & M64
    return h ^ (h >> 32)


def _xxh64_avalanche(h):
    h ^= h >> 33
    h = h * P64_2 & M64
    h ^= h >> 29
    h = h * P64_3 & M64
    return h ^ (h >> 32)


def _mix16(b, i, s):
    return _fold(_r64(b, i) ^ _r64(SECRET, s), _r64(b, i + 8) ^ _r64(SECRET, s + 8))


def xxh3(b):
    n = len(b)
    if n == 0:
        return _xxh64_avalanche(_r64(SECRET, 56) ^ _r64(SECRET, 64))
    if n <= 3:
        combined = b[0] << 16 | b[n >> 1] << 24 | b[n - 1] | n << 8
        return _xxh64_avalanche(combined ^ (_r32(SECRET, 0) ^ _r32(SECRET, 4)))
    if n <= 8:
        x = (_r32(b, n - 4) + (_r32(b, 0) << 32)) ^ (_r64(SECRET, 8) ^ _r64(SECRET, 16))
        x ^= ((x << 49 | x >> 15) & M64) ^ ((x << 24 | x >> 40) & M64)
        x = x * MX2 & M64
        x ^= (x >> 35) + n
        x = x * MX2 & M64
        return x ^ (x >> 28)
    if n <= 16:
        lo = _r64(b, 0) ^ (_r64(SECRET, 24) ^ _r64(SECRET, 32))
        hi = _r64(b, n - 8) ^ (_r64(SECRET, 40) ^ _r64(SECRET, 48))
        swapped = int.from_bytes(lo.to_bytes(8, "little"), "big")
        return _avalanche((n + swapped + hi + _fold(lo, hi)) & M64)
    if n <= 128:
        acc = n * P64_1
        if n > 32:
            if n > 64:
                if n > 96:
                    acc += _mix16(b, 48, 96) + _mix16(b, n - 64, 112)
                acc += _mix16(b, 32, 64) + _mix16(b, n - 48, 80)
            acc += _mix16(b, 16, 32) + _mix16(b, n - 32, 48)
        acc += _mix16(b, 0, 0) + _mix16(b, n - 16, 16)
        return _avalanche(acc & M64)
    if n <= 240:
        acc = n * P64_1
        for i in range(8):
            acc += _mix16(b, 16 * i, 16 * i)
        acc = _avalanche(acc & M64)
        end = _mix16(b, n - 16, 136 - 17)
        for i in range(8, n // 16):
            end += _mix16(b, 16 * i, 16 * (i - 8) + 3)
        return _avalanche((acc + end) & M64)
    return _xxh3_long(b)


def _accumulate(acc, b, at, s):
    for lane in range(8):
        v = _r64(b, at + lane * 8)
        k = v ^ _r64(SECRET, s + lane * 8)
        acc[lane ^ 1] = (acc[lane ^ 1] + v) & M64
        acc[lane] = ((k & M32) * (k >> 32) + acc[lane]) & M64


def _xxh3_long(b):
    n = len(b)
    acc = [P32_3, P64_1, P64_2, P64_3, P64_4, P32_2, P64_5, P32_1]
    stripes = (len(SECRET) - 64) // 8
    block = 64 * stripes
    blocks = (n - 1) // block
    for k in range(blocks):
        for s in range(stripes):
            _accumulate(acc, b, k * block + s * 64, s * 8)
        for lane in range(8):
            a = acc[lane]
            a ^= a >> 47
            a ^= _r64(SECRET, len(SECRET) - 64 + lane * 8)
            acc[lane] = a * P32_1 & M64
    for s in range(((n - 1) - block * blocks) // 64):
        _accumulate(acc, b, blocks * block + s * 64, s * 8)
    _accumulate(acc, b, n - 64, len(SECRET) - 64 - 7)
    r = n * P64_1
    for i in range(4):
        r += _fold(acc[2 * i] ^ _r64(SECRET, 11 + 16 * i), acc[2 * i + 1] ^ _r64(SECRET, 11 + 16 * i + 8))
    return _avalanche(r & M64)


# ---------------------------------------------------------------- the game (RULES.md)

PROFILE, MODE, BYTES, FIRST, EVERY, FRAME_US = "toy@0", "1v1", 4, 120, 30, 16683
BUG = bool(os.environ.get("TOY2_BUG"))


def s32(v):
    v &= M32
    return v - (1 << 32) if v & 0x80000000 else v


def s8(v):
    return v - 256 if v & 0x80 else v


class Game:
    """rng, frame, end, then x[0] x[1] y[0] y[1] hp[0] hp[1]."""

    __slots__ = ("rng", "frame", "end", "x", "y", "hp")

    def __init__(self, setup):
        seed, length = struct.unpack(">II", bytes(setup[:8]))
        self.rng, self.frame, self.end = seed, FIRST, (FIRST + length) & M32
        self.x, self.y, self.hp = [0, 1000], [0, 0], [1000000, 1000000]

    def rand(self):
        self.rng = (self.rng * 1103515245 + 12345) & M32
        return self.rng >> 16

    def step(self, inputs):
        for p in (0, 1):
            x, y, buttons = inputs[p * BYTES], inputs[p * BYTES + 1], inputs[p * BYTES + 2]
            self.x[p] = s32(self.x[p] + s8(x))
            self.y[p] = s32(self.y[p] + s8(y))
            if buttons & 1:
                self.hp[1 - p] = s32(self.hp[1 - p] - self.rand() % 50)
            if buttons & 2:
                self.x[p] = s32(self.x[p] ^ (self.rand() & 15))
        self.frame = (self.frame + 1) & M32
        if BUG and self.frame == FIRST + 180:
            self.hp[1] -= 1

    def l1(self):
        v = (self.rng, self.frame, self.x[0], self.x[1], self.y[0], self.y[1], self.hp[0], self.hp[1])
        return xxh3(struct.pack(">8I", *(a & M32 for a in v)))

    def proof(self):
        return struct.pack("<2i4i", self.hp[0], self.hp[1], self.x[0], self.x[1], self.y[0], self.y[1])

    def save(self):
        return (self.rng, self.frame, self.end, self.x[:], self.y[:], self.hp[:])

    def load(self, s):
        self.rng, self.frame, self.end, x, y, hp = s
        self.x, self.y, self.hp = x[:], y[:], hp[:]


def allowed(mode, record, setup):
    """The mode's rules: True = this setup (or, with `setup`, this completed one) may be played."""
    if mode != MODE or len(record) != 8 or record[4] != 0 or record[5] > 15:
        return False
    if setup is None:
        return True
    return len(setup) == 8 and record[0] == setup[0] and record[2:] == setup[2:]


def bot(state, held):
    state = (state * 1664525 + 1013904223) & M32
    if state >> 29:
        return state, held
    return state, bytes([((state >> 8 & 7) - 3) & 0xFF, ((state >> 12 & 7) - 3) & 0xFF, state >> 16 & 3, 0])


# ---------------------------------------------------------------- match records (.omr, docs/OMR.md)


def pack(rows, width):
    """Packed rows: XOR each row with the one before, then zero-run and literal tokens."""
    d, prev = bytearray(), bytes(width)
    for r in rows:
        d += bytes(a ^ b for a, b in zip(r, prev))
        prev = r
    out, i, n = bytearray(), 0, len(d)
    while i < n:
        run = 0
        while run < 128 and i + run < n and d[i + run] == 0:
            run += 1
        if run >= 2:
            out.append(0x80 + run - 1)
            i += run
            continue
        lit = bytearray()
        while len(lit) < 128 and i < n:
            if d[i] == 0 and i + 1 < n and d[i + 1] == 0:
                break
            lit.append(d[i])
            i += 1
        out.append(len(lit) - 1)
        out += lit
    return bytes(out)


def unpack(data, width, n):
    d, p = bytearray(), 0
    while p < len(data):
        t = data[p]
        p += 1
        k = (t & 0x7F) + 1
        if t & 0x80:
            d += bytes(k)
        else:
            d += data[p:p + k]
            p += k
    if len(d) != width * n:
        raise ValueError("packed rows have the wrong length")
    rows, prev = [], bytes(width)
    for r in range(n):
        row = bytes(a ^ b for a, b in zip(d[r * width:(r + 1) * width], prev))
        rows.append(row)
        prev = row
    return rows


class Record:
    def __init__(self):
        self.head = {}  # insertion order is file order
        self.setup = self.start_l1 = self.result = None
        self.first, self.ports, self.port_bytes, self.inputs = 0, [], 0, []  # inputs: one row (all ports) a frame
        self.hashes = {}
        self.proof_first, self.proof_cols, self.proof = 0, [], []

    def input(self, frame):
        i = frame - self.first
        return self.inputs[i] if 0 <= i < len(self.inputs) else None

    def set_input(self, frame, row):
        """Writing a frame again replaces it and drops everything after it."""
        i = frame - self.first
        del self.inputs[i:]
        if i == len(self.inputs):
            self.inputs.append(bytes(row))

    @staticmethod
    def load(path):
        b = open(path, "rb").read()
        if b[:4] != b"OMR0":
            raise ValueError(path + ": not a match record")
        r, p = Record(), 4
        while p + 8 <= len(b):
            tag, n = b[p:p + 4], struct.unpack(">I", b[p + 4:p + 8])[0]
            body = b[p + 8:p + 8 + n]
            if tag == b"ENDS":
                if struct.unpack(">Q", body)[0] != xxh3(b[:p]):
                    raise ValueError(path + ": damaged (ENDS)")
                return r
            if tag == b"HEAD":
                for line in body.decode().split("\n"):
                    if "=" in line:
                        k, v = line.split("=", 1)
                        r.head[k] = v
            elif tag == b"SETP":
                r.setup = body
            elif tag == b"STRT":
                r.start_l1 = struct.unpack(">Q", body)[0]
            elif tag == b"INPT":
                first, frames, pb, nports = struct.unpack(">IIHB", body[:11])
                r.first, r.port_bytes, r.ports = first, pb, list(body[11:11 + nports])
                q, cols = 11 + nports, []
                for _ in range(nports):
                    ln = struct.unpack(">I", body[q:q + 4])[0]
                    cols.append(unpack(body[q + 4:q + 4 + ln], pb, frames))
                    q += 4 + ln
                r.inputs = [b"".join(c[f] for c in cols) for f in range(frames)]
            elif tag == b"HASH":
                for q in range(0, n, 12):
                    f, h = struct.unpack(">IQ", body[q:q + 12])
                    r.hashes[f] = h
            elif tag == b"RSLT":
                r.result = body
            p += 8 + n
        raise ValueError(path + ": cut short (no ENDS)")

    def save(self, path):
        out = bytearray(b"OMR0")

        def chunk(tag, body):
            out.extend(tag + struct.pack(">I", len(body)) + body)

        chunk(b"HEAD", "".join("%s=%s\n" % kv for kv in self.head.items()).encode())
        if self.setup is not None:
            chunk(b"SETP", bytes(self.setup))
        if self.start_l1 is not None:
            chunk(b"STRT", struct.pack(">Q", self.start_l1))
        if self.ports:
            body = struct.pack(">IIHB", self.first, len(self.inputs), self.port_bytes, len(self.ports))
            body += bytes(self.ports)
            for k in range(len(self.ports)):
                packed = pack([row[k * self.port_bytes:(k + 1) * self.port_bytes] for row in self.inputs],
                              self.port_bytes)
                body += struct.pack(">I", len(packed)) + packed
            chunk(b"INPT", body)
        if self.hashes:
            chunk(b"HASH", b"".join(struct.pack(">IQ", f, self.hashes[f]) for f in sorted(self.hashes)))
        if self.proof_cols:
            width = sum(w for _, w in self.proof_cols)
            body = struct.pack(">IIH", self.proof_first, len(self.proof), len(self.proof_cols))
            for name, w in self.proof_cols:
                body += struct.pack(">HB", w, len(name)) + name.encode()
            packed = pack(self.proof, width)
            chunk(b"PROF", body + struct.pack(">I", len(packed)) + packed)
        if self.result is not None:
            chunk(b"RSLT", self.result)
        chunk(b"ENDS", struct.pack(">Q", xxh3(bytes(out))))
        with open(path, "wb") as f:
            f.write(out)


def new_record():
    build = os.environ.get("TOY2_BUILD", "toy2")  # the record's build name; "toy" to compare bytes with the C toy
    r = Record()
    r.head = {"contract": "omc-0", "profile": PROFILE, "mode": MODE, "build": build, "fingerprint": "0" * 64}
    return r


# ---------------------------------------------------------------- make, replay


def make(path, seed=1, frames=1800):
    setup = struct.pack(">II", seed & M32, frames & M32)
    g, r = Game(setup), new_record()
    bots, held = [(seed * 3 + 1) & M32, (seed * 5 + 2) & M32], [bytes(4), bytes(4)]
    r.setup, r.start_l1 = setup, g.l1()
    r.first, r.ports, r.port_bytes = FIRST, [0, 1], BYTES
    for f in range(FIRST, g.end):
        for p in (0, 1):
            bots[p], held[p] = bot(bots[p], held[p])
        row = held[0] + held[1]
        r.set_input(f, row)
        g.step(row)
        if f % EVERY == 0:
            r.hashes[f] = g.l1()
    r.save(path)
    return 0


def replay(src, dst):
    a = Record.load(src)
    if a.setup is None or len(a.setup) != 8:
        return 1
    g, b = Game(a.setup), new_record()
    b.start_l1 = g.l1()
    proof = bool(os.environ.get("OMC_PROOF"))
    if proof:
        b.proof_first, b.proof_cols = FIRST, [("hp", 8), ("pos", 16)]
    f = FIRST
    while True:
        row = a.input(f)
        if row is None:
            break
        g.step(row)
        if f % EVERY == 0:
            b.hashes[f] = g.l1()
        if proof:
            b.proof.append(g.proof())
        f += 1
    b.save(dst)
    return 0


# ---------------------------------------------------------------- the network: libomc's public C API


class Event(C.Structure):
    _fields_ = [("type", C.c_int), ("frame", C.c_uint32), ("inputs", C.POINTER(C.c_uint8)),
                ("rolling_back", C.c_int), ("ports", C.c_uint8), ("data", C.POINTER(C.c_uint8)),
                ("len", C.c_size_t), ("text", C.c_char_p), ("mine", C.c_uint64), ("theirs", C.c_uint64),
                ("their_ports", C.c_uint8)]


SEND = C.CFUNCTYPE(None, C.c_void_p, C.c_void_p, C.c_size_t)
CHECK = C.CFUNCTYPE(C.c_int, C.c_char_p, C.c_void_p, C.c_size_t, C.c_void_p, C.c_size_t, C.c_uint8)
CLEAN = C.CFUNCTYPE(None, C.POINTER(C.c_uint8))


class Key(C.Structure):
    _fields_ = [("secret", C.c_uint8 * 32), ("id", C.c_uint8 * 32)]


class Seat(C.Structure):
    _fields_ = [("player", C.c_uint8 * 32), ("not_after", C.c_uint64), ("delegation", C.c_uint8 * 64),
                ("voucher", C.c_void_p * 4), ("voucher_len", C.c_size_t * 4), ("n_vouchers", C.c_int)]


class Identity(C.Structure):
    _fields_ = [("session", Key), ("nonce", C.c_uint8 * 16), ("seats", Seat * 8), ("n_seats", C.c_int),
                ("ticket", C.c_void_p), ("ticket_len", C.c_size_t)]


class ConfigV2(C.Structure):
    _fields_ = [("struct_size", C.c_uint32), ("host", C.c_int), ("secret", C.c_void_p), ("secret_len", C.c_size_t),
                ("profile", C.c_char_p), ("build", C.c_char_p), ("name", C.c_char_p),
                ("token", C.c_void_p), ("token_len", C.c_size_t),
                ("input_bytes", C.c_uint16), ("first_frame", C.c_uint32), ("hash_every", C.c_uint32),
                ("frame_us", C.c_uint32), ("delay", C.c_uint8), ("max_prediction", C.c_uint8), ("send", SEND),
                ("ctx", C.c_void_p), ("check", CHECK), ("clean", CLEAN), ("meet_us", C.c_uint32),
                ("me", C.POINTER(Identity)), ("unix_time", C.c_uint64), ("equiv", C.c_char_p),
                ("engine_release", C.c_char_p), ("resim_budget_us", C.c_uint32),
                ("frame_clock_us", C.CFUNCTYPE(C.c_uint64, C.c_void_p)), ("frame_clock_ctx", C.c_void_p),
                ("pacing", C.c_uint32)]


class Config(ConfigV2):
    _fields_ = [("input_schema", C.c_char_p)]


class Stats(C.Structure):
    _fields_ = [("struct_size", C.c_uint32), ("rtt_us", C.c_uint32), ("frames_ahead", C.c_float), ("frame", C.c_uint32),
                ("confirmed", C.c_uint32), ("rollbacks", C.c_uint32), ("longest_rollback", C.c_uint32),
                ("waits", C.c_uint32), ("checks_equal", C.c_uint32), ("wrong_frames", C.c_uint32),
                ("rtt_median_us", C.c_uint32), ("rtt_count", C.c_uint32), ("rtt_recent_us", C.c_uint32 * 8),
                ("resim_frames", C.c_uint32), ("resim_ewma_us", C.c_uint32), ("resim_p95_us", C.c_uint32),
                ("budget_overruns", C.c_uint32), ("delay_raises", C.c_uint32), ("effective_delay", C.c_uint32),
                ("pacing_corrections", C.c_uint32), ("pacing_held_us", C.c_uint64),
                ("pacing_samples", C.c_uint32), ("pacing_deadband", C.c_uint32),
                ("pacing_flips", C.c_uint32), ("pacing_flips_per_minute", C.c_uint32)]


class PortResult(C.Structure):
    _fields_ = [("port", C.c_uint8), ("placement", C.c_uint8), ("stocks", C.c_uint8), ("damage_bits", C.c_uint32)]


class Result(C.Structure):
    _fields_ = [("final_frame", C.c_uint32), ("final_l1", C.c_uint64), ("input_hash", C.c_uint64),
                ("n_ports", C.c_uint8), ("ports", PortResult * 8)]


assert C.sizeof(Event) == 72 and C.sizeof(Identity) == 1512 and C.sizeof(Result) == 96

SAVE, LOAD, ADVANCE = 1, 2, 3
CONNECTED, REJECTED, PROPOSAL, SETUP, BARRIER, START, RESULT, DESYNC, SLOW, LEFT = range(32, 42)


if __package__:
    from . import omc1
else:
    import omc1

ConfigV4, CallbacksV4, EventV4 = omc1.Config, omc1.Callbacks, omc1.Event
StatusV4, ReceiptV4, ResultV4 = omc1.status_type(Stats), omc1.Receipt, omc1.Result


def library():
    here = os.path.dirname(os.path.abspath(__file__))
    names = ["libomcshared.dylib", "libomcshared.so", "omcshared.dll"]
    places = [os.environ["TOY2_LIB"]] if os.environ.get("TOY2_LIB") else [
        os.path.join(here, "build", sub, n) for sub in ("", "Release", "Debug") for n in names]
    for p in places:
        if os.path.exists(p):
            lib = C.CDLL(p)
            break
    else:
        sys.exit("toy2: libomc shared library not found; build it (README.md) or set TOY2_LIB")
    v, p, i = C.c_void_p, C.c_void_p, C.c_int
    sigs = {
        "omc_udp_host": (v, [C.c_uint16, C.c_char_p, C.c_char_p]),
        "omc_udp_join": (v, [C.c_char_p]),
        "omc_udp_free": (None, [v]),
        "omc_udp_secret": (v, [v]),
        "omc_udp_poll": (None, [v, v, C.c_uint32]),
        "omc_now_us": (C.c_uint64, []),
        "omc_sizeof_config": (C.c_size_t, []),
        "omc_sizeof_config_v2": (C.c_size_t, []),
        "omc_session_new_v2": (v, [C.POINTER(ConfigV2)]),
        "omc_sizeof_config_v3": (C.c_size_t, []),
        "omc_sizeof_stats": (C.c_size_t, []),
        "omc_session_new_v3": (v, [C.POINTER(Config)]),
        "omc_session_free": (None, [v]),
        "omc_offer_mode": (i, [v, C.c_char_p, p]),
        "omc_update": (C.POINTER(Event), [v, C.c_uint64, C.POINTER(C.c_int)]),
        "omc_frame_done": (None, [v, C.c_uint32]),
        "omc_set_resim_budget": (None, [v, C.c_uint32]),
        "omc_setup": (i, [v, p, C.c_size_t, C.c_uint8, C.c_uint8]),
        "omc_barrier": (i, [v, p, C.c_size_t]),
        "omc_ready": (i, [v, C.c_uint64]),
        "omc_add_input": (i, [v, i, p]),
        "omc_add_hash": (i, [v, C.c_uint32, C.c_uint64]),
        "omc_finish": (i, [v, C.POINTER(Result)]),
        "omc_take_pacing_us_at": (C.c_int32, [v, C.c_uint64]),
        "omc_get_stats_v2": (i, [v, C.POINTER(Stats)]),
        "omc_session_record": (v, [v]),
        "omc_record_save_file": (i, [v, C.c_char_p]),
        "omc_session_receipt": (v, [v, C.POINTER(C.c_size_t)]),
        "omc_receipt_read": (i, [p, p, C.c_size_t]),
        "omc_key_new": (i, [C.POINTER(Key)]),
        "omc_identity_new": (i, [C.POINTER(Identity), v]),
        "omc_seat_sign": (i, [C.POINTER(Seat), C.POINTER(Key), C.c_char_p, p, C.c_uint8, C.c_uint64]),
        "omc_fp_folder": (i, [C.c_char_p, C.c_char_p, C.c_char_p, v, v, p]),
        "toy2_fp_rules": (C.c_char_p, []),
    }
    for name, (res, args) in sigs.items():
        f = getattr(lib, name)
        f.restype, f.argtypes = res, args
    # Keep the guard even under python -O: a short buffer would corrupt memory.
    for layout, size in ((ConfigV2, lib.omc_sizeof_config_v2()), (Config, lib.omc_sizeof_config_v3()),
                         (Stats, lib.omc_sizeof_stats())):
        if C.sizeof(layout) != size:
            raise AssertionError(f"{layout.__name__} size mismatch: ctypes {C.sizeof(layout)}, libomc {size}")
    if hasattr(lib, "omc_receipt_read_v4"):
        omc1.bind(lib, StatusV4)
    return lib


@CHECK
def check(mode, record, length, setup, setup_len, ports):
    """omc_config.check: not 0 = refuse this match."""
    try:
        rec = C.string_at(record, length) if record else b""
        first = C.string_at(setup, setup_len) if setup else None
        return 0 if ports == 3 and allowed(mode.decode(), rec, first) else 1
    except Exception:
        return 1


KINDS = {1: "complete", 2: "one-sided", 3: "void", 4: "unfinished"}


def play(host, code, src, port, dst, udp_port=0, public=None, code_file=None):
    lib = library()
    golden = Record.load(src)
    last = max(golden.hashes)
    own = C.create_string_buffer(64)
    udp = lib.omc_udp_host(udp_port, public.encode() if public else None, own) if host else lib.omc_udp_join(code.encode())
    if not udp:
        sys.exit("toy2: can't open the connection (bad join code, or the port is taken?)")
    if host:
        print("CODE", own.value.decode(), flush=True)
        if code_file:
            with open(code_file, "w") as f:
                f.write(own.value.decode() + "\n")
    c = Config(struct_size=C.sizeof(Config), pacing=1)
    c.host, c.secret, c.secret_len = int(host), lib.omc_udp_secret(udp), 10
    c.profile, c.build = PROFILE.encode(), b"toy2 (Python)"
    c.input_schema = b"toy-pad-v1"
    c.input_bytes, c.first_frame, c.hash_every, c.frame_us, c.max_prediction = BYTES, FIRST, EVERY, FRAME_US, 10
    c.send, c.ctx, c.check = C.cast(lib.omc_udp_send, SEND), udp, check
    # A signed result. A real game keeps its player's key; this one is gone after the match.
    c.unix_time = int(time.time())
    player, me = Key(), Identity()
    if (lib.omc_key_new(C.byref(player)) or lib.omc_identity_new(C.byref(me), None) or
            lib.omc_seat_sign(C.byref(me.seats[0]), C.byref(player), PROFILE.encode(), me.session.id, 0,
                              c.unix_time + 3600)):
        sys.exit("toy2: can't make an identity")
    me.n_seats, c.me = 1, C.pointer(me)
    s = lib.omc_session_new_v3(C.byref(c))
    if not s:
        sys.exit("toy2: session configuration refused")
    lib.omc_offer_mode(s, MODE.encode(), bytes(32))
    g, saved, done, why, desync_at = None, {}, 0, "", 0
    stats, n = Stats(struct_size=C.sizeof(Stats)), C.c_int()
    nxt = lib.omc_now_us()
    while not done:
        now = lib.omc_now_us()
        lib.omc_udp_poll(udp, s, nxt - now if nxt > now else 0)
        if lib.omc_now_us() + 500 < nxt:
            continue
        nxt += FRAME_US
        if lib.omc_get_stats_v2(s, C.byref(stats)):
            sys.exit("toy2: stats size refused")
        row = golden.input(stats.frame)
        if row is not None:
            lib.omc_add_input(s, port, row[port * BYTES:(port + 1) * BYTES])
        ev = lib.omc_update(s, lib.omc_now_us(), C.byref(n))
        for k in range(n.value):
            e = ev[k]
            t = e.type
            if t == CONNECTED and host:
                if lib.omc_setup(s, golden.setup, len(golden.setup), 1 << port, 1 << (1 - port)):
                    done, why = LEFT, "our own setup is refused"
            elif t == SETUP and host:
                data = C.string_at(e.data, e.len)
                g = Game(data)
                lib.omc_barrier(s, data, len(data))
                lib.omc_ready(s, g.l1())
            elif t == BARRIER:
                g = Game(C.string_at(e.data, e.len))
                lib.omc_ready(s, g.l1())
            elif t == SAVE:
                saved[e.frame % 64] = g.save()
            elif t == LOAD:
                g.load(saved[e.frame % 64])
            elif t == ADVANCE:
                g.step(C.string_at(e.inputs, 2 * BYTES))
                if e.frame % EVERY == 0:
                    lib.omc_add_hash(s, e.frame, g.l1())
                if e.frame == last:
                    r = Result()
                    r.final_frame, r.final_l1 = last, g.l1()
                    lib.omc_finish(s, C.byref(r))
            elif t in (RESULT, DESYNC, LEFT, REJECTED):
                done, why = t, (e.text or b"").decode(errors="replace")
                if t == DESYNC:
                    desync_at = e.frame
        nxt += lib.omc_take_pacing_us_at(s, lib.omc_now_us())
    for _ in range(60):  # let the last messages out before closing
        lib.omc_udp_poll(udp, s, 16000)
        lib.omc_update(s, lib.omc_now_us(), C.byref(n))
    if lib.omc_get_stats_v2(s, C.byref(stats)):
        sys.exit("toy2: stats size refused")
    rec = lib.omc_session_record(s)
    if rec:
        lib.omc_record_save_file(rec, dst.encode())
    words = {RESULT: "result", DESYNC: "desync", LEFT: "left", REJECTED: "rejected"}
    line = "END " + words.get(done, "?")
    if done == DESYNC:
        line += " at frame %d" % desync_at
    if why:
        line += " (%s)" % why
    line += ", %d checkpoints equal" % stats.checks_equal
    size = C.c_size_t()
    p = lib.omc_session_receipt(s, C.byref(size))
    receipt = C.create_string_buffer(4096)
    if p and not lib.omc_receipt_read(receipt, p, size.value):
        with open(dst + ".receipt", "wb") as f:
            f.write(C.string_at(p, size.value))
        kind = struct.unpack("=i", receipt.raw[:4])[0]
        line += ", receipt %s %s" % (KINDS.get(kind, "?"), receipt.raw[4:36].hex())
    else:
        line += ", no receipt"
    print(line, flush=True)
    lib.omc_session_free(s)
    lib.omc_udp_free(udp)
    return 0 if done == RESULT else 1


def fingerprint(folder, out):
    lib = library()
    h = C.create_string_buffer(32)
    if lib.omc_fp_folder(PROFILE.encode(), lib.toy2_fp_rules(), folder.encode(), None, None, h):
        return 1
    with open(out, "w") as f:
        f.write(h.raw.hex())
    return 0


def main(a):
    try:
        if len(a) >= 2 and a[0] == "make":
            return make(a[1], int(a[2]) if len(a) > 2 else 1, int(a[3]) if len(a) > 3 else 1800)
        if len(a) >= 3 and a[0] == "replay":
            return max(replay(a[i], a[i + 1]) for i in range(1, len(a) - 1, 2))
        if len(a) == 5 and a[0] == "join":
            return play(False, a[1], a[2], int(a[3]), a[4])
        if len(a) >= 3 and a[0] == "host":
            opt = dict(zip(a[3::2], a[4::2]))
            return play(True, None, a[1], 0, a[2], int(opt.get("--udp-port", 0)), opt.get("--public"),
                        opt.get("--code-file"))
        if len(a) == 3 and a[0] == "fp":
            return fingerprint(a[1], a[2])
    except (OSError, ValueError) as e:
        print("toy2:", e, file=sys.stderr)
        return 1
    print(__doc__, file=sys.stderr)
    return 77


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
