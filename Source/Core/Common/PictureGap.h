// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <string>
#include <string_view>

#include "Common/CommonTypes.h"

// One line on stderr (which the YouGame app keeps in the run's log) for every time the player saw
// the same picture for more than 100 ms, with what this process was doing meanwhile. Wall-clock
// time only: nothing here reaches emulation.
//
//   orca gap 3 22:41:07Z +74.2s 412ms scene=scSelctCharacter stalled fields=1 compile=388ms/2
//     swap=3ms/1 sound-gap=12ms
//
// "stalled": the emulated console lost that time too. "held": it ran on at speed and the game
// itself drew no new picture (a load). "unfocused": the window lost or lacked the focus. A kind of
// work is named only if some of it ran in the gap, as time/times; time is at most the gap's.
// sound-gap is the longest the sound device went without asking for samples: near the gap's own
// length means the whole process (or computer) stood still. Absent without a sound device.
namespace Common::PictureGap
{
using Nanoseconds = std::chrono::nanoseconds;

enum class Work : u8
{
  Compile,     // a shader or pipeline the picture waits for
  Background,  // one compiled on another thread
  Disc,        // reading the disc image
  DiscWait,    // the emulated CPU waiting for that read
  Card,        // reading or writing the SD card image
  Audio,       // starting or stopping the sound device
  Swap,        // blocked on the graphics card or the window system
  Draw,        // handing a draw to the graphics driver, which may build a shader on its first use
  Jit,         // translating game code that runs for the first time
  Sleep,       // the emulated CPU waiting for the clock: nothing was slow
  GpuWait,     // the emulated CPU waiting for the graphics thread (dual core)
  Rollback,    // saving or restoring the game for rollback
  Count,
};
constexpr std::size_t WORKS = static_cast<std::size_t>(Work::Count);

constexpr Nanoseconds LIMIT = std::chrono::milliseconds(100);
// Lines per run. Loads are ordinary and many, so they can't use up the stalls' lines.
constexpr int MAX_STALLED = 40;
constexpr int MAX_HELD = 15;

struct Span
{
  Nanoseconds time{};
  u64 count = 0;
};

struct Gap
{
  Nanoseconds length{};
  u64 fields = 0;
  std::array<Span, WORKS> work{};
  Nanoseconds sound_gap{};
  bool unfocused = false;
  std::string scene;

  // The emulated console ran through at least four fifths of it (60 fields a second).
  bool Held() const;
};
std::string Describe(const Gap& gap);

// Finds the gaps from clock readings, so tests can drive it. Presented and Break: one thread at a
// time. The rest: any thread.
class Meter
{
public:
  // A new picture is on the screen. True with `gap` filled when it took more than LIMIT.
  bool Presented(Nanoseconds now, Gap* gap);
  // The next picture starts over: a boot, a pause.
  void Break() { m_broken.store(true, std::memory_order_relaxed); }
  void Field() { m_fields.fetch_add(1, std::memory_order_relaxed); }
  void Begin(Work work, Nanoseconds now);
  void End(Work work, Nanoseconds began, Nanoseconds now);
  void Sound(Nanoseconds now);
  void Focus(bool focused);

private:
  struct Counter
  {
    std::atomic<s64> time{0};
    std::atomic<u64> count{0};
    std::atomic<int> open{0};
    std::atomic<s64> opened{0};  // when the first of the open ones began
  };
  std::array<Counter, WORKS> m_work;
  std::atomic<u64> m_fields{0};
  std::atomic<s64> m_sound_last{0};
  std::atomic<s64> m_sound_gap{0};
  std::atomic<bool> m_focused{true};
  std::atomic<bool> m_focus_lost{false};
  std::atomic<bool> m_broken{true};

  // The readings at the last picture.
  Nanoseconds m_last{};
  u64 m_last_fields = 0;
  std::array<Span, WORKS> m_last_work{};
};

// ---- At run time ----

#ifdef ORCA_GAP_TIMING
void Presented();
void Break();
void Field();
void Sound();
void Focus(bool focused);
void SetScene(std::string_view name);

class Scope
{
public:
  explicit Scope(Work work);
  ~Scope();
  Scope(const Scope&) = delete;
  Scope& operator=(const Scope&) = delete;

private:
  Work m_work;
  Nanoseconds m_began;
};
#else
// No clock, counter, log or runtime switch on the normal rendering path.
inline void Presented() {}
inline void Break() {}
inline void Field() {}
inline void Sound() {}
inline void Focus(bool) {}
inline void SetScene(std::string_view) {}

class [[maybe_unused]] Scope
{
public:
  explicit constexpr Scope(Work) {}
};
#endif
}  // namespace Common::PictureGap
