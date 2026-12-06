// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/SecondSeat.h"

#include "Core/Omc/BrawlMatch.h"
#include "Core/Omc/Guest.h"
#include "InputCommon/GCPadStatus.h"

namespace Omc::SecondSeat
{
namespace
{
// muSelCharTask and its players' areas.
constexpr u32 SCENE_TASK = 0x400, TASK_AREAS = 0x44;
constexpr u32 AREA_KIND = 0x1B4, AREA_CHARACTER = 0x1B8, AREA_IN_HAND = 0x1F8, AREA_FLYING = 0x1F9;
constexpr u32 NOBODY = 0, NO_CHARACTER = 0x28;

// A press every half second; up the screen and back down until the hand is on a fighter.
constexpr u32 PRESS_EVERY = 30, PRESS_FOR = 3, TURN_EVERY = 60;

std::optional<GCPadStatus> s_pad;
u32 s_frames = 0;
}  // namespace

void Frame(const Guest& g, bool connected, bool played)
{
  s_pad.reset();
  if (played && CurrentScene(g, "scVsResult"))
  {
    // Ready for the next battle: the results wait for both seats.
    s_pad.emplace();
    if (++s_frames % PRESS_EVERY < PRESS_FOR)
      s_pad->button |= PAD_BUTTON_A;
    return;
  }
  const auto scene = connected ? CurrentScene(g, "scSelctCharacter") : std::nullopt;
  const auto task = scene ? g.Ptr(*scene + SCENE_TASK) : std::nullopt;
  const auto area = task ? g.Ptr(*task + TASK_AREAS + 4 * PORT) : std::nullopt;
  if (!area)
  {
    s_frames = 0;
    return;
  }

  s_pad.emplace();
  ++s_frames;
  const bool in_hand = g.U8(*area + AREA_IN_HAND) != 0;
  if (g.U32(*area + AREA_KIND) == NOBODY || (in_hand && g.U32(*area + AREA_CHARACTER) != NO_CHARACTER))
  {
    if (s_frames % PRESS_EVERY < PRESS_FOR)
      s_pad->button |= PAD_BUTTON_A;
  }
  else if (in_hand && g.U8(*area + AREA_FLYING) == 0)
  {
    s_pad->stickY = s_frames / TURN_EVERY % 2 == 0 ? 0xFF : 0;
  }
}

std::optional<GCPadStatus> Pad()
{
  return s_pad;
}
}  // namespace Omc::SecondSeat
