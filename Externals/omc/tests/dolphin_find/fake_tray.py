"""Run the real local SDK transport with a fake tray and the offline online library."""
# SPDX-License-Identifier: MIT OR Apache-2.0
import json
import os
import socket
import subprocess
import sys
import tempfile
import threading

game = sys.argv[1]
for key in ("YOUGAME_STDIO", "YOUGAME_BRIDGE", "YOUGAME_STAGING", "YOUGAME_GAME"):
    os.environ.pop(key, None)
os.environ["YOUGAME_AGENT_TEST"] = "1"
with tempfile.TemporaryDirectory(dir=os.getcwd()) as folder:
    os.chdir(folder)
    os.environ["XDG_RUNTIME_DIR"] = os.getcwd()
    channel = "yougame-staging-" + str(os.getuid())
    os.mkdir(channel, 0o700)
    with socket.socket(socket.AF_UNIX) as server:
        server.bind(channel + "/sdk-v1.sock")
        server.listen()
        server.settimeout(4)
        if len(sys.argv) == 2:
            # A typed guest join waits. The player then signs in to the app and accepts an invite.
            log = open("log", "w+")
            with subprocess.Popen([game, "--room-hello"], stdout=subprocess.PIPE, stderr=log,
                                  env={**os.environ, "OMC_KIT_LOG": "1"}) as child:
                conn, _ = server.accept()
                with conn, conn.makefile("rb") as stream:
                    conn.settimeout(8)
                    result = {"app": True, "signedIn": False, "siteUrl": "https://staging.yougame.co"}

                    def answer_hellos():
                        for line in stream:
                            asked = json.loads(line[3:])
                            if asked.get("type") == "hello":
                                conn.sendall(b"yg " + json.dumps({"re": asked["id"], "ok": True,
                                                                  "result": result}).encode() + b"\n")

                    threading.Thread(target=answer_hellos, daemon=True).start()
                    assert child.stdout.readline() == b"guest\n"
                    result.update(signedIn=True, player={"id": "p1", "name": "Blue"},
                                  netBroker={"mode": "yougame"}, room="friend01", invite="invite-1")
                    conn.sendall(b'yg {"push":{"type":"signedIn"}}\n')
                    assert child.wait(timeout=9) == 0
            log.seek(0)
            typed, _, after = log.read().partition("join: a room code, 6 characters")
            assert "app: a friend's room (hello)" in after and "join: a room from the app" in after
            log.close()
            os.chdir("..")
            sys.exit()
        unconfigured, invalid = sys.argv[2:]
        for exe in (unconfigured, invalid):
            subprocess.run([exe, "--no-client"], check=True, timeout=2)
        for marker in ("YOUGAME_STDIO", "YOUGAME_BRIDGE"):
            subprocess.run([game, "--no-client"], env={**os.environ, marker: "legacy"},
                           check=True, timeout=2)
        with subprocess.Popen([game, "--tray"]) as child:
            conn, _ = server.accept()
            with conn, conn.makefile("rb") as stream:
                conn.settimeout(3)
                line = stream.readline()
                assert line.startswith(b"yg ")
                hello = json.loads(line[3:])
                assert hello["type"] == "hello" and hello["game"] == "tray-test"
                assert hello["channel"] == 1 and hello["engine"] == "omc-dolphin"
                assert hello["connects"] == 1 and "replays" in hello["caps"]
                reply = {"re": hello["id"], "ok": True, "result": {"app": True, "signedIn": False,
                         "siteUrl": "https://staging.yougame.co"}}
                conn.sendall(b'yg-pads {"seq":1,"pads":[{"slot":0,"lx":32767}]}\n'
                             + b"yg " + json.dumps(reply).encode() + b"\n")
                conn.sendall(b'yg {"push":{"type":"signedIn"}}\n')
                again = json.loads(stream.readline()[3:])
                assert again["type"] == "hello" and again["game"] == "tray-test"
                assert again["id"] != hello["id"]
                reply["re"] = again["id"]
                reply["result"].update(signedIn=True, netBroker={"mode": "yougame"})
                conn.sendall(b"yg " + json.dumps(reply).encode() + b"\n")
                assert child.wait(timeout=4) == 0
                assert not stream.readline(), "duplicate hello after signedIn"
    # Linux also checks /run/user even with an isolated XDG_RUNTIME_DIR.
    if not (sys.platform.startswith("linux") and
            os.path.exists(f"/run/user/{os.getuid()}/yougame-staging/sdk-v1.sock")):
        subprocess.run([game, "--no-tray"], check=True, timeout=4)
    os.chdir("..")
