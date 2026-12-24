// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdlib>
#include <string>
#include <string_view>

#include "Core/Orca/Session/YouGameRoom.h"

namespace Orca::Test
{
// Check both switches before any live test can ask for a ticket, including through a fake app.
inline std::string LiveRoomSite()
{
  const char* live = std::getenv("ORCA_LIVE_TEST");
  const char* site = std::getenv("ORCA_SITE");
  if (!live || std::string_view(live) != "1" || !site)
    return {};
  const auto origin = Net::ConfiguredRoomSite(site, false);
  return origin == "https://staging.yougame.co" ? origin : std::string{};
}

inline std::string LiveRoomSocketBase(const std::string& site, const std::string& url)
{
  std::string base;
  if (site != "https://staging.yougame.co" || Net::TicketSite(site, url, &base).empty() ||
      (base != "wss://rooms-staging.yougame.co" &&
       !base.starts_with("wss://rooms-staging.yougame.co/")))
    return {};
  return base;
}
}  // namespace Orca::Test
