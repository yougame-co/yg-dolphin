// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// The select screens of an online match, when it won't happen. Each player picks on their own
// screens, so the other player can be gone, or still picking, while this one is done. Then no match
// starts: this player is taken back out of the select screens to the main menu, as holding B would,
// and told why. Waiting for the other player's picks has no time limit while their link lives;
// libomc says when it is gone (7 s with no packet).

#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "Common/CommonTypes.h"

struct GCPadStatus;

namespace Omc
{
class Guest;

namespace SelectExit
{
// The longest the way out may take; then the controller is the player's again.
constexpr u32 LIMIT_FRAMES = 900;

enum class Screen
{
  Other,
  Characters,
  Stages,
};

// The buttons on the way out, `frame` frames after it began. Pure.
u16 Buttons(Screen screen, u32 frame);

// The other player, as their game names them, or "The other player". Pure.
std::string Them(std::string_view name);
// While this side waits for the other player's picks. `menu`: Escape opens the online menu. Pure.
std::string WaitingText(std::string_view them, bool menu);

// From the main menu's next frame on, nothing; any thread.
void Start();
void Stop();
bool Active();
// Once a frame, CPU thread.
void Frame(const Guest& g);
// Port 0's controller while it is under way.
std::optional<GCPadStatus> Pad();
}  // namespace SelectExit
}  // namespace Omc
