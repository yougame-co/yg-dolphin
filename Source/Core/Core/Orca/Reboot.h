// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Booting again in the same process: an embedder (a game's own online code built into Orca) asks
// for the running game to stop and another boot to start, in the same window, with some of Orca's
// environment switches changed first (ORCA_SESSION, ORCA_PROFILE: Profile.h reads them at boot).
//
// Only a frontend that supports it (DolphinNoGUI, which calls SetSupported) takes a request; it
// stops emulation, applies the environment, boots `path` and runs its main loop again.

#pragma once

#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Orca::Reboot
{
struct Request
{
  // The file to boot (a disc image, .dol or .elf), as on the command line.
  std::string path;
  // Environment variables set before the boot; an empty value unsets the variable.
  std::vector<std::pair<std::string, std::string>> env;
  // Runs on the frontend's thread once the old game has shut down, before the boot (for settings
  // the next boot reads, such as which SD card image to use). Optional.
  std::function<void()> prepare;
  // For the log.
  std::string reason;
};

// The frontend can boot again (DolphinNoGUI, behind a test switch).
void SetSupported(bool supported);
bool Supported();
// How the frontend stops the running game for a request (any thread). Ask calls it.
void SetStopper(std::function<void()> stopper);

// What the process booted first, so a session can return to it. Set by the frontend.
void SetFirstBoot(std::string path);
std::string FirstBoot();

// Any thread: asks for `request`. False when the frontend can't boot again, the path is empty, or
// a request is already waiting. Stops the running game through the frontend's stopper.
bool Ask(Request request);
// The frontend, once emulation has stopped: the waiting request, if any.
std::optional<Request> Take();
// A request is waiting.
bool Pending();

// Sets or unsets (empty value) an environment variable for this process.
void SetEnv(const std::string& name, const std::string& value);
}  // namespace Orca::Reboot
