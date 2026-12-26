// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/SecondSeat.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <string>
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
#include "Core/Orca/Games/Brawl/OnlineRules.h"
#include "Core/Orca/Games/Brawl/OnlineSeats.h"
#include "Core/Orca/Games/Brawl/PPlus/RankedPPlus.h"
#include "Core/Orca/Games/Brawl/PPlus/TeamRules.h"
#include "Core/Orca/UX/PadKeys.h"
#include "Core/Orca/UX/TextEntry.h"
#include "InputCommon/GCPadStatus.h"

namespace Omc::SecondSeat
{
namespace
{
constexpr u32 NOBODY = 0, HUMAN = 1, CPU = 2;

// A card can be blank for a moment as the select opens. It is open already, and A would make it a
// CPU's.
constexpr u32 BLANK_FRAMES = 5;

// A press every half second; up the screen and back down until the hand is on a fighter.
constexpr u32 PRESS_EVERY = 30, PRESS_FOR = 3, TURN_EVERY = 60;

// How long after the player's press its token or costume may still show up on the panel.
constexpr u32 PLACE_FRAMES = 60, COSTUME_FRAMES = 30;
// An A read this many frames before the panel shows the token in the hand can still place it: the
// frame that brings it there, one more as the game acts after its read, and two to spare, so that no
// quick pick is lost.
constexpr u32 EARLY_READS = 4;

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
std::optional<Choice> s_agreed;  // only while returning from stages with an accepted guest proposal
bool s_confirm = false;
u32 s_confirm_frames = 0;
bool s_put_back = false;    // PutBackBeforeSearch
int s_put_back_frames = 0;  // since it began, also while the panel can't be read
bool s_back_to_p1 = false;  // ReturnToP1 began it
u8 s_last_seat = 0;         // this player's port against the last opponent
u8 s_others = 0;            // the ports of the last opponents, as bits
bool s_leftover = false;    // a pairing left its tokens on the select
int s_leftover_frames = 0;  // since those of P2 to P4 began to come up
u8 s_lift = 0;              // Pad presses B for these ports, as bits
u32 s_lift_frames = 0;      // for the presses
bool s_hold_start = false;  // they lie there: START would open a match against nobody
bool s_hold_told = false;   // logged for this pairing
PlateGuard s_plates;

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

// Lifted. A token on its way up or down isn't, nor is one on a panel that is blank for a frame.
bool InHand(const SelectPanel& panel)
{
  return panel.kind == HUMAN && panel.in_hand && !panel.flying;
}

std::string Describe(const std::optional<Choice>& pick)
{
  return pick ? fmt::format("square {:#x} costume {}", pick->slot, pick->costume) : "nothing";
}
}  // namespace

void PlateGuard::Look(const SelectPanel& own, u8 port, const SelectPanel& over)
{
  namespace Rules = Orca::UX::Rules;
  m_empty = own.readable && own.kind == NOBODY ? m_empty + 1 : 0;
  m_on = m_near = false;
  if (!own.readable || !own.hand || own.name_list)
    return;
  const bool button = own.hand_target == Rules::CSS_HAND_BUTTON;
  const bool opens = own.hand_panel == port && m_empty > BLANK_FRAMES;
  m_on = button && own.hand_button == Rules::CSS_BUTTON_PLAYER_TYPE && !opens && over.kind != CPU;
  m_near = !button && own.kind != NOBODY &&
           own.hand_y < Orca::UX::OnlineSeats::TYPE_BUTTONS_A_FLOOR;
}

GCPadStatus PlateGuard::Read(GCPadStatus pad)
{
  const auto pushed = [](u8 at, int centre) {
    return std::abs(static_cast<int>(at) - centre) >= Orca::UX::PadKeys::STICK_OFF;
  };
  const bool a = (pad.button & PAD_BUTTON_A) != 0;
  const bool moves = pushed(pad.stickX, GCPadStatus::MAIN_STICK_CENTER_X) ||
                     pushed(pad.stickY, GCPadStatus::MAIN_STICK_CENTER_Y);
  m_held = a && (m_held || m_on || (m_near && moves));
  if (m_held)
    pad.button &= ~PAD_BUTTON_A;
  return pad;
}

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
  s_own.ForgetSearch();
  s_search_pick = pick;
  s_agreed.reset();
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
  const auto& chosen = s_own.Chosen();
  const auto& port = s_own.Port();
  // On its way from P2's card to P1's. ReturnToP1 made sure it is theirs.
  if (s_put_back && s_back_to_p1)
    return chosen;
  if (!Down(first) || !chosen)
    return std::nullopt;
  if (first.character == chosen->slot)
    return chosen;
  if (!port)
    return std::nullopt;
  // After a match Random shows the fighter it became. The search takes that one, the store doesn't.
  if (*port == 0)
    return chosen->slot == RANDOM ? std::optional(Choice{first.character, first.costume}) :
                                    std::nullopt;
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
  m_lift = m_hold_start = m_seat_blocks = m_touched = m_flying = m_only_join = false;
  m_nobody = 0;
  ForgetInput();
  m_buttons = 0xFFFF;
  m_costume.reset();
  m_pad.reset();
  m_steer = {};
  m_blocked_frames = m_colour_frames = 0;
}

bool OwnPick::IsMine(u8 port, const SelectPanel& own) const
{
  const auto& back = Back();
  if (!back)
    return false;
  // On the port their token lies on, the costume may be one the game gave out, and after a match a
  // Random pick shows the fighter it became. Any other fighter there isn't theirs.
  if (m_port == port &&
      (back->slot == own.character || (m_choice && m_choice->slot == RANDOM)))
    return true;
  return *back == Choice{own.character, own.costume};
}

void OwnPick::Store(u8 port, Choice pick, const char* hand)
{
  if (m_choice != pick)
  {
    NOTICE_LOG_FMT(ROLLBACK, "omc: stored pick: {} -> {}, by this player's {} on P{}",
                   Describe(m_choice), Describe(pick), hand, port + 1);
  }
  m_choice = pick;
  m_port = port;
  m_theirs &= ~(1 << port);
  m_search.reset();
}

void OwnPick::Input(const GCPadStatus& player)
{
  constexpr u16 NOT_COSTUME = PAD_BUTTON_A | PAD_BUTTON_B | PAD_BUTTON_START | PAD_BUTTON_LEFT |
                              PAD_BUTTON_RIGHT | PAD_BUTTON_UP | PAD_BUTTON_DOWN;
  const u16 before = std::exchange(m_held, player.button);
  const u16 fresh = player.button & Orca::UX::PadKeys::ALL_BUTTONS & ~before;
  if (fresh & PAD_BUTTON_A)
    m_placing = PLACE_FRAMES;
  if (fresh & PAD_BUTTON_B)
    m_lifting = PLACE_FRAMES;
  if (fresh & ~NOT_COSTUME)
    m_turning = COSTUME_FRAMES;
  // START moves no token: it says nothing about who put one down.
  m_moved |= (fresh & ~PAD_BUTTON_START) != 0 ||
             (Orca::UX::PadKeys::Down(player) & Orca::UX::PadKeys::STICK) != 0;
  // The same read's START then goes on: one press takes the fighter and enters with it.
  if ((fresh & PAD_BUTTON_START) && m_lying)
  {
    const auto [port, pick] = *std::exchange(m_lying, std::nullopt);
    Store(port, pick, "START");
    m_hold_start = m_wrong = false;
  }
}

void OwnPick::CountDown()
{
  if (m_placing)
    --m_placing;
  if (m_turning)
    --m_turning;
  if (m_lifting)
    --m_lifting;
}

void OwnPick::Sit(u8 port, const SelectPanel& own)
{
  m_theirs |= 0xF & ~(1 << port);
  if (Down(own) && m_choice && m_choice->slot == own.character)
    m_port = port;
  else if (m_port != port)
    m_port.reset();
}

std::string OwnPick::InFlight(u8 port, const SelectPanel& own) const
{
  return fmt::format("P{} square {:#x} costume {}, frame {}, stored: {}, {}", port + 1,
                     own.character, own.costume, m_frames, Describe(Back()),
                     m_theirs >> port & 1 ? "an opponent's last" : "no opponent's");
}

void OwnPick::Look(const SelectPanel& own)
{
  const bool before = std::exchange(m_in_hand, InHand(own));
  if (m_in_hand && !before)
  {
    if (m_placing <= PLACE_FRAMES - EARLY_READS)
      m_placing = 0;
    m_moved = false;
    m_left.reset();
  }
  else if (before && !m_in_hand)
  {
    m_left = Evidence{m_placing != 0, m_moved};
  }
}

void OwnPick::NoteFlight(u8 port, const SelectPanel& own, bool orca)
{
  if (std::exchange(m_flying, own.flying) || !own.flying || m_placing || m_lifting || orca)
    return;
  NOTICE_LOG_FMT(ROLLBACK, "omc: a token flies {} without the player's A or B: {}",
                 m_in_hand ? "from the hand" : "from its place", InFlight(port, own));
}

bool OwnPick::HandOver(u8 port, const SelectPanel& own)
{
  if (own.flying)
    NOTICE_LOG_FMT(ROLLBACK, "omc: hand-over with a token in flight: {}", InFlight(port, own));
  // Their first input was the A that put it down, or their fighter lies here, whatever its costume.
  const Choice shown{own.character, own.costume};
  if (Down(own) && m_touched && m_left && m_left->placing)
  {
    Store(port, shown, "A");
  }
  else if (Down(own) && Back() && Back()->slot == own.character)
  {
    m_port = port;
    m_theirs &= ~(1 << port);
  }
  m_watched = port;
  // Their A can have sent it off already. What moved it before was Orca.
  if (Down(own))
    m_left.reset();
  if (m_left)
    m_left->moved = false;
  m_moved = false;
  m_restoring = m_lift = m_seat_blocks = false;
  m_wrong = Down(own) && !IsMine(port, own);
  m_hold_start = m_wrong && Unclaimed(port);
  if (m_hold_start)
    m_lying.emplace(port, shown);
  m_costume = Down(own) ? std::optional(own.costume) : std::nullopt;
  m_pad.reset();
  return true;
}

void OwnPick::Watch(u8 port, const SelectPanel& own)
{
  m_lying.reset();
  if (!own.readable)
  {
    NewSelect();
    m_unseen = 0;
    return;
  }
  ++m_frames;
  if (std::exchange(m_watched, port) != port)
  {
    // What was in the hand on the other port says nothing about this one's token.
    m_costume.reset();
    m_unseen = 0;
    ForgetInput();
  }
  NoteFlight(port, own, SelectExit::Active());
  Look(own);
  const bool turning = m_turning != 0;
  CountDown();
  if (!Down(own))
  {
    m_costume.reset();
    return;
  }
  // The panels fill in over the select's first frames: a token down by then was kept by the game.
  const bool settled = m_frames > Orca::UX::Queue::STEER_SETTLE_FRAMES;
  // Without the player's A, Orca or the select itself put it there: not their pick. Should their A
  // ever go unseen, the second token on one select that went down after their own stick or button
  // moved while it was in the hand is theirs all the same: nobody is stuck on an old pick. A token
  // that moves with their controller at rest never is, however often it lands.
  const auto left = std::exchange(m_left, std::nullopt);
  const bool landed = left && settled;
  const bool placing = left && left->placing, moved = left && left->moved;
  if (landed && moved)
  {
    m_theirs &= ~(1 << port);
    if (!placing)
      ++m_unseen;
  }
  const bool placed = landed && (placing || (moved && m_unseen > 1));
  const Choice shown{own.character, own.costume};
  // X, not a costume the game chose (the other port has this player's).
  const auto before = std::exchange(m_costume, own.costume);
  const bool turned = settled && turning && before && *before != own.costume && m_port == port &&
                      m_choice && m_choice->slot == own.character;
  if (placed)
    m_placing = 0;
  if (placed || turned)
    Store(port, shown, !placed ? "costume button" : placing ? "A" : "second try (no A seen)");
  else if (settled && Unclaimed(port))
    m_lying.emplace(port, shown);
}

bool OwnPick::Frame(u8 port, const SelectPanel& own, const SelectPanel& seat,
                    const std::optional<Target>& theirs,
                    const std::optional<std::pair<float, float>>& place)
{
  m_lying.reset();
  if (own.readable)
    m_theirs |= 0xF & ~(1 << port);
  if (!m_restoring)
  {
    Watch(port, own);
    if (!own.readable)
      return false;
    m_wrong = Down(own) && !IsMine(port, own);
    // Nothing stored: it stays, and START waits for one of the player's own (Input).
    m_hold_start = m_wrong && Unclaimed(port);
    if (!m_wrong || m_hold_start || m_frames <= Orca::UX::Queue::STEER_SETTLE_FRAMES)
      return false;
    NOTICE_LOG_FMT(ROLLBACK, "omc: P{} shows square {:#x} costume {}, not this player's pick ({}): {}",
                   port + 1, own.character, own.costume, Describe(Back()),
                   Back() ? "putting theirs back" : "they pick again");
    // START waits from this frame on, as at a new pairing.
    Arm();
  }
  if (!own.readable)
  {
    NewSelect();
    m_unseen = 0;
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
  m_lift = false;
  const bool blocked_before = std::exchange(m_seat_blocks, false);
  const u32 t = m_frames++;
  const bool down = Down(own);
  NoteFlight(port, own, m_stage != Stage::Settle || SelectExit::Active());
  Look(own);
  CountDown();
  m_hold_start = m_wrong = down && !IsMine(port, own);
  if (m_stage == Stage::Settle)
  {
    if (t < static_cast<u32>(Orca::UX::Queue::STEER_SETTLE_FRAMES))
      return false;
    // Theirs already or to take with START, or the same port with the token up: as they left it.
    const bool as_left = !down && m_port == port;
    if (down ? !m_hold_start || Unclaimed(port) : as_left && own.kind != NOBODY)
      return HandOver(port, own);
    m_only_join = as_left;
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
  const auto& back = Back();
  // Their own card opens by itself, also for a player with no pick yet: until then only the other
  // player's shows.
  m_nobody = own.kind == NOBODY ? m_nobody + 1 : 0;
  if (m_nobody && !m_touched)
  {
    m_pad.emplace();
    if (m_nobody > BLANK_FRAMES && (m_nobody - BLANK_FRAMES - 1) % PRESS_EVERY < PRESS_FOR)
      m_pad->button |= PAD_BUTTON_A;
    return false;
  }
  if (m_touched || m_only_join || !back || !place || own.kind > HUMAN)
    return HandOver(port, own);
  const auto same = [&](u32 slot, u32 costume) { return *back == Choice{slot, costume}; };
  // The game gives out each costume of a fighter once. The last opponent's port may still show this
  // one: it lets go, unless this opponent picked the same. Then any costume the game gives will do.
  const bool taken = theirs && same(theirs->slot, theirs->costume);
  // On a swap, lifting the old token can leave its hand hovering on the same square.
  // Move it clear while our hand travels. A and X wait until that panel shows it gone, however many
  // presses of B that takes: in the hand and off the square. In flight or blank it isn't yet.
  constexpr u32 RELEASE_LIMIT_FRAMES = 90, STUCK_FRAMES = 12;
  const bool holds = seat.kind == HUMAN && seat.character == back->slot &&
                     (seat.in_hand || seat.costume == back->costume);
  m_seat_blocks = !taken && (holds || (blocked_before && !seat.in_hand && !Down(seat)));
  const bool releasing = m_seat_blocks && ++m_blocked_frames <= RELEASE_LIMIT_FRAMES;
  Orca::UX::Queue::Identity pick;
  pick.character = static_cast<int>(back->slot);
  pick.costume = static_cast<int>(taken && down ? own.costume : back->costume);
  pick.x = place->first;
  pick.y = place->second;
  // Settled already (Stage::Settle).
  m_steer.frames = std::max(m_steer.frames, Orca::UX::Queue::STEER_SETTLE_FRAMES);
  const auto step = Orca::UX::Queue::StepOwnPick(CssPortOf(own), pick, &m_steer);
  if (down && own.character == back->slot && own.character != RANDOM &&
      own.costume != back->costume)
  {
    // X advances through list positions. If it skips the requested position, keep the
    // adjacent free one. A stuck panel must not run out the generic three-second timer.
    const auto previous = std::exchange(m_costume, own.costume);
    if (previous != own.costume || releasing)
      m_colour_frames = 0;
    const bool skipped = previous && (*previous < back->costume || *previous > own.costume) &&
                         own.costume > back->costume;
    // A hand over the square reserves nothing for good: X goes on until it is clear.
    const bool blocked = m_seat_blocks && Down(seat) && !releasing &&
                         (own.costume == back->costume + 1 || own.costume + 1 == back->costume);
    if (taken || blocked || skipped || ++m_colour_frames > STUCK_FRAMES || step.done)
    {
      NOTICE_LOG_FMT(ROLLBACK, "omc: P{} costume wanted {}, shown {} ({}), other seat square {:#x} "
                               "costume {} ({})",
                     port + 1, back->costume, own.costume,
                     taken ? "opponent chose it" : blocked ? "still reserved" :
                     skipped ? "skipped" : "no progress",
                     seat.character, seat.costume, seat.in_hand ? "in hand" : "down");
      return HandOver(port, own);
    }
  }
  if (step.done)
    return HandOver(port, own);
  m_pad.emplace();
  m_pad->button = step.buttons;
  if (releasing)
    m_pad->button &= ~(PAD_BUTTON_A | PAD_BUTTON_X);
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
      const Choice pick = *m_restore->Back();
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
    if (m_restore && MatchesPick(panel, *m_restore->Back()) && m_state[port].frames % 4 == 0)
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

// After a pairing its tokens lie on the select, and START would open a match against nobody. The
// ports whose token has to come up now, as bits. It does so once: another player at this machine
// can sit down there after it. Off P1 this player's own fighter lies on their port, which the next
// search goes by (OwnToken), so it stays until P1's, another player's, is up (ReturnToP1, or the
// player's B). Once theirs lies on P1 it waits for nobody there. After a group match P3 and P4 lose
// their controllers: the wait ends then too.
static u8 LiftLeftover(const Guest& g)
{
  // Never for good: a select that can't be read is the player's too.
  const auto unread = [&g]() -> u8 {
    if (CurrentScene(g, "scSelctCharacter") &&
        ++s_leftover_frames >= Orca::UX::Queue::STEER_LIMIT_FRAMES)
    {
      s_leftover = false;
    }
    return 0;
  };
  if (SelectExit::Active())
    return 0;
  const SelectPanel first = ReadSelectPanel(g, 0);
  if (!first.readable)
    return unread();
  const bool own_stays = (s_others & 1) && s_own.Port() != 0 && (Down(first) || first.flying);
  const u8 ports = (s_others | (own_stays ? 0 : 1 << s_last_seat)) & 0b1110;
  u8 down = 0;
  bool waits = own_stays;
  for (u8 port = 1; port < 4; ++port)
  {
    if (!(ports >> port & 1))
      continue;
    const SelectPanel panel = ReadSelectPanel(g, port);
    if (!panel.readable && port == 1)
      return unread();
    waits |= !panel.readable || Down(panel) || panel.flying;
    if (Down(panel))
      down |= 1 << port;
  }
  if (!waits || (!own_stays && ++s_leftover_frames >= Orca::UX::Queue::STEER_LIMIT_FRAMES))
    s_leftover = false;
  return s_leftover ? down : 0;
}

void Frame(const Guest& g, bool connected, bool played, Ports ports,
           const std::optional<Picks>& theirs, u8 results, std::optional<Choice> agreed)
{
  // Raw input is sampled before OwnPad. Discard even a press carried into the
  // first frame of the lock, while the other panel may still be missing.
  if (!connected)
    agreed.reset();
  // The next pairing, or the way out of this select, comes before ReturnToP1's end.
  if (s_put_back && s_back_to_p1 &&
      (connected || SelectExit::Active() || !CurrentScene(g, "scSelctCharacter")))
    PutBackBeforeSearch(false);
  const bool new_lock = std::exchange(s_agreed, agreed) != agreed;
  if (agreed || SelectExit::Active())
    s_own.ForgetInput();
  if (agreed && new_lock)
  {
    s_restoring_search = false;
    s_own.Restore(*agreed);
  }
  s_confirm = s_hold_start = false;
  const SelectPanel mine = connected ? ReadSelectPanel(g, ports.own) : SelectPanel{};
  s_plates.Look(mine, ports.own,
                mine.hand_panel < 0 ? SelectPanel{} : ReadSelectPanel(g, mine.hand_panel));
  if (s_ranked)
  {
    const bool fighters = connected && CurrentScene(g, "scSelctCharacter").has_value();
    const auto stage = connected ? CurrentScene(g, "scSelStage") : std::nullopt;
    const bool stages = stage.has_value();
    JoinPanel::RankedScreen(fighters || stages, stages);
    const auto turn = CurrentSetTurn();
    const auto panel = fighters ? ReadSelectPanel(g, ports.own) : SelectPanel{};
    const bool placed = panel.readable && Down(panel);
    const bool other = fighters && Down(ReadSelectPanel(g, ports.other));
    s_ranked_input.Frame(turn, fighters, stages, placed && !s_own.Restoring(), other,
                         stages && OverStage(g), stage ? StageCursor::Read(g, *stage) : std::nullopt);
  }
  if (!connected || !CurrentScene(g, "scSelctCharacter"))
    s_restoring_search = false;
  s_ports = {};
  s_pad.reset();
  s_lift = 0;
  ++s_lift_frames;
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
  if (!connected && s_leftover)
    s_lift = LiftLeftover(g);
  s_hold_start = !connected && s_leftover && CurrentScene(g, "scSelctCharacter");
  if (!connected && s_put_back)
  {
    const SelectPanel own = ReadSelectPanel(g, 0), second = ReadSelectPanel(g, 1);
    // After a group match this player's token can lie on P3 or P4.
    const SelectPanel other = s_last_seat > 1 ? ReadSelectPanel(g, s_last_seat) : second;
    s_put_back = !s_own.Frame(0, own, other, std::nullopt, SquarePlace(s_own.Back()->slot));
    // Never for good: OwnPick counts only while the panel can be read.
    if (s_put_back && ++s_put_back_frames >= Orca::UX::Queue::STEER_LIMIT_FRAMES)
      PutBackBeforeSearch(false);
    if (s_put_back && Down(second))
      s_pad.emplace().button = ++s_frames % 4 == 0 ? PAD_BUTTON_B : 0;
    return;
  }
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
  s_last_seat = ports.own;
  s_others = 1 << ports.other;
  s_leftover = true;
  s_leftover_frames = 0;
  s_hold_told = false;
  const SelectPanel own = ReadSelectPanel(g, ports.own);
  if (agreed && !s_own.Restoring() && (!Down(own) || own.character != agreed->slot))
    s_own.Restore(*agreed);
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
  const auto& back = s_own.Back();
  if (s_own.Frame(ports.own, own, seat, target, back ? SquarePlace(back->slot) : std::nullopt))
  {
    NOTICE_LOG_FMT(ROLLBACK, "omc: P{} is this player's: square {:#x} costume {}, token {}",
                   ports.own + 1, own.character, own.costume, Down(own) ? "down" : "in hand");
  }
  const bool was_steering = s_state.steering;
  // The same costume can arrive in both previews before either learns the other's pick.
  // Once occupied here, let the second token keep the game's alternate instead of cycling X.
  auto preview = target;
  if (preview && !s_own.Restoring() && MatchesPick(own, {preview->slot, preview->costume}) &&
      Down(seat) && seat.character == preview->slot)
    preview->costume = seat.costume;
  s_pad = Step(seat, Down(own) && !s_own.Restoring(), preview, &s_state);
  // Never press through on a remembered port, a hovering token or another costume.
  // Ranked lets the player make a new choice and lock on their own turn.
  if (s_restoring_search && !s_own.Restoring())
  {
    if (s_ranked || !MatchesPick(own, *s_search_pick))
      s_restoring_search = false;
    else if (Down(seat) && !s_state.steering)
      s_confirm = ++s_confirm_frames % PRESS_EVERY < PRESS_FOR;
  }
  if (s_own.SeatBlocks())
  {
    s_pad->button = 0;
    if (seat.in_hand && !seat.flying)
    {
      // Toward the middle, one way for the whole select: on a middle column the hand's own side
      // changes with every crossing, and it would never leave the square. A second at most.
      constexpr u32 CLEAR_FRAMES = 60;
      if (!s_state.clear_x)
        s_state.clear_x = seat.hand_x < 0 ? 0xFF : 0;
      if (s_state.clear_frames < CLEAR_FRAMES)
      {
        ++s_state.clear_frames;
        s_pad->stickX = *s_state.clear_x;
      }
    }
    else if (Down(seat) && s_state.frames % 4 == 0)
      s_pad->button |= PAD_BUTTON_B;
  }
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
  s_leftover = s_hold_start = s_put_back = s_back_to_p1 = false;
  s_lift = 0;
  s_frames = 0;
  s_state = {};
  s_places = {};
  s_shown.reset();
  s_plates = {};
  s_own.ForgetPorts();
  s_own.Trust();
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

void OwnInput(const GCPadStatus& player)
{
  // A press for a panel isn't one for the fighters, nor is a button still held as it closes.
  if (s_agreed || Orca::UX::TextEntry::PadCaptured())
    s_own.ForgetInput();
  else
    s_own.Input(player);
}

bool OwnWrong()
{
  return s_own.Wrong();
}

void ForgetPickForTests()
{
  s_own = {};
  s_last_seat = 0;
  s_leftover = s_hold_start = false;
}

void OwnAgain()
{
  s_own.Arm();
}

void PutBackBeforeSearch(bool on)
{
  // Random has no square to steer to. The card stays, and OwnToken goes by what it shows.
  const auto& pick = s_own.Chosen();
  if (std::exchange(s_put_back, on && pick && SquarePlace(pick->slot)) || s_put_back)
    s_own.Arm();
  s_put_back_frames = 0;
  s_back_to_p1 = false;
  if (s_put_back)
    s_own.ForgetSearch();
  // With Random stored, any fighter on their port counts as theirs. After a match as P2 it isn't.
  if (s_put_back || (on && s_last_seat != 0))
    s_own.ForgetPorts();
}

void ReturnToP1(const Guest& g)
{
  // Once: what follows forgets the port of their pick, and only another pairing seats them on P2.
  if (!s_leftover || s_put_back || !(s_others & 1) || s_own.Port() != s_last_seat ||
      SelectExit::Active() || !OwnToken(g) || !Down(ReadSelectPanel(g, s_last_seat)))
    return;
  PutBackBeforeSearch(true);
  s_back_to_p1 = s_put_back;
}

bool PuttingBack()
{
  return s_put_back;
}

bool NearPlates()
{
  return s_plates.Near();
}

GCPadStatus OwnPlates(const GCPadStatus& player)
{
  return s_plates.Read(player);
}

bool OwnDrives()
{
  return s_results == SelectExit::SECOND_SEAT_PORT || s_own.Drives() || s_restoring_search ||
         s_ranked_input.Active() || s_stage_pad || s_agreed || s_hold_start;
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
  if (s_agreed)
    return s_own.Pad({});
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
  auto pad = s_own.Pad(s_ranked_input.Pad(player));
  if (s_hold_start && (pad.button & PAD_BUTTON_START))
  {
    if (!std::exchange(s_hold_told, true))
      NOTICE_LOG_FMT(ROLLBACK, "omc: START waits: the last match's fighters still lie on the select");
    pad.button &= ~PAD_BUTTON_START;
  }
  return pad;
}

void WatchOwn(const Guest& g, u8 port, u8 others)
{
  s_leftover = others != 0;
  s_leftover_frames = s_lift = 0;
  s_hold_told = false;
  s_plates = {};
  if (s_leftover)
  {
    s_last_seat = port;
    s_others = others;
  }
  if (SelectExit::Active())
    s_own.ForgetInput();
  const SelectPanel own = ReadSelectPanel(g, port);
  s_own.Watch(port, own);
  if (own.readable)
    s_own.Sit(port, own);
  s_own.Arm();
}

void TeamSelect::Drive(const Guest& g, const PortPicks& previews, bool played)
{
  s_team_pads = Frame(g, previews, played);
  if (!CurrentScene(g, "scSelctCharacter") && !(played && CurrentScene(g, "scVsResult")))
    return;
  for (const auto& row : m_peers.LocalSeats())
  {
    const SelectPanel own = ReadSelectPanel(g, row.port);
    PlateGuard& plates = m_plates[row.port];
    plates.Look(own, row.port,
                own.hand_panel < 0 ? SelectPanel{} : ReadSelectPanel(g, own.hand_panel));
    if (s_team_pads[row.port])
      continue;
    s_team_pads[row.port] = plates.Read(ReadLocalPad(nullptr, nullptr, row.local_seat));
    if (row.local_seat == 0)
      OwnInput(*s_team_pads[row.port]);
  }
}

int LocalPort()
{
  return s_ports.own;
}

std::optional<GCPadStatus> Pad(int port)
{
  // Port zero still samples the actual controller for the host menu (MenuPad).
  // The deadline can also press Start back on the fighter screen, where the guest drives P2.
  if ((s_ranked_input.Stages() || s_stage_pad) && port != s_ports.own)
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
  if (port > 0 && port < 4 && (s_lift >> port & 1) && !(s_put_back && port == s_ports.other))
    return GCPadStatus{.button = static_cast<u16>(s_lift_frames % 4 == 0 ? PAD_BUTTON_B : 0)};
  return port == s_ports.other ? s_pad : std::nullopt;
}
}  // namespace Omc::SecondSeat
