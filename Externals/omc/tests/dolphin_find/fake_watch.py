"""Offer a real driver recording to the kit over yougame-native's stdio bridge."""
# SPDX-License-Identifier: MIT OR Apache-2.0
import base64
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

from log_hygiene import check


def run(game, root, source, order):
    late = order in ("late", "timeout")
    launch = order.startswith("launch")
    launch_reads = 0

    def send(msg):
        game.stdin.write("yg " + json.dumps(msg, separators=(",", ":")) + "\n")
        game.stdin.flush()

    def offer(**changes):
        send({"push": {**request, **changes}})

    build = {"id": "toy-build", "sha256": "a" * 64, "netplay_key": "toy-net"}
    expected = ["readFailure", "wrongSize", "badBase64", "wrongFile", "corrupt", "delayed", "cup/match"]
    claimed, read = [], []
    caps_seen = False
    advertised = False
    damage = "signature" if order == "launchBadProof" else None
    for line in game.stdout:
        if not line.startswith("yg "):
            continue
        msg = json.loads(line[3:])
        name = msg.get("type")
        if caps_seen and not name:
            assert late and not advertised and line.rstrip() == 'yg {"caps":["replays"]}'
            assert time.monotonic() - first_caps < 0.250, "missed the app's Watch grace period"
            advertised = True
            continue
        assert name and (caps_seen or name == "hello"), "unexpected or duplicate startup signal"
        reply = {"re": msg["id"], "ok": True, "result": {}}
        if name == "hello":
            assert not caps_seen
            advertised = "replays" in msg.get("caps", [])
            assert advertised == (not late)
            # Stop needs a standalone signal. yg_init must send it without waiting for our hello reply.
            caps = next(line for line in game.stdout if line.startswith("yg "))
            first_caps = time.monotonic()
            assert len(caps.rstrip()) <= 256
            initial = ["pads", "controls", "join", "omc1:0"]
            assert json.loads(caps[3:]) == {"caps": initial if late else initial + ["replays"]}
            caps_seen = True
            reply["result"] = {"game": {"id": "g", "slug": "relay-test"}, "app": True}
            reply["result"]["build"] = (build if source == "hello" else
                                        {"id": "wrong", "sha256": "b" * 64})
            data = sorted((root / "Replays").glob("*.omr"))[0].read_bytes()
            packet = (root / "packet").read_bytes()
            end = 4 + int.from_bytes(packet[:4], "big")
            header, shared = packet[4:end], packet[end:]
            (root / "shared.omr").write_bytes(shared)
            shared_id = "shared:" + json.loads(header)["manifest"]["match"]
            reply["result"]["sharedId"] = shared_id
            expected.append(shared_id)
            request = {"type": "replayRequest", "id": "cup/match", "format": "omr", "match": True,
                       "build": build, "engine_release": "toy-1", "size": len(data)}
            if order == "launchSlowHello":
                pending_hello = reply
                continue  # The page cannot answer hello yet. The app already has the evidence.
        elif name == "incompatible":
            assert advertised, "Watch was never announced"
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
        elif name == "sharedOffer":
            damage = "signature"
            offer(id=shared_id, size=len(shared))
        elif name == "replayClaim":
            assert not launch, "the app pre-claimed this launch"
            claimed.append(msg["replayId"])
            assert claimed == expected[:len(claimed)], claimed
            reply["result"] = {"claimed": True}
        elif name in ("noEvidence", "signature", "receipt", "checkpoint", "match", "policy"):
            damage = name
        elif name == "replayRead" and msg["replayId"] == shared_id:
            if launch:
                launch_reads += 1
                assert launch_reads == 1
            if len(claimed) > len(read):
                read.append(shared_id)
                assert read == claimed
            evidence = json.loads(header)
            receipt = (root / "receipt").read_bytes()
            raw = shared
            if damage == "signature":
                evidence["signatures"][1] = "0" * 128
            elif damage == "receipt":
                receipt = receipt[:-1]
            elif damage == "checkpoint":
                raw = bytearray(shared)
                raw[raw.index(b"HASH") + 12] ^= 1
                evidence["manifest"]["sha256"] = hashlib.sha256(raw).hexdigest()
            elif damage == "match":
                evidence["manifest"]["match"] = "0" * 32
            elif damage == "policy":
                evidence["manifest"]["shareReplay"][0] = False
            evidence["receipt"] = base64.b64encode(receipt).decode()
            if damage == "noEvidence":
                evidence = {}
                raw = data
            reply["result"] = {"id": shared_id, "kind": "file", "format": "omr",
                               "base64": base64.b64encode(raw).decode(), **evidence}
            if order == "launchReadFailure":
                reply = {"re": msg["id"], "ok": False, "code": "not_found"}
            damage = None
            if order == "launchSlowHello":
                send({"re": msg["id"] + 1, "ok": False})  # unrelated answer
                send(reply)
                send(pending_hello)
                continue
            if order in ("launchBadProof", "launchReadFailure"):
                send(reply)
                offer(id=shared_id, size=len(shared))  # a late fallback must never claim or boot
                continue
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
        elif name == "autoFinish":
            assert order == "launch" and launch_reads == 1 and not claimed and not read
            send(reply)
            start = time.monotonic()
            assert game.wait(timeout=6) == 0  # stdin stays open, no embed quit
            assert time.monotonic() - start >= 2.95
            return
        elif name == "finished":
            if launch:
                assert launch_reads == 1 and not claimed and not read
            else:
                assert claimed == read == expected
            send(reply)
            start = time.monotonic()
            game.stdin.write("embed quit\n")
            game.stdin.flush()
            assert game.wait(timeout=2) == 0
            elapsed = time.monotonic() - start
            print(f"OMC1 Watch quit to process exit {elapsed * 1000:.1f} ms")
            assert elapsed < 2
            return
        else:
            raise AssertionError(name)
        send(reply)
    raise AssertionError("game exited early")


for source, order in (("environment", "early"), ("hello", "early"), ("hello", "qt"),
                      ("hello", "late"), ("hello", "timeout"), ("hello", "launch"),
                      ("hello", "launchSlowHello"), ("hello", "launchBadProof"), ("hello", "launchReadFailure")):
    env = dict(os.environ, YOUGAME_STDIO="1", YOUGAME_GAME="relay-test", YOUGAME_STAGING="1")
    env.pop("YOUGAME_BUILD_ID", None)
    env.pop("YOUGAME_BUILD_SHA256", None)
    env.pop("YOUGAME_WATCH_SHARED", None)
    if order.startswith("launch"):
        env["OMC_KIT_LOG"] = "1"
    if source == "environment":
        env.update(YOUGAME_BUILD_ID="toy-build", YOUGAME_BUILD_SHA256="a" * 64)
    with tempfile.TemporaryDirectory(dir=".", prefix="watch push ") as folder:
        root = Path(folder).absolute()
        args = [sys.argv[1], str(root), order]
        with subprocess.Popen(args, env=env, stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE if order.startswith("launch") else None,
                              text=True, encoding="utf-8") as game:
            run(game, root, source, order)
            if game.stderr:
                lines = game.stderr.readlines()
                check(lines, "stdio relay available: ")
                assert not any("[omc-kit] notice: Couldn't verify" in line for line in lines)
                failed = [line.strip() for line in lines if "[omc-kit] WatchShared failed:" in line]
                expected = {"launchBadProof": "omc_archive_verify",
                            "launchReadFailure": "replayRead refused"}.get(order)
                assert failed == ([f"[omc-kit] WatchShared failed: {expected}"] if expected else []), failed
