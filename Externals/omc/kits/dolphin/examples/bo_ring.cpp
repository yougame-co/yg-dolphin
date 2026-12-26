// Scoped boot in EmuThread before BootUp. The real boot body follows the guard.
// SPDX-License-Identifier: GPL-2.0-or-later
#include "profiles/BrawlOnlineBoot.h"

namespace Rollback
{
OmcKit::Boot InstallOmc(bool allowed)
{
  return OmcKit::BootBrawlOnline(allowed, "BO omc.kit1");
}
}  // namespace Rollback
