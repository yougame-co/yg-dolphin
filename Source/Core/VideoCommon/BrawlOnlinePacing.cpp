// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/BrawlOnlinePacing.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <optional>
#include <utility>

#include "Common/SPSCQueue.h"
#include "Core/Config/GraphicsSettings.h"
#include "Core/Config/MainSettings.h"
#include "Core/CoreTiming.h"
#include "Core/Rollback/Rollback.h"
#include "Core/System.h"
#include "VideoCommon/Fifo.h"
#include "VideoCommon/VideoConfig.h"

namespace BrawlOnlinePacing
{
namespace
{
struct Decision
{
  bool present = false;
  std::optional<TimePoint> due;
  DT slack{};
};

// The token shows the picture drawn after this pass's XFB copy. A second copy without a
// token in between shows the missing picture at the copy instead.
bool s_awaiting_token = false;
bool s_show_token = false;
Common::SPSCQueue<Decision> s_copies;
Common::SPSCQueue<Decision> s_tokens;
std::atomic<u32> s_overlay_copies_left{0};

// Video thread only.
bool s_after_token = false;
Decision s_picture;
DT s_offset{};
std::array<double, 120> s_arrivals{};
size_t s_count = 0;

Decision Decide(Event event)
{
  auto& timing = Core::System::GetInstance().GetCoreTiming();
  Decision decision;
  if (event == Event::Token)
  {
    decision.present = std::exchange(s_awaiting_token, false) && s_show_token;
  }
  else
  {
    const bool shown = !Rollback::IsResimulating();
    const bool frame_end = timing.LoopTopPacing(Clock::now()) && timing.UseImmediateXFB() &&
                           g_backend_info.bSupportsCopyToVram &&
                           !Config::Get(Config::GFX_HACK_DISABLE_COPY_TO_VRAM) &&
                           s_overlay_copies_left.load(std::memory_order_relaxed) == 0;
    decision.present = shown && (!frame_end || s_awaiting_token);
    s_awaiting_token = frame_end;
    s_show_token = shown;
    if (decision.present)
      timing.OnPresentedXFBCopy();
  }

  // Stock single core re-arms at a shown copy but only holds pictures shown at tokens.
  if (decision.present && (event == Event::Token || Core::System::GetInstance().IsDualCoreMode()))
  {
    decision.slack = timing.TakeThrottleSleep();
    if (timing.PresentPacingActive())
    {
      decision.due = event == Event::Token ?
                         timing.LoopTopDue() :
                         timing.GetTargetHostTime(static_cast<s64>(timing.GetTicks()));
    }
  }
  return decision;
}

// The 95th percentile of recent arrivals, excluding stalls a field beyond the median.
// A hold can spend at most the CPU sleep preceding this picture, and never more than 8 ms.
TimePoint PresentHoldUntil(TimePoint now)
{
  const Decision picture = std::exchange(s_picture, Decision{});
  if (!picture.due)
  {
    s_count = 0;
    return now;
  }
  constexpr size_t MIN_SAMPLES = 20;
  constexpr double FIELD_MS = 1000.0 * 1001.0 / 60000.0;
  const size_t n = std::min(s_count, s_arrivals.size());
  TimePoint until = now;
  if (n >= MIN_SAMPLES)
  {
    auto kept = s_arrivals;
    std::nth_element(kept.begin(), kept.begin() + n / 2, kept.begin() + n);
    const double cutoff = kept[n / 2] + FIELD_MS;
    const auto end = std::remove_if(kept.begin(), kept.begin() + n,
                                    [cutoff](double arrival) { return arrival >= cutoff; });
    const auto count = static_cast<size_t>(end - kept.begin());
    if (count >= MIN_SAMPLES)
    {
      const auto nth = kept.begin() + static_cast<std::ptrdiff_t>(95 * (count - 1) / 100);
      std::nth_element(kept.begin(), nth, end);
      const TimePoint target = *picture.due + std::chrono::duration_cast<DT>(DT_ms(*nth));
      const DT cap = std::min<DT>(std::chrono::milliseconds(8), picture.slack);
      until = std::clamp(target, now, now + cap);
    }
  }
  s_arrivals[s_count++ % s_arrivals.size()] = DT_ms(now - *picture.due).count();
  return until;
}
}  // namespace

void Reset()
{
  s_awaiting_token = false;
  s_show_token = false;
  s_copies.Clear();
  s_tokens.Clear();
  s_overlay_copies_left.store(0, std::memory_order_relaxed);
  s_after_token = false;
  s_picture = {};
  s_offset = {};
  s_count = 0;
}

void Preprocess(Event event)
{
  if (Core::System::GetInstance().GetCoreTiming().InPacedSession())
    (event == Event::Token ? s_tokens : s_copies).Push(Decide(event));
}

bool ShouldPresent(Event event)
{
  auto& system = Core::System::GetInstance();
  const bool token = event == Event::Token;
  if (!system.GetCoreTiming().InPacedSession())
    return !token;

  if (!system.IsDualCoreMode())
    s_picture = Decide(event);
  else if (!system.GetFifo().UseDeterministicGPUThread())
    return !token && !Rollback::IsResimulating();
  else if (!(token ? s_tokens : s_copies).Pop(s_picture))
  {
    // An unpaired copy can still be shown, but never on a previous picture's schedule.
    s_picture = {};
    s_picture.present = !token;
  }

  s_after_token = token;
  if (!token && s_overlay_copies_left.load(std::memory_order_relaxed) != 0)
    s_overlay_copies_left.fetch_sub(1, std::memory_order_relaxed);
  return s_picture.present;
}

void OnGuestDraw()
{
  if (!s_after_token)
    return;
  s_after_token = false;
  s_overlay_copies_left.store(120, std::memory_order_relaxed);
}

TimePoint PresentationTime(TimePoint intended)
{
  // Use stock smoothing here, keeping Orca's Immediate XFB pacer and its history separate.
  const TimePoint now = Clock::now();
  const DT arrival = std::min(now - intended, DT{});
  if (Config::Get(Config::MAIN_SMOOTH_EARLY_PRESENTATION))
  {
    s_offset += (arrival - s_offset) / (arrival < s_offset ? 100 : 2);
    intended += s_offset;
  }
  else
  {
    s_offset = arrival;
    const auto& timing = Core::System::GetInstance().GetCoreTiming();
    if (timing.UseImmediateXFB() || timing.SessionRush())
      intended = now;
  }
  return std::max(intended, PresentHoldUntil(now));
}
}  // namespace BrawlOnlinePacing
