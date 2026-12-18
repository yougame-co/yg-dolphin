#!/usr/bin/env python3
# Copyright 2026 YouGame
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the diagnostic startup hook and a live wait without starting Dolphin."""

from pathlib import Path
import subprocess
import tempfile
import unittest


class PresentDiagTest(unittest.TestCase):
    def test_startup_and_wait(self):
        root = Path(__file__).resolve().parents[2]
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "test"
            source = Path(tmp) / "test.cpp"
            source.write_text(r"""
#include "DolphinNoGUI/DiagOverrides.h"
#include "Common/OrcaPresentDiag.h"
#include <cassert>

using namespace Orca::PresentDiag;
__attribute__((constructor(101))) static void Early() { ApplyOverrides(); }
static const bool before_main = std::getenv("YG_DUAL_CORE") &&
                                std::string_view(std::getenv("YG_DUAL_CORE")) == "0";

int main()
{
  assert(before_main);
  assert(std::string_view(std::getenv("ORCA_TEST_COMMANDS")) == "1");
  assert(std::string_view(std::getenv("ORCA_GPU_IDLE_SLEEP")) == "0");
  assert(std::string_view(std::getenv("YG_OTHER")) == "private-value");
  assert(!std::getenv("UNRELATED"));
  assert(!std::getenv("XORCA_TEST"));
  assert(!std::getenv("YG_BAD-NAME"));
  {
    Wait hold(fifo);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    assert(fifo.Milliseconds() >= 9);
    assert(swap.Milliseconds() == 0);
  }
  assert(fifo.Milliseconds() >= 9);
}
""")
            subprocess.run(["c++", "-std=c++20", "-pthread", "-DORCA_DIAG_ENV_OVERRIDE",
                            "-I", str(root / "Source/Core"), str(source), "-o", str(exe)],
                           check=True)
            commands = ("1 env:YG_DUAL_CORE=0;ORCA_GPU_IDLE_SLEEP=0;UNRELATED=0;XORCA_TEST=1;"
                        "YG_BAD-NAME=1;malformed env:YG_OTHER=private-value")
            result = subprocess.run([exe], env={"ORCA_TEST_COMMANDS": commands, "YG_DUAL_CORE": "1"},
                                    check=True, capture_output=True, text=True)
            self.assertIn("applied YG_DUAL_CORE=0", result.stderr)
            self.assertIn("applied ORCA_GPU_IDLE_SLEEP=0", result.stderr)
            self.assertIn("applied YG_OTHER=set", result.stderr)
            self.assertNotIn("private-value", result.stderr)
            self.assertEqual(result.stderr.count("rejected"), 4)


if __name__ == "__main__":
    unittest.main()
