// SPDX-License-Identifier: GPL-2.0-or-later
#include <cstdlib>
#include <memory>
#include "Common/Version.h"
#include "Core/Core.h"
#include "Core/Orca/Mod.h"
#include "Core/Rollback/SessionPort.h"
#include "Core/System.h"
#include "OmcKit.h"
#include "OmcKitFind.h"

namespace Rollback::Omc
{
static std::unique_ptr<RingPort> ring;

static bool Wanted()
{
  if (OmcKitFind::Available())
    return true;
  for (const char* key : {"OMC_SECRET", "OMC_JOIN_CODE", "OMC_REPLAY", "OMC_MENU"})
    if (const char* value = std::getenv(key); value && *value)
      return true;
  return false;
}

void Install()
{
  if (!Wanted())
    return;
  static const auto build = "Orca " + std::string(Orca::Mod::EngineVersion()) + " kit " +
                            Common::GetScmRevGitStr().substr(0, 10);
  OmcKit::Install({.build = build.c_str(), .receipt = OmcKitFind::Receipt},
      {.begin = [](int depth) {
         ring = std::make_unique<RingPort>(Core::System::GetInstance(), depth);
         Core::SetIsThrottlerTempDisabled(false);
       },
       .end = [] { ring.reset(); },
       .save = [](int64_t f) { ring->Save(static_cast<int>(f)); },
       .load = [](uint32_t f) { return ring->Load(static_cast<int>(f)); },
       .resim_set = [](bool on) { ring->SetResimulating(on); },
       .reset_pacing = [] { ring->ResetPacing(); },
       .step = [](uint32_t f) { ring->SetPads(static_cast<int>(f), Orca::Net::Pads{}); }});
}
}  // namespace Rollback::Omc
