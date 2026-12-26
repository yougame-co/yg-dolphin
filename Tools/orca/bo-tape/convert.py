"""Convert one sanitized two-seat game to interleaved gfPadStatus pairs."""
import argparse
import json
from pathlib import Path


def pairs(rows):
    seats = {"A>B": {}, "B>A": {}}
    for row in rows:
        if row.get("type") not in ("G", "B") or row.get("direction") not in seats:
            continue
        seat = seats[row["direction"]]
        for msg in row["messages"]:
            if msg["type"] != 1:
                continue
            if msg["input_count"] != len(msg["inputs"]):
                raise ValueError("short input packet")
            for frame, value in enumerate(msg["inputs"], msg["start_frame"]):
                pad = bytes.fromhex(value)
                if len(pad) != 64 or frame < 0 or seat.setdefault(frame, pad) != pad:
                    raise ValueError(f"invalid or conflicting input at {frame}")
    a, b = seats.values()
    count = min(max(a, default=-1), max(b, default=-1)) + 1
    if count <= 300:
        raise ValueError("need more than 300 shared frames")
    for frame in range(count):
        if frame not in a or frame not in b:
            raise ValueError(f"missing input at {frame}")
        yield a[frame] + b[frame]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("packets", type=Path)
    parser.add_argument("tape", type=Path)
    args = parser.parse_args()
    with args.packets.open(encoding="utf8") as source:
        data = b"".join(pairs(map(json.loads, source)))
    with args.tape.open("xb") as target:
        target.write(data)
    print(f"{len(data) // 128} paired frames")
