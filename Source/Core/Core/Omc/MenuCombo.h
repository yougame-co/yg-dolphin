// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "Common/CommonTypes.h"
#include "InputCommon/GCPadStatus.h"

namespace Omc
{
// Z and Start held together for a second are Escape in the game's window, for a player with no
// keyboard at hand. Let go sooner, they are the game's: Project+ picks a character's Z alternate
// when Start is pressed with Z held. It looks for Z only as it leaves the character screen, so Z
// stays down for a while after such a press.
class MenuCombo
{
public:
  struct Step
  {
    u16 hidden = 0;   // what the game must not see of the controller
    u16 pressed = 0;  // what it sees pressed besides
    bool open = false;
  };

  Step Next(u16 buttons, u64 now_us)
  {
    const u16 down = buttons & BOTH;
    // Nothing asks while a match runs: a hold counts only while it is watched.
    const bool watched = now_us - m_asked_us <= GAP_US;
    m_asked_us = now_us;
    if (down != BOTH || !watched)
      m_since_us = now_us;
    if (!watched)
    {
      m_before = BOTH;
      m_tap_until_us = m_z_until_us = 0;
      m_owed = false;
    }
    if (down == BOTH && !m_hidden)
    {
      // With Start down first, the game has had its Start already.
      m_owed = !(m_before & PAD_BUTTON_START);
      m_hidden = m_owed ? PAD_BUTTON_START : BOTH;
    }
    m_before = down;

    Step step;
    if (down == BOTH && !m_done && now_us - m_since_us >= HOLD_US)
    {
      m_done = step.open = true;
      m_owed = false;
    }
    if (down != BOTH && m_owed)
    {
      m_owed = false;
      m_tap_until_us = now_us + TAP_US;
      m_z_until_us = now_us + Z_US;
    }
    if (now_us < m_tap_until_us)
      step.pressed = BOTH;
    else
    {
      step.hidden = m_hidden;
      if (now_us < m_z_until_us)
        step.pressed = PAD_TRIGGER_Z;
    }
    if (down == 0)
    {
      m_hidden = 0;
      m_done = false;
    }
    return step;
  }

private:
  static constexpr u16 BOTH = PAD_TRIGGER_Z | PAD_BUTTON_START;
  static constexpr u64 HOLD_US = 1'000'000;
  static constexpr u64 GAP_US = 250'000;
  static constexpr u64 TAP_US = 50'000;
  static constexpr u64 Z_US = 500'000;
  u64 m_since_us = 0;
  u64 m_asked_us = 0;
  u64 m_tap_until_us = 0;
  u64 m_z_until_us = 0;
  u16 m_before = 0;
  u16 m_hidden = 0;
  bool m_owed = false;  // the game hasn't seen this press of Start
  bool m_done = false;  // this press has had its answer
};
}  // namespace Omc
