// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef ORCA_BRAWL_ONLINE
#include "Core/Orca/BrawlOnline/BoMode.h"
#endif
#include "Core/Orca/Profile.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Rollback/Diag.h"
#include "Core/Rollback/Harness.h"

namespace Orca
{
// Share the activity gate with thread priority so that the diagnostic reports the same
// decision in both places. BO plays online too, even outside an Orca session.
inline bool InteractiveGame()
{
  bool playing = SessionActive();
#ifdef ORCA_BRAWL_ONLINE
  playing |= BoMode::Enabled();
#endif
  return playing;
}

// Return nullptr when the caller should request interactive priority.
inline const char* SkipThreadPriority(LatencyThread thread)
{
  if (!InteractiveGame())
    return "no-interactive-game";
  const std::string knob = GetEnv("ORCA_THREAD_QOS");
  if (knob == "0")
    return "ORCA_THREAD_QOS=0";
  if (knob == "1" || thread != LatencyThread::Cpu)
    return nullptr;
  // A standalone unpaced harness runs flat out, so it must not hold an interactive core.
  if (Rollback::Harness::Active() && !Online::Enabled() && !Rollback::Diag::KeepThrottle())
    return "unpaced-harness";
  return nullptr;
}
}  // namespace Orca
