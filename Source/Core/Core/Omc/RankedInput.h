// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "Core/Omc/MatchSet.h"
#include "Core/Omc/StageWait.h"
#include "InputCommon/GCPadStatus.h"

namespace Omc
{
// Only on the two native select screens of a ranked pairing. The ordinary game transition
// to scSelStage is the fighter lock, whether the player or the clock pressed Start.
class RankedInput
{
public:
  void Frame(const SetTurn& turn, bool fighters, bool stages, bool placed, bool other_down,
             bool over_tile, std::optional<StageCursor> cursor = std::nullopt)
  {
    m_stages = stages;
    m_fighters = fighters;
    m_mine = fighters && turn.kind == SetTurn::Kind::Fighter && turn.mine;
    m_placed = placed;
    if (!m_mine)
      m_release = true;
    const bool automatic = m_mine && turn.auto_lock && placed && other_down;
    // SETUP can clear the turn just before this copy finishes leaving the native screen.
    m_confirmed = stages && ((turn.kind == SetTurn::Kind::Done && turn.stage != 0xff) ||
                             (m_confirmed && turn.kind == SetTurn::Kind::Off));
    m_press = {};
    if (m_confirmed)
      m_press = m_close.Press(over_tile, cursor);
    else
      m_close = {};
    if (!automatic)
      m_frames = 0;
    else if (++m_frames % 16 < 3)
      m_press.button = PAD_BUTTON_START;
    m_automatic = automatic;
  }

  bool Active() const { return m_stages || m_fighters; }
  bool Stages() const { return m_stages; }

  GCPadStatus Pad(GCPadStatus player)
  {
    if (m_stages || m_automatic)
      return m_press;
    if (!m_fighters)
      return player;
    if (!m_mine)
      return {};
    if (!(player.button & PAD_BUTTON_START))
      m_release = false;
    if (!m_placed || m_release)
      player.button &= ~PAD_BUTTON_START;
    return player;
  }

private:
  bool m_stages = false, m_fighters = false;
  bool m_confirmed = false;
  bool m_mine = false, m_placed = false, m_release = true, m_automatic = false;
  u32 m_frames = 0;
  StageClose m_close;
  GCPadStatus m_press;
};
}  // namespace Omc
