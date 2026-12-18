#!/usr/bin/env python3
"""Headless P+ integration tests with local game files and the Zelda/Sheik vs Fox vector."""

import argparse
import os
from pathlib import Path
import re
import struct
import subprocess
import sys

HERE = Path(__file__).resolve().parent


def chunk(path, tag):
    data = path.read_bytes()
    assert data[:4] == b"OMR0"
    offset = 4
    while offset < len(data):
        key, size = struct.unpack_from(">4sI", data, offset)
        offset += 8
        if key == tag:
            assert size and offset + size <= len(data)
            return data[offset:offset + size]
        offset += size
    raise AssertionError(f"{path} lacks {tag}")


def start(args, name, **settings):
    out = args.out / name
    user = out / "user"
    user.mkdir(parents=True)
    command = [args.binary, "-p", "headless", "-v", "Null", "-u", user]
    for option in ("Dolphin.DSP.Backend=No Audio Output", "Dolphin.Core.EmulationSpeed=0",
                   "Dolphin.Interface.UsePanicHandlers=False", "SYSCONF.IPL.AR=True",
                   "Dolphin.Core.WiiSDCard=True", "Dolphin.Core.WiiSDCardAllowWrites=False",
                   "Dolphin.Core.WiiSDCardEnableFolderSync=False", "Dolphin.Analytics.Enabled=False",
                   f"Dolphin.Core.DefaultISO={args.disc}", f"Dolphin.General.WiiSDCardPath={args.sd}",
                   "Logger.Options.WriteToFile=True", "Logger.Logs.ROLLBACK=True",
                   "Logger.Options.Verbosity=4"):
        command.extend(["-C", option])
    command.extend(["-e", args.launcher])
    local = dict(ORCA_SESSION="1", ORCA_PROFILE="PPLUS321", ORCA_NO_LOCAL_INPUT="1",
                 YG_INPUT=str(HERE.parent / "menus.txt"), YOUGAME_DATA=str(out),
                 HOME=str(user), USERPROFILE=str(user), APPDATA=str(user), LOCALAPPDATA=str(user),
                 TEMP=str(out), TMP=str(out), YG_VCLOCK="1", OMC_OUT=str(out / "out.omr"))
    if os.name == "nt":
        local.update(SystemRoot=r"C:\Windows", WINDIR=r"C:\Windows", PATH=r"C:\Windows\System32")
    local.update(settings)
    with (out / "console.log").open("wb") as console:
        return subprocess.Popen(command, cwd=args.binary.parent, env=local,
                                stdout=console, stderr=subprocess.STDOUT)


def log(args, name):
    return (args.out / name / "user/Logs/dolphin.log").read_text(errors="replace")


def stop(process):
    if process.poll() is None:
        process.terminate()
    process.wait()


def transformation(args):
    # First fighter instance change at game frame 343. The previous boundary was settled.
    for mode in ("0", "1"):
        process = start(args, "form" + mode, OMC_REPLAY=str(args.zelda), OMC_PROOF="1",
                        YG_REGION_MODE=mode, YG_BENCH="2", YG_BENCH_AT="1050")
        try:
            assert process.wait(timeout=750) == 0
        finally:
            stop(process)
    text = log(args, "form1")
    assert text.count("waiting for I/O at game frame 343") == 2
    assert "forced rollback at 1050 to 1048 pc 800171b4" in text
    assert "Region probe: 1 loads" in text
    for tag in (b"PROF", b"HASH"):
        assert chunk(args.out / "form0/out.omr", tag) == chunk(args.out / "form1/out.omr", tag)
    assert chunk(args.out / "form1/out.omr", b"HASH") == chunk(args.zelda, b"HASH")
    print("Zelda transformed on both passes at frame 343. Whole and Region agree.")


def recovery(args, record, fault, count, delay=3):
    prefix = fault if delay == 3 else fault + "-refresh"
    expected = chunk(record, b"HASH")
    assert len(expected) == count * 12
    relay = subprocess.Popen([sys.executable, "-B", HERE / "vclock_relay.py",
                              "--delay", str(delay), "--timeout", "120"],
                             stdout=subprocess.PIPE, text=True)
    clients = []
    try:
        port = relay.stdout.readline().strip()
        assert port.isdigit()
        for seat, role in enumerate(("HOST", "JOIN")):
            clients.append(start(args, prefix + str(seat), **{"OMC_" + role: "virtual"},
                                 OMC_PORT=str(seat), OMC_RECORD=str(record), YG_VCLOCK_PORT=port,
                                 YG_REGION_MODE=str(1 - seat), YG_SNAPTIME="1",
                                 YG_TEST_REGION_FAIL=fault if not seat else ""))
        for process in clients:
            assert process.wait(timeout=900) == 0
        assert relay.wait(timeout=15) == 0
    finally:
        for process in [*clients, relay]:
            stop(process)

    host = log(args, prefix + "0")
    assert "Using region snapshots" in host
    assert host.count("switching to Whole") == 1
    points = re.findall(r"recovery frame (\d+), (\d+) RAM bytes", host)
    assert points, "missing recovery diagnostics"
    if delay == 1 or fault == "timeout":
        assert len(points) >= 2 and 0 < int(points[-1][1]) < int(points[0][1]), points
    assert re.search(rf"rebuilding from {points[-1][0]}\b", host)
    if fault == "timeout":
        assert "waiting for I/O at game frame 343" in host
        assert "a load did not finish in 600 retraces" in host
        assert "switching to Whole after I/O timeout at 344" in host
    elif fault == "device":
        assert "device save failed at recovery frame 360" in host
        assert [int(frame) for frame, _ in points] == [120, 240]
        assert "after save failure at 365, rebuilding from 240" in host
    elif fault == "reprotect":
        assert "COW re-protection failed, dropping all snapshots" in host
        assert "after save failure" in host
    elif fault == "remap":
        assert "same-layout DBAT remap, 2 write faults" in host
        assert int(points[-1][0]) >= 360 and "after load failure" in host
    else:
        assert f"after {fault} failure" in host
    assert host.count("Region sound:") == host.count("Region audio:") == 1
    assert "Using whole snapshots" in log(args, prefix + "1")
    for seat in ("0", "1"):
        name = prefix + seat
        assert f"virtual result: {count} equal" in log(args, name)
        assert chunk(args.out / name / "out.omr", b"HASH") == expected
    print(f"{fault} recovered from frame {points[-1][0]}. "
          f"Both seats matched all {count} checkpoints.", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("binary", "launcher", "disc", "sd", "zelda", "ff", "out"):
        parser.add_argument("--" + name, required=True, type=lambda path: Path(path).resolve())
    parser.add_argument("--case", choices=("form", "save", "load", "timeout", "remap",
                                           "reprotect", "device"))
    args = parser.parse_args()
    if args.case in (None, "form"):
        transformation(args)
    for fault in ("save", "load"):
        if args.case in (None, fault):
            recovery(args, args.ff, fault, 248)
            # At delay 3 the fault may precede the first confirmed refresh. Also force it
            # after a refresh while keeping enough prediction to exercise the load failure.
            recovery(args, args.ff, fault, 248, delay=1)
    if args.case in (None, "timeout"):
        recovery(args, args.zelda, "timeout", 113)
    for fault in ("remap", "reprotect", "device"):
        if args.case in (None, fault):
            recovery(args, args.ff, fault, 248, delay=1)


if __name__ == "__main__":
    main()
