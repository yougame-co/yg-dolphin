// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/SelectExit.h"

#include <atomic>

#include <fmt/format.h>

#include "Core/Omc/BrawlMatch.h"
#include "Core/Omc/Guest.h"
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
u32 s_frames = 0;  // CPU thread
}  // namespace

u16 Buttons(Screen screen, u32 frame)
{
  switch (screen)
  {
  case Screen::Stages:
    return frame % TAP_EVERY < TAP_FOR ? PAD_BUTTON_B : 0;
  case Screen::Characters:
    return frame % HOLD_EVERY < HOLD_FOR ? PAD_BUTTON_B : 0;
  default:
    return 0;
  }
}

std::string Them(std::string_view name)
{
  while (!name.empty() && name.front() == ' ')
    name.remove_prefix(1);
  while (!name.empty() && name.back() == ' ')
    name.remove_suffix(1);
  return name.empty() ? "The other player" : std::string(name);
}

std::string WaitingText(std::string_view them, u64 waited_us, bool menu)
{
  const u64 left_s = waited_us >= PICK_WAIT_US ? 0 : (PICK_WAIT_US - waited_us + 999'999) / 1'000'000;
  // "The other player" in the middle of a sentence.
  const std::string who = them == "The other player" ? "the other player" : std::string(them);
  return fmt::format("Waiting for {} to pick ({} s){}", who, left_s,
                     menu ? ". Press Escape, or hold Z and Start, to leave" : "");
}

void Start()
{
  s_frames = 0;
  s_buttons = 0;
  s_active = true;
}

void Stop()
{
  s_active = false;
  s_buttons = 0;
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

std::optional<GCPadStatus> Pad()
{
  if (!s_active)
    return std::nullopt;
  GCPadStatus pad;
  pad.button = s_buttons;
  return pad;
}
}  // namespace Omc::SelectExit
