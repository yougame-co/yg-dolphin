#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Convert a Brawl Online gp-vN.json using the structure layout from GameplayRollback.cpp.

Run from the repository root with no arguments for the pinned set, or pass input and output paths.
"""
import argparse
import hashlib
import json
from pathlib import Path


def ranges(entries):
    result = []
    for address, size, *label in entries:
        fields = [hex(int(x, 0) if isinstance(x, str) else x) for x in (address, size)]
        result.append(fields + label)
    return result


def convert(spec, layout):
    name = spec["name"]
    unknown = spec.keys() - {"name", "notes", "heaps", "remove_heaps", "rel_data",
                             "sound_heaps", "sound_group_table", "add", "remove", "exclude"}
    if unknown:
        raise ValueError(f"unhandled region keys: {sorted(unknown)}")
    include = []
    if spec.get("heaps") or spec.get("remove_heaps"):
        include.append({"table": {**layout["table"], "names": spec.get("heaps", []),
                                   "removeNames": spec.get("remove_heaps", [])}})
    if spec.get("rel_data"):
        include.append({"modules": layout["rel_data"]})
    for key in ("sound_heaps", "sound_group_table"):
        if spec.get(key):
            include.extend({"pointer": p} for p in layout[key])
    include.extend({"range": r} for r in ranges(spec.get("add", [])))
    return {
        "format": 1, "id": f"brawl-{name}", "game": layout["game"], "boundary": layout["boundary"],
        "audio": layout["audio"],
        "from": f"Brawl Online {name} (GPL-2.0-or-later), converted by Tools/orca/rollback/from-bo-set.py",
        "resolveAt": "start-barrier", "include": include,
        "remove": ranges(spec.get("remove", [])), "exclude": ranges(spec.get("exclude", [])),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", nargs="?", type=Path, default=Path(
        "Externals/BrawlOnlineCore/dolphin-side/Data/Sys/Rollback/gp-v29.json"))
    parser.add_argument("output", nargs="?", type=Path)
    parser.add_argument("--pplus", action="store_true", help="include Project+ gameplay globals")
    args = parser.parse_args()
    layout = Path(__file__).with_name("brawl-layout.json")
    doc = convert(json.loads(args.source.read_bytes()), json.loads(layout.read_bytes()))
    # Keep the provenance of a known resolution only when its entire labeled body matches.
    fixture = Path("Source/UnitTests/Core/Orca/Rollback") / f"{args.source.stem}-f1159.runs"
    if fixture.is_file() and args.source.stem == doc["id"].removeprefix("brawl-"):
        header, body = fixture.read_text(encoding="utf-8").split("\n", 1)
        doc["reference"] = {"header": header, "sha1": hashlib.sha1(body.encode()).hexdigest().upper()}
    if args.pplus:
        doc["id"] += "-pplus"
        doc.pop("reference", None)
        doc["include"].append({"range": ["0x8059c66c", "0x4", "gfTask::updateId counter (.sdata)"]})
    suffix = "-pplus" if args.pplus else ""
    output = args.output or Path("Data/Sys/Orca/Rollback") / f"brawl-{args.source.stem}{suffix}.json"
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_bytes((json.dumps(doc, indent=2, ensure_ascii=False) + "\n").encode())


if __name__ == "__main__":
    main()
