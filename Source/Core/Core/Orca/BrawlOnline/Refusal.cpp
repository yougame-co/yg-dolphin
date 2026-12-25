// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BrawlOnline/Refusal.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <regex>

#include <fmt/format.h>
#include <picojson.h>

#include "BrawlOnline/Online/OnlineClient.h"
#include "BrawlOnline/Online/Rooms.h"
#include "Common/Logging/Log.h"
#include "Core/Orca/UX/Overlay.h"

namespace Orca::BrawlOnline::Refusal
{
namespace
{
std::string s_rooms_shown;
std::string s_search_shown;
std::chrono::steady_clock::time_point s_next{};

bool Mentions(std::string_view text, std::string_view word)
{
  return std::search(text.begin(), text.end(), word.begin(), word.end(), [](char a, char b) {
           return std::tolower(static_cast<unsigned char>(a)) ==
                  std::tolower(static_cast<unsigned char>(b));
         }) != text.end();
}

void Show(std::string_view where, const std::string& error, std::string* shown)
{
  if (error == *shown)
    return;
  *shown = error;
  if (error.empty())
    return;
  NOTICE_LOG_FMT(NETPLAY, "BO mode: Brawl Online's server refused us ({}): {}", where, error);
  if (const auto notice = NoticeFor(error))
    Orca::UX::ShowNotice(*notice);
}
}  // namespace

std::optional<std::string> NoticeFor(std::string_view error)
{
  if (error.empty())
    return std::nullopt;
  if (Mentions(error, "update"))
  {
    static const std::regex version(R"((\d+\.\d+\.\d+))");
    std::match_results<std::string_view::const_iterator> match;
    if (std::regex_search(error.begin(), error.end(), match, version))
    {
      return fmt::format("Brawl Online needs an update (needs {}). YouGame is getting it.",
                         match.str(1));
    }
    return std::string("Brawl Online needs an update. YouGame is getting it.");
  }
  return fmt::format("Brawl Online: {}", error);
}

void Poll()
{
  const auto now = std::chrono::steady_clock::now();
  if (now < s_next)
    return;
  s_next = now + std::chrono::seconds(1);
  const picojson::object rooms = ::Online::Rooms::Status();
  const auto it = rooms.find("connection_error");
  Show("rooms", it != rooms.end() && it->second.is<std::string>() ? it->second.get<std::string>() :
                                                                     std::string(),
       &s_rooms_shown);
  const ::Online::Client::MatchState search = ::Online::Client::GetMatchState();
  Show("search",
       search.state == ::Online::Matchmaking::State::ErrorEncountered ? search.error : std::string(),
       &s_search_shown);
}

void ResetForTests()
{
  s_rooms_shown.clear();
  s_search_shown.clear();
  s_next = {};
}
}  // namespace Orca::BrawlOnline::Refusal
