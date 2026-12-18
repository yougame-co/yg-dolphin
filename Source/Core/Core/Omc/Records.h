// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Online match records (.omr) and --omc-replay, which plays one back.
//
// With the app or signed in standalone, without OMC_OUT, the record and its .receipt go to
//   <data>/Online/Records/<UTC yyyymmdd-hhmmss>-<YouGame room, or "local">.omr
// For the app's sandboxed user-listings/<listing> profiles, <data> is the writable profile
// itself. For other layouts, including -u <data>/User, it is the parent of the user folder.
//
// --omc-replay <file.omr> plays that record with no network and closes at its end (Replay.cpp). It
// needs only the normal launch's disc, launcher and SD card: the menus to the Versus setup are
// driven by the harness (Rollback/Harness.h) from steps built in here, the kit's
// Tools/orca/omc/menus.txt, and the replay's own result goes to a folder that is deleted after.

#pragma once

#include <ctime>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// libomc's (omc/record.h), declared here so the program's own code needs no libomc headers.
extern "C" {
typedef struct omc_record omc_record;
}

namespace Omc::Records
{
// Live should choose a path per match. Standalone sign-in is checked at match end.
bool KeepEveryMatch();
// The path above for the given user directory. The room keeps letters,
// digits, '-' and '_' (anything else becomes '_'), at most 64 of them; with none it is "local".
std::string DefaultPath(std::string_view user_dir, std::string_view room, std::time_t now);
// DefaultPath with its folder made, or empty for a standalone guest or a filesystem failure.
std::string ForMatchEndingNow(std::string_view room);

// Whole records to and from files, with UTF-8 paths on every system. Load: null when unreadable.
bool Save(const omc_record* record, const std::string& path);
omc_record* Load(const std::string& path);

// Takes "--omc-replay <file>" or "--omc-replay=<file>" out of `args` (args[0] is the program; "--"
// ends the options). Returns the file, empty when the option isn't there, or nullopt with `error`.
std::optional<std::string> TakeReplayArgument(std::vector<char*>* args, std::string* error);

// The harness's input script from the title screen to the Versus setup (Rollback/Harness.h).
extern const std::string_view REPLAY_MENUS;

// Sets this process up to play `record` alone. Call on the main thread before anything boots.
// Returns the folder to delete when the run ends, or nullopt with `error`.
std::optional<std::string> PrepareReplay(const std::string& record, std::string* error);
}  // namespace Omc::Records
