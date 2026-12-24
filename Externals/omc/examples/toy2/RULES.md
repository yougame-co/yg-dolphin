# The toy game, `toy@0`: its rules

The C toy (`examples/toy.h`, `examples/toy.c`) was the only place these rules were written. This page
writes them down so a second build can be made from the page alone; `toy2.py` is made from it, not from
the C code. All integers are big-endian on the wire and in records unless a line says otherwise.

## Match

| What             | Value                                                                                                     |
| ---------------- | --------------------------------------------------------------------------------------------------------- |
| contract         | `omc-0`                                                                                                   |
| profile          | `toy@0`                                                                                                   |
| mode             | `1v1`, the only one                                                                                       |
| mode fingerprint | 32 zero bytes (the toy has no files)                                                                      |
| ports            | exactly two, 0 and 1, both played (port mask 3)                                                           |
| input            | 4 bytes a port, a frame: `x` (int8), `y` (int8), `buttons` (bit 0 = hit, bit 1 = jitter), one unused byte |
| first frame      | 120                                                                                                       |
| checkpoint       | every frame `f` with `f % 30 == 0`, the L1 of the state **after** running `f`                             |
| frame length     | 16683 µs (59.94 Hz)                                                                                       |
| record `HEAD`    | `contract=omc-0`, `profile=toy@0`, `mode=1v1`, `build=<name>`, `fingerprint=` 64 zeros                    |

## Setup record

8 bytes: `seed` u32, then `length` u32 (frames).

A setup is allowed when the mode is `1v1`, the record is exactly 8 bytes, both ports 0 and 1 play (no
other), and `length < 0x00100000` (its byte 4 is 0 and byte 5 at most 15).

At the barrier the host may fill in what only a loaded match has: for this game that is **byte 1 of the
seed** and nothing else. A completed record that is not 8 bytes, or differs from the first setup in any
byte other than byte 1, is refused.

## State

Nine 32-bit values: `rng` (u32), `frame` (u32), `end` (u32), `x[0] x[1] y[0] y[1] hp[0] hp[1]` (int32,
two's complement, wrapping).

**Start**, from the setup: `rng = seed`, `frame = 120`, `end = 120 + length`, `x = (0, 1000)`,
`y = (0, 0)`, `hp = (1000000, 1000000)`.

`end` is where a match made from the setup alone stops. It is not hashed. (A live match stops where the
players agreed, see "End".)

## Random numbers

`rand()`: `rng = rng * 1103515245 + 12345` (mod 2³²), return `rng >> 16`.

## One frame

With the frame's 8 input bytes (port 0's 4, then port 1's 4):

```
for p in 0, 1:               # port 0 completely first, then port 1
    x[p] += x_byte(p)        # as a signed 8-bit number
    y[p] += y_byte(p)        # signed
    if buttons(p) & 1:  hp[other p] -= rand() % 50
    if buttons(p) & 2:  x[p] ^= rand() & 15
frame += 1
```

So `rand()` is drawn in that order: port 0's hit, port 0's jitter, port 1's hit, port 1's jitter, each
only when its button is held.

## L1 (the state hash)

The 32 bytes `rng, frame, x[0], x[1], y[0], y[1], hp[0], hp[1]`, each as a big-endian u32 (the int32s
as their two's-complement bits), hashed with XXH3-64, seed 0. `end` is not in it.

The start L1 is the L1 of the state before the first frame, frame field 120.

## End

A record made from a setup alone runs frames `120 .. end-1`. In a live match (and the kit's `join`) the
match ends on the last checkpoint of the record being played, `omc_finish` with that frame and its L1 and
no ports.

## Proof rows (optional, `OMC_PROOF=1`)

One row a frame, after running it: column `hp`, 8 bytes, then `pos`, 16 bytes:
`hp[0] hp[1]` and `x[0] x[1] y[0] y[1]` as **little-endian** int32s (the C toy copies its memory, and every
machine it runs on is little-endian). Same names and widths in both builds, so `omc diff` compares them.

## Fingerprint (kit test C8)

The toy has no files of its own, so it borrows Brawl P+'s rules: the fingerprint of a folder is
`omc_fp_folder("toy@0", omc_bpp0_fp_rules, folder)`.

## Appendix: the test bot (not a game rule)

`toy make` makes its matches with two bots, so this is how a record of the same match comes out of
either build. Each bot keeps a u32 and the input it holds (all zero at first). Every frame:

```
r = r * 1664525 + 1013904223      (mod 2^32)
if r >> 29 != 0: keep holding the same input
else: x = ((r >> 8) & 7) - 3, y = ((r >> 12) & 7) - 3, buttons = (r >> 16) & 3, unused = 0
```

Port 0's bot starts at `seed * 3 + 1`, port 1's at `seed * 5 + 2` (mod 2³²). A made record has setup
`(seed, frames)`, the start L1, all inputs from frame 120, and every checkpoint.
