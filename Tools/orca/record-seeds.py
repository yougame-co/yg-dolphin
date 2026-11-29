#!/usr/bin/env python3
# Records the lists Orca ships for a player who has none yet (ORCA.md "Match start" and "Shaders"):
# Data/Sys/Orca/<profile>.jitwarm (the JIT warm-up) and Data/Sys/Orca/<profile>.uidcache (the
# pipelines compiled before the first frame). Each list comes from Orca playing a scripted match
# (Tools/orca/inputs) on a fresh user folder with the shipped lists turned off, so it holds what that
# match needs and nothing from an earlier run.
#
#   python3 Tools/orca/record-seeds.py --engine <Orca or DolphinNoGUI> --disc <Brawl rev 2>
#       [--launcher <Project+ Netplay Launcher.dol, sd.raw beside it>] [--backend D3D11]
#       [--platform win32] [--games RSBE01,PPLUS32,PPLUS321] [--lists jitwarm,uidcache]
#       [--out Data/Sys/Orca] [--merge]
#
# The pipeline list needs a real video backend (Null compiles no pipelines, so it records none): D3D11
# or Vulkan on Windows, Metal or Vulkan on macOS. The JIT list is recorded with Null, as before. A
# pipeline list from one backend serves every backend: its records are GX state, not host shaders.
#
# Run it for an Orca release when the games' patches, the scene detection, how the JIT splits blocks,
# the pipeline UID format (GX_PIPELINE_UID_VERSION) or the shader generators changed. A game whose
# record failed keeps its old list; the run exits non-zero.
#
# --merge adds a new pipeline recording to the list already in --out instead of replacing it, when
# both have the same UID version: one scripted match covers fewer stages and characters than several
# recorded blocks, so a re-record would otherwise drop pipelines the old list had. A UID version
# change starts the list over.
import argparse
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PUID_MAGIC = 0x44495550
PUID_RECORD = 636  # sizeof(SerializedGXPipelineUid) at GX_PIPELINE_UID_VERSION 9

# What each game plays. The JIT list covers the match start, so it stops soon after the stage shows;
# the pipeline list plays the whole match and its results screen.
GAMES = {
    "RSBE01": {"input": "bf-two-new.txt", "jitwarm_frames": 11500, "uidcache_frames": 11500},
    "PPLUS32": {"input": "pplus-1v1.txt", "jitwarm_frames": 1150, "uidcache_frames": 20000},
    "PPLUS321": {"input": "pplus-1v1.txt", "jitwarm_frames": 1150, "uidcache_frames": 20000},
}


def uid_version():
    text = (ROOT / "Source/Core/VideoCommon/GXPipelineTypes.h").read_text()
    m = re.search(r"GX_PIPELINE_UID_VERSION\s*=\s*(\d+)", text)
    if not m:
        sys.exit("GX_PIPELINE_UID_VERSION not found in GXPipelineTypes.h")
    return int(m.group(1))


def check_uidcache(path, version):
    data = path.read_bytes()
    if len(data) <= 8:
        return f"{path.name}: no pipelines"
    magic, ver = struct.unpack("<II", data[:8])
    if magic != PUID_MAGIC or ver != version:
        return f"{path.name}: header {magic:#x} version {ver}, expected PUID version {version}"
    if (len(data) - 8) % PUID_RECORD:
        return f"{path.name}: {len(data) - 8} bytes of records is not a whole number of {PUID_RECORD}"
    return None


def merge_uidcache(old, new, dest, version):
    """Writes to dest the old list's records then the new ones it lacks; returns (old, added)."""
    def records(data):
        body = data[8:]
        return [body[i:i + PUID_RECORD] for i in range(0, len(body), PUID_RECORD)]
    old_data, new_data = old.read_bytes(), new.read_bytes()
    kept = records(old_data)
    seen = set(kept)
    added = [r for r in records(new_data) if r not in seen and not seen.add(r)]
    dest.write_bytes(new_data[:8] + b"".join(kept + added))
    return len(kept), len(added)


def record(args, game, kind, version):
    spec = GAMES[game]
    launcher = game != "RSBE01"
    if launcher and not args.launcher:
        return None, f"{game}: needs --launcher"
    frames = spec[f"{kind}_frames"]
    backend = "Null" if kind == "jitwarm" else args.backend
    user = Path(tempfile.mkdtemp(prefix=f"orca-seed-{game}-{kind}-"))
    env = dict(os.environ, ORCA_SESSION="1", YG_SCENES="1", YG_EXIT_AFTER=str(frames),
               ORCA_JITWARM_SEED="0", ORCA_SHADER_SEED="0", ORCA_NO_LOCAL_INPUT="1",
               YG_INPUT=str(ROOT / "Tools/orca/inputs" / spec["input"]))
    if launcher:
        env["ORCA_PROFILE"] = game
    else:
        env.pop("ORCA_PROFILE", None)
    env.pop("ORCA_MOD_DIR", None)
    platform = "headless" if backend == "Null" else args.platform
    cmd = [str(args.engine.resolve()), "-p", platform, "-u", str(user), "-v", backend,
           "-C", "Dolphin.DSP.Backend=No Audio Output", "-C", "Logger.Logs.ROLLBACK=True",
           "-C", "Logger.Options.Verbosity=2"]
    if launcher:
        cmd += ["-C", f"Dolphin.Core.DefaultISO={args.disc.resolve()}", "-e", str(args.launcher.resolve())]
    else:
        cmd += ["-e", str(args.disc.resolve())]
    log = args.logs / f"{game}-{kind}.log"
    with log.open("w") as output:
        try:
            result = subprocess.run(cmd, env=env, stdout=output, stderr=subprocess.STDOUT,
                                    timeout=frames / 60 * 4 + 300)
        except subprocess.TimeoutExpired:
            return None, f"{game} {kind}: timed out, see {log}"
    if result.returncode != 0:
        return None, f"{game} {kind}: exit {result.returncode}, see {log}"
    if f"Harness done at frame {frames}" not in log.read_text(errors="replace"):
        return None, f"{game} {kind}: did not reach frame {frames}, see {log}"
    cache = user / "Cache"
    if kind == "jitwarm":
        found = [cache / f"{game}.jitwarm"]
    else:
        found = [p for p in cache.glob("*.uidcache") if not p.name.endswith(".efbcopy.uidcache")]
    found = [p for p in found if p.is_file()]
    if len(found) != 1:
        return None, f"{game} {kind}: expected one list in {cache}, found {[p.name for p in found]}"
    if kind == "uidcache":
        problem = check_uidcache(found[0], version)
        if problem:
            return None, f"{game} {kind}: {problem}"
    return (found[0], user), None


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--engine", type=Path, required=True)
    ap.add_argument("--disc", type=Path, required=True)
    ap.add_argument("--launcher", type=Path)
    ap.add_argument("--backend", default="D3D11" if sys.platform == "win32" else "Vulkan")
    # A real backend needs a window on Windows (DolphinNoGUI's win32 platform); headless elsewhere.
    ap.add_argument("--platform", default="win32" if sys.platform == "win32" else "headless")
    ap.add_argument("--games", default="RSBE01,PPLUS32,PPLUS321")
    ap.add_argument("--lists", default="jitwarm,uidcache")
    ap.add_argument("--out", type=Path, default=ROOT / "Data/Sys/Orca")
    ap.add_argument("--merge", action="store_true",
                    help="add new pipelines to the list in --out instead of replacing it")
    ap.add_argument("--logs", type=Path, default=Path(tempfile.gettempdir()) / "orca-seed-logs")
    args = ap.parse_args()
    if args.backend == "Null" and "uidcache" in args.lists:
        sys.exit("--backend Null records no pipelines; use D3D11, Vulkan or Metal")
    args.logs.mkdir(parents=True, exist_ok=True)
    version = uid_version()
    failed = []
    for game in [g for g in args.games.split(",") if g]:
        if game not in GAMES:
            sys.exit(f"unknown game {game}; known: {', '.join(GAMES)}")
        for kind in [k for k in args.lists.split(",") if k]:
            if kind not in ("jitwarm", "uidcache"):
                sys.exit(f"unknown list {kind}")
            got, problem = record(args, game, kind, version)
            if problem:
                print(f"FAILED {problem}")
                failed.append(problem)
                continue
            src, user = got
            dest = args.out / f"{game}.{kind}"
            note = ""
            if (kind == "uidcache" and args.merge and dest.exists()
                    and not check_uidcache(dest, version)):
                kept, added = merge_uidcache(dest, src, dest, version)
                note = f", merged: {kept} kept, {added} added"
            else:
                shutil.copyfile(src, dest)
            size = dest.stat().st_size
            print(f"{dest}: {size} bytes" +
                  (f" ({(size - 8) // PUID_RECORD} pipelines{note})" if kind == "uidcache" else ""))
            shutil.rmtree(user, ignore_errors=True)
    if failed:
        sys.exit(f"{len(failed)} list(s) not recorded; logs in {args.logs}")


if __name__ == "__main__":
    main()
