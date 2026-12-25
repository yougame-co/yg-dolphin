// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <bit>
#include <optional>

#include "BrawlOnline/Online/GameSetup.h"
#include "BrawlOnline/Rollback/GameplaySession.h"
#include "Core/Orca/BoProto/Mode.h"
#include "Core/Orca/BoProto/Scheduler.h"

namespace Orca::BoProto
{
// Ranked and Twos searches carry the waiting-room fighter for game zero. Only the
// character step on the connected CSS can lock game one (online_menu.cpp).
inline bool LockForGame(const Gprb::Session::LockIn& lock, u32 game, const ModeProperties& mode)
{
  return lock.game == game || (!lock.game && (!mode.waiting_room_fighter || !lock.ready));
}

// Read after the rollback tail from the same guest image as the fighter fields.
// SESSION is rolled back too. Never accumulate predicted eliminations or quits.
struct PortFinish
{
  std::array<u8, 4> out{}, score_place{};
  u8 gone = 0, quit_ports = 0, left_with_stocks = 0;
};

inline LedgeGrabs CheckLimit(u8 ports, u8 limit, const std::array<u32, 4>& counts)
{
  LedgeGrabs result{counts, limit};
  for (unsigned port = 0; port < counts.size(); ++port)
    if (limit && (ports & (1u << port)) && counts[port] > limit)
      result.over |= static_cast<u8>(1u << port);
  return result;
}

inline int StockWinner(u32 ports, const Checksum& state, const LedgeGrabs& ledge)
{
  const int a = std::countr_zero(ports);
  const int b = 31 - std::countl_zero(ports);
  const bool over_a = (ledge.over & (1u << a)) != 0;
  const bool over_b = (ledge.over & (1u << b)) != 0;
  if (over_a != over_b)
    return over_a ? b : a;
  const auto& fa = state.fighters[a];
  const auto& fb = state.fighters[b];
  const auto sa = static_cast<s32>(fa[2]), sb = static_cast<s32>(fb[2]);
  if (sa != sb)
    return sa > sb ? a : b;
  const auto da = std::bit_cast<float>(fa[1]), db = std::bit_cast<float>(fb[1]);
  return sa > 0 && da != db ? (da < db ? a : b) : -1;
}

// Use the same placement for the guest's sudden-death decision and the final report.
inline ::Online::GameSetup::Outcome PlacePorts(const Gprb::Session::Lobby& lobby,
                                               const Checksum& final, const PortFinish& finish,
                                               const LedgeGrabs& ledge)
{
  std::array<::Online::GameSetup::PortEnd, 4> ends{};
  for (size_t port = 0; port < ends.size(); ++port)
  {
    const auto& player = lobby.players[port];
    if (!player.present || ((finish.gone | finish.quit_ports) & (1u << port)))
      continue;
    auto& end = ends[port];
    end.present = true;
    end.team = player.team;
    end.stocks = static_cast<s32>(final.fighters[port][2]);
    end.damage = std::bit_cast<float>(final.fighters[port][1]);
    end.out = end.stocks > 0 ? 0 : finish.out[port];
    end.score_place = finish.score_place[port];
    end.over_ledge_grabs = (ledge.over & (1u << port)) != 0;
  }
  return ::Online::GameSetup::DecideOutcome(lobby.teams, ends);
}

// The session game, before the lobby advances. GameSetup maps it to a set game
// (retries after desync keep their index). The stock callback owns all reporting.
inline std::optional<Gprb::Session::GameResult>
GameResultFor(const Gprb::Session::Lobby& lobby, const Outcome& outcome, const Checksum& final,
              int winner, u8 quit_by, bool runback, const ModeProperties& mode, bool cancelled,
              const PortFinish* finish = nullptr, bool restore = false)
{
  using End = Gprb::Session::GameEnd;
  Gprb::Session::GameResult r;
  r.game = lobby.game;
  r.stage = lobby.stage;
  r.asl = lobby.asl;
  r.frames = final.game_frame;
  if (lobby.pair_room || mode.report == ReportShape::None)
    return {};
  // After a leave, only a port gone by the final game set frame: every survivor's game left it out
  // the same way (a seat dropped mid-game, then the group leaving at game set one frame ahead of
  // us, 12-21). A port marked gone later only here is one the other peers never saw.
  if (finish && outcome.end.peer_left &&
      (!outcome.final_before_leave || (finish->gone & ~outcome.gone_at_set)))
    return {};
  if (outcome.end.desync)
  {
    if (mode.recovery == RecoveryPolicy::None && !restore)
      return {};
    r.end = End::Desync;
    r.cancelled = cancelled;
    return r;
  }
  // A disconnect alone has no game result. A final game set before the
  // disconnect still counts (GameplaySession's game_set_final).
  if (outcome.set_frame < 0 || (outcome.end.peer_left && !outcome.final_before_leave))
    return {};
  r.ledge_grab_limit = outcome.ledge.limit;
  r.ledge_grab_over = outcome.ledge.over;
  r.ledge_grabs = outcome.ledge.counts;
  unsigned ports = 0;
  for (size_t port = 0; port < lobby.players.size(); ++port)
  {
    const auto& player = lobby.players[port];
    if (!player.present)
      continue;
    ports |= 1u << port;
    r.team[port] = player.team;
    if (finish && ((finish->gone | finish->quit_ports) & (1u << port)))
      continue;
    ++r.num_players;
    r.present[port] = true;
    r.char_kind[port] = player.char_kind;
    r.stocks[port] = static_cast<s32>(final.fighters[port][2]);
    r.damage[port] = std::bit_cast<float>(final.fighters[port][1]);
  }
  // Use the original roster even if only two fighters stayed until game set.
  if (finish ? std::popcount(ports) < 3 : r.num_players != 2)
    return {};
  if (outcome.quit)
  {
    if (!quit_by || quit_by > lobby.players.size() || !(ports & (1u << (quit_by - 1))))
      return {};
    r.quitter = static_cast<u8>(quit_by - 1);
    // A per-port quit never awards the game to an arbitrary remaining port.
    const bool forfeit = !finish && mode.duel_forfeit;
    r.end = runback && !forfeit ? End::Runback : End::Quit;
    if (!forfeit)
      return r;
    winner = std::countr_zero(ports & ~(1u << r.quitter));
  }
  if (finish)
  {
    const auto result = PlacePorts(lobby, final, *finish, outcome.ledge);
    r.winner = result.winner;
    r.pickers = result.pickers;
    r.place = result.place;
    r.left_with_stocks = static_cast<u8>(finish->left_with_stocks & ports);
    return r;
  }
  r.winner = winner < 0 ? 0xfe : static_cast<u8>(winner);
  r.pickers = static_cast<u8>(winner < 0 ? ports : ports & ~(1u << winner));
  return r;
}

// Stock WinnerPorts credits every first-place teammate, but nobody on a draw.
inline void CountWins(Gprb::Session::Lobby& lobby, const Gprb::Session::GameResult& result)
{
  if (result.winner >= lobby.session_wins.size())
    return;
  for (size_t port = 0; port < lobby.session_wins.size(); ++port)
  {
    auto& wins = lobby.session_wins[port];
    if ((result.place[port] == 1 || result.winner == port) && wins < 255)
      ++wins;
  }
}
}  // namespace Orca::BoProto
