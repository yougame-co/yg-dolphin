# Copyright 2026 YouGame
# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline Windows caster check. Use the .oml emitted by feed_test and a fresh work folder."""

import argparse
import base64
from contextlib import contextmanager
import hashlib
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
import os
from pathlib import Path
import statistics
import struct
import subprocess
import threading
import time


def chunks(path):
    data = path.read_bytes()
    assert data.startswith(b"OMR0")
    result = {}
    at = 4
    while at < len(data):
        tag, size = struct.unpack_from(">4sI", data, at)
        at += 8
        result[tag] = data[at:at+size]
        at += size
    assert at == len(data) and b"ENDS" in result
    return result


def packets(path, mode):
    data = bytearray(path.read_bytes())
    at = 12 + struct.unpack_from("<I", data, 8)[0]
    parts = [data[:at]]
    while at < len(data):
        assert data[at:at+4] == b"YGRC"
        end = at + 32 + struct.unpack_from("<I", data, at + 20)[0]
        part = data[at:end]
        if mode == "start":
            # Keep the chain intact so only the emulator's barrier can detect this.
            if len(parts) == 1:
                part[32 + 64] ^= 1
            else:
                part[64:96] = hashlib.sha256(parts[-1][32:-64]).digest()
        if mode == "chain" and len(parts) == 2:
            part[64] ^= 1
        parts.append(part)
        at = end
    return parts


def next_idle(previous):
    # Extend the short recording with neutral pads, one second per packet.
    part = bytearray(previous)
    seq, first, count = struct.unpack_from(">III", previous, 32 + 20)
    assert count == 60
    struct.pack_into("<I", part, 4, seq + 1)
    struct.pack_into(">II", part, 32 + 20, seq + 1, first + 60)
    part[64:96] = hashlib.sha256(previous[32:-64]).digest()
    part[96:-64] = bytes(60 * 128)
    return part


def measure_late(proc, feed, previous, status, start):
    # Poll the caster status locally. "time" reports the first row of each
    # group of 15. Record arrivals relative to both sent rows and the game clock.
    first = live = None
    batches = 120
    buffered, delay = [], []
    with status.open("rb") as log:
        while True:
            now = time.monotonic() - start
            assert proc.poll() is None and now < 260, "did not catch up within the test window"
            if live is not None and now >= live + 20:
                break
            if now >= batches - 119:
                previous = next_idle(previous)
                feed.write(previous)
                batches += 1
            for raw in log:
                if raw.startswith(b"orca replay live ") and live is None:
                    live = now
                    print(f"live after {live:.2f}s from launch, {live-first:.2f}s from first input",
                          flush=True)
                if not raw.startswith(b"orca replay time "):
                    continue
                if first is None:
                    first = now
                if live is not None and now >= live + 1:
                    played = int(raw.split()[3]) - 120
                    buffered.append(batches * 60 - played)
                    delay.append(7200 + now * 60 - played)
            time.sleep(0.01)
    assert len(buffered) >= 60, "insufficient live samples"
    for label, samples in [("confirmed buffer", buffered), ("simulated source lag", delay)]:
        print(f"{label} ({len(samples)} samples): min={min(samples):.1f} "
              f"median={statistics.median(samples):.1f} max={max(samples):.1f} frames")
    return batches * 60


@contextmanager
def launch_source(mode, parts, source, proof, env):
    if mode not in ("socket", "mixer"):
        env.update(ORCA_REPLAY_SOURCE=str(source), OMC_OUT=str(proof), ORCA_TEST_COMMANDS="1")
        with source.open("xb", buffering=0) as feed:
            if mode == "late":
                parts.pop()  # discard the last partial second
                while len(parts) < 122:  # stream header, setup, then 7200 input rows
                    parts.append(next_idle(parts[-1]))
                feed.write(b"".join(parts))
            else:
                feed.write(b"".join(parts[:4 if mode == "wait" else 3]))
            yield feed
        return

    # Only serve the fixture on loopback. The second connection repeats the
    # entire prefix including the partial packet, in different message sizes.
    class Watch(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *args):
            pass

        def send(self, message):
            data = json.dumps(message).encode("ascii")
            size = len(data)
            length = bytes([size]) if size < 126 else struct.pack(">BH", 126, size)
            self.wfile.write(b"\x81" + length + data)

        def send_bytes(self, data):
            self.send({"t": "rs", "b": base64.b64encode(data).decode("ascii")})

        def do_GET(self):
            assert self.path == "/watch/ol0102030405"
            self.send_response(101)
            self.send_header("Upgrade", "websocket")
            self.send_header("Connection", "Upgrade")
            nonce = self.headers["Sec-WebSocket-Key"] + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
            accept = base64.b64encode(hashlib.sha1(nonce.encode("ascii")).digest())
            self.send_header("Sec-WebSocket-Accept", accept.decode("ascii"))
            self.end_headers()
            self.close_connection = True
            self.server.count += 1
            if self.server.count == 1:
                self.send_bytes(b"".join(parts[:3]) + parts[3][:111])
                return
            backlog = b"".join(parts[:10])
            for offset in range(0, len(backlog), 4093):
                self.send_bytes(backlog[offset:offset + 4093])
            for part in parts[10:]:
                time.sleep(1)
                self.send_bytes(part)
            time.sleep(3)
            self.send({"t": "end"})
            time.sleep(0.2)

    with HTTPServer(("127.0.0.1", 0), Watch) as server:
        server.count = 0
        host = f"127.0.0.1:{server.server_port}"
        env.update(ORCA_REPLAY_SOURCE=f"ws://{host}/watch/ol0102030405",
                   ORCA_REPLAY_ROOMS_ORIGIN=f"http://{host}", ORCA_TEST_DEV_GAME="offline-fixture")
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            yield None
        finally:
            server.shutdown()
            thread.join()
        assert server.count == 2, "expected one reconnect"


def run(args):
    root = args.work.resolve()
    root.mkdir(parents=True)
    parts = packets(args.fixture, args.case)
    source, proof = root / "live.oml", root / "out.omr"
    ring = root / "sink.bin"
    video = 1280 * 720 * 4
    size = 256 + (64 + video) * 3 + 64 * (64 + 480 * 4)
    with ring.open("xb") as stream:
        stream.write(struct.pack("<12I", 0x31424759, 1, 1280, 720, 30, 48000, 2, 3, 64,
                                 video, 480, size))
        stream.truncate(size)

    env = {key: os.environ[key] for key in (
        "SystemRoot", "SystemDrive", "PATH", "TEMP", "TMP", "windir", "NUMBER_OF_PROCESSORS",
        "PROCESSOR_ARCHITECTURE", "ProgramData", "LOCALAPPDATA", "APPDATA", "USERPROFILE"
    ) if key in os.environ}
    env.update(ORCA_BROADCAST_SINK=str(ring), ORCA_SESSION="1", ORCA_PROFILE="PPLUS321",
               ORCA_NO_LOCAL_INPUT="1", YOUGAME_TEST_LABEL="AGENT TEST",
               SDL_JOYSTICK_HIDAPI="0", SDL_HIDAPI_LIBUSB="0",
               SDL_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT="0x0000/0x0000")
    cmd = [str(args.orca.resolve()), "-p", "headless", "-v", "D3D", "-u", str(root / "User")]
    # Match the app's muted spectator: keep the pre-volume mixer running.
    if args.case != "mixer":
        cmd.extend(["-C", "Dolphin.DSP.Backend=No Audio Output"])
    for setting in [
        "Dolphin.DSP.Volume=0", "Dolphin.DSP.Muted=True", "Dolphin.Interface.UsePanicHandlers=False",
        "Dolphin.Display.Fullscreen=False", "SYSCONF.IPL.AR=True", "Logger.Options.WriteToFile=True",
        "Logger.Options.Verbosity=4", "Logger.Logs.ROLLBACK=True", "Dolphin.Core.WiiSDCard=True",
        "Dolphin.Core.WiiSDCardAllowWrites=False", "Dolphin.Core.WiiSDCardEnableFolderSync=False",
        f"Dolphin.General.WiiSDCardPath={args.card.resolve()}",
        f"Dolphin.Core.DefaultISO={args.disc.resolve()}",
    ]:
        cmd.extend(["-C", setting])
    cmd.extend(["-e", str(args.launcher.resolve())])
    status = root / "status.log"
    expected_frames = 2057
    with launch_source(args.case, parts, source, proof, env) as feed, \
            status.open("xb") as out, (root / "stderr.log").open("xb") as err:
        start = time.monotonic()
        proc = subprocess.Popen(cmd, cwd=args.orca.resolve().parent, env=env, stdin=subprocess.PIPE,
                                stdout=out, stderr=err, creationflags=subprocess.BELOW_NORMAL_PRIORITY_CLASS)
        print(f"AGENT TEST {args.case} pid={proc.pid}", flush=True)
        try:
            if args.case == "late":
                expected_frames = measure_late(proc, feed, parts[-1], status, start)
            elif args.case == "wait":
                # Hold at 120 rows until the game has actually consumed them, even on a slow boot.
                deadline = time.monotonic() + 100
                while "orca replay time 225 " not in status.read_text(errors="replace"):
                    assert proc.poll() is None and time.monotonic() < deadline, "never reached row 105"
                    time.sleep(0.1)
                feed.write(parts[4][:17])
                time.sleep(3)
                stalled = status.read_text(errors="replace")
                assert proc.poll() is None and "orca replay done " not in stalled
                assert "orca replay time 240 " not in stalled, "played an unconfirmed row"
                print("waiting with a split packet after 120 rows", flush=True)
                feed.write(parts[4][17:] + parts[5])
                for part in parts[6:]:
                    time.sleep(1)
                    feed.write(part)
                time.sleep(4)
                assert proc.poll() is None, "current EOF mistaken for end"
            elif args.case == "good":
                for i, part in enumerate(parts[3:]):
                    if proc.poll() is not None:
                        break
                    # Force a dry interval and a split packet. Neither should end playback.
                    if i == 12:
                        feed.write(part[:17])
                        time.sleep(4)
                        assert proc.poll() is None
                        part = part[17:]
                    time.sleep(1)
                    feed.write(part)
                time.sleep(1)
            elif feed is not None:
                feed.write(b"".join(parts[3:]))
            if feed is not None:
                Path(str(source) + ".end").touch()
            proc.wait(timeout=150)
        finally:
            if proc.poll() is None:
                proc.stdin.write(b"quit\n")
                proc.stdin.flush()
                proc.wait(timeout=20)

    lines = [line for line in status.read_text(errors="replace").splitlines()
             if line.startswith("orca replay ")]
    for line in lines:
        if not line.startswith(("orca replay time ", "orca replay catchup ")):
            print(line)
    with ring.open("r+b") as stream:
        stream.seek(64)
        frames, audio = struct.unpack("<II", stream.read(8))
        print(f"exit={proc.returncode}, video={frames}, audio blocks={audio}")
        if args.case == "mixer":
            # Test the retained stereo blocks in place. Keep only counts and the picture.
            offset = 256 + 3 * (64 + video)
            active = [0, 0]
            try:
                for ticket in range(max(1, audio - 63), audio + 1):
                    stream.seek(offset + (ticket - 1) % 64 * (64 + 1920))
                    guard, length, stamp, count = struct.unpack_from("<IIQI", stream.read(64))
                    assert guard == ticket * 2 and length == 1920 and stamp and count == 480
                    block = struct.unpack("<960h", stream.read(1920))
                    for channel in range(2):
                        active[channel] += int(any(block[channel::2]))
            finally:
                stream.seek(offset)
                stream.write(bytes(size - offset))
            print(f"non-silent blocks in last {min(audio, 64)}: L={active[0]} R={active[1]}")
            assert all(active), "muted speaker test received no stereo signal"
        if frames:
            stream.seek(256 + ((frames - 1) % 3) * (64 + video) + 64)
            pixels = stream.read(video)
            assert len(set(pixels[::128])) > 8, "flat picture"
    done = [line for line in lines if line.startswith("orca replay done ")]
    assert len(done) == 1, "missing or repeated final status"
    if args.case in ("chain", "start"):
        expected = "start hash mismatch" if args.case == "start" else "broken live packet hash chain"
        assert "done fail" in done[0] and expected in done[0]
        assert not proof.exists() and not frames and not audio
        print("PASS: refused before publishing")
        return
    assert not proc.returncode and f"done ok frames={expected_frames} " in done[0] and frames and audio
    if args.case == "late":
        print("PASS: two-minute synthetic backlog, continued at one send per second, drained at end")
        return
    if args.case in ("socket", "mixer"):
        assert "orca replay reconnected 1" in lines
        assert any(line.startswith("orca replay live ") for line in lines)
        assert not proof.exists()
        print("PASS: watch URL, mid-packet reconnect, 2057 frames, picture, audio blocks and end")
        return
    got, want = chunks(proof), chunks(args.record)
    assert got[b"STRT"] == want[b"STRT"], "start L1"
    assert got[b"INPT"] == want[b"INPT"], "input rows"
    assert got[b"HASH"] == want[b"HASH"], "checkpoint hashes"
    assert len(got[b"HASH"]) == 69 * 12
    print("PASS: start, 2057 frames and 69 checkpoints all equal")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for option in ("orca", "fixture", "record", "launcher", "disc", "card", "work"):
        parser.add_argument("--" + option, type=Path, required=True)
    parser.add_argument("--case", choices=["good", "wait", "start", "chain", "socket", "mixer", "late"],
                        default="good")
    run(parser.parse_args())
