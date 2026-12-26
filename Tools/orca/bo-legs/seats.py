"""Private room handoff and scripted CSS, derived from m2c_pair_s253.py."""
import datetime as dt
import json
import os
import shutil
import socket
import subprocess
import time


def frame(n, *buttons, x=128, y=128):
    return dict(main=[x, y], buttons=list(buttons), hold=n)


class Seat:
    def __init__(self, pair, label):
        self.pair = pair
        self.label = label
        self.orca = label == "A"
        self.port = pair.ports[label]
        self.user = pair.folder / label / "user"
        self.online = self.user / "Online"
        self.online.mkdir(parents=True)
        (self.user / "Config").mkdir()
        (self.user / "Logs").mkdir()
        # Only disposable credentials provisioned for this stand-in. Do not parse or log.
        shutil.copyfile(pair.login(label), self.online / "user.json")
        self.p = self.sock = None
        self.screen = -1
        self.last_pad = self.last_tick = -10
        self.handed = self.running = self.selected = self.taped = False
        self.offset = 0
        self.reader = None

    def launch(self):
        pair = self.pair
        kit = pair.args.kit
        ip = pair.args.server
        opts = ['DSP.Backend=No Audio Output', 'DSP.Muted=True', 'DSP.Volume=0',
                'Interface.UsePanicHandlers=False', 'Interface.ConfirmStop=False',
                'Analytics.Enabled=False', 'Analytics.PermissionAsked=True',
                'General.UseDiscordPresence=False', 'Display.Fullscreen=False',
                'Display.RenderToMain=False', 'NetPlay.UseUPNP=False', 'Core.SIDevice0=6',
                'Input.BackgroundInput=' + str(self.orca), 'Online.MatchmakingHost=' + ip,
                'Online.MatchmakingHost6=', 'Online.MatchmakingPort=43113',
                'Online.AccountsUrl=http://' + ip + ':8080', 'Online.UseDevServer=False',
                'Online.UPnP=False', 'Online.ForceNetplayPort=True',
                'Online.NetplayPort=' + str(self.port), 'Online.ForceLanIP=True',
                'Online.LanIP=' + pair.alias[self.label], 'Online.SaveReplays=False',
                'Online.InputDelay=2', 'Core.WiiSDCard=True', 'Core.WiiSDCardAllowWrites=False',
                'Core.WiiSDCardEnableFolderSync=False',
                'General.WiiSDCardPath=' + str(kit / 'sd.raw'),
                'Core.DefaultISO=' + str(pair.args.disc)]
        child = {k: os.environ[k] for k in ('SystemRoot', 'SystemDrive', 'APPDATA', 'LOCALAPPDATA',
                 'TEMP', 'TMP', 'PATH', 'USERPROFILE', 'ProgramData', 'ProgramFiles', 'WINDIR')
                 if k in os.environ}
        child['YOUGAME_TEST_LABEL'] = 'AGENT TEST BO ' + pair.folder.name + self.label
        exe = pair.args.engine if self.orca else kit / 'stock253' / 'Dolphin.exe'
        if self.orca:
            child.update(ORCA_BO_BACKEND='bo', ORCA_BO_MODE='1', YOUGAME_ORCA_MUTE='1',
                         YG_INPUT=str(kit / 'A-pad.txt'), YG_SCENES='1', YG_THROTTLE='1')
            opts += ['Core.CPUThread=True', 'Core.RushFramePresentation=True', 'Core.TimingVariance=8']
            args = [str(exe), '-p', 'win32', '-C', 'Graphics.Hacks.ImmediateXFBEnable=True']
        else:
            args = [str(exe), '-b', '-v', 'D3D11', '--harness-port', str(self.port + 100)]
        args += ['-u', str(self.user), '-C', 'SYSCONF.IPL.AR=True',
                 '-C', 'Logger.Options.WriteToFile=True', '-C', 'Logger.Options.Verbosity=4',
                 '-C', 'Logger.Logs.BRAWLBACK=True', '-C', 'Logger.Logs.ROLLBACK=True',
                 '-C', 'Logger.Logs.NETPLAY=True']
        for opt in opts:
            args += ['-C', 'Dolphin.' + opt]
        args += ['-e', str(kit / 'Project+ Netplay Launcher.dol')]
        self.p = subprocess.Popen(args, cwd=exe.parent, env=child, stdout=subprocess.DEVNULL,
                                  stderr=subprocess.DEVNULL, stdin=subprocess.DEVNULL)
        self.boot = time.monotonic()

    def handoff(self, host):
        if self.orca:
            req = dict(kind='create', public=False)
        else:
            try:
                code = json.loads((host.online / 'game-status.json').read_bytes()).get('room')
            except (OSError, ValueError):
                return
            if not code:
                return
            req = dict(kind='room', code=code)
        req.update(version=1, id='leg-' + self.pair.folder.name + self.label,
                   createdAt=dt.datetime.now(dt.timezone.utc).strftime('%Y-%m-%dT%H:%M:%S.000Z'))
        path = self.online / 'join-room.json'
        path.with_suffix('.tmp').write_text(json.dumps(req), encoding='utf8')
        path.with_suffix('.tmp').replace(path)
        self.handed = True

    def read_orca(self):
        log = self.user / 'Logs' / 'dolphin.log'
        if not log.exists():
            return
        with log.open('rb') as stream:
            stream.seek(self.offset)
            for line in stream:
                if not line.endswith(b'\n'):
                    break
                self.offset = stream.tell()
                if b'BO mode: selected bo session backend' in line:
                    self.selected = True
                if b'BO protocol start:' in line:
                    self.running = True
                if any(s in line for s in (b'BO rollback failed', b'BO protocol driver unavailable',
                                           b'BO protocol end current=')):
                    raise RuntimeError('orca-ended')

    def call(self, cmd, **kw):
        try:
            if self.sock is None:
                self.sock = socket.create_connection(('127.0.0.1', self.port + 100), .25)
                self.sock.settimeout(1)
                self.reader = self.sock.makefile('rb')
            self.sock.sendall(json.dumps(dict(id=1, cmd=cmd, **kw)).encode() + b'\n')
            return json.loads(self.reader.readline()).get('result') or {}
        except (OSError, ValueError):
            if self.sock:
                self.sock.close()
                if self.reader:
                    self.reader.close()
                self.sock = None
            return {}

    def tick(self, host):
        if self.p.poll() is not None:
            raise RuntimeError('seat-exited')
        if not self.handed and time.monotonic() - self.boot > 8:
            self.handoff(host)
        if self.orca:
            return self.read_orca()
        if self.running and time.monotonic() - self.last_tick < 1:
            return
        self.last_tick = time.monotonic()
        g = self.call('gprb_status')
        if g.get('desyncs_detected', 0) or g.get('phase') == 'error' or g.get('recovery_pending'):
            raise RuntimeError('stock-desync')
        if g.get('phase') == 'running':
            self.running = True
            self.last_running = time.monotonic()
        if self.running and (g.get('end_reason') or time.monotonic() - self.last_running > 5):
            raise RuntimeError('stock-ended')
        screen = self.call('rooms_status').get('screen')
        if screen is None:
            return
        if screen != self.screen:
            self.screen = int(screen)
        elif time.monotonic() - self.last_pad < 2 or self.call('pad_script_status', port=0).get('active', True):
            return
        rows = [frame(3,'A'),frame(57)]*80
        if screen in (2,3):
            rows = [frame(60),frame(30,y=255),frame(20),frame(3,'A'),frame(57)]
            rows += [frame(3,'START'),frame(87)]*60
        elif screen == 4:
            rows = [frame(3,'START'),frame(45),frame(3,'A'),frame(45)]*60
        elif screen == 5:
            # A's block-0 tape B (make_tapes.py), from about scMelee frame 300 as seat A's; again if it runs out.
            rows = (self.pair.tape['lead'] if not self.taped else []) + self.pair.tape['tape']
            self.taped = True
        elif screen == 1:
            rows = []
        if rows:
            self.call('pad_script',port=0,start='next',frames=rows)
        else:
            self.call('pad_clear',port=0)
        self.last_pad = time.monotonic()

    def close(self):
        if self.p and self.p.poll() is None:
            # Stop only this child. Harness sockets are for scripted input, never process control.
            try:
                self.p.terminate()
                self.p.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.p.kill()
                self.p.wait(timeout=5)
        if self.sock:
            self.sock.close()
            self.reader.close()
