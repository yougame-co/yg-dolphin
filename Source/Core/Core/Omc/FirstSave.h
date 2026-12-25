// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <optional>
#include <string_view>

#include "Common/CommonTypes.h"
#include "Core/Orca/Engine/GuestMemory.h"

namespace Omc
{
// A new player's first start: Project+ asks "Create save file?" on its boot scene, with Yes already
// picked, and then writes for about 13 seconds. Answers Yes for the player, once, and says when to
// show what is going on. As the direct Brawl Online build does (BoMode.cpp, FirstSaveFrame).
class FirstSave
{
public:
  static constexpr std::string_view LINE = "Creating your save. Only this once, about 15 seconds.";
  // Presses stop here: on an error the question belongs to the player.
  static constexpr u32 LAST_PRESS_FRAME = 240;

  // Once per frame of the player's own game. `written`: the game has begun to write its save.
  // `writing`: it still does. True while LINE belongs on screen, so not over the game's own "A new
  // save file was created", which waits for the player on the same scene.
  bool Frame(const Orca::UX::GuestMemory& memory, std::string_view scene, bool written, bool writing)
  {
    m_input.reset();
    if (m_done)
      return false;
    if (scene != "scBoot" || !AsksItself(memory))
    {
      // Not there yet, or over: never again in this run.
      m_done = m_frames != 0 || scene == "muMenuMain" || scene == "scSelctCharacter";
      return false;
    }
    ++m_frames;
    if (!written && m_frames <= LAST_PRESS_FRAME)
      m_input = m_frames % 40 == 30;
    return written ? writing : m_frames <= LAST_PRESS_FRAME;
  }

  // Before every frame: a frame that isn't the player's own gives the pads back.
  void Release() { m_input.reset(); }

  // Port 1's A button while this answers; nothing when the pad is the player's.
  std::optional<bool> Input() const { return m_input; }

private:
  // muBootNandTask's own six words, which the "continue without saving" patch replaces
  // (PPLUS321.patches). Anything else there is not the question we know.
  static bool AsksItself(const Orca::UX::GuestMemory& memory)
  {
    constexpr u32 TASK = 0x811A6430;
    constexpr std::array<u32, 6> WORDS{0x80030068, 0x83E3005C, 0x2C000000,
                                       0x4182001C, 0x7C030378, 0x4AF193ED};
    for (u32 i = 0; i < WORDS.size(); ++i)
    {
      if (!memory.Valid(TASK + 4 * i) || memory.Read32(TASK + 4 * i) != WORDS[i])
        return false;
    }
    return true;
  }

  std::optional<bool> m_input;
  u32 m_frames = 0;
  bool m_done = false;
};
}  // namespace Omc
