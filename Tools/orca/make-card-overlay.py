#!/usr/bin/env python3
# Copyright 2026 YouGame
# SPDX-License-Identifier: GPL-2.0-or-later
"""Writes the sectors that turn one SD card image into another (Core/Orca/CardOverlay.h).

    make-card-overlay.py <base sd.raw> <new sd.raw> <out>

Both images must be the same size. The file, little endian: "ORCACARD", u32 1, u32 sector count,
u64 image size; then per sector, in order: u32 sector number, u32 CRC-32 of the base's sector,
512 bytes of the new one.
"""
import struct
import sys
import zlib

SECTOR = 512
CHUNK = 1 << 20


def main() -> int:
    base_path, new_path, out_path = sys.argv[1:4]
    sectors = []
    size = 0
    with open(base_path, "rb") as base, open(new_path, "rb") as new:
        while True:
            a, b = base.read(CHUNK), new.read(CHUNK)
            if len(a) != len(b):
                sys.exit("the images are not the same size")
            if not a:
                break
            if a != b:
                for i in range(0, len(a), SECTOR):
                    if a[i : i + SECTOR] != b[i : i + SECTOR]:
                        sectors.append(((size + i) // SECTOR, zlib.crc32(a[i : i + SECTOR]), b[i : i + SECTOR]))
            size += len(a)
    if size % SECTOR:
        sys.exit("the images are not whole sectors")
    with open(out_path, "wb") as out:
        out.write(struct.pack("<8sIIQ", b"ORCACARD", 1, len(sectors), size))
        for number, crc, data in sectors:
            out.write(struct.pack("<II", number, crc) + data)
    print(f"{len(sectors)} sectors, {size} bytes of card")
    return 0


if __name__ == "__main__":
    sys.exit(main())
