// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <map>
#include <string_view>

#include "Common/CommonTypes.h"
#include "Core/Orca/Engine/GuestMemory.h"

namespace Omc
{
// The player's own unlocks and challenges while Hooks::UnlockBrawl holds everything open.
// Each frame boundary outside a match unlocks first, so a session that opens there finds the memory
// it always found. Where the game may save, Restore puts the player's values back before the game
// runs on. One word that isn't what we left there makes the whole run uncertain, for good:
// then nothing is put back, and the caller must keep nothing of the run.
class OwnUnlocks
{
public:
  // Before `forced` replaces the bits of `mask`. `word` is what the game holds now.
  void Replace(u32 address, u32 word, u32 mask, u32 forced)
  {
    Entry& entry = m_words[address];
    // Still ours a moment ago: the game loaded or cleared its record under the unlocks.
    if (entry.held)
      m_uncertain = true;
    entry = {mask, forced, word & mask, true};
  }

  // Puts every own value back. False, and nothing written, when any of them is uncertain.
  bool Restore(Orca::UX::GuestMemory& memory)
  {
    for (const auto& [address, entry] : m_words)
    {
      if (entry.held && (!memory.Valid(address) || (memory.Read32(address) & entry.mask) != entry.forced))
        m_uncertain = true;
    }
    if (m_uncertain)
      return false;
    for (auto& [address, entry] : m_words)
    {
      if (!entry.held)
        continue;
      memory.Write32(address, (memory.Read32(address) & ~entry.mask) | entry.own);
      entry.held = false;
    }
    return true;
  }

  // The game holds an unlock the player doesn't have.
  bool Held() const
  {
    for (const auto& [address, entry] : m_words)
    {
      if (entry.held)
        return true;
    }
    return false;
  }

  // In a match: the game holds a value of the player's own where it must have everything open.
  bool Loose(const Orca::UX::GuestMemory& memory) const
  {
    for (const auto& [address, entry] : m_words)
    {
      if (!entry.held && memory.Valid(address) && (memory.Read32(address) & entry.mask) != entry.forced)
        return true;
    }
    return false;
  }

  // The save can still be loading and we no longer look at every frame.
  void LoseTrack() { m_uncertain |= Held(); }
  bool Uncertain() const { return m_uncertain; }

private:
  struct Entry
  {
    u32 mask = 0;
    u32 forced = 0;
    u32 own = 0;
    bool held = false;
  };
  std::map<u32, Entry> m_words;
  bool m_uncertain = false;
};

// When the player's own values may be back at all, in the scenes below. `alone`: no session is
// open. With one open, only while no match is being set up, loaded or played (`waiting`,
// Match::BetweenMatches) and outside the match scene. The two games compare memory only from a
// match's start to its end, never these words, and only a running match loads a snapshot.
// A character select left with B needs this: its session closes on the menu, and the game writes a
// tag made there about a second later.
constexpr bool OwnValuesMayReturn(bool alone, bool waiting, bool in_match)
{
  return alone || (waiting && !in_match);
}

// Where the player's own values are back: while the save loads, on the main menu (its name list
// included) and on its Controls page, scButton. Also on the way between those, so that a save
// written on coming back to the menu still has them. A menu that is leaving (`step` 2,
// OnlineMenu.h) gets the unlocks again: a character select, which must show everyone, may follow.
// `pending` is the scene that comes next, `controls` whether the last real scene was scButton, which
// only leads back to the menu. In every other scene the unlocks stay, and a save there is refused.
// The offline trace of Dec 24: tags, controls and settings are always saved on muMenuMain, also a
// tag made on a character select, a second after leaving it. A match's end only adds to the album.
constexpr bool OwnValuesBelong(std::string_view scene, u32 step, std::string_view pending,
                               bool controls)
{
  if (scene == "scBoot" || scene == "scButton")
    return true;
  if (scene == "muMenuMain")
    return step != 2;
  return scene == "scMemoryChange" &&
         (pending == "muMenuMain" || pending == "scButton" || (controls && pending.empty()));
}
}  // namespace Omc
