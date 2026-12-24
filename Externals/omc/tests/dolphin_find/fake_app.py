"""Exercise Find and placement on the same pipe. No broker mode substitution."""
# SPDX-License-Identifier: MIT OR Apache-2.0
import json
import os
import subprocess
import sys
import time

exe, mode = sys.argv[1:3]
pool_first = sys.argv[3:] == ["1"]
env = dict(os.environ, YOUGAME_STDIO="1", YOUGAME_GAME="relay-test", YOUGAME_STAGING="1",
           YOUGAME_EMBED="1", YOUGAME_AGENT_TEST="1", YOUGAME_AGENT_COPY="1", OMC_KIT_LOG="1")
offline = mode in ("offline", "no-broker")
seen = []
account = mode in ("shared", "signed-out", "notHere")
retried = ["hello", "mpTicket", "mpTicket"]
with subprocess.Popen([exe, mode], env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                      text=True, encoding="utf-8") as game:
    for line in game.stdout:
        if not line.startswith("yg "):
            continue
        request = json.loads(line[3:])
        name = request.get("type")
        if not name:
            versions = [c for c in request.get("caps", []) if c.startswith("omc1:")]
            assert versions == (["omc1:0"] if mode == "omc1" else [])
            continue
        if name == "hello":
            assert not seen and "replays" not in request.get("caps", [])
            assert "game" not in request and "channel" not in request
            game.stdin.write("embed rect 1 2 375 240\n")
            if mode in ("watch", "match"):
                seen.append(name)
                break
            result = {"game": {"id": "g", "slug": "relay-test"}, "app": True,
                      "siteUrl": "https://staging.yougame.co"}
            if not offline:
                result["netBroker"] = {"mode": "yougame" if mode == "omc1" or account else mode}
        elif name == "mpTicket":
            assert request["id"] >= 0x100000000000
            if mode == "notHere" and seen == retried[:2]:
                assert 2 <= time.monotonic() - refused_at < 3.75
            else:
                assert seen == ["hello"]
            if account:
                assert request.get("own_mm") == (None if pool_first else "example")
                assert request["mode"] == "unranked" and "guest" not in request
                assert request["lobby"]["compatibility"] == "omc-0:toy"
            assert request["omc_fingerprint"] == "a" * 64
            if mode == "notHere" and seen == ["hello"]:
                seen.append(name)
                refusal = {"re": request["id"], "ok": False, "code": "notHere",
                           "error": "Try again in a moment.", "retryAfter": 2}
                refused_at = time.monotonic()
                game.stdin.write("yg " + json.dumps(refusal) + "\n")
                game.stdin.flush()
                continue
            if mode == "signed-out":
                seen.append(name)
                refusal = {"re": request["id"], "ok": False, "code": "signed_out",
                           "error": "Sign in to YouGame to play online."}
                game.stdin.write("yg " + json.dumps(refusal) + "\n")
                game.stdin.flush()
                continue
            game.stdin.write("embed hide\n")
            result = {"ticket": "offline-fixture"}
        elif name == "playerSeat" and mode == "omc1":
            assert seen == ["hello"] and request["profile"] == "toy@0" and request["seat"] == 0
            result = {}  # Have native make its local test delegation.
        elif name == "mpFriendRoom" and mode == "omc1":
            assert request["room"] == "abcdef" and request["queue"] == "private"
            assert request["mode"] == "2v2" and request["players"] == 4
            assert request["omc_major"] == 1 and request["omc_minor"] == 0
            assert request["lobby"]["compatibility"] == "omc-1:toy"
            seen.append(name)
            break
        elif name == "playerSeat":
            assert seen == (retried if mode == "notHere" else ["hello", "mpTicket"])
            assert request["id"] >= 0x100000000000
            assert request["profile"] == "toy@0"
            seen.append(name)
            game.stdin.write("embed show\n")
            break
        else:
            assert name != "signIn"
            continue
        seen.append(name)
        answer = {"re": request["id"], "ok": True, "result": result}
        game.stdin.write("yg " + json.dumps(answer, separators=(",", ":")) + "\n")
        game.stdin.flush()
    assert seen == (["hello"] if offline or mode in ("watch", "match") else
                    retried + ["playerSeat"] if mode == "notHere" else
                    ["hello", "mpTicket"] if mode == "signed-out" else
                    ["hello", "playerSeat", "mpFriendRoom"] if mode == "omc1" else
                    ["hello", "mpTicket", "playerSeat"]), (mode, seen)
    if offline or mode == "signed-out":
        assert game.wait(timeout=5) == 0
    else:
        start = time.monotonic()
        game.stdin.write("embed quit\nembed quit\n")
        game.stdin.flush()
        assert game.wait(timeout=2) == 0
        elapsed = time.monotonic() - start
        print(f"{mode} quit to process exit {elapsed * 1000:.1f} ms")
        assert elapsed < 2
