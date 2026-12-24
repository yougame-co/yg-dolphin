// SPDX-License-Identifier: GPL-2.0-or-later
#include <memory>
#include "Common/FPURoundMode.h"
#include "Common/Version.h"
#include "Core/CoreTiming.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/Rollback.h"
#include "Core/System.h"
#include "OmcKit.h"
#include "OmcKitFind.h"

namespace OmcKitPort
{
static std::unique_ptr<Rollback::SnapshotRing> ring;
static Core::System& System() { return Core::System::GetInstance(); }

struct HostFloats
{
  HostFloats() { Common::FPU::LoadDefaultSIMDState(); }
  ~HostFloats() { PowerPC::RoundingModeUpdated(System().GetPPCState()); }
};

void Install()
{
  static const auto build = "Brawlback " + Common::GetScmDescStr();
  OmcKit::Install({.build = build.c_str(), .receipt = OmcKitFind::Receipt},
      {.begin = [](int depth) { ring = std::make_unique<Rollback::SnapshotRing>(depth + 2); },
       .end = [] {
         ring->Reset(System());
         ring.reset();
       },
       .save = [](int64_t f) {
         const HostFloats host;
         ring->Save(System(), f);
       },
       .load = [](uint32_t f) {
         const HostFloats host;
         return ring->Load(System(), f);
       },
       .has = [](uint32_t f) { return ring->Has(f); },
       .resim_begin = [] {
         const HostFloats host;
         Rollback::BeginResimulationBatch(System());
       },
       .resim_set = [](bool on) { Rollback::SetResimulating(on); },
       .reset_pacing = [] { System().GetCoreTiming().ResetThrottleToNow(); }});
}
}  // namespace OmcKitPort
