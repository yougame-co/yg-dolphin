// Optional scoped install for a Dolphin fork with its own savestates.
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once

#include "OmcKit.h"
#include "OmcKitFind.h"

namespace OmcKit
{
// Keep on the emulation thread's stack until just before core teardown.
// The fork still decides whether this boot permits loading states.
class Boot
{
  const bool watch = Watching();

public:
  Boot(bool enabled, const Options& options, const StateRing& ring)
      : installed(enabled && (watch ? Attach(options) : Install(options, ring)))
  {
  }
  Boot(const Boot&) = delete;
  Boot& operator=(const Boot&) = delete;
  ~Boot()
  {
    if (installed || watch)
      Detach();
  }
  const bool installed;
};

// For tagged rollback managers with the usual Dolphin frames-back interface.
// The fork provides its singleton accessors and capacity, without global state here.
template <typename Manager, typename System, auto GetEngine>
StateRing TaggedRing(int capacity)
{
  return {.begin = [](int) {
            Manager::Get().EndRegionMode();
            Manager::Get().ToggleFrameSave();
          },
          .end = [] { Manager::Get().ToggleFrameSave(); },
          .save = [](int64_t f) { Manager::Get().SaveFrame(System::GetInstance(), f); },
          .slots_back = [](uint32_t f) { return Manager::Get().SlotsBackForTag(f); },
          .load_back = [](int n) { return Manager::Get().LoadFrame(System::GetInstance(), n); },
          .untagged = Manager::NO_TAG,
          .resim_set = [](bool on) { GetEngine().SetRollbackResimulating(on); },
          .reset_pacing = [] { GetEngine().ResetThrottleToNow(); },
          .max_states = capacity};
}

// At the top of PatchFixedFunctions, including forks with early returns.
struct PatchOnExit
{
  Core::System& system;
  ~PatchOnExit()
  {
    if (Attached())
      PatchHooks(system);
  }
};
}  // namespace OmcKit
