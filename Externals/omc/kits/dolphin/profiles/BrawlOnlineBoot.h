// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "BrawlOnline/Engine.h"
#include "Core/Rollback/RollbackManager.h"
#include "Core/System.h"
#include "OmcKitBoot.h"

namespace OmcKit
{
[[nodiscard]] inline Boot BootBrawlOnline(bool enabled, const char* build)
{
  return Boot(enabled,
              {.build = build, .receipt = OmcKitFind::Receipt, .app_pad = OmcKitFind::AppPad,
               .engine_release = "", .honours_pacing = true},
              TaggedRing<Rollback::RollbackManager, Core::System, ::BrawlOnline::GetEngine>(
                  Rollback::NUM_SAVE_SLOTS));
}
}  // namespace OmcKit
