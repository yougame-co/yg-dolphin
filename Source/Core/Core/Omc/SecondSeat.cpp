// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/SecondSeat.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <utility>

#include <fmt/format.h>

#include "Common/Logging/Log.h"
#include "Core/Omc/BrawlMatch.h"
#include "Core/Omc/Guest.h"
#include "Core/Omc/JoinPanel.h"
#include "Core/Omc/LocalPad.h"
#include "Core/Omc/Picks.h"
#include "Core/Omc/RankedInput.h"
#include "Core/Omc/SelectExit.h"
#include "Core/Orca/Games/Brawl/PPlus/RankedPPlus.h"
#include "Core/Orca/Games/Brawl/PPlus/TeamRules.h"
#include "Core/Orca/UX/PadKeys.h"
#include "InputCommon/GCPadStatus.h"

namespace Omc::SecondSeat
{
namespace
{
constexpr u32 NOBODY = 0, HUMAN = 1;

// A press every half second; up the screen and back down until the hand is on a fighter.
constexpr u32 PRESS_EVERY = 30, PRESS_FOR = 3, TURN_EVERY = 60;

// Project+ 3.2.1b's grid: each square's middle in hand coordinates, by its slot. Measured from both
// hands swept over the grid holding their tokens (5 rows, 9 and 8 squares; Random's, in the bottom
// row's middle, is never steered to).
struct Square
{
  u32 slot;
  float x, y;
};
constexpr std::array<Square, 42> SQUARES{{
    {0x00, -25.0f, 12.5f},
    {0x01, 13.0f, 12.5f},
    {0x02, -2.5f, 9.5f},
    {0x03, 19.5f, 6.5f},
    {0x04, 25.5f, 6.5f},
    {0x05, 0.5f, 12.5f},
    {0x06, -9.0f, 3.5f},
    {0x07, -22.0f, 9.5f},
    {0x08, -25.0f, 6.5f},
    {0x09, -18.5f, 12.5f},
    {0x0a, 25.5f, 12.5f},
    {0x0b, -22.0f, 3.5f},
    {0x0c, 6.5f, 12.5f},
    {0x0d, -12.5f, 12.5f},
    {0x0e, 10.0f, 9.5f},
    {0x0f, 16.5f, 9.5f},
    {0x10, -12.5f, 0.5f},
    {0x11, 10.0f, 3.5f},
    {0x12, -25.0f, 0.5f},
    {0x13, -15.5f, 9.5f},
    {0x14, 22.5f, 9.5f},
    {0x15, -6.0f, 12.5f},
    {0x16, -2.5f, 3.5f},
    {0x17, -6.0f, 0.5f},
    {0x18, 6.5f, 0.5f},
    {0x19, -15.5f, 3.5f},
    {0x1a, 19.5f, 12.5f},
    {0x1f, 3.5f, 3.5f},
    {0x20, 13.0f, 6.5f},
    {0x21, 22.5f, 3.5f},
    {0x22, -18.5f, 0.5f},
    {0x23, -18.5f, 6.5f},
    {0x24, 3.5f, 9.5f},
    {0x25, -9.0f, 9.5f},
    {0x26, 13.0f, 0.5f},
    {0x27, 19.5f, 0.5f},
    {0x2a, 6.5f, 6.5f},
    {0x2b, -6.0f, 6.5f},
    {0x2c, 0.5f, 6.5f},
    {0x2d, 16.5f, 3.5f},
    {0x2e, -12.5f, 6.5f},
    {0x30, 25.5f, 0.5f},
}};

Ports s_ports;
std::optional<GCPadStatus> s_pad;
std::optional<u8> s_results;  // on the results: the ports s_pad confirms
bool s_results_released = false;
u32 s_frames = 0;
State s_state;
Orca::UX::Queue::PickPlaces s_places;
std::optional<Target> s_shown;  // last logged
OwnPick s_own;
std::optional<Choice> s_search_pick;
bool s_ranked = false;
RankedInput s_ranked_input;
std::optional<GCPadStatus> s_stage_pad;
bool s_restoring_search = false;
bool s_confirm = false;
u32 s_confirm_frames = 0;

Orca::UX::Queue::CssPort CssPortOf(const SelectPanel& panel)
{
  Orca::UX::Queue::CssPort port;
  port.readable = panel.readable;
  port.human = panel.kind == HUMAN;
  port.character = static_cast<int>(panel.character);
  port.costume = static_cast<int>(panel.costume);
  port.placed = port.human && panel.character != NO_CHARACTER && !panel.in_hand && !panel.flying;
  if (panel.hand)
  {
    port.hand_target = panel.hand_target;
    port.hand_x = panel.hand_x;
    port.hand_y = panel.hand_y;
  }
  return port;
}

bool Down(const SelectPanel& panel)
{
  return panel.kind == HUMAN && panel.character != NO_CHARACTER && !panel.in_hand && !panel.flying;
}
}  // namespace

GCPadStatus Step(const SelectPanel& seat, bool own_down, const std::optional<Target>& target,
                 State* s)
{
  GCPadStatus pad;
  const u32 t = s->frames++;
  const bool press = t % PRESS_EVERY < PRESS_FOR;
  s->own_down = own_down ? s->own_down + 1 : 0;
  if (seat.kind == NOBODY)
  {
    // Joins.
    if (press)
      pad.button |= PAD_BUTTON_A;
    return pad;
  }
  if (target != s->target)
  {
    s->target = target;
    s->steer = {};
    s->steering = target.has_value();
  }
  if (s->steering)
  {
    // Until this player's own token is down, their pick is only previewed: the token stays in the
    // hand over it, so neither side waits on the other.
    if (!own_down && seat.in_hand && !seat.flying && seat.character == target->slot)
      return pad;
    Orca::UX::Queue::Identity pick;
    pick.character = static_cast<int>(target->slot);
    pick.costume = static_cast<int>(target->costume);
    pick.x = target->x;
    pick.y = target->y;
    const Orca::UX::Queue::OwnStep step =
        Orca::UX::Queue::StepOwnPick(CssPortOf(seat), pick, &s->steer);
    if (!step.done)
    {
      pad.button = own_down ? step.buttons : step.buttons & ~PAD_BUTTON_A;
      pad.stickX = step.stick_x;
      pad.stickY = step.stick_y;
      return pad;
    }
    s->steering = false;
  }
  // Shown, or as near as it got. A token left in the hand still has to go down.
  if (Down(seat) || (!target && s->own_down < STAND_IN_AFTER))
    return pad;
  // The stand-in: wherever the hand is.
  if (seat.in_hand && seat.character != NO_CHARACTER)
  {
    if (press)
      pad.button |= PAD_BUTTON_A;
  }
  else if (seat.in_hand && !seat.flying)
  {
    pad.stickY = t / TURN_EVERY % 2 == 0 ? 0xFF : 0;
  }
  return pad;
}

std::optional<std::pair<float, float>> SquarePlace(u32 slot)
{
  if (const auto seen = s_places.Find(static_cast<int>(slot)))
    return seen;
  for (const Square& square : SQUARES)
  {
    if (square.slot == slot)
      return std::pair{square.x, square.y};
  }
  return std::nullopt;
}

void SetSearchPick(std::optional<Choice> pick, bool ranked)
{
  if (s_ranked)
    JoinPanel::RankedScreen(false, false);
  s_ranked_input = {};
  s_search_pick = pick;
  s_ranked = ranked;
  s_restoring_search = s_confirm = false;
  s_confirm_frames = 0;
}

std::optional<Choice> SearchPick()
{
  return s_search_pick;
}

std::optional<Choice> OwnToken(const Guest& g)
{
  const SelectPanel first = ReadSelectPanel(g, 0);
  if (!Down(first))
    return std::nullopt;
  if (!s_own.P1IsTheirs())
    return Choice{first.character, first.costume};
  const auto& port = s_own.Port();
  const auto& chosen = s_own.Chosen();
  if (!port || *port == 0 || !chosen)
    return std::nullopt;
  const SelectPanel own = ReadSelectPanel(g, *port);
  return Down(own) && own.character == chosen->slot ? chosen : std::nullopt;
}

void RestoreSearchPick()
{
  if (s_search_pick)
  {
    s_own.Restore(*s_search_pick);
    s_restoring_search = true;
    s_confirm_frames = 0;
  }
}

bool MatchesPick(const SelectPanel& panel, Choice pick)
{
  return panel.readable && Down(panel) && Choice{panel.character, panel.costume} == pick;
}

void OwnPick::NewSelect()
{
  m_stage = Stage::Settle;
  m_frames = 0;
  m_up = m_lift = m_hold_start = m_seat_blocks = m_touched = false;
  m_buttons = 0xFFFF;
  m_costume.reset();
  m_pad.reset();
  m_steer = {};
}

bool OwnPick::IsMine(u8 port, const SelectPanel& own) const
{
  // By port too: after a match a Random pick shows the fighter it became.
  return m_choice && (m_port == port || *m_choice == Choice{own.character, own.costume});
}

bool OwnPick::HandOver(u8 port, const SelectPanel& own)
{
  // Their fighter lies here, whatever its costume.
  if (Down(own) && m_choice && m_choice->slot == own.character)
  {
    m_port = port;
    if (port == 0)
      m_p1_theirs = false;
  }
  m_watched = port;
  m_restoring = m_lift = m_hold_start = m_seat_blocks = m_up = false;
  m_costume = Down(own) ? std::optional(own.costume) : std::nullopt;
  m_pad.reset();
  return true;
}

void OwnPick::Watch(u8 port, const SelectPanel& own)
{
  if (!own.readable)
  {
    NewSelect();
    return;
  }
  ++m_frames;
  if (std::exchange(m_watched, port) != port)
  {
    // What was in the hand on the other port says nothing about this one's token.
    m_up = false;
    m_costume.reset();
  }
  m_p1_theirs |= port != 0;
  if (!Down(own))
  {
    // In flight, it can still be the one the last opponent let go of.
    if (own.kind == HUMAN && !own.flying)
    {
      m_up = true;
      if (port == 0 && m_frames > Orca::UX::Queue::STEER_SETTLE_FRAMES)
        m_p1_theirs = false;
    }
    m_costume.reset();
    return;
  }
  // The panels fill in over the select's first frames: a token down by then was kept by the game.
  const bool settled = m_frames > Orca::UX::Queue::STEER_SETTLE_FRAMES;
  const bool placed = std::exchange(m_up, false) && settled;
  // X, not a costume the game chose (the other port has this player's).
  const auto before = std::exchange(m_costume, own.costume);
  const bool turned = settled && before && *before != own.costume && m_port == port && m_choice &&
                      m_choice->slot == own.character;
  if (!placed && !turned)
    return;
  m_choice = Choice{own.character, own.costume};
  m_port = port;
}

bool OwnPick::Frame(u8 port, const SelectPanel& own, const SelectPanel& seat,
                    const std::optional<Target>& theirs,
                    const std::optional<std::pair<float, float>>& place)
{
  if (!m_restoring)
  {
    Watch(port, own);
    return false;
  }
  m_p1_theirs |= port != 0;
  if (!own.readable)
  {
    NewSelect();
    return false;
  }
  if (!std::exchange(m_begun, true))
  {
    NewSelect();
    // The other port is this opponent's from here on, whoever put its token down.
    if (m_port != port)
      m_port.reset();
  }
  m_pad.reset();
  m_lift = m_seat_blocks = false;
  const u32 t = m_frames++;
  const bool down = Down(own);
  m_hold_start = down && !IsMine(port, own);
  if (m_stage == Stage::Settle)
  {
    if (t < static_cast<u32>(Orca::UX::Queue::STEER_SETTLE_FRAMES))
      return false;
    // Theirs already, or the same port with the token up: as they left it.
    if (down ? !m_hold_start : m_port == port)
      return HandOver(port, own);
    m_stage = down ? Stage::Lift : Stage::Carry;
  }
  // Never for good: a select that takes none of this is the player's.
  if (t >= static_cast<u32>(Orca::UX::Queue::STEER_LIMIT_FRAMES))
    return HandOver(port, own);
  if (m_stage == Stage::Lift)
  {
    if (down)
    {
      // B on every fourth frame, beside whatever the player does.
      m_lift = t % 4 == 0;
      return false;
    }
    m_stage = Stage::Carry;
  }
  if (port == 0)
    m_p1_theirs = false;  // It has been lifted.
  if (m_touched || !m_choice || !place || own.kind > HUMAN)
    return HandOver(port, own);
  if (own.kind == NOBODY)
  {
    m_pad.emplace();
    if (t % PRESS_EVERY < PRESS_FOR)
      m_pad->button |= PAD_BUTTON_A;
    return false;
  }
  const auto same = [&](u32 slot, u32 costume) { return *m_choice == Choice{slot, costume}; };
  // The game gives out each costume of a fighter once. The last opponent's port may still show this
  // one: it lets go, unless this opponent picked the same. Then any costume the game gives will do.
  const bool taken = theirs && same(theirs->slot, theirs->costume);
  m_seat_blocks = !theirs && Down(seat) && same(seat.character, seat.costume);
  Orca::UX::Queue::Identity pick;
  pick.character = static_cast<int>(m_choice->slot);
  pick.costume = static_cast<int>(taken && down ? own.costume : m_choice->costume);
  pick.x = place->first;
  pick.y = place->second;
  // Settled already (Stage::Settle).
  m_steer.frames = std::max(m_steer.frames, Orca::UX::Queue::STEER_SETTLE_FRAMES);
  const auto step = Orca::UX::Queue::StepOwnPick(CssPortOf(own), pick, &m_steer);
  if (step.done)
    return HandOver(port, own);
  m_pad.emplace();
  m_pad->button = step.buttons;
  m_pad->stickX = step.stick_x;
  m_pad->stickY = step.stick_y;
  return false;
}

GCPadStatus OwnPick::Pad(const GCPadStatus& player)
{
  if (!Drives())
    return player;
  const auto pushed = [](u8 at, int centre) {
    return std::abs(static_cast<int>(at) - centre) >= Orca::UX::PadKeys::STICK_OFF;
  };
  // START alone picks nothing: it waits for the token like every other press of it.
  const u16 fresh = player.button & Orca::UX::PadKeys::ALL_BUTTONS & ~m_buttons & ~PAD_BUTTON_START;
  m_buttons = player.button;
  // Nor does a press while the select still comes up.
  if (m_stage != Stage::Settle)
  {
    m_touched |= fresh != 0 || pushed(player.stickX, GCPadStatus::MAIN_STICK_CENTER_X) ||
                 pushed(player.stickY, GCPadStatus::MAIN_STICK_CENTER_Y);
  }
  if (m_pad && !m_touched)
    return *m_pad;
  GCPadStatus pad = player;
  if (m_hold_start)
    pad.button &= ~PAD_BUTTON_START;
  if (m_lift)
    pad.button |= PAD_BUTTON_B;
  return pad;
}

static std::optional<Target> TargetFor(const Guest& g, const Picks* pick)
{
  const auto slot = pick ? CharacterSlot(g, pick->character) : std::nullopt;
  const auto place = slot ? SquarePlace(*slot) : std::nullopt;
  if (!place)
    return std::nullopt;
  return Target{*slot, CostumePlace(g, pick->character, pick->costume), place->first, place->second};
}

std::optional<u8> TeamSelect::LocalSeat(u8 port) const
{
  const auto* row = m_peers.Port(port);
  if (row && row->peer_id == m_peers.LocalPeer())
    return row->local_seat;
  return std::nullopt;
}

TeamSelect::RemotePads TeamSelect::Frame(const Guest& g, const PortPicks& previews, bool played)
{
  RemotePads pads;
  const bool results = played && CurrentScene(g, "scVsResult");
  m_result_frames = results ? m_result_frames + 1 : 0;
  if (!results)
    Orca::UX::TeamRules::PinSelectTeams(g, m_peers);

  bool local_down = true;
  for (const auto& row : m_peers.LocalSeats())
  {
    const SelectPanel own = ReadSelectPanel(g, row.port);
    if (m_restore && row.local_seat == 0 && own.readable && !results)
    {
      // The search used P1. The grant can put that player on any port. Drive only the
      // assigned hand, and let go as soon as the token and costume have been restored.
      const Choice pick = *m_restore->Chosen();
      if (m_restore->Frame(row.port, own, {}, std::nullopt, SquarePlace(pick.slot)))
        m_restore.reset();
      else
        pads[row.port] = m_restore->Pad({});
    }
    local_down &= Down(own) && !m_restore;
  }

  for (u8 port = 0; port < pads.size(); ++port)
  {
    if (!m_peers.Port(port) || LocalSeat(port))
      continue;
    if (results)
    {
      pads[port].emplace();
      if (m_result_frames % PRESS_EVERY < PRESS_FOR)
        pads[port]->button |= PAD_BUTTON_A;
      continue;
    }
    const auto panel = ReadSelectPanel(g, port);
    if (!panel.readable)
    {
      m_state[port] = {};
      continue;
    }
    const auto it = previews.find(port);
    const auto target = TargetFor(g, it == previews.end() ? nullptr : &it->second);
    pads[port] = Step(panel, local_down, target, &m_state[port]);
    // A token left on the old port can reserve the only copy of this costume.
    if (m_restore && MatchesPick(panel, *m_restore->Chosen()) && m_state[port].frames % 4 == 0)
      pads[port]->button |= PAD_BUTTON_B;
  }
  return pads;
}

bool OverStage(const Guest& g)
{
  const auto stage = CurrentScene(g, "scSelStage");
  const auto task = stage ? g.Ptr(*stage + 0x3AC) : std::nullopt;
  const u32 hover = task ? g.U32(*task + Orca::UX::RankedPPlus::SSS_HOVERED) : 0;
  return hover > 0 && hover < Orca::UX::RankedPPlus::PAGE_ITEM;
}

void SetStagePad(std::optional<GCPadStatus> pad)
{
  s_stage_pad = pad;
}

void Frame(const Guest& g, bool connected, bool played, Ports ports,
           const std::optional<Picks>& theirs, u8 results)
{
  s_confirm = false;
  if (s_ranked)
  {
    const bool fighters = connected && CurrentScene(g, "scSelctCharacter").has_value();
    const bool stages = connected && CurrentScene(g, "scSelStage").has_value();
    JoinPanel::RankedScreen(fighters || stages, stages);
    const auto turn = CurrentSetTurn();
    const auto panel = fighters ? ReadSelectPanel(g, ports.own) : SelectPanel{};
    const bool placed = panel.readable && Down(panel);
    const bool other = fighters && Down(ReadSelectPanel(g, ports.other));
    s_ranked_input.Frame(turn, fighters, stages, placed && !s_own.Restoring(), other,
                         stages && OverStage(g));
  }
  if (!connected || !CurrentScene(g, "scSelctCharacter"))
    s_restoring_search = false;
  s_ports = {};
  s_pad.reset();
  if (s_results != SelectExit::SECOND_SEAT_PORT)
    s_results_released = false;
  s_results.reset();
  if (played && CurrentScene(g, "scVsResult"))
  {
    // Between matches both machines drive P1 locally. In singles, automatic P2
    // confirms would hide its stats before the player got to read them.
    s_results = static_cast<u8>(results & 0xF & ~(1 << s_ports.own));
    s_pad.emplace();
    if (results != RESULTS_1V1 && ++s_frames % PRESS_EVERY < PRESS_FOR)
      s_pad->button |= PAD_BUTTON_A;
    return;
  }
  const SelectPanel seat = connected ? ReadSelectPanel(g, ports.other) : SelectPanel{};
  if (!connected)
  {
    // Between pairings this machine's controller is port 0's.
    s_own.Watch(0, ReadSelectPanel(g, 0));
    s_own.Arm();
  }
  if (!seat.readable)
  {
    if (connected)
      s_own.Frame(ports.own, {}, {}, std::nullopt, std::nullopt);
    s_frames = 0;
    s_state = {};
    return;
  }
  s_ports = ports;
  const SelectPanel own = ReadSelectPanel(g, ports.own);
  // Where the squares are, from both hands.
  s_places.Frame(ports.own, CssPortOf(own));
  s_places.Frame(ports.other, CssPortOf(seat));

  const auto target = TargetFor(g, theirs ? &*theirs : nullptr);
  if (target != s_shown)
  {
    s_shown = target;
    if (theirs)
    {
      NOTICE_LOG_FMT(ROLLBACK, "omc: the other player picked character {:#x} costume {}: {}",
                     theirs->character, theirs->costume,
                     target ? fmt::format("square {:#x} at {:.2f}, {:.2f}, colour {}", target->slot,
                                          target->x, target->y, target->costume) :
                              "no square for it, so a stand-in");
    }
  }
  const auto& chosen = s_own.Chosen();
  if (s_own.Frame(ports.own, own, seat, target, chosen ? SquarePlace(chosen->slot) : std::nullopt))
  {
    NOTICE_LOG_FMT(ROLLBACK, "omc: P{} is this player's: square {:#x} costume {}, token {}",
                   ports.own + 1, own.character, own.costume, Down(own) ? "down" : "in hand");
  }
  const bool was_steering = s_state.steering;
  s_pad = Step(seat, Down(own) && !s_own.Restoring(), target, &s_state);
  // Never press through on a remembered port, a hovering token or another costume.
  // Ranked lets the player make a new choice and lock on their own turn.
  if (s_restoring_search && !s_own.Restoring())
  {
    if (s_ranked || !MatchesPick(own, *s_search_pick))
      s_restoring_search = false;
    else if (Down(seat) && !s_state.steering)
      s_confirm = ++s_confirm_frames % PRESS_EVERY < PRESS_FOR;
  }
  if (s_own.SeatBlocks() && s_state.frames % 4 == 0)
    s_pad->button |= PAD_BUTTON_B;
  if (was_steering && !s_state.steering)
  {
    NOTICE_LOG_FMT(ROLLBACK, "omc: the second seat shows square {:#x} colour {} ({} frames)",
                   seat.character, seat.costume, s_state.steer.frames);
  }
}

// Team selects can have interleaved local and remote hands. Snapshot the
// controllers once per menu frame, in the same seat order as gameplay.
static TeamSelect::RemotePads s_team_pads;

void ClearTeam()
{
  s_team_pads = {};
}

void ClearSteering()
{
  SetSearchPick(std::nullopt);
  SetStagePad(std::nullopt);
  ClearTeam();
  s_ports = {};
  s_pad.reset();
  s_results.reset();
  s_frames = 0;
  s_state = {};
  s_places = {};
  s_shown.reset();
  s_own.ForgetPorts();
  s_own.Arm();
}

bool OwnTokenDown(const SelectPanel& own)
{
  return own.readable && Down(own) && !s_own.Restoring();
}

bool OwnRestoring()
{
  return s_own.Restoring();
}

bool OwnDrives()
{
  return s_results == SelectExit::SECOND_SEAT_PORT || s_own.Drives() || s_restoring_search ||
         s_ranked_input.Active() || s_stage_pad;
}

GCPadStatus OwnPad(const GCPadStatus& player)
{
  if (s_results == SelectExit::SECOND_SEAT_PORT)
  {
    // A or Start left down from the fight must not dismiss either column.
    // A pages through details, Start skips them. Only P1 gets replay (Z).
    constexpr u16 confirm = PAD_BUTTON_A | PAD_BUTTON_START;
    if (!(player.button & confirm))
      s_results_released = true;
    s_pad->button = s_results_released ? player.button & confirm : 0;
    auto local = player;
    local.button = static_cast<u16>((player.button & ~confirm) | s_pad->button);
    return local;
  }
  if (s_stage_pad)
    return *s_stage_pad;
  if (s_ranked_input.Stages())
    return s_ranked_input.Pad(player);
  if (s_restoring_search)
  {
    // An actual input wins even on the sample that would have pressed Start.
    if (!s_ranked && ((player.button & Orca::UX::PadKeys::ALL_BUTTONS) ||
                      std::abs(int(player.stickX) - GCPadStatus::MAIN_STICK_CENTER_X) >=
                          Orca::UX::PadKeys::STICK_OFF ||
                      std::abs(int(player.stickY) - GCPadStatus::MAIN_STICK_CENTER_Y) >=
                          Orca::UX::PadKeys::STICK_OFF))
    {
      s_restoring_search = s_confirm = false;
      s_own.StopRestoring();
      return player;
    }
    GCPadStatus pad = s_own.Pad({});
    if (s_confirm)
      pad.button |= PAD_BUTTON_START;
    return pad;
  }
  return s_own.Pad(s_ranked_input.Pad(player));
}

void WatchOwn(const Guest& g, u8 port)
{
  s_own.Watch(port, ReadSelectPanel(g, port));
  s_own.Arm();
}

void TeamSelect::Drive(const Guest& g, const PortPicks& previews, bool played)
{
  s_team_pads = Frame(g, previews, played);
  if (!CurrentScene(g, "scSelctCharacter") && !(played && CurrentScene(g, "scVsResult")))
    return;
  for (const auto& row : m_peers.LocalSeats())
    if (!s_team_pads[row.port])
      s_team_pads[row.port] = ReadLocalPad(nullptr, nullptr, row.local_seat);
}

int LocalPort()
{
  return s_ports.own;
}

std::optional<GCPadStatus> Pad(int port)
{
  // Port zero still samples the actual controller for the host menu (MenuPad).
  if ((s_ranked_input.Stages() || s_stage_pad) && port != 0)
    return GCPadStatus{};
  if (port >= 0 && static_cast<size_t>(port) < s_team_pads.size() && s_team_pads[port])
    return s_team_pads[port];
  if (s_results)
  {
    if (port < 0 || port >= 4 || !(*s_results >> port & 1))
      return std::nullopt;
    // A pairing accepted over the results drives P1 before OwnPad runs.
    if (*s_results == SelectExit::SECOND_SEAT_PORT)
    {
      if (auto exit = SelectExit::Pad(0))
      {
        exit->button &= PAD_BUTTON_A | PAD_BUTTON_START;
        return exit;
      }
    }
    return s_pad;
  }
  return port == s_ports.other ? s_pad : std::nullopt;
}
}  // namespace Omc::SecondSeat
