#!/usr/bin/env python3
# Copyright 2026 YouGame
# SPDX-License-Identifier: GPL-2.0-or-later
"""Release packages must disable and exclude the scripted virtual-clock signer."""

from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


class BundleKeyGuardTests(unittest.TestCase):
    def test_diagnostic_guards(self):
        guard = Path(__file__).with_name("bundle-key-guard.py")
        base = ("ORCA_BUNDLE_TRUST_TEST_KEY:BOOL=OFF\nORCA_SIGNIN_PREVIEW:BOOL=OFF\n"
                "ORCA_BO_LIVE:BOOL=OFF\n")
        with tempfile.TemporaryDirectory() as tmp:
            cache = Path(tmp) / "CMakeCache.txt"
            program = Path(tmp) / "Orca.exe"

            def check(option, data):
                cache.write_text(base + option + "\n")
                program.write_bytes(data)
                return subprocess.run([sys.executable, guard, tmp, program], env={},
                                      capture_output=True, text=True)

            for name, marker, reason, other in (
                ("ORCA_VCLOCK_TEST", b"YG_VCLOCK_SCRIPT", "virtual-clock test signer",
                 "ORCA_DIAG_ENV_OVERRIDE"),
                ("ORCA_DIAG_ENV_OVERRIDE", b"ORCA_DIAG_ENV_OVERRIDE",
                 "diagnostic environment overrides", "ORCA_VCLOCK_TEST"),
            ):
                prefix = other + ":BOOL=OFF\n"
                off = name + ":BOOL=OFF"
                self.assertEqual(check(prefix + off, b"clean").returncode, 0)
                for option, data in (("", b"clean"), (name + ":BOOL=ON", b"clean"),
                                     (off + "X", b"clean"), (off, b"bin\0" + marker + b"\0ary")):
                    with self.subTest(option=option, data=data):
                        result = check(prefix + option, data)
                        self.assertEqual(result.returncode, 1)
                        self.assertIn(reason, result.stderr)


if __name__ == "__main__":
    unittest.main()
