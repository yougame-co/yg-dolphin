// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <string>
#include <vector>

#include "Common/CommonTypes.h"

namespace Broadcast
{
struct LiveOptions;
}

namespace Orca::BroadcastTrace
{
// FrameLog owns the writer, including in PERF-only runs. No clock reads when off.
extern std::atomic<bool> g_on;
inline bool On()
{
  return g_on.load(std::memory_order_relaxed);
}

// One capture opportunity. The id follows the submitted copy through the staging ring to
// the worker. present is FrameLog's CSV key (zero for offscreen captures).
struct Frame
{
  u64 id = 0;
  u64 present = 0;
  u64 submit_ns = 0;
  u64 flush_ns = 0;
  u32 drops = 0;
  bool ready = false;
  bool submitted = false;
  bool flushed = false;
};

struct Samples
{
  std::vector<u64> submit, flush, write;
  u64 ready = 0, drops = 0, submitted = 0, flushed = 0;
  void Add(const Frame& frame);
  std::string Summary() const;
};

// Producers never block on the writer, the summary, or each other.
u64 NextId();
void Record(const Frame& frame);
void RecordWrite(u64 id, u64 ns);
// Live feed boundaries are independent of Diag's match boundaries. The writer emits
// completed windows even without a CSV, including the last one at shutdown.
using Clock = std::chrono::steady_clock;
void SetLive(bool enabled, const Broadcast::LiveOptions& options, std::string backend,
             Clock::time_point now = Clock::now());
std::vector<std::string> Drain(std::string* csv, bool stopping, Clock::time_point now = Clock::now());
// CPU thread. A write completing after reset keeps the original capture's id.
void Reset();
std::string Summary();
}  // namespace Orca::BroadcastTrace
