// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <string>
#include <string_view>

// Her matchmaker's refusals on screen. The game answers a refused hello or ticket ("Close Dolphin
// and update to 0.2.53") with its error sound only; the player never sees why. BO mode's shell frame
// polls the rooms connection's and the search's errors and shows each new one as an overlay notice,
// and logs it plainly.
namespace Orca::BrawlOnline::Refusal
{
// What the overlay says for her server's refusal text `error`: an update refusal names the version
// her text asks for; any other refusal is shown as she wrote it. nullopt for an empty text.
std::optional<std::string> NoticeFor(std::string_view error);

// Once a second at most (CPU thread, BO mode's shell frame): reads the rooms connection's error
// (Rooms::Status "connection_error") and a failed search's (Client::GetMatchState), and shows and
// logs each that changed. A cleared error is forgotten, so the same refusal later shows again.
void Poll();
// Tests: forget what was shown.
void ResetForTests();
}  // namespace Orca::BrawlOnline::Refusal
