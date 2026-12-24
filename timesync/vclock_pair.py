"""Windows runner for the uncapped virtual-clock correctness pair (Tools/orca/omc/vclock), for time sync v2.

Same children as run_pair.py through adapter.sh (host/join "virtual", the recorded tape, Null video,
headless), launched directly with an explicit, isolated environment. Loopback relay only.

  python timesync/vclock_pair.py <Binaries dir> <new out dir> --seed N [--v2 0|1] [--delay 4 --jitter 1]
"""
import argparse, json, os, re, struct, subprocess as sp, sys, time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BASE = Path('C:/src/agent-omc-orca/reverbhle/build-reverb')
TAPE = BASE / 'eq/w00ff_eq0/result.omr'
SD = BASE / 'verify-79bf0ce742/fixtures'
DISC = Path('C:/src/agent-discs/brawl-rev2.wbfs')
MENUS = ROOT / 'Tools/orca/omc/menus.txt'
RELAY = ROOT / 'Tools/orca/omc/vclock/vclock_relay.py'
# Lines that describe pacing and its outcome; the V2-off proof compares these byte for byte.
PACING = re.compile(r'omc: (time sync|phase|catch-up|arrival slack|time sync v2|virtual result|checkpoints|'
                    r'replay vs record|rollbacks)')


def chunk(path, tag):
    b = path.read_bytes()
    i = 4
    while i < len(b):
        k, n = struct.unpack_from('>4sI', b, i)
        if k == tag:
            return b[i + 8:i + 8 + n]
        i += 8 + n
    raise ValueError(tag)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('bin', type=Path)
    ap.add_argument('out', type=Path)
    ap.add_argument('--seed', type=int, required=True)
    ap.add_argument('--v2', choices=('0', '1'))
    ap.add_argument('--delay', type=int, default=4)
    ap.add_argument('--jitter', type=int, default=1)
    ap.add_argument('--input-delay', default='2')
    ap.add_argument('--timeout', type=int, default=900)
    a = ap.parse_args()
    a.out, a.bin = a.out.resolve(), a.bin.resolve()
    a.out.mkdir(parents=True)
    relay = sp.Popen([sys.executable, '-B', str(RELAY), '--delay', str(a.delay), '--jitter', str(a.jitter),
                      '--seed', str(a.seed), '--timeout', '300'], stdout=sp.PIPE, stderr=open(a.out / 'relay.txt', 'w'),
                     text=True)
    kids = []
    start = time.monotonic()
    try:
        port = relay.stdout.readline().strip()
        assert port.isdigit(), 'relay failed to start'
        for i, role in enumerate(('OMC_HOST', 'OMC_JOIN')):
            d = a.out / str(i)
            d.mkdir()
            cfg = ['Dolphin.DSP.Backend=No Audio Output', 'Dolphin.Interface.UsePanicHandlers=False',
                   'Dolphin.Display.Fullscreen=False', 'SYSCONF.IPL.AR=True', 'Logger.Options.WriteToFile=True',
                   'Logger.Options.Verbosity=4', 'Logger.Logs.ROLLBACK=True', 'Dolphin.Core.WiiSDCard=True',
                   'Dolphin.Core.WiiSDCardAllowWrites=False', 'Dolphin.Core.WiiSDCardEnableFolderSync=False',
                   f'Dolphin.General.WiiSDCardPath={SD}/sd.raw', f'Dolphin.Core.DefaultISO={DISC}']
            cmd = [str(a.bin / 'DolphinNoGUI.exe'), '-p', 'headless', '-v', 'Null', '-u', str(d / 'user')]
            for c in cfg:
                cmd += ['-C', c]
            cmd += ['-e', str(SD / 'Project+ Netplay Launcher.dol')]
            env = dict(SystemRoot=r'C:\Windows', TEMP=str(d), TMP=str(d), USERPROFILE=str(d), APPDATA=str(d),
                       LOCALAPPDATA=str(d), OMC_OUT=str(d / 'result.omr'), ORCA_SESSION='1',
                       ORCA_PROFILE='PPLUS321', YG_INPUT=str(MENUS), YG_VCLOCK='1', YG_VCLOCK_PORT=port,
                       OMC_RECORD=str(TAPE), OMC_PORT=str(i), OMC_DELAY=a.input_delay)
            env[role] = 'virtual'
            if a.v2 is not None:
                env['ORCA_TIMESYNC_V2'] = a.v2
            kids.append(sp.Popen(cmd, cwd=str(a.bin), env=env, stdout=sp.DEVNULL, stderr=sp.DEVNULL,
                                 creationflags=sp.CREATE_NO_WINDOW))
        for p in kids + [relay]:
            p.wait(timeout=max(1, start + a.timeout - time.monotonic()))
    finally:
        for p in kids + [relay]:
            if p.poll() is None:
                p.kill()
                p.wait()
    info = dict(seed=a.seed, v2=a.v2, bin=str(a.bin), delay=a.delay, jitter=a.jitter, input_delay=a.input_delay,
                seconds=round(time.monotonic() - start, 1), codes=[p.returncode for p in kids], seats=[])
    tape_hash = chunk(TAPE, b'HASH')
    for i in range(2):
        d = a.out / str(i)
        log = (d / 'user/Logs/dolphin.log')
        text = log.read_text(errors='ignore') if log.exists() else ''
        lines = [re.sub(r'^\S+\s+', '', l, count=1) for l in text.splitlines() if PACING.search(l)]
        lines = [re.sub(r'^.*?(omc: )', r'\1', l) for l in lines]
        (d / 'pacing.txt').write_text('\n'.join(lines) + '\n')
        res = re.findall(r'omc: virtual result: (\d+) equal through frame (\d+)', text)
        omr = d / 'result.omr'
        info['seats'].append(dict(result=res[-1] if res else None,
                                  incomplete='incomplete virtual result' in text,
                                  hash_equal=omr.exists() and chunk(omr, b'HASH') == tape_hash))
    (a.out / 'run.json').write_text(json.dumps(info, indent=2))
    print(json.dumps(info))


if __name__ == '__main__':
    main()
