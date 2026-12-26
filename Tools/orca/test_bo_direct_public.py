#!/usr/bin/env python3
# Copyright 2026 YouGame
# SPDX-License-Identifier: GPL-2.0-or-later
"""The public Brawl Online direct build (hers-full, live, PRODUCTION key) and nothing else.

  python3 Tools/orca/test_bo_direct_public.py        (standard library; cmake for the CMake rule)

Runs bundle-key-guard.py over every flavour, key and staging setting with made-up programs, the CMake
rule (CMake/OrcaBoDirect.cmake) over the same settings with cmake -P, and both package scripts'
argument checks with a stand-in cmake that stops before any build. Builds and starts nothing.
"""
import itertools
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
GUARD = os.path.join(HERE, "bundle-key-guard.py")
RULE = os.path.join(ROOT, "CMake", "OrcaBoDirect.cmake")
MAC = os.path.join(ROOT, "Tools", "orca-package-macos.sh")
LINUX = os.path.join(ROOT, "Tools", "orca-package-linux.sh")
# Public halves only, as the package scripts carry them.
PRODUCTION = "3b658bd504fde78f3ddd9bcb04a93a095df737fbbe657e83ba373f994cfcd87f"
STAGING = "8422b8b28b82aff024427d77e6c72a38d9ea75bcb6533fe706c61006f742c0ab"
OTHER = "0" * 63 + "1"
FLAVOURS = ("yougame", "hers", "hers-full")
LIVE_TEXT = b"https://brawlonline.net ORCA_BO_LIVE_TRANSPORT "


def clean_env(**extra):
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(("ORCA_", "CSC_", "APPLE_API_", "YOUGAME_"))}
    env.update(extra)
    return env


def on(value):
    return "ON" if value else "OFF"


class Guard(unittest.TestCase):
    def guard(self, *, flavour, live, staging_build, site, key, bo=True, program_live=None):
        with tempfile.TemporaryDirectory() as d:
            with open(os.path.join(d, "CMakeCache.txt"), "w") as f:
                f.write("ORCA_BUNDLE_TRUST_TEST_KEY:BOOL=OFF\nORCA_SIGNIN_PREVIEW:BOOL=OFF\n"
                        f"ORCA_BRAWL_ONLINE:BOOL={on(bo)}\nORCA_BO_SERVERS:STRING={flavour}\n"
                        f"ORCA_BO_LIVE:BOOL={on(live)}\nYOUGAME_STAGING:BOOL={on(site)}\n")
            program = os.path.join(d, "program")
            with open(program, "wb") as f:
                f.write(b"program " + key.encode() + b" " +
                        (LIVE_TEXT if (live if program_live is None else program_live) else b""))
            env = clean_env(ORCA_BUNDLE_PUBLIC_KEY=key, ORCA_STAGING_BUILD="1" if staging_build else "")
            return subprocess.run([sys.executable, GUARD, d, program], env=env,
                                  capture_output=True, text=True).returncode == 0

    def test_only_two_live_builds_pass(self):
        for flavour, staging_build, site, key, bo in itertools.product(
                FLAVOURS, (False, True), (False, True), ("", PRODUCTION, STAGING, OTHER), (False, True)):
            public = (flavour == "hers-full" and bo and not staging_build and not site and
                      key == PRODUCTION)
            hand_test = (flavour == "hers-full" and bo and staging_build and
                         (key == "" or (key == STAGING and site)))
            with self.subTest(flavour=flavour, staging_build=staging_build, site=site, key=key[:4], bo=bo):
                self.assertEqual(self.guard(flavour=flavour, live=True, staging_build=staging_build,
                                            site=site, key=key, bo=bo), public or hand_test)

    def test_a_live_program_behind_another_cache_is_refused(self):
        for flavour in FLAVOURS:
            self.assertFalse(self.guard(flavour=flavour, live=False, staging_build=False, site=False,
                                        key=PRODUCTION, program_live=True), flavour)

    def test_the_public_build_must_hold_the_live_transport(self):
        self.assertFalse(self.guard(flavour="hers-full", live=True, staging_build=False, site=False,
                                    key=PRODUCTION, program_live=False))

    def test_an_ordinary_production_build_still_passes(self):
        self.assertTrue(self.guard(flavour="yougame", live=False, staging_build=False, site=False,
                                   key=PRODUCTION, bo=False))


@unittest.skipUnless(shutil.which("cmake"), "needs cmake")
class CMakeRule(unittest.TestCase):
    def test_exactly_one_build(self):
        with tempfile.TemporaryDirectory() as d:
            script = os.path.join(d, "run.cmake")
            with open(script, "w") as f:
                f.write(f'include("{RULE}")\norca_bo_direct_public(r)\nmessage("R=${{r}}")\n')
            for flavour, bo, live, site, staging, key in itertools.product(
                    FLAVOURS, (0, 1), (0, 1), (0, 1), ("", "0", "1"), ("", PRODUCTION, STAGING, OTHER)):
                want = (flavour == "hers-full" and bo and live and not site and staging != "1" and
                        key == PRODUCTION)
                out = subprocess.run(
                    ["cmake", f"-DORCA_BO_SERVERS={flavour}", f"-DORCA_BRAWL_ONLINE={on(bo)}",
                     f"-DORCA_BO_LIVE={on(live)}", f"-DYOUGAME_STAGING={on(site)}",
                     f"-DORCA_BUNDLE_PUBLIC_KEY={key}", "-P", script],
                    env=clean_env(ORCA_STAGING_BUILD=staging), capture_output=True, text=True)
                with self.subTest(flavour=flavour, bo=bo, live=live, site=site, staging=staging, key=key[:4]):
                    self.assertIn(f"R={on(want)}", out.stderr + out.stdout)

    def test_both_gates_use_the_rule(self):
        for path in ("Source/Core/Core/CMakeLists.txt", "Source/Core/Core/Orca/BrawlOnline/CMakeLists.txt"):
            with open(os.path.join(ROOT, path)) as f:
                text = f.read()
            self.assertIn("orca_bo_direct_public(_orca_bo_direct_public)", text)
            self.assertIn("AND NOT _orca_bo_direct_public) OR", text)


class Package:
    """The checks both scripts share. SCRIPT is the script, FAKES the tools it only looks for."""
    SCRIPT = ""
    FAKES = ()
    UNAME = None

    def package(self, **settings):
        """The script's arguments to cmake, or None when it refused before calling it."""
        with tempfile.TemporaryDirectory() as d:
            tools = os.path.join(d, "bin")
            os.mkdir(tools)
            log = os.path.join(d, "cmake.args")
            for name in ("cmake", "ninja"):
                with open(os.path.join(tools, name), "w") as f:
                    f.write(f'#!/bin/sh\nprintf "%s\\n" "$@" >"{log}"\nexit 99\n')
                os.chmod(os.path.join(tools, name), 0o755)
            for name in self.FAKES + (("uname",) if self.UNAME else ()):
                with open(os.path.join(tools, name), "w") as f:
                    f.write("#!/bin/sh\n" + (self.UNAME if name == "uname" else "exit 0") + "\n")
                os.chmod(os.path.join(tools, name), 0o755)
            env = clean_env(ORCA_UNSIGNED_ONLY="1", ORCA_CCACHE="0", **settings)
            env["PATH"] = tools + os.pathsep + env["PATH"]
            subprocess.run(["bash", self.SCRIPT, os.path.join(d, "build"), os.path.join(d, "out")], env=env,
                           capture_output=True, text=True)
            if not os.path.exists(log):
                return None
            with open(log) as f:
                return f.read().splitlines()

    def test_the_public_build(self):
        args = self.package(ORCA_BO_HERS_FULL_LIVE="1", ORCA_BUNDLE_PUBLIC_KEY=PRODUCTION)
        self.assertIsNotNone(args)
        for arg in ("-DORCA_BO_LIVE=ON", "-DORCA_BO_SERVERS=hers-full", "-DORCA_BRAWL_ONLINE=ON",
                    "-DYOUGAME_STAGING=OFF"):
            self.assertIn(arg, args)
        self.assertNotIn("-DYOUGAME_STAGING=ON", args)
        own = self.package(ORCA_BO_HERS_FULL_LIVE="1", ORCA_BO_OWN_ENGINE="1", ORCA_BUNDLE_PUBLIC_KEY=PRODUCTION)
        self.assertIn("-DORCA_BO_OWN_ENGINE=ON", own or [])
        self.assertNotIn("-DYOUGAME_STAGING=ON", own or [])

    def test_the_twin_cannot_be_live(self):
        args = self.package(ORCA_BO_OWN_ENGINE="1", ORCA_STAGING_BUILD="1", ORCA_BUNDLE_PUBLIC_KEY=STAGING)
        self.assertIn("-DORCA_BO_LIVE=OFF", args or [])
        self.assertNotIn("-DORCA_BO_LIVE=ON", args or [])

    def test_refusals_stay(self):
        for settings in (
                dict(ORCA_BO_HERS_FULL_LIVE="1"),
                dict(ORCA_BO_HERS_FULL_LIVE="1", ORCA_BUNDLE_PUBLIC_KEY=OTHER),
                dict(ORCA_BO_HERS_FULL_LIVE="1", ORCA_BUNDLE_PUBLIC_KEY=STAGING),
                dict(ORCA_BO_HERS_FULL_LIVE="1", ORCA_BUNDLE_PUBLIC_KEY=PRODUCTION, ORCA_STAGING_BUILD="1"),
                dict(ORCA_BO_OWN_ENGINE="1", ORCA_BUNDLE_PUBLIC_KEY=PRODUCTION, ORCA_STAGING_BUILD="1"),
                dict(ORCA_BO_OWN_ENGINE="1", ORCA_BUNDLE_PUBLIC_KEY=PRODUCTION)):
            with self.subTest(**settings):
                self.assertIsNone(self.package(**settings))

    def test_an_ordinary_build_is_never_live(self):
        args = self.package(ORCA_BUNDLE_PUBLIC_KEY=PRODUCTION)
        self.assertIn("-DORCA_BO_LIVE=OFF", args or [])
        self.assertNotIn("-DORCA_BO_LIVE=ON", args or [])


@unittest.skipUnless(sys.platform == "darwin", "the Mac package script runs on a Mac")
class MacPackage(Package, unittest.TestCase):
    SCRIPT = MAC

    def test_never_an_internal_build(self):
        self.assertIsNone(self.package(ORCA_BO_HERS_FULL_LIVE="1", ORCA_BUNDLE_PUBLIC_KEY=PRODUCTION,
                                       ORCA_INTERNAL="1"))


@unittest.skipIf(sys.platform == "win32", "needs a Unix shell")
class LinuxPackage(Package, unittest.TestCase):
    SCRIPT = LINUX
    FAKES = ("pkg-config", "zip", "readelf", "objdump", "objcopy", "strip", "strings")
    UNAME = 'case "$1" in -m) echo x86_64 ;; *) echo Linux ;; esac'

    def test_a_staging_live_build_is_never_a_release(self):
        self.assertIsNone(self.package(
            ORCA_BO_HERS_FULL_LIVE="1", ORCA_BUNDLE_PUBLIC_KEY=STAGING, ORCA_STAGING_BUILD="1",
            ORCA_VERSION="0.0.1", ORCA_SOURCE_URL="https://example.invalid/x"))


if __name__ == "__main__":
    unittest.main()
