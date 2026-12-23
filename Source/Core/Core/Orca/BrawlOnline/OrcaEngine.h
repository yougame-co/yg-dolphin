// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Orca as the Brawl Online core's engine (BrawlOnline::Engine; ORCA_BRAWL_ONLINE builds only).
// This header carries none of the core's headers: Orca's own files include it.

#pragma once

namespace Orca::BoMode
{
// Makes Orca the core's engine. Already done when the program loads; Core::Init calls it too (that
// call also keeps the engine's file linked in). Harmless with BO mode off: nothing calls the
// engine then.
void RegisterEngine();
}  // namespace Orca::BoMode
