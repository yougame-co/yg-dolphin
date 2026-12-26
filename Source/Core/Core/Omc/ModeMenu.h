// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <string_view>

#include "Core/Omc/OnlineModes.h"
#include "Core/Omc/YouGameMatch.h"

namespace Omc::JoinPanel
{
// The cursor lives on the host. Even Back from character select needs no guest menu edits.
struct ModeMenu
{
  enum class Level
  {
    Online,
    Friends,
    Anyone,
    Create,
    TeamSize,
    JoinSize,
  };
  struct Button
  {
    std::string_view label;
    OnlineMode mode;
  };
  static constexpr std::array<Button, 3> FRIENDS{{
      {"CREATE ROOM", OnlineMode::Room},
      {"DIRECT 1V1", OnlineMode::Direct},
      {"JOIN ROOM", OnlineMode::Room},
  }};
  static constexpr std::array<Button, 3> TYPES{{
      {"1V1", OnlineMode::Room},
      {"TEAMS", OnlineMode::PrivateTeams},
      {"FREE-FOR-ALL", OnlineMode::RoomFreeForAll},
  }};
  static constexpr std::array<Button, 3> ANYONE{{
      {"UNRANKED", OnlineMode::Unranked},
      {"RANKED", OnlineMode::Ranked},
      {"2V2", OnlineMode::Teams},
  }};

  Level level = Level::Online;
  int cursor = 0;  // -1 is Back, above the first row.
  bool unavailable = false;

  bool Root() const { return level == Level::Online; }
  bool PickingSize() const { return level == Level::TeamSize || level == Level::JoinSize; }
  int Count() const
  {
    return PickingSize() || (Root() && !YouGame::ModeReady(OnlineMode::Cup)) ? 2 : 3;
  }
  // Ask after the fourth letter. No request leaves this computer until the player chooses.
  bool AskJoinSize()
  {
    if (!YouGame::ModeReady(OnlineMode::LocalTeams))
      return false;
    *this = {Level::JoinSize};
    return true;
  }
  Button At(int index) const
  {
    if (PickingSize())
    {
      if (index == 1)
        return {"2 PLAYERS HERE", OnlineMode::LocalTeams};
      return {"1 PLAYER HERE", level == Level::TeamSize ? OnlineMode::PrivateTeams : OnlineMode::Room};
    }
    if (Root() && index == 2)
      return {"TOURNAMENT", OnlineMode::Cup};
    return (level == Level::Create ? TYPES : level == Level::Friends ? FRIENDS : ANYONE)[index];
  }
  std::string_view Label(int index) const
  {
    if (Root() && index != 2)
      return index == 0 ? "WITH FRIENDS" : "WITH ANYONE";
    return At(index).label;
  }
  std::string_view Title() const
  {
    if (PickingSize())
      return level == Level::TeamSize ? "TEAMS" : "JOIN ROOM";
    return Root() ? "ONLINE" : level == Level::Create ? "CREATE ROOM" :
                              level == Level::Friends ? "WITH FRIENDS" : "WITH ANYONE";
  }
  bool Ready(int index) const
  {
    if (level == Level::Friends && index == 0)
      return YouGame::ModeReady(OnlineMode::Room) || YouGame::ModeReady(OnlineMode::PrivateTeams) ||
             YouGame::ModeReady(OnlineMode::RoomFreeForAll) || YouGame::ModeReady(OnlineMode::LocalTeams);
    if (level == Level::Create && index == 1 && YouGame::ModeReady(OnlineMode::LocalTeams))
      return true;
    return (Root() && index != 2) || YouGame::ModeReady(At(index).mode);
  }

  void Focus(int index)
  {
    if (index != cursor)
      unavailable = false;
    cursor = index;
  }
  // The two upper buttons sit side by side. The third spans both columns.
  void Move(bool horizontal, bool forward)
  {
    if (cursor < 0)
      Focus(forward ? 0 : Count() - 1);
    else if (!horizontal && !forward && cursor < 2)
      Focus(-1);
    else if (Count() == 3 && !horizontal)
      Focus(cursor == 2 ? (forward ? 0 : 1) : 2);
    else
      Focus((cursor + Count() + (forward ? 1 : -1)) % Count());
  }
  bool Back()
  {
    if (Root())
      return false;
    if (level == Level::TeamSize)
      *this = {Level::Create, 1};
    else if (level == Level::JoinSize)
      *this = {Level::Friends, 2};
    else if (level == Level::Create)
      *this = {Level::Friends};
    else
      *this = {Level::Online, level == Level::Friends ? 0 : 1};
    return true;
  }
  // Only an enabled mode can leave these pages. The next step is never a search.
  bool Pick()
  {
    if (Root() && cursor != 2)
    {
      *this = {cursor == 0 ? Level::Friends : Level::Anyone};
      return false;
    }
    if (level == Level::Create && cursor == 1 && YouGame::ModeReady(OnlineMode::LocalTeams))
    {
      *this = {Level::TeamSize};
      return false;
    }
    unavailable = !Ready(cursor);
    return !unavailable;
  }
};
}  // namespace Omc::JoinPanel
