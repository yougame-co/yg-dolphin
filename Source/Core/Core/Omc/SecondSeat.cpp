// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/SecondSeat.h"

#include <array>

#include <fmt/format.h>

#include "Common/Logging/Log.h"
#include "Core/Omc/BrawlMatch.h"
#include "Core/Omc/Guest.h"
#include "Core/Omc/LocalPad.h"
#include "Core/Omc/Picks.h"
#include "Core/Orca/Games/Brawl/PPlus/TeamRules.h"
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
u32 s_frames = 0;
State s_state;
Orca::UX::Queue::PickPlaces s_places;
std::optional<Target> s_shown;  // last logged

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
    local_down &= Down(ReadSelectPanel(g, row.port));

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
  }
  return pads;
}

void Frame(const Guest& g, bool connected, bool played, Ports ports,
           const std::optional<Picks>& theirs, u8 results)
{
  s_ports = {};
  s_pad.reset();
  s_results.reset();
  if (played && CurrentScene(g, "scVsResult"))
  {
    // Ready for the next battle: the results wait for every fighter, and this machine's own
    // controller confirms only port 0.
    s_results = static_cast<u8>(results & 0xF & ~(1 << s_ports.own));
    s_pad.emplace();
    if (++s_frames % PRESS_EVERY < PRESS_FOR)
      s_pad->button |= PAD_BUTTON_A;
    return;
  }
  const SelectPanel seat = connected ? ReadSelectPanel(g, ports.other) : SelectPanel{};
  if (!seat.readable)
  {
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
  const bool was_steering = s_state.steering;
  s_pad = Step(seat, Down(own), target, &s_state);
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
  ClearTeam();
  s_ports = {};
  s_pad.reset();
  s_results.reset();
  s_frames = 0;
  s_state = {};
  s_places = {};
  s_shown.reset();
}

void TeamSelect::Drive(const Guest& g, const PortPicks& previews, bool played)
{
  s_team_pads = Frame(g, previews, played);
  if (!CurrentScene(g, "scSelctCharacter") && !(played && CurrentScene(g, "scVsResult")))
    return;
  for (const auto& row : m_peers.LocalSeats())
    s_team_pads[row.port] = ReadLocalPad(nullptr, nullptr, row.local_seat);
}

int LocalPort()
{
  return s_ports.own;
}

std::optional<GCPadStatus> Pad(int port)
{
  if (port >= 0 && static_cast<size_t>(port) < s_team_pads.size() && s_team_pads[port])
    return s_team_pads[port];
  if (s_results)
    return port >= 0 && port < 4 && (*s_results >> port & 1) ? s_pad : std::nullopt;
  return port == s_ports.other ? s_pad : std::nullopt;
}
}  // namespace Omc::SecondSeat
