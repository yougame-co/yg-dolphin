// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <string_view>

#include "Core/Omc/MatchSet.h"

namespace Omc::JoinPanel
{
// Names by srStageKind. Positions, strikes and legal choices all come from the current SetTurn.
constexpr std::string_view StageLabel(u8 stage)
{
  switch (stage)
  {
  case 1:
    return "Battlefield";
  case 4:
    return "Luigi's Mansion";
  case 9:
    return "Temple of Time";
  case 33:
    return "Smashville";
  case 46:
    return "Pokemon Stadium 2";
  case 12:
    return "Frigate Husk";
  case 31:
    return "Fountain of Dreams";
  case 35:
    return "Green Hill Zone";
  case 45:
    return "Dream Land";
  default:
    return {};
  }
}

struct SetMenu
{
  using Kind = SetTurn::Kind;
  int cursor = 0;

  // The wire counts every setup, even a replay. Players count decided games,
  // and see their own score first just as they do on the results screen.
  static std::string Score(const SetTurn& turn)
  {
    const u32 game = turn.wins[0] + turn.wins[1] + 1;
    return "Game " + std::to_string(game) + "     You " + std::to_string(turn.wins[turn.local]) +
           " - " + std::to_string(turn.wins[1 - turn.local]);
  }

  static bool StageChoice(Kind kind)
  {
    return kind == Kind::Strike || kind == Kind::Ban || kind == Kind::Pick;
  }
  static int Count(const SetTurn& turn)
  {
    if (turn.kind == Kind::Ping)
      return 2;
    return turn.kind == Kind::Strike ? 5 : 9;
  }
  static bool Available(const SetTurn& turn, int index)
  {
    if (!turn.mine || index < 0 || index >= Count(turn))
      return false;
    if (turn.kind == Kind::Ping)
      return true;
    return StageChoice(turn.kind) && (turn.allowed & (1u << index)) &&
           !(turn.struck & (1u << index)) && !StageLabel(turn.stages[index]).empty();
  }
  void Move(const SetTurn& turn, int delta)
  {
    const int count = Count(turn);
    for (int n = 1; n <= count; ++n)
    {
      const int next = (cursor + n * (count + delta)) % count;
      if (Available(turn, next))
      {
        cursor = next;
        return;
      }
    }
  }
  void Reset(const SetTurn& turn)
  {
    cursor = 0;
    if (!Available(turn, cursor))
      Move(turn, 1);
  }
};
}  // namespace Omc::JoinPanel
