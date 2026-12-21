// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BroadcastTrace.h"

#include <algorithm>
#include <mutex>
#include <numeric>
#include <variant>

#include <fmt/format.h>

#include "Core/Orca/FrameLog.h"

namespace Orca::BroadcastTrace
{
std::atomic<bool> g_on{false};

namespace
{
struct Write
{
  u64 id, ns;
};
using Event = std::variant<Frame, Write>;
FrameLog::Ring<2048, Event> s_ring;
std::atomic<u64> s_next{1}, s_lost{0};

// Only the FrameLog writer and match boundaries take this lock. If a summary drains the
// queue first, leave the raw events for the writer to format outside the lock.
std::mutex s_mutex;
std::vector<Event> s_pending;
Samples s_samples;
u64 s_first = 1;

void Collect()
{
  while (const auto event = s_ring.Pop())
  {
    s_pending.push_back(*event);
    if (const auto* frame = std::get_if<Frame>(&*event))
    {
      if (frame->id >= s_first)
        s_samples.Add(*frame);
    }
    else if (const auto& write = std::get<Write>(*event); write.id >= s_first)
    {
      s_samples.write.push_back(write.ns);
    }
  }
}

std::string Describe(std::vector<u64> ns)
{
  if (ns.empty())
    return "no samples";
  std::sort(ns.begin(), ns.end());
  const double mean = std::accumulate(ns.begin(), ns.end(), 0.0) / ns.size();
  // Nearest rank: the first observation at or above the requested cumulative fraction.
  const auto p = [&](size_t percent) { return ns[(ns.size() * percent - 1) / 100] / 1e6; };
  return fmt::format("mean {:.3f} p95 {:.3f} p99 {:.3f}", mean / 1e6, p(95), p(99));
}
}  // namespace

void Samples::Add(const Frame& frame)
{
  // Per presented frame, including zero cost on cadence skips and elided flushes.
  submit.push_back(frame.submit_ns);
  flush.push_back(frame.flush_ns);
  ready += frame.ready;
  drops += frame.drops;
  submitted += frame.submitted;
  flushed += frame.flushed;
}

std::string Samples::Summary() const
{
  if (submit.empty() && write.empty())
    return {};
  return fmt::format("broadcast {} frames, ready {}, drops {}, submitted {}, flushed {}, "
                     "writes {}; submit ms {}, flush ms {}, ring-write ms {}",
                     submit.size(), ready, drops, submitted, flushed, write.size(),
                     Describe(submit), Describe(flush), Describe(write));
}

u64 NextId()
{
  return s_next.fetch_add(1, std::memory_order_relaxed);
}

void Record(const Frame& frame)
{
  if (!s_ring.Push(frame))
    s_lost.fetch_add(1, std::memory_order_relaxed);
}

void RecordWrite(u64 id, u64 ns)
{
  if (!s_ring.Push(Write{id, ns}))
    s_lost.fetch_add(1, std::memory_order_relaxed);
}

void Drain(std::string* csv)
{
  std::vector<Event> events;
  {
    std::lock_guard lock(s_mutex);
    Collect();
    events.swap(s_pending);
  }
  if (!csv)
    return;
  for (const Event& event : events)
  {
    if (const auto* f = std::get_if<Frame>(&event))
    {
      *csv += fmt::format("# broadcast id={} present={} submitted={} submit_ns={} flushed={} "
                          "flush_ns={} ready={} drops={}\n",
                          f->id, f->present, f->submitted, f->submit_ns, f->flushed, f->flush_ns,
                          f->ready, f->drops);
    }
    else
    {
      const auto& w = std::get<Write>(event);
      *csv += fmt::format("# broadcast id={} ring_write_ns={}\n", w.id, w.ns);
    }
  }
}

void Reset()
{
  std::lock_guard lock(s_mutex);
  s_first = s_next.load(std::memory_order_relaxed);
  s_samples = {};
  s_lost.store(0, std::memory_order_relaxed);
}

std::string Summary()
{
  std::lock_guard lock(s_mutex);
  Collect();
  std::string out = s_samples.Summary();
  if (const u64 lost = s_lost.load(std::memory_order_relaxed))
    out += fmt::format(" (lost {} trace events)", lost);
  return out;
}
}  // namespace Orca::BroadcastTrace
