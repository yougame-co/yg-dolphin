// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

namespace Orca::HiddenStart
{
// Part of a start the player has no use for: the window stays black, nothing is heard, and the
// game runs as fast as this machine can, without the time a Wii's storage would take. Host state
// only, never for a match. CPU thread; Active on any thread.
void Begin();
void End();
bool Active();
}  // namespace Orca::HiddenStart
