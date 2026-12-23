// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <string>

#include "Common/CommonTypes.h"

// Test only: the CPU thread's waits for the video thread, split by what made it wait and by the pass
// it waited in, so a live match can say where its "waits for the video thread" go (Rollback/Diag.h
// GpuWait). On only with the test mark (ORCA_TEST_COMMANDS=1) or ORCA_TEST_PERF; off, each wait costs
// one branch on a constant.
//
// Causes:
//   readwait  the game is about to read a draw done or a PE token: the video thread must be done
//             with the commands before it (PixelEngine SetTokenFinish -> Fifo WaitForSyncPoints)
//   wrap      the 2 MiB command buffer is full: the whole of it drains before it starts over
//             (Fifo ReadDataFromFifoOnCPU, SyncGPUReason::Wraparound)
//   reset     the aux buffer is full (Fifo PushFifoAuxBuffer), or the game reset the FIFO
//             (ProcessorInterface PI_FIFO_RESET, SyncGPUReason::FifoReset)
//   other     every other wait: a present, a swap, an EFB peek, a bounding box or perf query, a
//             rollback snapshot of the video state, any other SyncGPU
// Passes (Rollback::OnFrameBoundary, as Diag splits them): shown (a first run), drawn (a rollback
// re-run that draws) and hidden (a re-run RerunHide hid). A wait at a frame boundary counts toward
// the pass that just ended.
//
// Reported once a second as an `orca perf {"v":1,"k":"vwait",...}` line beside the window lines
// (Perf.cpp), and at a match's end in one "omc: video wait by cause" line (Live.cpp). Wall-clock
// time only: nothing here reaches emulation.
namespace Orca::VideoWait
{
enum class Cause : u8
{
  ReadWait,
  Wrap,
  Reset,
  Other,
  Count,
};
constexpr std::size_t CAUSES = static_cast<std::size_t>(Cause::Count);

enum class Pass : u8
{
  Shown,
  Drawn,
  Hidden,
  Count,
};
constexpr std::size_t PASSES = static_cast<std::size_t>(Pass::Count);

Pass PassFor(bool rerun, bool hidden);

struct Cell
{
  u64 ns = 0;
  u64 waits = 0;
};

// What the waits came to, by pass and cause, and how many passes of each kind there were.
struct Totals
{
  std::array<std::array<Cell, CAUSES>, PASSES> cells{};
  std::array<u64, PASSES> passes{};
  // Disjoint PE callbacks that never entered the wait: video already caught up, or bypassed
  // unfinished tokens (all callbacks in off mode, which queues no markers).
  u64 ready = 0;
  u64 skipped = 0;

  // These totals less earlier ones of the same accumulator.
  Totals Since(const Totals& earlier) const;
  // One cause over every pass.
  Cell Of(Cause cause) const;
};

// Running totals. Add: any thread; StartPass: the CPU thread. Lock-free.
class Accumulator
{
public:
  // A wait of `ns`, counted toward the pass running now.
  void Add(Cause cause, u64 ns);
  void ReadWaitSkipped(bool unfinished);
  // The pass that runs next.
  void StartPass(Pass pass);
  Totals Read() const;

private:
  struct Counter
  {
    std::atomic<u64> ns{0};
    std::atomic<u64> waits{0};
  };
  std::array<std::array<Counter, CAUSES>, PASSES> m_cells;
  std::array<std::atomic<u64>, PASSES> m_passes{};
  std::atomic<u64> m_ready{0};
  std::atomic<u64> m_skipped{0};
  std::atomic<u8> m_pass{static_cast<u8>(Pass::Shown)};
};

// `{"v":1,"k":"vwait",...}`, at most 300 bytes: p, the passes shown, drawn and hidden; then for each
// cause (r readwait, w wrap, x reset, o other) its ms and waits in each of those passes.
// skip and ready count the two kinds of immediate return across all passes (see Totals).
std::string Json(const Totals& totals);
// "readwait X ms/frame (n), wrap Y (n), reset Z (n), other W (n); S shown frames, D drawn and H
// hidden passes": each cause's time over every pass per shown frame, and its waits.
std::string Summary(const Totals& totals);

// ---- At run time ----

// ORCA_TEST_COMMANDS=1 or ORCA_TEST_PERF set, read once at startup.
extern const bool g_on;
inline bool On()
{
  return g_on;
}
u64 NowNs();
void Add(Cause cause, u64 ns);
void ReadWaitSkipped(bool unfinished);
void StartPassOn(bool rerun, bool hidden);
// Rollback::OnFrameBoundary, as the next pass starts.
inline void StartPass(bool rerun, bool hidden)
{
  if (On())
    StartPassOn(rerun, hidden);
}
// The running totals (for Since).
Totals Read();

// Times its scope as one wait of `cause`, while On().
class Scope
{
public:
  explicit Scope(Cause cause) : m_cause(cause), m_on(On())
  {
    if (m_on)
      m_start = NowNs();
  }
  ~Scope()
  {
    if (m_on)
      Add(m_cause, NowNs() - m_start);
  }
  Scope(const Scope&) = delete;
  Scope& operator=(const Scope&) = delete;

private:
  Cause m_cause;
  bool m_on;
  u64 m_start = 0;
};
}  // namespace Orca::VideoWait
