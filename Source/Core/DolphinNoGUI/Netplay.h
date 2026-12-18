// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <memory>
#include <string>

struct BootParameters;
class Platform;

// Orca netplay (Core/Orca/Netplay.h, ORCA.md "Netplay"): Dolphin's own delay-based NetPlay for any
// GameCube or Wii game, with no dialog. The YouGame room finds the players and carries NetPlay's
// ENet datagrams (direct link first, relay fallback); a loopback tunnel in this process joins the
// two. The game boots from the main loop once the host starts it.
namespace OrcaNetplay
{
// Boots the game the way MainNoGUI does; true once it booted. Main thread.
using BootFn = std::function<bool(std::unique_ptr<BootParameters>)>;

// Opens the room for `disc` and hooks the main loop. False (with an error line) when it can't.
bool Begin(Platform& platform, const std::string& disc, BootFn boot);
// True while a player joining mid-game restarts the game: its core stops without ending Orca.
bool Restarting();
// After the main loop: leaves NetPlay and the room.
void End();
}  // namespace OrcaNetplay
