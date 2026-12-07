// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// This player's controller, and a controller reading as the game's own pad structure. The
// conversion is ported from Brawl Online's core.

#pragma once

#include <array>
#include <cstddef>
#include <optional>
#include <span>

#include "Common/CommonTypes.h"

struct GCPadStatus;

namespace Omc
{
// OMC_BPP0_PAD_BYTES: this header is also for code without libomc.
inline constexpr std::size_t PAD_BYTES = 64;

// This run plays contract matches and the player's own serial ports are set to the GameCube adapter
// (the YouGame app sets them before it starts the game). The session's ports are always standard
// controllers, so the adapter is read here.
bool WantsAdapter();

// Menus: the app's controller or the adapter's, or nullopt for Dolphin's own mapping.
std::optional<GCPadStatus> MenuPad();

// While a match stands still and nothing reads the controller: Z and Start held for a second count
// as Escape, as they do in MenuPad. CPU thread only.
void WatchMenuCombo();

// This player has something to play with, the keyboard included. Wii Remotes don't count: a match's
// ports are GameCube controllers. Any thread.
bool HasController();

// Call once per frame, from the CPU thread.
GCPadStatus ReadLocalPad();

// `layout`: the port's button layout (omc_bpp0_setup::pad_layout).
std::array<u8, PAD_BYTES> GamePad(const GCPadStatus& status, std::span<const u8, 12> layout);
}  // namespace Omc
