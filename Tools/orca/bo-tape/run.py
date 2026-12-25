"""Run the same offline tape twice in separate engine processes, with drawing on/off on reruns."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile


def complete(report, frames, depth, hide):
    bursts = len(range(300, frames, 60))
    reruns = bursts * depth
    hidden = bursts * (depth - 1) if hide else 0
    expected = (f"BO tape frames {frames} depth {depth} rollbacks {bursts} reruns {reruns} "
                f"hidden {hidden} ms/rollback ")
    drawn_passes = re.search(r"Diag passes, re-runs shown to no one, drawn: (\d+);", report)
    hidden_passes = re.search(r"Diag passes, re-runs hidden \(RerunHide\): (\d+);", report)
    return (bursts > 0 and expected in report and "ms/rerun " in report
            and "Diag passes, first runs:" in report
            and int(drawn_passes[1] if drawn_passes else 0) == reruns - hidden
            and int(hidden_passes[1] if hidden_passes else 0) == hidden)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("engine", "setup", "tape", "disc", "card", "launcher", "output"):
        parser.add_argument(name, type=Path)
    parser.add_argument("--depth", type=int, choices=range(1, 8), default=3)
    args = parser.parse_args()
    exe = args.engine.resolve()
    if "LIVE" in exe.name.upper() or b"ORCA_BO_LIVE_TRANSPORT" in exe.read_bytes():
        parser.error("use the non-live harness engine")
    frames, tail = divmod(args.tape.stat().st_size, 128)
    if tail or frames <= 300 or frames > 2 * 60 * 60 * 60:
        parser.error("expected 301 to 432000 complete two-seat frames")
    args.output.mkdir(parents=True, exist_ok=False)
    menus = Path(__file__).resolve().parents[1] / "omc" / "menus.txt"
    for hide in ("0", "1"):
        with tempfile.TemporaryDirectory(dir=args.output.resolve()) as root:
            options = ["Dolphin.DSP.Backend=No Audio Output", "Dolphin.DSP.Muted=True",
                       "Dolphin.Interface.UsePanicHandlers=False", "Dolphin.Analytics.Enabled=False",
                       "Dolphin.General.UseDiscordPresence=False", "Dolphin.Core.EmulationSpeed=0",
                       "Dolphin.Core.WiiSDCard=True", "Dolphin.Core.WiiSDCardAllowWrites=False",
                       "Dolphin.Core.WiiSDCardEnableFolderSync=False", "SYSCONF.IPL.AR=True",
                       "Dolphin.General.WiiSDCardPath=" + str(args.card.resolve()),
                       "Dolphin.Core.DefaultISO=" + str(args.disc.resolve()),
                       "Logger.Options.WriteToFile=True", "Logger.Options.Verbosity=4",
                       "Logger.Logs.ROLLBACK=True"]
            cmd = [str(exe), "-p", "headless", "-v", "Null", "-u", root]
            for option in options:
                cmd += ["-C", option]
            cmd += ["-e", str(args.launcher.resolve())]
            child = {k: os.environ[k] for k in ("HOME", "PATH", "SystemRoot", "TMP", "TEMP",
                     "APPDATA", "LOCALAPPDATA", "USERPROFILE", "WINDIR") if k in os.environ}
            child.update(ORCA_BO_MODE="0", ORCA_SESSION="1", ORCA_PROFILE="PPLUS321",
                         OMC_REPLAY=str(args.setup.resolve()), YG_BO_TAPE=str(args.tape.resolve()),
                         YG_BENCH=str(args.depth), YG_SNAPTIME="1", YG_THROTTLE="0",
                         YG_RERUN_HIDE=hide, YG_INPUT=str(menus), YOUGAME_ORCA_MUTE="1",
                         YOUGAME_TEST_LABEL="AGENT TEST BO tape")
            try:
                proc = subprocess.run(cmd, cwd=exe.parent, env=child, timeout=300,
                                      stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                      stderr=subprocess.DEVNULL)
            finally:
                log = Path(root) / "Logs" / "dolphin.log"
                lines = log.read_text(errors="replace").splitlines() if log.exists() else []
                report = "\n".join(line for line in lines if re.search(
                    r"BO tape|Diag passes|Diag session port|omc: game frame", line))
                (args.output / f"hide-{hide}.txt").write_text(report)
                print(f"YG_RERUN_HIDE={hide}\n{report}", flush=True)
            if proc.returncode or not complete(report, frames, args.depth, hide == "1"):
                raise SystemExit(f"incomplete tape run (exit {proc.returncode})")


if __name__ == "__main__":
    main()
