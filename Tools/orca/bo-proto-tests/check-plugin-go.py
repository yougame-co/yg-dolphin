#!/usr/bin/env python3
# Copyright 2026 YouGame
# SPDX-License-Identifier: GPL-2.0-or-later
"""On Linux, check the removal decision from the same game-code tree used to build PPOnline.rel."""

import subprocess
import sys
import tempfile
from pathlib import Path


def check(game_code: Path) -> None:
    source = (game_code / "PPOnline/source/online_match.cpp").read_text()

    def section(start: str, end: str) -> str:
        at = source.index(start)
        return source[at : source.index(end, at)]

    # Compile the plugin's reads and its actual decision, substituting only the objects that
    # normally surround them. A private mapping at guest addresses lets the reads stay unchanged.
    cpp = """
#include <cassert>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <sys/mman.h>
using u8 = uint8_t;
using u32 = uint32_t;
using s32 = int32_t;
"""
    cpp += section("static bool isPtr(u32 p)", "\n") + "\n"
    cpp += section("static s32 fighterStatus(u32 fighter)", "\n    }") + "\n}\n"
    cpp += section("static const s32 STATUS_ENTRY", "\n    }") + "\n}\n"
    cpp += """
bool removeNow(bool dropped, bool quit, bool out) {
    constexpr u32 p = 1, fighter = 0x80001000;
    struct { bool gone[2]; } se{{false, dropped}};
    struct { u32 scratch[16]; } dbg{};
    bool tested = false;
"""
    cpp += section("bool leaving = (se.gone[p]", "if (leaving) {")
    cpp += """
    return leaving;
}

int main() {
    void* base = reinterpret_cast<void*>(0x80000000);
    // This is only a hint. Never replace an existing mapping.
    assert(mmap(base, 0x600000, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == base);
    auto word = [](uintptr_t p) -> u32& { return *reinterpret_cast<u32*>(p); };
    word(0x80001060) = 0x80002000; // fighter -> accesser -> modules -> status
    word(0x800020D8) = 0x80003000;
    word(0x80003070) = 0x80004000;
    word(0x805A0060) = 0x80005000; // scene manager -> scene -> operator -> name
    word(0x80005004) = 0x80006000;
    word(0x80006048) = 0x80007000;
    word(0x80007000) = 0x80008000;
    strcpy(reinterpret_cast<char*>(0x80008000), "OperatorGo");
    for (int state : {0, 1, 2, 3, 4, 5, 3, 4}) { // includes a rollback across GO
        *reinterpret_cast<u8*>(0x80007040) = state;
        word(0x80004034) = 0x10E;
        assert(!removeNow(true, false, false));
        word(0x80004034) = 0;
        assert(removeNow(true, false, false) == (state >= 4));
        assert(removeNow(false, true, false) == (state >= 4));
        assert(removeNow(false, false, true) == (state >= 4));
        assert(!removeNow(false, false, false));
    }
    word(0x80006048) = 0; // operator already gone
    assert(removeNow(true, false, false));
}
"""
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "check-go"
        subprocess.run(
            ["c++", "-std=c++17", "-Wno-int-to-pointer-cast", "-x", "c++", "-", "-o", exe],
            input=cpp, text=True, check=True,
        )
        subprocess.run([exe], check=True)
    print("PASS PPOnline stock removal at GO")


if __name__ == "__main__":
    check(Path(sys.argv[1]))
