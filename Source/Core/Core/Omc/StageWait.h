// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <bit>
#include <optional>
#include <random>
#include <utility>

#include "Common/CommonTypes.h"
#include "Core/Omc/Guest.h"
#include "Core/Omc/MatchSet.h"
#include "Core/Omc/Picks.h"
#include "Core/Orca/Games/Brawl/PPlus/RankedPPlus.h"
#include "InputCommon/GCPadStatus.h"

namespace Omc
{
// A stage is due 45 s after the first PROPOSAL of either side, and never sooner than 15 s after the
// second. In Externals/omc/src/session.c (Brawl Online's libomc too) SECOND_PICK_US, 60 s, counts
// only while exactly one side has picked. Our fighter goes out as the stage screen opens, so from
// then on the limit is LOBBY_US: 180 s to the host's SETUP.
constexpr u64 STAGE_PICK_US = 45'000'000, STAGE_PICK_LEAST_US = 15'000'000;
// SECOND_PICK_US there. Only their side enforces it.
constexpr u64 SECOND_PICK_US = 60'000'000;
// How much of the time for a fighter is counted down on the screen.
constexpr u64 LAST_SECONDS_US = 15'000'000;

// A native tile is needed only to leave the screen. The match uses the agreed stage.
// The cursor can be a whole column outside the grid, even with a stage still in the preview.
struct StageCursor
{
  float x, y;
  bool page_button = false;

  static std::optional<StageCursor> Read(const Guest& g, u32 scene)
  {
    namespace S = Orca::UX::RankedPPlus;
    const auto task = g.Ptr(scene + 0x3AC);
    const auto cursor = task ? g.Ptr(*task + S::SSS_CURSOR) : std::nullopt;
    if (!cursor)
      return std::nullopt;
    return StageCursor{std::bit_cast<float>(g.U32(*cursor + S::SSS_CURSOR_X)),
                       std::bit_cast<float>(g.U32(*cursor + S::SSS_CURSOR_Y)),
                       g.U32(*task + S::SSS_HOVERED) == S::PAGE_ITEM};
  }
};

class StageClose
{
public:
  GCPadStatus Press(bool over_tile, std::optional<StageCursor> cursor)
  {
    GCPadStatus pad;
    constexpr u32 CENTRE = 60, ROW = 160, PAGE = CENTRE + 4 * ROW;
    const auto axis = [](float delta) -> u8 { return delta < -1 ? 46 : delta > 1 ? 210 : 128; };
    if (m_turning)
    {
      --m_turning;
      return pad;  // release A while the new page builds
    }
    // Some presets have a second page. Only after four full row sweeps failed, seek its
    // button near the bottom. Press only on the game's actual page item, never on Random.
    if (m_moves >= PAGE)
    {
      m_hover = 0;
      if (cursor && cursor->page_button)
      {
        pad.button = PAD_BUTTON_A;
        pad.analogA = 255;
        m_turning = 30;
        m_moves = 0;
        return pad;
      }
      if (cursor && m_moves < PAGE + 80)
      {
        ++m_moves;
        pad.stickX = axis(10 - cursor->x);
        pad.stickY = axis(-21 - cursor->y);
        return pad;
      }
      m_moves = 0;  // no page button on this layout
    }

    // A may be ignored during the transition or on a struck tile. Give it two fresh presses,
    // then move on for a few frames even if the same tile still reports a hover.
    if (!over_tile)
      m_hover = 0;
    const u32 hover = over_tile ? m_hover++ % 44 : 0;
    if (over_tile && hover < 32)
    {
      if (hover % 16 < 3)
      {
        pad.button = PAD_BUTTON_A;
        pad.analogA = 255;
      }
      return pad;
    }

    // StageCursors.cpp: x -31..31, y -23.5..20.5. Head towards the middle of the grid,
    // then sweep across several rows if that page has a gap there. Only native hover permits A.
    // Count actual movement commands. Waiting for a press must not eat the row traversal.
    const u32 frame = m_moves++;
    if (frame < CENTRE)
    {
      pad.stickX = cursor ? axis(-cursor->x) : 46;
      pad.stickY = cursor ? axis(-9 - cursor->y) : 46;
    }
    else
    {
      // Without coordinates, a diagonal can still miss the grid forever. First clamp at
      // bottom left, then rise a few frames and cross a full row. Try a different height
      // each pass (Project+ moves about 1.6 units per frame at full tilt).
      const u32 sweep = (frame - CENTRE) % ROW;
      if (sweep < 80)
        pad.stickX = pad.stickY = 0;
      else if (sweep < 85 + 3 * ((frame - CENTRE) / ROW))
        pad.stickY = 255;
      else
        pad.stickX = 255;
    }
    return pad;
  }

private:
  u32 m_moves = 0, m_hover = 0, m_turning = 0;
};

// A private rematch uses only the last loser's stage. A ready fighter without a stage
// is not yet the picker's final proposal. The other player never supplies a fallback.
enum class StagePicker { Both, Host, Guest, Random };

constexpr StagePicker PickerAfter(int winner)
{
  return winner == 0 ? StagePicker::Guest : winner == 1 ? StagePicker::Host : StagePicker::Both;
}

constexpr bool PicksStage(StagePicker picker, bool host)
{
  return picker == StagePicker::Both || picker == (host ? StagePicker::Host : StagePicker::Guest);
}

// Nothing is left for this side to pick. The stage screen waits for the other fighter, so
// until that one is in, the own fighter is all there is. After it a stage counts too.
inline bool PickDone(const Picks& own, const Picks& other, StagePicker picker, bool host)
{
  return own.ready && (!other.ready || !PicksStage(picker, host) || own.stage != NO_STAGE);
}

inline u16 RandomSetStage()
{
  const auto stages = SetTurn{}.stages;
  std::random_device random;
  return stages[std::uniform_int_distribution<std::size_t>(0, stages.size() - 1)(random)];
}

inline bool SetStage(u32 stage)
{
  const auto stages = SetTurn{}.stages;
  return std::ranges::find(stages, stage) != stages.end();
}

// Only the host draws the opening stage. Both proposals carry NO_STAGE.
inline u16 PickedStage(StagePicker picker, u16 host, u16 guest)
{
  if (picker == StagePicker::Random)
    return RandomSetStage();
  if (picker == StagePicker::Guest)
    return guest;
  if (picker == StagePicker::Host)
    return host;
  return ChooseStage(host, guest);
}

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
    if (first)
      m_first_us = now_us;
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

  // Back on the fighter screen after both STARTs. A withdrawal or a new fighter cannot
  // extend this deadline. Before both picks the ordinary character-select limits apply.
  std::optional<u32> FighterSeconds(u64 now_us) const
  {
    if (!m_ours || !m_theirs)
      return std::nullopt;
    return Seconds(now_us);
  }

  // They locked in, this player hasn't yet: the last seconds before `due_us`, when their side ends
  // the pairing. Without it, SECOND_PICK_US from the first pick.
  std::optional<u32> LastSeconds(u64 now_us) const
  {
    return LastSeconds(now_us, m_first_us + SECOND_PICK_US);
  }
  std::optional<u32> LastSeconds(u64 now_us, u64 due_us) const
  {
    if (m_ours || !m_theirs || now_us + LAST_SECONDS_US < due_us || now_us >= due_us)
      return std::nullopt;
    return static_cast<u32>((due_us - now_us + 999'999) / 1'000'000);
  }

  std::optional<GCPadStatus> FighterPad(bool setup, bool placed, u64 now_us)
  {
    if (!placed || (!setup && FighterSeconds(now_us) != 0u))
    {
      m_start_frames = 0;
      return std::nullopt;
    }
    GCPadStatus pad;
    if (m_start_frames++ % 16 < 3)
      pad.button = PAD_BUTTON_START;
    return pad;
  }

  // One menu frame. `theirs`: the other side has locked in. `setup`: the host's SETUP is here, so
  // its stage is played whatever tile closes the screen.
  Step Frame(bool open, bool theirs, bool setup, bool over_tile, u64 now_us,
             std::optional<StageCursor> cursor = std::nullopt)
  {
    if (!open)
    {
      m_settle = 0;
      m_close = {};
      return {};
    }
    if (setup)
      return {{}, m_close.Press(over_tile, cursor)};
    if (!theirs || !(m_ours || m_theirs))
      return {};
    if (now_us < m_due_us)
      return {Seconds(now_us), {}};
    if (m_settle < SETTLE_FRAMES)
    {
      ++m_settle;
      return {{}, GCPadStatus{}};
    }
    if (!m_stage)
      m_stage = RandomSetStage();
    return {{}, m_close.Press(over_tile, cursor)};
  }

private:
  u32 Seconds(u64 now_us) const
  {
    return now_us >= m_due_us ? 0 : static_cast<u32>((m_due_us - now_us + 999'999) / 1'000'000);
  }

  StageClose m_close;
  u32 m_start_frames = 0;
  bool m_ours = false, m_theirs = false;
  u64 m_first_us = 0, m_due_us = 0;
  std::optional<u16> m_stage;
  u32 m_settle = 0;
};
}  // namespace Omc
