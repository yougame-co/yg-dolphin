// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Orca's stand-in for the guest CPU trace hooks the Brawl Online core calls each frame
// (ORCA_BRAWL_ONLINE builds only). Its Dolphin tree defines them in a diagnostics file Orca does
// not carry; Orca traces nothing, so both do nothing.

#include "BrawlOnline/Rollback/GameplayRollback.h"

namespace Gprb
{
void CpuTraceOnLoopTop(Core::System&)
{
}

void CpuTraceOnFrameEnd(Core::System&)
{
}
}  // namespace Gprb
