// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/UX/MenuEvents.h"

#include <fmt/format.h>

#include "Core/Omc/Hooks.h"
#include "Core/Omc/YouGameMatch.h"
#include "Core/Orca/BootAudit.h"
#include "Core/Orca/Status.h"
#include "Core/Orca/UX/QueueApp.h"
#include "Core/Orca/UX/Search.h"

namespace Orca::UX
{
bool QueuePick(OnlinePick pick)
{
  return pick == OnlinePick::Casual || pick == OnlinePick::Ranked;
}

std::string_view MenuEventText(OnlinePick pick, bool queue)
{
  switch (pick)
  {
  case OnlinePick::Casual:
    return queue ? "online casual" : "online casual local";
  case OnlinePick::Ranked:
    return queue ? "online ranked" : "online ranked local";
  case OnlinePick::Friends:
    return "online friends";
  case OnlinePick::BrawlOnline:
    return "online brawlonline";
  }
  return {};
}

void AnnounceOnlinePick(OnlinePick pick, bool arm)
{
  if (const auto audit = BootAudit::SessionAudit(); audit && audit->Finished() &&
      !audit->OnlineAllowed())
    return;
  // With the app's "host" capability, the queue searches while the player waits on the character
  // select.
  const bool queue = Orca::Status::Cap("host");
  if (!arm)
  {
    // Kept: the friends stay, nothing starts, and the app knows this pick never searches here.
    Orca::Status::Menu(fmt::format("{} kept", MenuEventText(pick, queue)));
    return;
  }
  // "online casual local" means unavailable to the page. The finder reports its own search.
  if (pick != OnlinePick::Casual || !Omc::YouGame::HostedPool())
    Orca::Status::Menu(MenuEventText(pick, queue));
  // With `queue2` the app searches once the player is ready on the queue's own character select
  // (Games/Brawl/Queue.h, UX/QueueApp.h). Without it, the search starts at the pick.
  if (queue && QueuePick(pick) && Orca::Status::Cap("queue2"))
  {
    Search::End();
    QueueApp::Begin(pick == OnlinePick::Ranked);
  }
  else if (queue && QueuePick(pick))
  {
    QueueApp::End();
    Search::Begin(pick == OnlinePick::Ranked);
  }
  else
  {
    QueueApp::End();
    Search::End();
    // No app queue here (a native or standalone copy): Casual is OMC's Find a match, the shared
    // cross-play pool (crossplay.28), when this copy has OMC's menu. Ranked stays local.
    if (pick == OnlinePick::Casual)
      Omc::Hooks::FindFromMenu();
  }
}

bool PickSearchable(OnlinePick pick)
{
  switch (pick)
  {
  case OnlinePick::Casual:
    return Orca::Status::Cap("pick-casual");
  case OnlinePick::Ranked:
    return Orca::Status::Cap("pick-ranked");
  case OnlinePick::Friends:
  case OnlinePick::BrawlOnline:
    break;
  }
  return false;
}

void AnnounceMenuCancel()
{
  Search::End();
  QueueApp::End();
  Orca::Status::Menu("cancel");
}
}  // namespace Orca::UX
