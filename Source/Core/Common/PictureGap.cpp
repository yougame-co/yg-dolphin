// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Common/PictureGap.h"

#include <algorithm>
#include <cstdio>
#include <mutex>

#include <fmt/chrono.h>
#include <fmt/format.h>

namespace Common::PictureGap
{
namespace
{
constexpr std::array<std::string_view, WORKS> NAMES{"compile", "background-compile", "disc",
                                                    "disc-wait", "card", "audio", "swap",
                                                    "draw", "jit", "sleep",
                                                    "gpu-wait", "rollback"};

long long Ms(Nanoseconds time)
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(time).count();
}

#ifdef ORCA_GAP_TIMING
Nanoseconds Now()
{
  return std::chrono::duration_cast<Nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch());
}

Meter s_meter;
// Set on the CPU thread, read on the one that presents.
std::mutex s_scene_mutex;
std::string s_scene;
#endif
}  // namespace

bool Gap::Held() const
{
  return static_cast<double>(fields) / 60 >=
         std::chrono::duration<double>(length).count() * 4 / 5;
}

std::string Describe(const Gap& gap)
{
  std::string line = fmt::format("{}ms scene={} {} fields={}", Ms(gap.length),
                                 gap.scene.empty() ? "unknown" : gap.scene,
                                 gap.Held() ? "held" : "stalled", gap.fields);
  for (std::size_t i = 0; i < WORKS; ++i)
  {
    if (gap.work[i].count != 0)
      line += fmt::format(" {}={}ms/{}", NAMES[i], Ms(gap.work[i].time), gap.work[i].count);
  }
  if (gap.sound_gap.count() != 0)
    line += fmt::format(" sound-gap={}ms", Ms(gap.sound_gap));
  if (gap.unfocused)
    line += " unfocused";
  return line;
}

bool Meter::Presented(Nanoseconds now, Gap* gap)
{
  const u64 fields = m_fields.load(std::memory_order_relaxed);
  std::array<Span, WORKS> work;
  for (std::size_t i = 0; i < WORKS; ++i)
  {
    work[i] = {Nanoseconds(m_work[i].time.load(std::memory_order_relaxed)),
               m_work[i].count.load(std::memory_order_relaxed)};
  }
  const s64 sound_last = m_sound_last.load(std::memory_order_relaxed);
  const s64 sound_gap = m_sound_gap.exchange(0, std::memory_order_relaxed);
  const bool focus_lost = m_focus_lost.exchange(false, std::memory_order_relaxed);

  const Nanoseconds length = now - m_last;
  const bool found = !m_broken.exchange(false, std::memory_order_relaxed) && length > LIMIT;
  if (found)
  {
    *gap = {};
    gap->length = length;
    gap->fields = fields - m_last_fields;
    for (std::size_t i = 0; i < WORKS; ++i)
    {
      Span& span = gap->work[i];
      span = {work[i].time - m_last_work[i].time, work[i].count - m_last_work[i].count};
      // One still going counts up to now.
      if (const int open = m_work[i].open.load(std::memory_order_relaxed); open > 0)
      {
        span.time += now - Nanoseconds(m_work[i].opened.load(std::memory_order_relaxed));
        span.count += open;
      }
      span.time = std::clamp(span.time, Nanoseconds(0), length);
    }
    if (sound_last != 0)
      gap->sound_gap = std::max(Nanoseconds(sound_gap), now - Nanoseconds(sound_last));
    gap->unfocused = focus_lost || !m_focused.load(std::memory_order_relaxed);
  }
  m_last = now;
  m_last_fields = fields;
  m_last_work = work;
  return found;
}

void Meter::Begin(Work work, Nanoseconds now)
{
  Counter& counter = m_work[static_cast<std::size_t>(work)];
  if (counter.open.fetch_add(1, std::memory_order_relaxed) == 0)
    counter.opened.store(now.count(), std::memory_order_relaxed);
}

void Meter::End(Work work, Nanoseconds began, Nanoseconds now)
{
  Counter& counter = m_work[static_cast<std::size_t>(work)];
  counter.time.fetch_add((now - began).count(), std::memory_order_relaxed);
  counter.count.fetch_add(1, std::memory_order_relaxed);
  counter.open.fetch_sub(1, std::memory_order_relaxed);
}

void Meter::Sound(Nanoseconds now)
{
  // One caller, the sound device's thread.
  const s64 last = m_sound_last.exchange(now.count(), std::memory_order_relaxed);
  if (last == 0)
    return;
  const s64 gap = now.count() - last;
  s64 longest = m_sound_gap.load(std::memory_order_relaxed);
  while (gap > longest &&
         !m_sound_gap.compare_exchange_weak(longest, gap, std::memory_order_relaxed))
  {
  }
}

void Meter::Focus(bool focused)
{
  if (m_focused.exchange(focused, std::memory_order_relaxed) && !focused)
    m_focus_lost.store(true, std::memory_order_relaxed);
}

#ifdef ORCA_GAP_TIMING
void Presented()
{
  const Nanoseconds now = Now();
  static Nanoseconds s_first = now;
  static int s_stalled = 0;
  static int s_held = 0;
  Gap gap;
  if (!s_meter.Presented(now, &gap))
    return;
  const bool held = gap.Held();
  int& lines = held ? s_held : s_stalled;
  const int most = held ? MAX_HELD : MAX_STALLED;
  if (lines >= most)
    return;
  ++lines;
  {
    std::lock_guard lock(s_scene_mutex);
    gap.scene = s_scene;
  }
  const std::string line = fmt::format(
      "orca gap {} {:%H:%M:%S}Z +{:.1f}s {}{}\n", s_stalled + s_held,
      std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()),
      std::chrono::duration<double>(now - s_first).count(), Describe(gap),
      lines == most ? (held ? " (no more held lines)" : " (no more stalled lines)") : "");
  std::fputs(line.c_str(), stderr);
  std::fflush(stderr);
}

void Break()
{
  s_meter.Break();
}

void Field()
{
  s_meter.Field();
}

void Sound()
{
  s_meter.Sound(Now());
}

void Focus(bool focused)
{
  s_meter.Focus(focused);
}

void SetScene(std::string_view name)
{
  std::lock_guard lock(s_scene_mutex);
  s_scene = name;
}

Scope::Scope(Work work) : m_work(work), m_began(Now())
{
  s_meter.Begin(m_work, m_began);
}

Scope::~Scope()
{
  s_meter.End(m_work, m_began, Now());
}
#endif
}  // namespace Common::PictureGap
