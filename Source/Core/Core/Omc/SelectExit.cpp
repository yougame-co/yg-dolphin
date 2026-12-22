// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/SelectExit.h"

#include <atomic>

#include <fmt/format.h>

#include "Core/Omc/BrawlMatch.h"
#include "Core/Omc/Guest.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/Games/Brawl/OnlineMenu.h"
#include "InputCommon/GCPadStatus.h"

namespace Omc::SelectExit
{
namespace
{
// The stage select goes back at a press; the character select once B is held, a placed token first
// going back to the hand at a press. So: taps on one, a long hold with a short let-go on the other.
constexpr u32 TAP_EVERY = 20, TAP_FOR = 4;
constexpr u32 HOLD_EVERY = 96, HOLD_FOR = 90;

std::atomic<bool> s_active = false;
std::atomic<u16> s_buttons = 0;
std::atomic<u8> s_ports = OWN_PORT;  // the ports s_buttons press
u32 s_frames = 0;  // CPU thread

// scClearGetter inherits the last menu controller, which can be the other seat. Its
// task reads that pad at 0x800BACEC. Point just this announcement at the local pad.
void UseLocalPad(Orca::UX::GuestMemory& memory)
{
  const u32 scene = memory.Read32(memory.Read32(0x805A0060) + 4);
  if (!memory.Valid(scene + 8) || !memory.Valid(scene + 0x14) || memory.Read32(scene + 0x14) != 1)
    return;
  const u32 task = memory.Read32(scene + 8);
  if (memory.Valid(task + 0x3C) && memory.Read32(task + 0x3C) == 0x80456CAC &&
      memory.Valid(task + 0xF8) && memory.Read32(task + 0xF8) != 0)
    memory.Write32(task + 0xF8, 0);
}
}  // namespace

u16 Buttons(Screen screen, u32 frame)
{
  switch (screen)
  {
  case Screen::Challenge:
  case Screen::Stages:
    return frame % TAP_EVERY < TAP_FOR ? PAD_BUTTON_B : 0;
  case Screen::Characters:
    return frame % HOLD_EVERY < HOLD_FOR ? PAD_BUTTON_B : 0;
  case Screen::Confirm:
    return frame % TAP_EVERY < TAP_FOR ? PAD_BUTTON_A : 0;
  case Screen::Title:
    return frame % TAP_EVERY < TAP_FOR ? PAD_BUTTON_START : 0;
  default:
    return 0;
  }
}

u8 PressedPorts(std::string_view scene, u8 results)
{
  return scene == "scVsResult" ? static_cast<u8>(results | OWN_PORT) : OWN_PORT;
}

bool Entry::Advance(Orca::UX::GuestMemory& memory, bool enter_versus)
{
  const std::string scene = Orca::UX::ReadSceneName(memory);
  const std::string sequence = Orca::UX::ReadSequenceName(memory);
  Screen screen = Screen::Other;
  // Any button dismisses the announcement (0x800BC554), then B leaves the board
  // (0x800BB0F0). Leave the Vault's own challenge board alone.
  if (sequence == "sqPrizeCheck" && scene == "scClearGetter")
  {
    UseLocalPad(memory);
    screen = Screen::Challenge;
  }
  else if (scene == "scVsResult" || (sequence == "sqPrizeCheck" && scene == "scPrizeInfo"))
    screen = Screen::Confirm;
  else if (scene == "scTitle")
    screen = Screen::Title;
  else if (sequence == "sqVsMelee" && scene == "scSelctCharacter")
    screen = Screen::Characters;
  else if (sequence == "sqVsMelee" && scene == "scSelStage")
    screen = Screen::Stages;

  if (screen == Screen::Other || pad_frames >= LIMIT_FRAMES)
  {
    Stop();
    return scene == "muMenuMain" && (!enter_versus || Orca::UX::RequestVersus(memory));
  }
  s_ports = PressedPorts(scene, results);
  s_buttons = Buttons(screen, ++pad_frames);
  s_active = true;
  return false;
}

std::string MatchName(std::string_view name)
{
  // The OMC0 peer's p_name holds 32 bytes plus the terminator. Show the same complete
  // UTF-8 prefix on this machine when the launcher provided a longer name.
  if (name.size() > 32)
  {
    size_t end = 32;
    while (end && (static_cast<u8>(name[end]) & 0xC0) == 0x80)
      --end;
    name = name.substr(0, end);
  }
  while (!name.empty() && name.front() == ' ')
    name.remove_prefix(1);
  while (!name.empty() && name.back() == ' ')
    name.remove_suffix(1);
  // "Player" is omc's own name for a copy nobody named (omc_config.name, $OMC_PLAYER_NAME): no name.
  return name == "Player" ? "" : std::string(name);
}

std::string Them(std::string_view name)
{
  const std::string player = MatchName(name);
  return player.empty() ? "The other player" : player;
}

std::string WaitingText(std::string_view them, bool menu)
{
  // "The other player" in the middle of a sentence.
  const std::string who = them == "The other player" ? "the other player" : std::string(them);
  return fmt::format("Waiting for {} to pick{}", who,
                     menu ? " · Esc or hold Z+Start to leave" : "");
}

void Start()
{
  s_frames = 0;
  s_buttons = 0;
  s_ports = OWN_PORT;
  s_active = true;
}

void Stop()
{
  s_active = false;
  s_buttons = 0;
  s_ports = OWN_PORT;
}

bool Active()
{
  return s_active;
}

void Frame(const Guest& g)
{
  if (!s_active)
    return;
  const Screen screen = CurrentScene(g, "scSelctCharacter") ? Screen::Characters :
                        CurrentScene(g, "scSelStage")       ? Screen::Stages :
                                                              Screen::Other;
  if (++s_frames > LIMIT_FRAMES || CurrentScene(g, "muMenuMain"))
    return Stop();
  s_buttons = Buttons(screen, s_frames);
}

std::optional<GCPadStatus> Pad(int port)
{
  if (!s_active || port < 0 || port > 3 || !(s_ports >> port & 1))
    return std::nullopt;
  GCPadStatus pad;
  pad.button = s_buttons;
  return pad;
}
}  // namespace Omc::SelectExit
