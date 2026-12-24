"""Check the actual stderr lines the app keeps. Never echo a rejected line."""
# SPDX-License-Identifier: MIT OR Apache-2.0
import os
import re
import subprocess
import sys
import tempfile


def check(lines, *required):
    messages = [line.partition("[omc-kit] ")[2].rstrip("\r\n")
                for line in lines if "[omc-kit] " in line]
    for message in messages:
        # Include compressed IPv6 (::), full IPv6 and bracketed endpoints.
        if re.search(r"[/\\@]|(?:[0-9]{1,3}\.){3}[0-9]{1,3}|::|(?:[0-9a-fA-F]+:){2}|[\w.\]-]:[0-9]", message):
            raise AssertionError("private data in a captured kit diagnostic")
    for prefix in required:
        if not any(message.startswith(prefix) for message in messages):
            raise AssertionError("missing diagnostic: " + prefix)


if __name__ == "__main__":
    find, watch = sys.argv[1:]

    def capture(command, mode="1v1"):
        env = dict(os.environ, OMC_KIT_LOG="1", OMC_KIT_SELFTEST=mode)
        with tempfile.TemporaryDirectory(dir=".") as root:
            return subprocess.run(command, cwd=root, env=env, check=True, stderr=subprocess.PIPE,
                                  text=True, encoding="utf-8").stderr.splitlines()

    check(capture([find, "--notices"]), "notice: Looking", "notice: [redacted]", "find: ")
    check(capture([watch]), "SelfTest(1v1):", "PatchHooks:", "over: Replay finished")
    for value in ("folder/file", r"folder\file", "192.0.2.10", "2001:db8::1",
                  "1:2:3:4:5:6:7:8", "host.test:443", "player@example.test"):
        check(capture([watch], value), "SelfTest([redacted]):")
