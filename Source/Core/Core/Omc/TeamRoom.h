// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <optional>
#include <string>
#include <string_view>

#include <picojson.h>

#include "Core/Omc/OnlineModes.h"

namespace Omc::TeamRoom
{
enum class State
{
  Waiting,
  Ready,
  Starting,
  Playing,
  Left,
  Failed
};

struct Seat
{
  std::string name;
  u8 team = 0xff;  // 0 red, 1 blue, 0xff free-for-all
  u8 port = 0;     // zero-based
  bool occupied = false;
  bool ready = false;
  bool you = false;
  bool away = false;
};

struct Page
{
  std::string code;
  std::array<Seat, 4> seats{};
  State state = State::Left;
  std::string text;
  bool can_change_team = false;
  bool can_find_pair = false;
};

// Menu thread. Pass the search to the same dispatcher as the other menu modes.
inline OnlineSearch Create()
{
  return {OnlineMode::PrivateTeams, {}};
}
inline OnlineSearch Join(std::string_view code)
{
  return {OnlineMode::PrivateTeams, std::string(code)};
}
constexpr bool Private(OnlineMode mode)
{
  return Info(mode).players == 4 && Info(mode).code == ModeCode::Room;
}

// The CPU thread cancels queued handoffs before consuming news, like the overlay's Leave.
inline std::atomic<bool> s_leave_requested{false};
inline void RequestLeave() { s_leave_requested = true; }
inline bool TakeLeave() { return s_leave_requested.exchange(false); }

Page View();
bool SetTeam(u8 team);
// Host only. A seat is addressed by the port shown on the current page.
bool SetTeamForPort(u8 port, u8 team);
bool Ready();
bool FindPair();
// Both machines receive the handoff. Only the host may request one.
bool AcceptPair();
void Leave();

// Finder thread. Begin on each new search (not a renewal). Page launches and random
// matches keep their automatic vote. Only the finder owns the socket and sends frames.
void Begin(const OnlineSearch& search);
// Extra fields for a random search. The finder supplies the mode, lobby and seat.
picojson::object TicketFields();
// Only enable team changes once the room service supports them.
void Observe(std::string_view room, std::string_view me, const picojson::value& snapshot,
             bool team_changes = false, bool ffa = false);
void Playing();
void Refused(std::string_view code, const picojson::value& frame = {});
void Failed(std::string_view text);
// Called for each validated vote, retries included. True means don't send it now.
bool HoldVote(s64 revision, std::string_view vote);
struct Action
{
  bool leave = false;  // use the finder's ordinary leave path
  std::string frame;
  bool vote = false;
};
std::optional<Action> TakeAction();
}  // namespace Omc::TeamRoom
