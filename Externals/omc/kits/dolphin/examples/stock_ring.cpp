// SPDX-License-Identifier: GPL-2.0-or-later
// Copy the namespace contents into State.cpp after its private buffer helpers.
// LoadFromBuffer's third argument selects the JIT-safe read in KIT-STATE-RING.md.
#include <atomic>
#include <vector>
#include "Common/Buffer.h"
#include "Common/FPURoundMode.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/State.h"
#include "Core/System.h"
#include "OmcKit.h"

namespace State
{
static std::atomic<bool> s_omc_replay{false};

// Gate host audio and presentation at their submission sites, outside the serializer.
bool IsOmcResimulating()
{
  return s_omc_replay.load();
}

bool InstallOmc(const OmcKit::Options& options)
{
  struct Snapshot
  {
    Common::UniqueBuffer<u8> data;
    std::size_t size = 0;
    int64_t frame = -1;
  };
  static std::vector<Snapshot> ring;
  static auto& system = Core::System::GetInstance();
  struct HostFloats
  {
    HostFloats() { Common::FPU::LoadDefaultSIMDState(); }
    ~HostFloats() { PowerPC::RoundingModeUpdated(system.GetPPCState()); }
  };

  return OmcKit::Install(options, {
      .begin = [](int depth) { ring.resize(depth + 2); },
      .end = [] { ring.clear(); },
      .save = [](int64_t frame) {
        const HostFloats host;
        auto& slot = ring[static_cast<uint32_t>(frame) % ring.size()];
        slot.size = SaveToBuffer(system, slot.data);
        slot.frame = slot.size ? frame : -1;
      },
      .load = [](uint32_t frame) {
        const HostFloats host;
        auto& slot = ring[frame % ring.size()];
        return slot.frame == frame && CheckIfStateLoadIsAllowed(system) &&
               LoadFromBuffer(system, {slot.data.data(), slot.size}, true);
      },
      .resim_begin = [] { s_omc_replay = true; },
      .resim_set = [](bool on) { s_omc_replay = on; },
      .max_states = 8});
}
}  // namespace State
