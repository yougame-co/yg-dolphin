"""Windows desktop integration check. Use a fresh unpacked, trusted Dolphin kit build.
python windows_embed.py path/to/Dolphin.exe path/to/owned/disc [--no-broker] [--composited]
No account, network service or global input. Use a dedicated test desktop.
"""
# SPDX-License-Identifier: MIT OR Apache-2.0
import argparse
from contextlib import ExitStack
import ctypes as c
from ctypes import wintypes as w
import json
import os
from pathlib import Path
import queue
import struct
import subprocess
import tempfile
import threading
import time
import uuid

user = c.WinDLL("user32", use_last_error=True)
gdi = c.WinDLL("gdi32")
for fn in [user.CreateWindowExW, user.GetParent, user.GetDC, gdi.CreateCompatibleDC,
           gdi.CreateCompatibleBitmap, gdi.SelectObject, user.SetParent]:
    fn.restype = w.HANDLE
gdi.CreateCompatibleDC.argtypes = [w.HDC]
gdi.CreateCompatibleBitmap.argtypes = [w.HDC, c.c_int, c.c_int]
gdi.SelectObject.argtypes = [w.HDC, w.HANDLE]
gdi.DeleteObject.argtypes = [w.HANDLE]
gdi.DeleteDC.argtypes = [w.HDC]
gdi.GetDIBits.argtypes = [w.HDC, w.HANDLE, w.UINT, w.UINT, c.c_void_p, c.c_void_p, w.UINT]
user.PrintWindow.argtypes = [w.HWND, w.HDC, w.UINT]
user.ReleaseDC.argtypes = [w.HWND, w.HDC]


def windows(pid, parent=None):
    found = []

    @c.WINFUNCTYPE(w.BOOL, w.HWND, w.LPARAM)
    def visit(hwnd, unused):
        owner = w.DWORD()
        user.GetWindowThreadProcessId(hwnd, c.byref(owner))
        if owner.value == pid and user.IsWindowVisible(hwnd):
            name, title = c.create_unicode_buffer(128), c.create_unicode_buffer(128)
            user.GetClassNameW(hwnd, name, len(name))
            user.GetWindowTextW(hwnd, title, len(title))
            rect = w.RECT()
            user.GetWindowRect(hwnd, c.byref(rect))
            found.append((hwnd, name.value, title.value, rect.left, rect.top,
                          rect.right - rect.left, rect.bottom - rect.top))
        return True

    if parent:
        user.EnumChildWindows(parent, visit, 0)
    else:
        user.EnumWindows(visit, 0)
    return found


def pixels(hwnd, width, height, output):
    # PW_RENDERFULLCONTENT includes composited children. Only the game's own window.
    dc = user.GetDC(hwnd)
    mem = gdi.CreateCompatibleDC(dc)
    bitmap = gdi.CreateCompatibleBitmap(dc, width, height)
    old = gdi.SelectObject(mem, bitmap)
    try:
        if not user.PrintWindow(hwnd, mem, 3):
            raise RuntimeError("PrintWindow failed")
        header = (w.DWORD * 10)(40, width, height, 0x200001)
        buf = c.create_string_buffer(4 * width * height)
        gdi.SelectObject(mem, old)
        if gdi.GetDIBits(mem, bitmap, 0, height, buf, header, 0) != height:
            raise RuntimeError("GetDIBits failed")
        output.write_bytes(struct.pack("<2sIII", b"BM", 54 + len(buf), 0, 54) + bytes(header) + buf.raw)
        data = buf.raw
        colors = [data[i:i+3] for y in range(height//5, 4*height//5, 7)
                  for x in range(width//5, 4*width//5, 7) for i in [4*(y*width+x)]]
        bright = sum(max(rgb) > 40 for rgb in colors)
        print("game pixels", bright, "of", len(colors), "colors", len(set(colors)), flush=True)
        return bright > len(colors) // 10 and len(set(colors)) > 64
    finally:
        gdi.SelectObject(mem, old)
        gdi.DeleteObject(bitmap)
        gdi.DeleteDC(mem)
        user.ReleaseDC(hwnd, dc)


def displayed_colors(parent, renderer, origin):
    # PrintWindow sees no bitmap on a DirectComposition parent. Count colors
    # only at points belonging to our renderer, with a solid test window behind
    # it so a transparent player cannot pass by showing the background.
    user.WindowFromPoint.argtypes = [w.POINT]
    user.WindowFromPoint.restype = w.HWND
    user.GetAncestor.argtypes = [w.HWND, w.UINT]
    user.GetAncestor.restype = w.HWND
    gdi.GetPixel.argtypes = [w.HDC, w.INT, w.INT]
    dc = user.GetDC(None)
    colors = []
    try:
        for y in range(125, 375, 25):
            for x in range(200, 620, 18):
                point = w.POINT(origin.x + x, origin.y + y)
                hit = user.WindowFromPoint(point)
                if hit == renderer and user.GetAncestor(hit, 2) == parent:
                    color = gdi.GetPixel(dc, point.x, point.y)
                    if color != -1:
                        colors.append(color)
    finally:
        user.ReleaseDC(None, dc)
    print("visible game samples", len(colors), "colors", len(set(colors)), flush=True)
    return len(colors) >= 180 and len(set(colors)) > 64


def check_focus(parent, game, renderer, samples, send, pump):
    # Deliver keys only to the test game's Qt window. No global key injection.
    user.GetFocus.restype = w.HWND
    for action, focused, pressed in [("blur", 0, 0), ("focus", 1, 0), ("down", 1, 1),
                                     ("hide", 0, 0), ("show", 1, 0), ("down", 1, 1),
                                     ("up", 1, 0), ("down", 1, 1), ("blur", 0, 0),
                                     ("focus", 1, 0), ("hold-up", 1, 0), ("hold-both", 1, 0),
                                     ("only-right", 1, 0), ("neutral", 1, 0),
                                     ("child-down", 1, 1), ("child-up", 1, 0), ("blur", 0, 0)]:
        while not samples.empty():
            samples.get()
        # WM_KEYDOWN/UP, one repeat, extended flag on the arrows.
        keys = {"down": (0x58, 0x2d, False), "up": (0x58, 0x2d, True),
                "child-down": (0x58, 0x2d, False), "child-up": (0x58, 0x2d, True),
                "hold-up": (0x26, 0x148, False), "hold-both": (0x27, 0x14d, False),
                "only-right": (0x26, 0x148, True), "neutral": (0x27, 0x14d, True)}
        if action in keys:
            vk, scan, released = keys[action]
            flags = (scan << 16) | 1 | (0xc0000000 if released else 0)
            target = renderer if action.startswith("child-") else game
            if action == "child-down":
                user.SetFocus(renderer)
                if user.GetFocus() != renderer:
                    raise RuntimeError("could not focus the render child")
            if not user.PostMessageW(target, 0x101 if released else 0x100, vk, flags):
                raise c.WinError(c.get_last_error())
        else:
            send("embed " + action)
        expected = f"focus={focused} gate={focused} connected=1 mapped={pressed}"
        up = int(action in ("hold-up", "hold-both"))
        right = int(action in ("hold-both", "only-right"))
        expected += f" up={up} right={right}"
        consecutive = 0
        deadline = time.monotonic() + 4
        last = "no SI samples (build with -DOMC_KIT_TEST_EMBED_FOCUS=ON)"
        while time.monotonic() < deadline:
            pump()
            if user.GetForegroundWindow() != parent:
                raise RuntimeError("test host lost the foreground")
            if not samples.empty():
                last = samples.get()
                hwnd = user.GetFocus()
                in_game = hwnd == game or bool(user.IsChild(game, hwnd))
                if last == expected and in_game == bool(focused):
                    consecutive += 1
                    if (up or right) and consecutive < 4:
                        continue
                    print(action, last, flush=True)
                    break
                consecutive = 0
        else:
            raise RuntimeError(f"{action}: expected {expected}, got {last}, focus HWND {user.GetFocus()}")


def sandbox_command(launcher, parent, root, disc, data, spec, variables, cmd, cleanup):
    # The launcher, not this host, must adopt an AppContainer's HWND. Give a
    # disposable profile just the test copy, its data and read access to one disc.
    profile = [str(launcher.resolve(strict=True)), "--profile", "YouGame.QtTest." + uuid.uuid4().hex]
    programs = data.parent / "programs.txt"
    programs.write_text("".join(f"{p}\n" for p in root.rglob("*")
                                if p.suffix.lower() in (".dll", ".exe") and p.is_file()),
                        encoding="utf-8")
    cleanup.callback(subprocess.run, profile + ["--reset-profile"], check=True)
    cleanup.callback(subprocess.run, profile + ["--grant-only", "--revoke-read-file", disc], check=True)
    options = ["--copy", str(root), "--copy-programs", str(programs), "--read", disc,
               "--write", str(data), "--cwd", str(root), "--net", "none", "--no-activate",
               "--no-strict-handles", "--parent-pid", str(os.getpid()), "--embed-parent", str(parent),
               "--embed-class", spec["embed"]["class"], "--embed-title", spec["embed"]["title"]]
    for key, value in variables.items():
        options.extend(["--env", f"{key}={value}"])
    return profile + options + ["--"] + cmd


def run(args, parent, cleanup):
    exe = args.exe.resolve(strict=True)
    root = exe.parent
    disc = str(args.disc.resolve(strict=True))
    spec = json.loads((root / "yougame-native.json").read_text(encoding="utf-8"))
    # Proposal with no online parent. The site's own-spec fallback offers relay only.
    grant = spec.get("net") == "yougame"
    if grant == args.no_broker:
        raise RuntimeError("unexpected proposal grant for this manifest")
    data = root / "agent-data"
    if args.sandbox_stop:
        data = Path(cleanup.enter_context(tempfile.TemporaryDirectory(dir=root.parent))) / "data"
    data.mkdir(exist_ok=True)
    env = dict(spec.get("env", {}))
    env.update(YOUGAME_AGENT_TEST="1", YOUGAME_AGENT_COPY="1", YOUGAME_TEST_LABEL="AGENT TEST Qt",
               YOUGAME_TEST_POOL="qt-local", YOUGAME_GAME="project-rollback", YOUGAME_STDIO="1",
               YOUGAME_STAGING="1", YOUGAME_DESKTOP="0.13.1804", YOUGAME_DATA=str(data),
               YOUGAME_DISC_BASE=disc, YOUGAME_EMBED="1", OMC_KIT_LOG="1",
               SDL_WINDOW_NO_ACTIVATION_WHEN_SHOWN="1", SDL_WINDOW_ACTIVATE_WHEN_SHOWN="0",
               SDL_AUDIODRIVER="dummy", SDL_AUDIO_DRIVER="dummy", SDL_JOYSTICK_HIDAPI="0",
               SDL_JOYSTICK_HIDAPI_GAMECUBE="0", SDL_HIDAPI_LIBUSB="0", SDL_JOYSTICK_IOKIT="0",
               SDL_JOYSTICK_MFI="0", SDL_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT="0x0000/0x0000",
               SDL_JOYSTICK_RAWINPUT="0")
    cmd = [str(exe)] + [s.format(build=root, disc=disc, data=data) for s in spec["args"]]
    user_dir = Path(cmd[cmd.index("-u") + 1]) if "-u" in cmd else root / "User"
    config = user_dir / "Config" / "Dolphin.ini"
    config.parent.mkdir(exist_ok=True, parents=True)
    if config.exists():
        raise RuntimeError("use a fresh unpacked test copy")
    # Match the launcher's controller setup without an adapter.
    config.write_text("[DSP]\nVolume = 0\nMute = True\n[Core]\nSIDevice0 = 6\n"
                      "SIDevice1 = 0\nSIDevice2 = 0\nSIDevice3 = 0\n", encoding="ascii")
    if args.test_focus:
        # Don't let a package's launch flag preconfigure the render handle for the kit.
        cmd = ["Dolphin.Display.RenderToMain=False" if s.startswith("Dolphin.Display.RenderToMain=")
               else s for s in cmd]
        with config.open("a", encoding="ascii") as ini:
            ini.write("[Display]\nRenderToMain = False\n[Input]\nBackgroundInput = False\n")
        env["OMC_KIT_TEST_EMBED_FOCUS"] = args.test_focus
        # Match the app. Always Connected would mask a missing keyboard.
        with config.with_name("GCPadNew.ini").open("x", encoding="ascii") as pad:
            pad.write("[GCPad1]\nDevice = DInput/0/Keyboard Mouse\nButtons/A = `X`\n"
                      "Main Stick/Up = `UP`\nMain Stick/Right = `RIGHT`\n")
    samples = queue.Queue()
    lines = queue.Queue()
    startup = subprocess.STARTUPINFO()
    startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW
    startup.wShowWindow = 4  # SW_SHOWNOACTIVATE, as with --no-activate in the agent launcher
    if args.sandbox_stop:
        cmd = sandbox_command(args.sandbox_stop, parent, root, disc, data, spec, env, cmd, cleanup)
    child = subprocess.Popen(cmd, cwd=root, env=None if args.sandbox_stop else {**os.environ, **env},
                             stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                             stderr=subprocess.PIPE, startupinfo=startup,
                             text=True, encoding="utf-8", errors="replace", bufsize=1)

    def read_stdout():
        for line in child.stdout:
            lines.put(line)

    # A slow cold boot can spend over a minute in the launcher. Qt may
    # already accept a menu click, even though no game frame exists yet.
    booted = threading.Event()
    native_keyboard = threading.Event()
    game_pid = None if args.sandbox_stop else child.pid

    def read_stderr():
        nonlocal game_pid
        for line in child.stderr:
            if args.sandbox_stop and line.startswith("sandbox: running pid "):
                game_pid = int(line.split()[3])
            if args.sandbox_stop and line.startswith("sandbox: exit "):
                print(line.strip(), flush=True)
            if line.startswith("[omc-kit] embed probe "):
                samples.put(line.split("embed probe ", 1)[1].strip())
            if line.strip() == "[omc-kit] embed native keyboard present":
                native_keyboard.set()
            if "[omc-kit] game code loaded at boundary " in line:
                print("game code loaded", flush=True)
                booted.set()

    threading.Thread(target=read_stdout, daemon=True).start()
    threading.Thread(target=read_stderr, daemon=True).start()

    def send(line):
        child.stdin.write(line + "\n")
        child.stdin.flush()

    def pump():
        event = w.MSG()
        while user.PeekMessageW(c.byref(event), 0, 0, 0, 1):
            user.TranslateMessage(c.byref(event))
            user.DispatchMessageW(c.byref(event))
        time.sleep(.01)

    game = clicked = opened = hello = ticket = drawn = fits = None
    caps_seen = stop_requested = False
    started = time.monotonic()
    sample_at = None
    moved = False
    try:
        send("embed volume 0\nembed scale 1\nembed rect 64 60 817 500\nembed show\nembed focus")
        while time.monotonic() - started < 210 and child.poll() is None:
            pump()
            elapsed = time.monotonic() - started
            if args.sandbox_stop and not game and game_pid:
                for hwnd, name, *_ in windows(game_pid, parent):
                    if name == spec["embed"]["class"] and user.GetParent(hwnd) == parent:
                        game = hwnd
                        print("sandbox adopted", game, round(elapsed, 2), flush=True)
                        break
            elif not game and not args.sandbox_stop:
                for hwnd, name, title, *_ in windows(child.pid):
                    if name == spec["embed"]["class"] and title == spec["embed"]["title"]:
                        # desktop/native/sandbox/launcher.cpp, standard child mode.
                        style = user.GetWindowLongW(hwnd, -16)
                        user.SetWindowLongW(hwnd, -16, c.c_long((style & ~0x80cf0000) | 0x44000000))
                        user.SetParent(hwnd, parent)
                        if user.GetParent(hwnd) != parent:
                            raise RuntimeError("SetParent failed")
                        game = hwnd
                        print("adopted", game, round(elapsed, 2), flush=True)
                        break
            while not lines.empty():
                line = lines.get()
                req = json.loads(line[3:]) if line.startswith("yg {") else {}
                kind = req.get("type")
                if args.sandbox_stop and set(req) == {"caps"}:
                    # native.ts selects stdin Stop on an id-less signal, never
                    # on the SDK hello (which may itself include replay caps).
                    caps = req["caps"]
                    if (caps_seen or len(line.rstrip()) > 256 or not isinstance(caps, list)
                            or len(caps) > 16 or not all(isinstance(c, str) for c in caps)
                            or caps[:3] != ["pads", "controls", "join"]):
                        raise RuntimeError("duplicate or invalid app caps signal")
                    caps_seen = True
                    print("stdio Stop negotiated", flush=True)
                # One diagnostic per stdout line. Never print arbitrary payloads.
                safe = {k: req[k] for k in ("id", "type", "engine", "connects", "mode",
                                            "players", "omc_fingerprint") if k in req}
                print("yg", json.dumps(safe, separators=(",", ":")) if safe else "other", flush=True)
                if kind == "hello":
                    assert not hello
                    hello = True
                    result = dict(game=dict(slug=env["YOUGAME_GAME"]), app=True, playerSeat=1,
                                  siteUrl="https://staging.yougame.co", modes=spec["modes"])
                    if grant:
                        result["netBroker"] = dict(mode="yougame", version=1)
                    send("yg " + json.dumps(dict(re=req["id"], ok=True, result=result)))
                if kind == "mpTicket":
                    assert grant and hello and clicked and req["id"] >= 0x100000000000
                    ticket = True
                assert kind != "signIn"
            if sample_at is None and booted.is_set():
                sample_at = elapsed + 4
                render_deadline = sample_at + 35
            if game and sample_at is not None and elapsed > sample_at and not opened:
                if args.sandbox_stop:
                    if not hello or not caps_seen:
                        raise RuntimeError("no stdio Stop negotiated: WM_CLOSE misses the adopted game")
                    stop_requested = True
                    return
                rect = w.RECT()
                user.GetWindowRect(game, c.byref(rect))
                children = windows(child.pid, game)
                print("visible children", children, flush=True)
                # The render widget is inside the stack. Even with a correctly
                # placed outer window, a stale frame can clip both descendants.
                render = [win for win in children if win[5] >= 600 and win[6] >= 350][-1]
                renderer = render[0]
                if args.test_focus:
                    if args.test_focus == "2" and not native_keyboard.is_set():
                        raise RuntimeError("this host did not register a DirectInput keyboard")
                    check_focus(parent, game, renderer, samples, send, pump)
                    return
                origin = w.POINT(64, 60)
                user.ClientToScreen(parent, c.byref(origin))
                expected = (origin.x, origin.y, 817, 500)
                outer = (rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top)
                fits = render[3:] == outer == expected
                print("render bounds", render[3:], "outer", outer, "expected", expected, flush=True)
                if args.test_offset and not moved:
                    # Reproduce the stale native stack origin, then give the
                    # player its rect again, as on a return from fullscreen.
                    stack = user.GetParent(renderer)
                    if not fits or user.GetParent(stack) != game:
                        raise RuntimeError("bad initial render hierarchy")
                    if not user.SetWindowPos(stack, None, 480, 220, 0, 0, 0x15):
                        raise c.WinError(c.get_last_error())
                    send("embed rect 64 60 817 500")
                    moved = True
                    sample_at = elapsed + 1
                    continue
                if args.composited:
                    drawn = displayed_colors(parent, renderer, origin)
                else:
                    drawn = pixels(game, *outer[2:], Path("game.bmp"))
                if not drawn and elapsed < render_deadline:
                    sample_at = time.monotonic() - started + 3
                    continue
                # Deliver the clicks only to this test process's render widget
                # and popup. Use Qt's actual menu action, never a Find shortcut.
                pos = (120 << 16) | 180
                for msg, key in [(0x200, 0), (0x204, 2), (0x205, 0)]:
                    user.PostMessageW(renderer, msg, key, pos)
                # Pixel readback can take longer than the popup timeout.
                opened = time.monotonic() - started
            if opened and not clicked and elapsed - opened > .6:
                popup = [win for win in windows(child.pid) if "Popup" in win[1]]
                if popup:
                    menu = popup[0][0]
                    for message, key in [(0x200, 0), (0x201, 1), (0x202, 0)]:
                        user.PostMessageW(menu, message, key, (12 << 16) | 36)
                    clicked = time.monotonic() - started
                    print("Find via Qt context menu", popup, flush=True)
                elif elapsed - opened > 3:
                    raise RuntimeError(("missing menu", windows(child.pid)))
            if ticket or (clicked and args.no_broker and elapsed - clicked > 32):
                break
        if not booted.is_set():
            raise RuntimeError("no game frame before timeout")
        if args.sandbox_stop:
            raise RuntimeError("no live sandboxed game under the test parent")
        if not hello or not clicked or bool(ticket) != grant or child.poll() is not None:
            raise RuntimeError("unexpected Find outcome")
        if not fits and not args.no_broker:
            raise RuntimeError("render widget did not fill the player")
        if not drawn:
            raise RuntimeError("black or blank player")
    finally:
        if args.sandbox_stop and not stop_requested:
            # Never mask a missing handshake by writing a quit the app would
            # withhold. The launcher's job owns the test process.
            if child.poll() is None:
                child.kill()
            child.wait()
        elif child.poll() is None:
            stopped = time.monotonic()
            send("embed quit")
            end = stopped + 2
            while child.poll() is None and time.monotonic() < end:
                pump()
            if child.poll() is None:
                child.kill()
                child.wait()
                raise RuntimeError("Dolphin failed to quit within two seconds")
            elapsed = time.monotonic() - stopped
            print(f"quit to process exit {elapsed * 1000:.1f} ms", flush=True)
            if elapsed >= 2:
                raise RuntimeError("Dolphin exceeded the Stop deadline")
        elif stop_requested:
            raise RuntimeError("Dolphin exited before Stop")
        if (not args.sandbox_stop or stop_requested) and child.wait() != 0:
            raise RuntimeError(f"Dolphin exited with {child.returncode}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("exe", type=Path)
    parser.add_argument("disc", type=Path)
    parser.add_argument("--no-broker", action="store_true")
    parser.add_argument("--composited", action="store_true")
    parser.add_argument("--test-offset", action="store_true")
    focus = parser.add_mutually_exclusive_group()
    focus.add_argument("--sandbox-stop", type=Path, metavar="LAUNCHER",
                       help="require real AppContainer adoption and negotiated stdio Stop")
    focus.add_argument("--test-focus", action="store_const", const="1",
                       help="check the mapped pad without a native keyboard in a focus-probe build")
    focus.add_argument("--test-focus-native", dest="test_focus", action="store_const", const="2",
                       help="require a registered native keyboard and test window-only key events")
    args = parser.parse_args()
    user.SetProcessDpiAwarenessContext(-4)
    x = max(0, (user.GetSystemMetrics(0) - 960) // 2)
    y = max(0, (user.GetSystemMetrics(1) - 640) // 2)
    user.SetWindowPos.argtypes = [w.HWND, w.HWND, w.INT, w.INT, w.INT, w.INT, w.UINT]
    backing = None
    user.GetForegroundWindow.restype = w.HWND
    style = 0x80 if args.test_focus else 0x08000080  # WS_EX_TOOLWINDOW, normally no activation
    if args.composited:
        # WS_EX_NOREDIRECTIONBITMAP, as on Electron's DirectComposition parent.
        style |= 0x00200008
        backing = user.CreateWindowExW(0x08000008, "STATIC", "AGENT TEST backing", 0x80000004,
                                       x, y, 960, 640, None, None, None, None)
        if not backing:
            raise c.WinError(c.get_last_error())
        user.ShowWindow(backing, 4)
    host = user.CreateWindowExW(style, "BUTTON", "AGENT TEST Qt", 0x86000000,
                                x, y, 960, 640, None, None, None, None)
    if not host:
        raise c.WinError(c.get_last_error())
    try:
        user.ShowWindow(host, 5 if args.test_focus else 4)
        if args.test_focus:
            user.SetForegroundWindow(host)
        if backing:
            if not user.SetWindowPos(host, w.HWND(-1), x, y, 960, 640, 0x50):
                raise c.WinError(c.get_last_error())
            if not user.SetWindowPos(backing, host, x, y, 960, 640, 0x50):
                raise c.WinError(c.get_last_error())
        with ExitStack() as cleanup:
            run(args, host, cleanup)
    finally:
        user.DestroyWindow(host)
        if backing:
            user.DestroyWindow(backing)
