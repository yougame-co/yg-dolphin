// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/SecondSeat.h"

#include <array>

#include <fmt/format.h>

#include "Common/Logging/Log.h"
#include "Core/Omc/BrawlMatch.h"
#include "Core/Omc/Guest.h"
#include "Core/Omc/Picks.h"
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

void Frame(const Guest& g, bool connected, bool played, Ports ports,
           const std::optional<Picks>& theirs)
{
  s_ports = {};
  s_pad.reset();
  if (played && CurrentScene(g, "scVsResult"))
  {
    // Ready for the next battle: the results wait for both seats.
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

  std::optional<Target> target;
  const auto slot = theirs ? CharacterSlot(g, theirs->character) : std::nullopt;
  const auto place = slot ? SquarePlace(*slot) : std::nullopt;
  if (place)
  {
    target = Target{*slot, CostumePlace(g, theirs->character, theirs->costume), place->first,
                    place->second};
  }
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

int LocalPort()
{
  return s_ports.own;
}

std::optional<GCPadStatus> Pad(int port)
{
  return port == s_ports.other ? s_pad : std::nullopt;
}
}  // namespace Omc::SecondSeat
