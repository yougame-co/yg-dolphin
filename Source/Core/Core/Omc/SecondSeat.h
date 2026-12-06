// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// The character select starts a match only for two players, and the other one is on another machine.
// While one is connected, the second port joins and takes a fighter by itself. Their own pick replaces
// it when the match is set up (Picks.h). The results wait for the second seat too.

#pragma once

#include <optional>

struct GCPadStatus;

namespace Omc
{
class Guest;

namespace SecondSeat
{
constexpr int PORT = 1;

// Once a frame, outside a match. CPU thread, as Pad. `played`: the last match was against them.
void Frame(const Guest& g, bool connected, bool played);
std::optional<GCPadStatus> Pad();
}  // namespace SecondSeat
}  // namespace Omc
