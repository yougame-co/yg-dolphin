// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/VideoWait.h"

#include <algorithm>
#include <chrono>

#include <fmt/format.h>

#include "Core/Orca/Profile.h"

namespace Orca::VideoWait
{
namespace
{
constexpr double MS_MAX = 9999.99;
constexpr u64 WAITS_MAX = 99'999;

std::size_t Index(Cause cause)
{
  return std::min(static_cast<std::size_t>(cause), CAUSES - 1);
}

double Ms(u64 ns)
{
  return static_cast<double>(ns) / 1e6;
}

std::string JsonMs(u64 ns)
{
  return fmt::format("{:.2f}", std::min(Ms(ns), MS_MAX));
}

u64 JsonWaits(u64 waits)
{
  return std::min(waits, WAITS_MAX);
}
}  // namespace

Pass PassFor(bool rerun, bool hidden)
{
  return !rerun ? Pass::Shown : hidden ? Pass::Hidden : Pass::Drawn;
}

Totals Totals::Since(const Totals& earlier) const
{
  // The counters only grow; a later reading of the same accumulator is never smaller.
  const auto less = [](u64 now, u64 then) { return now >= then ? now - then : 0; };
  Totals out;
  out.ready = less(ready, earlier.ready);
  out.skipped = less(skipped, earlier.skipped);
  for (std::size_t p = 0; p < PASSES; ++p)
  {
    out.passes[p] = less(passes[p], earlier.passes[p]);
    for (std::size_t c = 0; c < CAUSES; ++c)
    {
      out.cells[p][c].ns = less(cells[p][c].ns, earlier.cells[p][c].ns);
      out.cells[p][c].waits = less(cells[p][c].waits, earlier.cells[p][c].waits);
    }
  }
  return out;
}

Cell Totals::Of(Cause cause) const
{
  Cell out;
  for (const auto& pass : cells)
  {
    out.ns += pass[Index(cause)].ns;
    out.waits += pass[Index(cause)].waits;
  }
  return out;
}

void Accumulator::Add(Cause cause, u64 ns)
{
  Counter& cell = m_cells[std::min<std::size_t>(m_pass.load(std::memory_order_relaxed), PASSES - 1)]
                         [Index(cause)];
  cell.ns.fetch_add(ns, std::memory_order_relaxed);
  cell.waits.fetch_add(1, std::memory_order_relaxed);
}

void Accumulator::ReadWaitSkipped(bool unfinished)
{
  (unfinished ? m_skipped : m_ready).fetch_add(1, std::memory_order_relaxed);
}

void Accumulator::StartPass(Pass pass)
{
  const auto index = std::min(static_cast<std::size_t>(pass), PASSES - 1);
  m_passes[index].fetch_add(1, std::memory_order_relaxed);
  m_pass.store(static_cast<u8>(index), std::memory_order_relaxed);
}

Totals Accumulator::Read() const
{
  Totals out;
  out.ready = m_ready.load(std::memory_order_relaxed);
  out.skipped = m_skipped.load(std::memory_order_relaxed);
  for (std::size_t p = 0; p < PASSES; ++p)
  {
    out.passes[p] = m_passes[p].load(std::memory_order_relaxed);
    for (std::size_t c = 0; c < CAUSES; ++c)
    {
      out.cells[p][c].ns = m_cells[p][c].ns.load(std::memory_order_relaxed);
      out.cells[p][c].waits = m_cells[p][c].waits.load(std::memory_order_relaxed);
    }
  }
  return out;
}

std::string Json(const Totals& totals)
{
  const auto cause = [&totals](Cause c) {
    const auto& cells = totals.cells;
    const std::size_t i = Index(c);
    return fmt::format("[{},{},{},{},{},{}]", JsonMs(cells[0][i].ns), JsonWaits(cells[0][i].waits),
                       JsonMs(cells[1][i].ns), JsonWaits(cells[1][i].waits), JsonMs(cells[2][i].ns),
                       JsonWaits(cells[2][i].waits));
  };
  return fmt::format("{{\"v\":1,\"k\":\"vwait\",\"p\":[{},{},{}],\"r\":{},\"w\":{},\"x\":{},"
                     "\"o\":{},\"skip\":{},\"ready\":{}}}",
                     JsonWaits(totals.passes[0]), JsonWaits(totals.passes[1]),
                     JsonWaits(totals.passes[2]), cause(Cause::ReadWait), cause(Cause::Wrap),
                     cause(Cause::Reset), cause(Cause::Other), JsonWaits(totals.skipped),
                     JsonWaits(totals.ready));
}

std::string Summary(const Totals& totals)
{
  const u64 shown = totals.passes[static_cast<std::size_t>(Pass::Shown)];
  const auto per_frame = [shown](const Cell& cell) {
    return shown ? Ms(cell.ns) / static_cast<double>(shown) : 0.0;
  };
  const Cell read = totals.Of(Cause::ReadWait), wrap = totals.Of(Cause::Wrap),
             reset = totals.Of(Cause::Reset), other = totals.Of(Cause::Other);
  return fmt::format("readwait {:.3f} ms/frame ({}), wrap {:.3f} ({}), reset {:.3f} ({}), other "
                     "{:.3f} ({}); {} shown frames, {} drawn and {} hidden passes; "
                     "readwait {} skipped, {} already ready",
                     per_frame(read), read.waits, per_frame(wrap), wrap.waits, per_frame(reset),
                     reset.waits, per_frame(other), other.waits, shown,
                     totals.passes[static_cast<std::size_t>(Pass::Drawn)],
                     totals.passes[static_cast<std::size_t>(Pass::Hidden)], totals.skipped,
                     totals.ready);
}

// ---- At run time ----

namespace
{
Accumulator s_waits;
}  // namespace

const bool g_on = GetEnv("ORCA_TEST_COMMANDS") == "1" || !GetEnv("ORCA_TEST_PERF").empty();

u64 NowNs()
{
  return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count());
}

void Add(Cause cause, u64 ns)
{
  s_waits.Add(cause, ns);
}

void ReadWaitSkipped(bool unfinished)
{
  s_waits.ReadWaitSkipped(unfinished);
}

void StartPassOn(bool rerun, bool hidden)
{
  s_waits.StartPass(PassFor(rerun, hidden));
}

Totals Read()
{
  return s_waits.Read();
}
}  // namespace Orca::VideoWait
