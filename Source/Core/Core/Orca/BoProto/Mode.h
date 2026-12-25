// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <optional>

namespace Orca::BoProto
{
// Wire IDs belong here. Reporting a game, playing a set and rating the result
// are independent decisions. The pinned core still owns the actual HTTP bodies.
enum class ReportShape
{
  None,
  Singles,
  RoomPorts,
  TeamPorts
};

enum class RosterKind
{
  Unsupported,
  Duel,
  Room,
  TicketSplits
};

enum class PortOrder
{
  Server,
  HostFirst
};

enum class SetSource
{
  None,
  FixedPorts,
  TicketSides
};

enum class StagePolicy
{
  Pickers,
  Anyone,
  Strikes
};

enum class RecoveryPolicy
{
  None,
  ReplaySet
};

enum class CodePolicy
{
  Optional,
  Empty,
  Required
};

struct ModeProperties
{
  bool ranked = false;
  ReportShape report = ReportShape::None;
  RosterKind roster = RosterKind::Unsupported;
  PortOrder order = PortOrder::Server;
  SetSource set = SetSource::None;
  int best_of = 0;
  StagePolicy stage = StagePolicy::Pickers;
  RecoveryPolicy recovery = RecoveryPolicy::None;
  bool use_stock_desync_limit = false;
  bool waiting_room_fighter = false;
  bool duel_forfeit = false;
  bool duel_quality = false;
  bool twos_group = false;  // party handoff, ready timer and requeue
  bool rotate_splits = false;
  bool standalone = false;  // generic heartbeat, no stock ranked set lifecycle
  CodePolicy code = CodePolicy::Optional;

  constexpr bool ChecksQuality(std::size_t seats) const { return duel_quality && seats == 2; }

  // A valid room ticket can request strikes even without a scored set.
  constexpr ModeProperties Resolve(std::optional<int> ticket_best_of) const
  {
    auto rules = *this;
    if (set == SetSource::TicketSides)
    {
      rules.best_of = ticket_best_of.value_or(0);
      if (!ticket_best_of)
      {
        rules.set = SetSource::None;
        rules.stage = StagePolicy::Pickers;
      }
      if (rules.best_of <= 0)
        rules.recovery = RecoveryPolicy::None;
    }
    return rules;
  }

  constexpr bool AcceptsSeats(std::size_t count) const
  {
    switch (roster)
    {
    case RosterKind::Duel:
      return count == 2;
    case RosterKind::Room:
      return count >= 2 && count <= 4;
    case RosterKind::TicketSplits:
      return count == 4;
    default:
      return false;
    }
  }
};

constexpr ModeProperties PropertiesFor(int mode)
{
  switch (mode)
  {
  case 0:  // Ranked
    return {.ranked = true, .report = ReportShape::Singles, .roster = RosterKind::Duel,
            .order = PortOrder::HostFirst, .set = SetSource::FixedPorts, .best_of = 3,
            .stage = StagePolicy::Strikes, .recovery = RecoveryPolicy::ReplaySet,
            .use_stock_desync_limit = true, .waiting_room_fighter = true,
            .duel_forfeit = true, .duel_quality = true};
  case 1:  // Unranked
    return {.report = ReportShape::Singles, .roster = RosterKind::Duel,
            .order = PortOrder::HostFirst, .standalone = true, .code = CodePolicy::Empty};
  case 2:  // Direct
    return {.report = ReportShape::Singles, .roster = RosterKind::Duel,
            .order = PortOrder::HostFirst, .stage = StagePolicy::Anyone,
            .standalone = true, .code = CodePolicy::Required};
  case 3:  // Room
    return {.report = ReportShape::RoomPorts, .roster = RosterKind::Room,
            .set = SetSource::TicketSides, .stage = StagePolicy::Strikes,
            .recovery = RecoveryPolicy::ReplaySet, .standalone = true,
            .code = CodePolicy::Required};
  case 5:  // Twos
    return {.report = ReportShape::TeamPorts, .roster = RosterKind::TicketSplits,
            .waiting_room_fighter = true, .twos_group = true, .rotate_splits = true,
            .standalone = true};
  default:  // Party is not a guest search.
    return {};
  }
}
}  // namespace Orca::BoProto
