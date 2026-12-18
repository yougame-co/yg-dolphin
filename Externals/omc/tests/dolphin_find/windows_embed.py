"""Windows desktop integration check. Use a fresh unpacked, trusted Dolphin kit build.
python windows_embed.py path/to/Dolphin.exe path/to/owned/disc [--no-broker] [--composited]
No account, network service or global input. Use a dedicated test desktop.
"""
# SPDX-License-Identifier: MIT OR Apache-2.0
import argparse
import ctypes as c
from ctypes import wintypes as w
import json
import os
from pathlib import Path
import queue
import struct
import subprocess
import threading
import time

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


def check_focus(parent, game, samples, send, pump):
    # Deliver X only to the test game's Qt window. No global key injection.
    user.GetFocus.restype = w.HWND
    for action, focused, pressed in [("blur", 0, 0), ("focus", 1, 0), ("down", 1, 1),
                                     ("hide", 0, 0), ("show", 1, 0), ("down", 1, 1),
                                     ("up", 1, 0), ("down", 1, 1), ("blur", 0, 0),
                                     ("focus", 1, 0)]:
        while not samples.empty():
            samples.get()
        if action in ("down", "up"):
            # WM_KEYDOWN/UP, VK_X, one repeat, scan code 0x2D and key-up flags.
            up = action == "up"
            if not user.PostMessageW(game, 0x101 if up else 0x100, 0x58,
                                     0xc02d0001 if up else 0x002d0001):
                raise c.WinError(c.get_last_error())
        else:
            send("embed " + action)
        expected = f"focus={focused} gate={focused} connected=1 mapped={pressed}"
        deadline = time.monotonic() + 4
        last = "no SI samples (build with -DOMC_KIT_TEST_EMBED_FOCUS=ON)"
        while time.monotonic() < deadline:
            pump()
            if user.GetForegroundWindow() != parent:
                raise RuntimeError("test host lost the foreground")
            if not samples.empty():
                last = samples.get()
                if last == expected and (user.GetFocus() == game) == bool(focused):
                    print(action, last, flush=True)
                    break
        else:
            raise RuntimeError(f"{action}: expected {expected}, got {last}, focus HWND {user.GetFocus()}")


def run(args, parent):
    exe = args.exe.resolve(strict=True)
    root = exe.parent
    disc = str(args.disc.resolve(strict=True))
    spec = json.loads((root / "yougame-native.json").read_text(encoding="utf-8"))
    # Proposal with no online parent. The site's own-spec fallback offers relay only.
    grant = spec.get("net") == "yougame"
    if grant == args.no_broker:
        raise RuntimeError("unexpected proposal grant for this manifest")
    data = root / "agent-data"
    data.mkdir(exist_ok=True)
    env = dict(os.environ, **spec.get("env", {}))
    env.update(YOUGAME_AGENT_TEST="1", YOUGAME_AGENT_COPY="1", YOUGAME_TEST_LABEL="AGENT TEST Qt",
               YOUGAME_TEST_POOL="qt-local", YOUGAME_GAME="project-rollback", YOUGAME_STDIO="1",
               YOUGAME_STAGING="1", YOUGAME_DESKTOP="0.13.1790", YOUGAME_DATA=str(data),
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
        env["OMC_KIT_TEST_EMBED_FOCUS"] = "1"
        # Match the app. Always Connected would mask a missing keyboard.
        with config.with_name("GCPadNew.ini").open("x", encoding="ascii") as pad:
            pad.write("[GCPad1]\nDevice = DInput/0/Keyboard Mouse\nButtons/A = `X`\n")
    samples = queue.Queue()
    lines = queue.Queue()
    startup = subprocess.STARTUPINFO()
    startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW
    startup.wShowWindow = 4  # SW_SHOWNOACTIVATE, as with --no-activate in the agent launcher
    child = subprocess.Popen(cmd, cwd=root, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                             stderr=subprocess.PIPE, startupinfo=startup,
                             text=True, encoding="utf-8", errors="replace", bufsize=1)

    def read_stdout():
        for line in child.stdout:
            lines.put(line)

    # A slow cold boot can spend over a minute in the launcher. Qt may
    # already accept a menu click, even though no game frame exists yet.
    booted = threading.Event()

    def read_stderr():
        for line in child.stderr:
            if line.startswith("[omc-kit] embed probe "):
                samples.put(line.split("embed probe ", 1)[1].strip())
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
    started = time.monotonic()
    sample_at = None
    moved = False
    try:
        send("embed volume 0\nembed scale 1\nembed rect 64 60 817 500\nembed show\nembed focus")
        while time.monotonic() - started < 210 and child.poll() is None:
            pump()
            elapsed = time.monotonic() - started
            if not game:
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
                if args.test_focus:
                    check_focus(parent, game, samples, send, pump)
                    return
                rect = w.RECT()
                user.GetWindowRect(game, c.byref(rect))
                children = windows(child.pid, game)
                print("visible children", children, flush=True)
                # The render widget is inside the stack. Even with a correctly
                # placed outer window, a stale frame can clip both descendants.
                render = [win for win in children if win[5] >= 600 and win[6] >= 350][-1]
                renderer = render[0]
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
        if not hello or not clicked or bool(ticket) != grant or child.poll() is not None:
            raise RuntimeError("unexpected Find outcome")
        if not fits and not args.no_broker:
            raise RuntimeError("render widget did not fill the player")
        if not drawn:
            raise RuntimeError("black or blank player")
    finally:
        if child.poll() is None:
            send("embed quit")
            end = time.monotonic() + 6
            while child.poll() is None and time.monotonic() < end:
                pump()
            if child.poll() is None:
                child.kill()
        child.wait()


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("exe", type=Path)
    parser.add_argument("disc", type=Path)
    parser.add_argument("--no-broker", action="store_true")
    parser.add_argument("--composited", action="store_true")
    parser.add_argument("--test-offset", action="store_true")
    parser.add_argument("--test-focus", action="store_true",
                        help="check the mapped pad in a focus-probe build instead of clicking Find")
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
        run(args, host)
    finally:
        user.DestroyWindow(host)
        if backing:
            user.DestroyWindow(backing)
