// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/UX/PadKeys.h"

#include <cstddef>

namespace Orca::UX
{
using TextEntry::Key;

u8 PadKeys::StickDirections(const GCPadStatus& pad, u8 already)
{
  const int x = static_cast<int>(pad.stickX) - GCPadStatus::MAIN_STICK_CENTER_X;
  const int y = static_cast<int>(pad.stickY) - GCPadStatus::MAIN_STICK_CENTER_Y;
  // A direction already held stays held until the stick comes back near the centre.
  const auto held = [&](int value, u8 direction) {
    return value >= ((already & direction) ? STICK_OFF : STICK_ON);
  };
  u8 directions = 0;
  if (held(y, UP))
    directions |= UP;
  if (held(-y, DOWN))
    directions |= DOWN;
  if (held(-x, LEFT))
    directions |= LEFT;
  if (held(x, RIGHT))
    directions |= RIGHT;
  return directions;
}

u16 PadKeys::Down(const GCPadStatus& pad)
{
  return static_cast<u16>((pad.button & ALL_BUTTONS) | (StickDirections(pad, ANY) ? STICK : 0));
}

// What the game must not see once the screen is closed. While it is open, everything held.
u16 PadKeys::Hide(const GCPadStatus& pad, bool capturing, Clock::time_point now)
{
  const u16 down = Down(pad);
  u16 held = m_down;  // since before this sample, a gap shorter than LET_GO included
  for (std::size_t i = 0; i < m_last_down.size(); ++i)
  {
    const u16 bit = static_cast<u16>(1u << i);
    if (now - m_last_down[i] < TextEntry::LET_GO)
      held |= bit;
    if ((down | m_down) & bit)
      m_last_down[i] = now;
  }
  if (const u8 pushed = StickDirections(pad, ANY))
  {
    if (!capturing && (pushed & m_pushed) == 0)
      held &= static_cast<u16>(~STICK);  // Another way: a new push, the game's.
    m_pushed = pushed;
  }
  m_down = down;
  return static_cast<u16>(capturing ? held | down : m_hidden & held);
}

PadKeys::Step PadKeys::Next(const GCPadStatus& pad, bool capturing, Clock::time_point now)
{
  Step step;
  const u16 buttons = pad.button & BUTTONS;
  const u8 stick = StickDirections(pad, m_stick);
  constexpr u16 DPAD = PAD_BUTTON_UP | PAD_BUTTON_DOWN | PAD_BUTTON_LEFT | PAD_BUTTON_RIGHT;
  step.from_centre = m_stick == 0 && (m_buttons & DPAD) == 0;
  if (capturing)
  {
    // The first sample after the screen opened only sets what counts as already down.
    if (m_capturing)
    {
      const u16 pressed = buttons & static_cast<u16>(~m_buttons);
      const u8 pushed = stick & static_cast<u8>(~m_stick);
      if (pressed & PAD_BUTTON_B)
        step.keys.push_back(Key::Escape);
      if (pressed & PAD_BUTTON_A)
        step.keys.push_back(Key::Enter);
      if ((pressed & PAD_BUTTON_UP) || (pushed & UP))
        step.keys.push_back(Key::Up);
      if ((pressed & PAD_BUTTON_DOWN) || (pushed & DOWN))
        step.keys.push_back(Key::Down);
      if ((pressed & PAD_BUTTON_LEFT) || (pushed & LEFT))
        step.keys.push_back(Key::Left);
      if ((pressed & PAD_BUTTON_RIGHT) || (pushed & RIGHT))
        step.keys.push_back(Key::Right);
    }
    else
    {
      m_released = false;
    }
    if ((pad.button & ALL_BUTTONS) == 0)
      m_released = true;
    step.released = m_released;
  }
  m_hidden = Hide(pad, capturing, now);
  if (!capturing)
    step.hidden = m_hidden;
  m_capturing = capturing;
  m_buttons = buttons;
  m_stick = stick;
  return step;
}
}  // namespace Orca::UX
