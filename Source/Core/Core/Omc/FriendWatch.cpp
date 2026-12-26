// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/FriendWatch.h"

#include <array>
#include <chrono>

#include "OmcKitLivePermit.h"

namespace Omc
{
namespace
{
constexpr std::array<std::string_view, 2> BASES{"https://staging.yougame.co/api/omc/live",
                                                "https://yougame.co/api/omc/live"};
constexpr std::size_t MAX_MESSAGE = 512;

// A whole number from 1 to `most`, or 0.
int Whole(const picojson::object& frame, const char* key, int most)
{
  const auto found = frame.find(key);
  if (found == frame.end() || !found->second.is<double>())
    return 0;
  const double n = found->second.get<double>();
  return n >= 1 && n <= most && n == static_cast<int>(n) ? static_cast<int>(n) : 0;
}

std::string_view Base(const picojson::object& frame)
{
  const auto found = frame.find("base");
  if (found != frame.end() && found->second.is<std::string>())
  {
    for (const auto base : BASES)
    {
      if (found->second.get<std::string>() == base)
        return base;
    }
  }
  return {};
}
}  // namespace

void FriendWatchPermission::Hear(const picojson::object& frame, std::size_t size)
{
  if (size > MAX_MESSAGE || Whole(frame, "v", 1) != 1)
    return;
  std::lock_guard lock(m_mutex);
  if (frame.contains("stop"))
  {
    // Also for a match that is over and still sends its last seconds.
    if (Whole(frame, "stop", 1) == 1 && m_watch.permit)
    {
      m_watch.permit->Withdraw();
      m_watch = {};
    }
    return;
  }
  const auto base = Base(frame);
  const int seconds = Whole(frame, "for", static_cast<int>(OmcKit::LivePermit::MOST.count()));
  if (base.empty() || !seconds || !m_seated || m_other.empty())
    return;
  if (!m_watch.permit || m_forgotten)
    m_watch.permit = std::make_shared<OmcKit::LivePermit>();
  m_forgotten = false;
  m_watch.base = base;
  m_watch.permit->Allow(std::chrono::seconds(seconds));
}

void FriendWatchPermission::Seats(std::string_view room, std::string_view other)
{
  std::lock_guard lock(m_mutex);
  if (room != m_room || other != m_other)
    m_watch.base = {};
  if (room != m_room || (!other.empty() && other != m_last_other))
    m_forgotten = true;
  m_room = room;
  m_other = other;
  if (!other.empty())
    m_last_other = other;
  m_seated = !room.empty();
}

void FriendWatchPermission::Left(bool back)
{
  std::lock_guard lock(m_mutex);
  m_seated = false;
  if (!back)
  {
    m_room.clear();
    m_other.clear();
    m_last_other.clear();
    m_watch.base = {};
    m_forgotten = true;
  }
}

FriendWatch FriendWatchPermission::Current() const
{
  std::lock_guard lock(m_mutex);
  return m_seated && !m_watch.base.empty() ? m_watch : FriendWatch{};
}

std::string FriendWatchPermission::OtherPlayer(const picojson::object& frame, std::string_view me)
{
  std::string other;
  const auto players = frame.find("players");
  if (players == frame.end() || !players->second.is<picojson::array>())
    return other;
  for (const auto& player : players->second.get<picojson::array>())
  {
    if (!player.is<picojson::object>())
      continue;
    const auto& id = player.get("id");
    if (!id.is<std::string>() || id.get<std::string>().empty() || id.get<std::string>() == me)
      continue;
    if (!other.empty())
      return {};
    other = id.get<std::string>();
  }
  return other;
}
}  // namespace Omc
