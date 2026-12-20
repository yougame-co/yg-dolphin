"""Exercise Find and placement on the same pipe. No broker mode substitution."""
# SPDX-License-Identifier: MIT OR Apache-2.0
import json
import os
import subprocess
import sys

exe, mode = sys.argv[1:]
env = dict(os.environ, YOUGAME_STDIO="1", YOUGAME_GAME="relay-test", YOUGAME_STAGING="1",
           YOUGAME_EMBED="1", YOUGAME_AGENT_TEST="1", YOUGAME_AGENT_COPY="1", OMC_KIT_LOG="1")
seen = []
with subprocess.Popen([exe, mode], env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                      text=True, encoding="utf-8") as game:
    for line in game.stdout:
        if not line.startswith("yg "):
            continue
        request = json.loads(line[3:])
        name = request.get("type")
        if not name:
            assert not any(c.startswith("omc1:") for c in request.get("caps", []))
            continue
        if name == "hello":
            assert not seen and "replays" not in request.get("caps", [])
            game.stdin.write("embed rect 1 2 375 240\n")
            result = {"game": {"id": "g", "slug": "relay-test"}, "app": True,
                      "siteUrl": "https://staging.yougame.co"}
            if mode != "offline":
                result["netBroker"] = {"mode": mode}
        elif name == "mpTicket":
            assert seen == ["hello"] and request["id"] >= 0x100000000000
            game.stdin.write("embed hide\n")
            result = {"ticket": "offline-fixture"}
        elif name == "playerSeat":
            assert seen == ["hello", "mpTicket"] and request["id"] >= 0x100000000000
            seen.append(name)
            game.stdin.write("embed show\nembed quit\n")
            game.stdin.flush()
            break
        else:
            assert name != "signIn"
            continue
        seen.append(name)
        answer = {"re": request["id"], "ok": True, "result": result}
        game.stdin.write("yg " + json.dumps(answer, separators=(",", ":")) + "\n")
        game.stdin.flush()
    assert seen == (["hello"] if mode == "offline" else ["hello", "mpTicket", "playerSeat"]), (mode, seen)
    assert game.wait(timeout=5) == 0
