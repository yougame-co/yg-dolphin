// PPOM's two readers. GameBridge still opens the CSS and writes SESSION.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "BrawlOnline/Online/OnlineClient.h"
#include "BrawlOnline/Rollback/GameplaySession.h"
#include "OmcKitSession.h"

namespace OmcKit::PPOM
{
inline bool MatchState(Online::Client::MatchState& ms)
{
  const auto st = GameSession::Read();
  if (!st)
    return false;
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
    p.display_name = p.is_local ? "Player" : st->peer;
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
