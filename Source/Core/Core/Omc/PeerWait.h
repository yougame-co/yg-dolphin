// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <cstddef>
#include <deque>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "Common/CommonTypes.h"
#include "Core/Omc/OMC0/session.h"
#include "Core/Rollback/EarlySplit.h"

namespace Omc::PeerWait
{
// FrameLog owns the writer, including in PERF-only runs. No packet contents enter the log.
extern std::atomic<bool> g_on;
inline bool On()
{
  return g_on.load(std::memory_order_relaxed);
}
std::optional<std::string> TakeLine();

enum class LoadResult
{
  Exact,
  WholeRecovery,
  Abort,
};

struct RollbackRow
{
  Rollback::EarlyDecision early;
  u32 target, current;  // [target, current) runs again
  std::optional<int> region_tag;  // empty for a Whole-only load
  bool found;
  LoadResult result = LoadResult::Exact;
};
void NoteRollback(const RollbackRow& row);

enum class Carrier
{
  Direct,
  Relay,
  Udp
};

struct Packet
{
  u32 seq = 0;
  u32 frame = 0;
  u32 ack = 0;
  u32 first = 0;
  u8 count = 0;
  u8 type = 0;
};
Packet Describe(std::span<const u8> bytes);

struct Send
{
  const char* stage;
  Packet packet;
  u64 at_us;
  u64 sample_us = 0;
  u32 next_local = 0;  // before this update
};
std::string FormatSend(const Send& send);
void NoteSend(const char* stage, const void* packet, size_t len, u64 sample_us = 0,
              u32 next_local = 0);
// The room frame, or that same frame JSON-quoted in a bridge line.
void NoteRelay(const char* stage, std::string_view line, bool quoted);

struct Poll
{
  u64 start_us, end_us;
  u32 drained;
  bool blocking;
};
struct Arrival
{
  u64 at_us;
  Packet packet;
  bool accepted;
  u32 next_remote;
};
struct Wait
{
  Carrier carrier{};
  omc0_input_window window{};
  u64 last_us = 0;
  u64 start_us = 0;
  u64 end_us = 0;
  u64 represent_us = 0;
  u64 represent_at = 0;
  std::deque<Poll> polls;
  std::deque<Arrival> packets;
  u32 omitted_polls = 0;
  u32 omitted_packets = 0;
};
std::string FormatWait(const Wait& wait);

// One real-clock singles session, CPU thread. Keep the last confirmed arrival even outside a
// stall. A wait spans all empty update retries, including the final nonblocking drain.
class Trace
{
public:
  explicit Trace(Carrier carrier) : m_carrier(carrier) {}
  void Sampled(u64 now) { m_sample_us = now; }
  void BeforeUpdate(u32 next_local) { m_next_local = next_local; }
  void Submitting(const void* packet, size_t len) const;
  void Begin(omc0_input_window window, u64 now);
  bool Waiting() const { return m_wait.start_us != 0; }
  void Received(std::span<const u8> packet, u64 at_us, bool accepted, u32 next_remote);
  void Polled(u64 start_us, u64 end_us, bool blocking);
  void Represented(u64 start_us, u64 end_us);
  void End(u64 now);

private:
  Carrier m_carrier;
  u64 m_sample_us = 0;
  u32 m_next_local = 0;
  u32 m_next_remote = 0;
  u64 m_last_us = 0;
  u32 m_drained = 0;
  Wait m_wait;
};
}  // namespace Omc::PeerWait
