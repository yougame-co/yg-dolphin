#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""One-off cross-check. Pass the directory containing the reference analyze.py."""
import argparse
import json
from pathlib import Path
import sys


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reference", type=Path)
    args = parser.parse_args()
    sys.path.insert(0, str(args.reference))
    import analyze

    repo = Path(__file__).resolve().parents[3]
    fixture = repo / "Source/UnitTests/Core/Orca/Rollback/gp-v29-f1159.memory"
    source = repo / "Externals/BrawlOnlineCore/dolphin-side/Data/Sys/Rollback/gp-v29.json"
    guest = analyze.Guest(bytearray(analyze.MEM1), bytearray(analyze.MEM2))
    for line in fixture.read_text().splitlines():
        if not line or line.startswith("#"):
            continue
        address, words = line.split(" ", 1)
        data = bytes.fromhex(words)
        bank, offset = guest.ptr(int(address, 16), len(data))
        bank[offset:offset + len(data)] = data
    runs, excludes, _, _ = analyze.resolve(guest, json.loads(source.read_bytes()))
    actual = [f"run {a:08x} {n:x} {label}" for a, n, label in runs]
    actual.extend(f"exclude {a:08x} {n:x}" for a, n in excludes)
    if actual != fixture.with_suffix(".runs").read_text().splitlines()[1:]:
        sys.exit("Reference output differs from the golden vector")
    print(len(runs), "runs,", sum(n for _, n, _ in runs), "bytes,", len(excludes), "excludes")


if __name__ == "__main__":
    main()
