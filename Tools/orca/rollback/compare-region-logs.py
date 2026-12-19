#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Compare two first-pass YG_REGION_HASHLOGs. Fail on any mismatch or missing frame."""

import argparse
from itertools import zip_longest
from pathlib import Path


def read(path):
    with path.open(encoding="utf-8") as source:
        labels = []
        previous = None
        for line in source:
            if line.startswith("# ") and previous is None:
                labels.append(line[2:].rstrip())
                continue
            frame, sp, l1, full, live, *spans = line.split()
            frame = int(frame)
            if not labels or len(spans) != len(labels) or (
                    previous is not None and frame != previous + 1):
                raise ValueError(f"{path}: invalid row or missing frames at {frame}")
            previous = frame
            yield frame, labels, (l1, full, live), [s.split("/") for s in spans]
        if previous is None:
            raise ValueError(f"{path}: no frames")


def compare(a, b):
    different = [0, 0, 0]
    first = [None, None, None]
    names = ["OMC L1", "full set", "live set"]
    for count, (left, right) in enumerate(zip_longest(read(a), read(b)), 1):
        if left is None or right is None or left[:2] != right[:2]:
            raise ValueError(f"incompatible ranges or frame numbers at row {count}")
        frame, labels, hashes, components = left
        for i, (x, y) in enumerate(zip(hashes, right[2])):
            if x == y:
                continue
            different[i] += 1
            if first[i] is None:
                first[i] = str(frame)
                if i:
                    index = 0 if i == 1 else -1
                    label = next(label for label, u, v in zip(labels, components, right[3])
                                 if u[index] != v[index])
                    first[i] += " " + label
    for name, n, where in zip(names, different, first):
        print(f"{name}: {count - n}/{count} match" + (f", first difference {where}" if n else ""))
    return any(different)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", type=Path)
    parser.add_argument("rollback", type=Path)
    args = parser.parse_args()
    raise SystemExit(compare(args.baseline, args.rollback))
