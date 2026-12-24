// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <optional>
#include <random>
#include <utility>

#include "Common/CommonTypes.h"
#include "Core/Omc/MatchSet.h"
#include "Core/Omc/Picks.h"
#include "InputCommon/GCPadStatus.h"

namespace Omc
{
// A stage is due 45 s after the first PROPOSAL of either side, and never sooner than 15 s after the
// second. In Externals/omc/src/session.c (Brawl Online's libomc too) SECOND_PICK_US, 60 s, counts
// only while exactly one side has picked. Our fighter goes out as the stage screen opens, so from
// then on the limit is LOBBY_US: 180 s to the host's SETUP.
constexpr u64 STAGE_PICK_US = 45'000'000, STAGE_PICK_LEAST_US = 15'000'000;

// The native stage screen of every 1v1 but Ranked, whose steps have their own clock (RankedInput).
// Nothing here is on the wire: the stage goes out as this player's normal pick.
class StageWait
{
public:
  // Menu frames without input once the time is up. A stage the player chose just before closes the
  // screen in them and stays theirs.
  static constexpr u32 SETTLE_FRAMES = 60;

  struct Step
  {
    std::optional<u32> seconds;     // left for the player, while the other side waits for them
    std::optional<GCPadStatus> pad;  // what the screen gets instead of the player's controller
  };

  // A PROPOSAL went or came. Each side's first since Reset counts.
  void Proposal(bool ours, u64 now_us)
  {
    const bool first = !m_ours && !m_theirs;
    if (std::exchange(ours ? m_ours : m_theirs, true))
      return;
    m_due_us = first ? now_us + STAGE_PICK_US : std::max(m_due_us, now_us + STAGE_PICK_LEAST_US);
  }
  // The next match, or another player.
  void Reset() { *this = {}; }
  // What counts as this player's stage once their time was up: the one the other side chose
  // (`theirs`, from its picks), else a random one. nullopt: they chose in time.
  std::optional<u16> Stage(u16 theirs = NO_STAGE) const
  {
    return m_stage && theirs != NO_STAGE ? theirs : m_stage;
  }

  // One menu frame. `theirs`: the other side has locked in. `setup`: the host's SETUP is here, so
  // its stage is played whatever tile closes the screen.
  Step Frame(bool open, bool theirs, bool setup, bool over_tile, u64 now_us)
  {
    if (!open)
    {
      m_settle = m_frames = 0;
      return {};
    }
    if (setup)
      return {{}, Press(over_tile)};
    if (!theirs || !(m_ours || m_theirs))
      return {};
    if (now_us < m_due_us)
      return {static_cast<u32>((m_due_us - now_us + 999'999) / 1'000'000), {}};
    if (m_settle < SETTLE_FRAMES)
    {
      ++m_settle;
      return {{}, GCPadStatus{}};
    }
    if (!m_stage)
    {
      const auto stages = SetTurn{}.stages;  // the nine stages Ranked allows
      std::random_device random;
      m_stage = stages[std::uniform_int_distribution<std::size_t>(0, stages.size() - 1)(random)];
    }
    return {{}, Press(over_tile)};
  }

private:
  // As RankedInput closes the screen: down and up until the cursor is over a tile, then A.
  GCPadStatus Press(bool over_tile)
  {
    GCPadStatus pad;
    const u32 frame = m_frames++;
    if (!over_tile)
    {
      pad.stickY = (frame / 45) % 2 ? 210 : 46;
    }
    else if (frame % 16 < 3)
    {
      pad.button = PAD_BUTTON_A;
      pad.analogA = 255;
    }
    return pad;
  }

  bool m_ours = false, m_theirs = false;
  u64 m_due_us = 0;
  std::optional<u16> m_stage;
  u32 m_settle = 0, m_frames = 0;
};
}  // namespace Omc
