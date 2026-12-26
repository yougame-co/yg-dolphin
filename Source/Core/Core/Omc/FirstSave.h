// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <optional>
#include <string_view>

#include "Common/CommonTypes.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/PPlusSave.h"

namespace Omc
{
// A new player's first start: Project+ asks "Create save file?" on its boot scene, with Yes already
// picked, writes, and then waits on "A new save file was created". Answers both for the player and
// says how long to keep all of it out of sight (Orca/HiddenStart.h), so the first start goes
// straight to the menu like every other one.
class FirstSave
{
public:
  // Only for a machine so slow that the player would look at a black window for long.
  static constexpr std::string_view LINE = "Creating your save. Only this once.";
  static constexpr std::string_view DISK_FULL =
      "Your disk is full, so this session won't be saved. Free some space and restart the game.";
  static constexpr std::string_view NOT_MADE =
      "Your save couldn't be created, so this session won't be saved.";
  // The save is 15 MB, once in this run's own storage and once or twice where it is kept.
  static constexpr u64 NEEDED = 64 * 1024 * 1024;
  // Presses stop here, before the save and after it: on an error the page belongs to the player.
  static constexpr u32 LAST_PRESS_FRAME = 240;
  static constexpr u32 LAST_WRITE_FRAME = 60 * 60;
  // From the boot scene to the menu, or to the boot scene.
  static constexpr u32 LAST_FRAME_ELSEWHERE = 600;

  // Once per frame of the player's own game. `written`: the game has begun to write its save.
  // `writing`: it still does. True: keep this frame from the player.
  bool Frame(const Orca::UX::GuestMemory& memory, std::string_view scene, bool written, bool writing,
             bool write_failed = false)
  {
    m_input.reset();
    if (write_failed)
      return Finish();
    if (m_done)
      return false;
    if (scene == "muMenuMain" || scene == "scSelctCharacter" || scene == "scMelee")
      return Finish();
    if (scene != "scBoot" || m_left || !AsksItself(memory))
    {
      // Not there yet, or over: never again in this run.
      m_left = m_asked != 0;
      if (++m_elsewhere > LAST_FRAME_ELSEWHERE)
        return Finish();
      if (m_left)
        m_input = false;
      return true;
    }
    if (written && writing)
    {
      // An abandoned IOS writer can stay open on an error page. Give that page back too.
      if (++m_writing > LAST_WRITE_FRAME)
        return Finish();
      m_input = false;
      return true;
    }
    // Counted over the whole run, so a game that fails again and again still ends here.
    u32& frames = written ? m_answered : m_asked;
    if (++frames > LAST_PRESS_FRAME)
      return Finish();
    m_input = frames % 40 == 30;
    return true;
  }

  // A refusal already has a reason at boot. A player may exit directly from
  // character select or start inside a room without ever reaching a checkpoint.
  static bool CanShowRefusal(const Orca::PPlusWrites& writes, std::string_view scene, u32 step,
                             bool in_match, bool hidden)
  {
    return writes.RefusedAtStart() && !hidden && !in_match && step != 2 &&
           (scene == "scSelctCharacter" || scene == "muMenuMain");
  }

  // Called after the usual menu checkpoint. A good save can still be settling at the
  // first menu frame. An abandoned writer shares the same limit here and on the boot scene.
  // No result yet or already reported: nullopt. Verified publication: no warning.
  std::optional<std::string_view> MenuNotice(const Orca::PPlusWrites& writes, u64 now,
                                             bool disk_full, bool failed, bool can_check)
  {
    if (m_reported || writes.RefusedAtStart())
      return std::nullopt;
    if (!disk_full && !failed && !writes.FirstSaveVerified() && m_writing <= LAST_WRITE_FRAME)
    {
      // A room can open before the first checkpoint. Wait for a safe opportunity to check.
      if (writes.Writing(now))
      {
        if (++m_writing <= LAST_WRITE_FRAME)
          return std::nullopt;
      }
      else if (writes.Written() && !can_check)
      {
        return std::nullopt;
      }
    }
    m_reported = true;
    if (!failed && writes.FirstSaveVerified())
      return std::string_view{};
    return disk_full ? DISK_FULL : NOT_MADE;
  }

  // Before every frame: a frame that isn't the player's own gives the pads back.
  void Release() { m_input.reset(); }

  // Port 1's A button while this answers, the other ports quiet; nothing when the pads are the
  // player's.
  std::optional<bool> Input() const { return m_input; }

  bool Done() const { return m_done; }
  // The question was there.
  bool Asked() const { return m_asked != 0; }

private:
  bool Finish()
  {
    m_done = true;
    return false;
  }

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
  u32 m_asked = 0, m_answered = 0, m_elsewhere = 0, m_writing = 0;
  bool m_left = false, m_done = false, m_reported = false;
};
}  // namespace Omc
