// PPOM's two readers. GameBridge still opens the CSS and writes SESSION.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "BrawlOnline/Online/OnlineClient.h"
#include "BrawlOnline/Rollback/GameplaySession.h"
#include "OmcKitPool.h"
#include "OmcKitSession.h"

namespace OmcKit::PPOM
{
// The caller distinguishes loss of its server from a refusal or a failed
// peer connection. Never call back into the client under its matchmaking lock.
inline bool MatchState(Online::Client::MatchState& ms, bool server_lost = false,
                       uint64_t generation = 0)
{
  const auto st = GameSession::Read();
  if (!st)
  {
    if (!server_lost || !OmcKitPool::Pending(generation))
      return false;
    ms.state = Online::Matchmaking::State::Matchmaking;
    ms.error.clear();
    return true;
  }
  if (st->phase == OmcKitMenu::Phase::Searching)
  {
    ms.state = Online::Matchmaking::State::Matchmaking;
    return true;
  }
  ms.handoff = "started";
  if (st->phase != OmcKitMenu::Phase::Connected)
  {
    ms.session.phase = "ended";
    ms.session.error = st->outcome.text;
    // CSS consumes this marker for all ends. Only the HUD distinguishes a drop.
    ms.session.detail["disconnected"] = picojson::value(true);
    return true;
  }
  ms.state = Online::Matchmaking::State::ConnectionSuccess;
  ms.session.phase = "running";
  auto& match = ms.match.emplace();
  match.mode = static_cast<int>(Online::Matchmaking::Mode::Unranked);
  match.is_host = st->host;
  match.local_player_index = st->host ? 0 : 1;
  for (int i = 0; i < 2; ++i)
  {
    auto& p = match.players.emplace_back();
    p.port = i + 1;
    p.is_local = i == match.local_player_index;
    p.display_name = p.is_local ? st->local_name : st->peer;
  }
  return true;
}

inline Gprb::Session::Lobby Lobby()
{
  const auto st = GameSession::Read();
  if (!st)
    return Gprb::Session::GetLobby();
  Gprb::Session::Lobby value{};
  if (const auto* ready = std::any_cast<Gprb::Session::Lobby>(&st->setup))
    value = *ready;
  else if (st->phase == OmcKitMenu::Phase::Connected)
  {
    value.active = value.connected = true;
    value.local_port = st->host ? 0 : 1;
    value.num_players = 2;
    value.game = 1;
  }
  value.in_match = st->driver == DriverState::Playing;
  value.disconnected = GameSession::Dropped(*st);
  return value;
}
}  // namespace OmcKit::PPOM
