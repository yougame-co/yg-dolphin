// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Pad sampler for input suggestions (gap analysis C2/§6, 12-16). A match reads the local pad once a
// frame, at the frame boundary, and sends that input then. A change made mid-frame waits up to a frame
// to be read. The sampler reads the pad on its own thread about 1000 times a second and hands each
// meaningful change to a callback as it happens, so the other side can predict with it up to a frame
// sooner. What the callback does with it (Orca: libomc's suggestion packet; Brawl Online's backend:
// her own suggestion message) is the caller's.
//
// Independent of libomc and of any session type: a Read callback gives the bytes, a Meaningful
// callback (the game's map) decides what counts as a change, an Emit callback takes each change, and
// a Clock callback gives the time. All three callbacks run on the sampler's thread.

#include <array>
#include <atomic>
#include <cstddef>
#include <functional>
#include <mutex>
#include <span>
#include <thread>
#include <utility>

#include "Common/CommonTypes.h"

namespace Omc
{
// One reading of the local pad: the bytes the game's frame read would give at this moment. Orca:
// the game's cleaned input (64 bytes, GamePad). Another backend may give its own pad bytes. At most
// MAX_BYTES; `size` says how many.
struct PadSnapshot
{
  static constexpr std::size_t MAX_BYTES = 64;
  std::array<u8, MAX_BYTES> bytes{};
  u8 size = 0;
  u64 at_us = 0;  // when it was read, on the Clock's time
};

// Whether `after` differs from `before` in a way the game cares about (the game-declared map).
// Default (an empty function): any byte differs. Must be pure: the same two inputs, the same answer.
using Meaningful = std::function<bool(std::span<const u8> before, std::span<const u8> after)>;

// The pure part: keeps the last change it passed on and says whether a new reading is another one.
class ChangeFilter
{
public:
  explicit ChangeFilter(Meaningful meaningful = {}) : m_meaningful(std::move(meaningful)) {}
  // True when `now` is a meaningful change from the last one passed (the first reading always is,
  // and so is a change of size). It then becomes the last one passed.
  bool Feed(std::span<const u8> now);
  // A new match: forget the last reading, so the next one passes.
  void Reset() { m_has = false; }

private:
  Meaningful m_meaningful;
  std::array<u8, PadSnapshot::MAX_BYTES> m_last{};
  std::size_t m_size = 0;
  bool m_has = false;
};

class PadSampler
{
public:
  // Fill the snapshot (bytes, size; at_us is set by the sampler). False: nothing to read now (no
  // match on, or between frames that take no input); the sampler tries again next period.
  using Read = std::function<bool(PadSnapshot* out)>;
  // A meaningful change, as it happened.
  using Emit = std::function<void(const PadSnapshot& change)>;
  // Microseconds on a steady clock. Orca passes omc_now_us so the times match libomc's.
  using Clock = std::function<u64()>;

  struct Options
  {
    u32 period_us = 1000;  // ~1 kHz
    Meaningful meaningful;  // empty: any byte change
    Clock clock;            // empty: std::chrono::steady_clock
  };

  struct Stats
  {
    u64 samples = 0;     // readings taken
    u64 changes = 0;     // meaningful changes emitted
    u64 max_gap_us = 0;  // longest time between two readings
  };

  PadSampler() = default;
  ~PadSampler() { Stop(); }
  PadSampler(const PadSampler&) = delete;
  PadSampler& operator=(const PadSampler&) = delete;

  // Starts the thread. False if it already runs.
  bool Start(Read read, Emit emit, Options options);
  bool Start(Read read, Emit emit) { return Start(std::move(read), std::move(emit), Options{}); }
  // Stops and joins the thread. Safe to call when stopped.
  void Stop();
  // Forget the last change (a new match): the next reading is emitted. Any thread.
  void Reset() { m_reset.store(true); }
  bool Running() const { return m_thread.joinable(); }
  Stats GetStats() const;

private:
  void Run(Read read, Emit emit, Options options);

  std::thread m_thread;
  std::atomic<bool> m_stop{false}, m_reset{false};
  mutable std::mutex m_stats_lock;
  Stats m_stats;
};
}  // namespace Omc
