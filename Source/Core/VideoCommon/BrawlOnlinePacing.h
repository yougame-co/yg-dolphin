// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "Common/CommonTypes.h"

// Brawl Online's gameplay presentation (the pacing part of Rollback/PresentStats).
namespace BrawlOnlinePacing
{
constexpr u16 END_OF_RENDER_TOKEN = 0xffe0;

// At session boundaries, with the video thread parked.
void Reset();

// Deterministic dual core decides on the CPU thread, in FIFO order. Single core decides
// directly at the copy or token. Only the CPU thread ever consults the throttle's schedule.
enum class Event
{
  XFBCopy,
  Token,
};
void Preprocess(Event event);
bool ShouldPresent(Event event);

// Video thread. A draw after the token means part of the picture would be missing.
void OnGuestDraw();
TimePoint PresentationTime(TimePoint intended);
}  // namespace BrawlOnlinePacing
