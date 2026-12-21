// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BroadcastTrace.h"

#include <algorithm>
#include <mutex>
#include <numeric>
#include <optional>
#include <utility>
#include <variant>

#include <fmt/format.h>

#include "Core/BroadcastSink.h"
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

// Only the FrameLog writer and match or feed boundaries take this lock. If a summary drains the
// queue first, leave the raw events for the writer to format outside the lock.
std::mutex s_mutex;
std::vector<Event> s_pending;
Samples s_samples;
u64 s_first = 1;

// A worker write belongs to the interval in which it finishes, but never to a
// different feed or capture size. Keep the id cutoff across periodic reports.
struct LiveWindow
{
  Broadcast::LiveOptions options;
  std::string backend;
  u64 first;
  Clock::time_point start;
  Samples samples;
};
std::optional<LiveWindow> s_live;
std::vector<std::string> s_lines;

void Collect()
{
  while (const auto event = s_ring.Pop())
  {
    s_pending.push_back(*event);
    if (const auto* frame = std::get_if<Frame>(&*event))
    {
      if (frame->id >= s_first)
        s_samples.Add(*frame);
      if (s_live && frame->id >= s_live->first)
        s_live->samples.Add(*frame);
    }
    else
    {
      const auto& write = std::get<Write>(*event);
      if (write.id >= s_first)
        s_samples.write.push_back(write.ns);
      if (s_live && write.id >= s_live->first)
        s_live->samples.write.push_back(write.ns);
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

// Under s_mutex, after Collect(). Leave logging to the writer even on a rapid off/on.
void FinishWindow(Clock::time_point now)
{
  const auto& o = s_live->options;
  Samples& s = s_live->samples;
  const size_t frames = s.submit.size(), writes = s.write.size();
  s_lines.push_back(fmt::format(
      "orca: broadcast cost {}x{}@{} {} window={:.3f}s submit_ms=[{}] flush_ms=[{}] "
      "write_ms=[{}] captures={} dropped={} ready={} frames={} flushed={} writes={}",
      o.width, o.height, o.fps, s_live->backend,
      std::chrono::duration<double>(now - s_live->start).count(), Describe(std::move(s.submit)),
      Describe(std::move(s.flush)), Describe(std::move(s.write)), s.submitted, s.drops, s.ready,
      frames, s.flushed, writes));
  s = {};
  s_live->start = now;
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

void SetLive(bool enabled, const Broadcast::LiveOptions& options, std::string backend,
             Clock::time_point now)
{
  std::lock_guard lock(s_mutex);
  if (s_live && enabled && s_live->options == options)
    return;
  if (s_live)
  {
    Collect();
    FinishWindow(now);
    s_live.reset();
    if (!enabled)
      return;
  }
  if (backend == "D3D")
    backend = "d3d11";
  s_live = LiveWindow{options, std::move(backend), s_next.load(std::memory_order_relaxed), now, {}};
  if (!enabled)  // An explicit off while already off reports an empty window.
  {
    FinishWindow(now);
    s_live.reset();
  }
}

std::vector<std::string> Drain(std::string* csv, bool stopping, Clock::time_point now)
{
  std::vector<Event> events;
  std::vector<std::string> lines;
  {
    std::lock_guard lock(s_mutex);
    Collect();
    events.swap(s_pending);
    if (s_live && (stopping || now - s_live->start >= std::chrono::seconds(30)))
    {
      FinishWindow(now);
      if (stopping)
        s_live.reset();
    }
    lines.swap(s_lines);
  }
  if (!csv)
    return lines;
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
  return lines;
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
