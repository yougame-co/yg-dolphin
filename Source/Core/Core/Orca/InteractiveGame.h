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

#if defined(__APPLE__) && defined(__aarch64__)
#include <atomic>
#include "Core/Omc/Match.h"
#include "Core/Orca/Bridge.h"
#endif

namespace Orca
{
#if defined(__APPLE__) && defined(__aarch64__)
namespace MacInteractive
{
// The window is created before the bridge writer is installed, so HostedPool() is still
// false here. Remember the app launch for CPU and input threads across any window fallback.
// This only affects scheduling. The session and game profile are unchanged.
inline std::atomic<bool> app_priority{false};

inline void RegisterLaunch(bool embedded)
{
  if (GetEnv("ORCA_MAC_INTERACTIVE") == "0")
    return;
  if (embedded || (Bridge::Enabled() && (!GetEnv("OMC_POOL").empty() || Omc::MeshRequested())))
    app_priority = true;
}
}  // namespace MacInteractive
#endif

// Share the activity gate with thread priority so that the diagnostic reports the same
// decision in both places. BO plays online too, even outside an Orca session.
inline bool InteractiveGame()
{
  bool playing = SessionActive();
#ifdef ORCA_BRAWL_ONLINE
  playing |= BoMode::Enabled();
#endif
#if defined(__APPLE__) && defined(__aarch64__)
  playing |= MacInteractive::app_priority.load();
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
#if defined(__APPLE__) && defined(__aarch64__)
  // A harness attached to the app must not lower a live game's QoS. Keep the explicit
  // ORCA_THREAD_QOS opt-out above.
  if (MacInteractive::app_priority)
    return nullptr;
#endif
  if (knob == "1" || thread != LatencyThread::Cpu)
    return nullptr;
  // A standalone unpaced harness runs flat out, so it must not hold an interactive core.
  if (Rollback::Harness::Active() && !Online::Enabled() && !Rollback::Diag::KeepThrottle())
    return "unpaced-harness";
  return nullptr;
}
}  // namespace Orca
