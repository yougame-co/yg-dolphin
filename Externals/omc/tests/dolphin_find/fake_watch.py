"""Offer a real driver recording to the kit over yougame-native's stdio bridge."""
# SPDX-License-Identifier: MIT OR Apache-2.0
import base64
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def run(game, root):
    def send(msg):
        game.stdin.write("yg " + json.dumps(msg, separators=(",", ":")) + "\n")
        game.stdin.flush()

    def offer(**changes):
        send({"push": {**request, **changes}})

    build = {"id": "toy-build", "sha256": "a" * 64, "netplay_key": "toy-net"}
    expected = ["readFailure", "wrongSize", "badBase64", "wrongFile", "corrupt", "delayed", "cup/match"]
    claimed, read = [], []
    for line in game.stdout:
        if not line.startswith("yg "):
            continue
        msg = json.loads(line[3:])
        name = msg.get("type")
        if not name:
            assert {"pads", "controls", "join"} <= set(msg["caps"])
            assert [c for c in msg["caps"] if c.startswith("omc1:")] == ["omc1:0"]
            continue
        reply = {"re": msg["id"], "ok": True, "result": {}}
        if name == "hello":
            assert "replays" in msg["caps"]
            reply["result"] = {"game": {"id": "g", "slug": "relay-test"}, "app": True}
            data = sorted((root / "Replays").glob("*.omr"))[0].read_bytes()
            request = {"type": "replayRequest", "id": "cup/match", "format": "omr", "match": True,
                       "build": build, "engine_release": "toy-1", "size": len(data)}
        elif name == "incompatible":
            offer(format="slp")
            offer(build={})
            for key in build:
                offer(build={**build, key: "b" * 64})
            offer(engine_release="toy-2")
            offer(build={**build, "sha256": None})
            for size in (0, -1, 1.5, 8 * 1024 * 1024 + 1):
                offer(size=size)
        elif name in ("searching", "inMatch", "paused", "watching"):
            offer(id=name)
        elif name == "readFailure":
            send({"push": {"type": "replayRequest", "id": name, "format": "omr",
                           "build": {"id": build["id"]}, "size": len(data)}})
        elif name in expected:
            offer(id=name)
        elif name == "compatible":
            offer()
            offer(id="already-reading")
        elif name == "replayClaim":
            claimed.append(msg["replayId"])
            assert claimed == expected[:len(claimed)], claimed
            reply["result"] = {"claimed": True}
        elif name == "replayRead":
            key = msg["replayId"]
            read.append(key)
            assert claimed == read
            raw = data[:-3] if key == "wrongSize" else data
            if key == "corrupt":
                raw = bytes(len(data))
            encoded = base64.b64encode(raw).decode()
            if key == "badBase64":
                encoded = "!" + encoded[1:]
            reply["result"] = {"id": "other" if key == "wrongFile" else key, "kind": "file",
                               "format": "omr", "encoding": "identity", "base64": encoded}
            if key == "readFailure":
                reply = {"re": msg["id"], "ok": False, "code": "not_found"}
            if key == "delayed":
                delayed = reply
                continue
        elif name == "releaseRead":
            send(delayed)
        elif name == "finished":
            assert claimed == read == expected
            send(reply)
            return
        else:
            raise AssertionError(name)
        send(reply)
    raise AssertionError("game exited early")


env = dict(os.environ, YOUGAME_STDIO="1", YOUGAME_GAME="relay-test", YOUGAME_STAGING="1")
with tempfile.TemporaryDirectory(dir=".", prefix="watch push ") as folder:
    root = Path(folder).absolute()
    with subprocess.Popen([sys.argv[1], str(root)], env=env, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, text=True, encoding="utf-8") as game:
        run(game, root)
        assert game.wait(timeout=5) == 0
