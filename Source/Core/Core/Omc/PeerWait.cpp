// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/PeerWait.h"

#include <array>
#include <cstring>
#include <memory>
#include <utility>
#include <variant>

#include <fmt/format.h>
#include <mbedtls/base64.h>

#include "Common/Swap.h"
#include "Core/Omc/OMC0/udp.h"
#include "Core/Orca/FrameLog.h"

namespace Omc::PeerWait
{
std::atomic<bool> g_on{false};

namespace
{
constexpr u8 INPUT = 32, SUGGEST = 36;
using Entry = std::variant<Send, std::unique_ptr<Wait>, RollbackRow>;
auto& Queue()
{
  // The detached protocol writer can still be unwinding at exit.
  static auto* const queue = new Orca::FrameLog::Ring<2048, Entry>;
  return *queue;
}
std::atomic<u64> s_dropped{0};

void Push(Entry entry)
{
  if (!Queue().Push(std::move(entry)))
    s_dropped.fetch_add(1, std::memory_order_relaxed);
}

std::string FormatRollback(const RollbackRow& row)
{
  constexpr std::array admissions{"Wait", "Full", "Split"};
  constexpr std::array results{"exact", "Whole-recovery", "abort"};
  const auto& early = row.early;
  return fmt::format(
      "omc rollback: early={} early_depth={} depth={} target={} current={} tag={} found={} result={}",
      early.depth ? admissions[static_cast<size_t>(early.admission)] : "none", early.depth,
      row.current - row.target, row.target, row.current,
      row.region_tag ? std::to_string(*row.region_tag) : "none",
      row.region_tag ? (row.found ? "yes" : "no") : "n/a", results[static_cast<size_t>(row.result)]);
}

std::string Range(const Packet& p)
{
  if (p.type == SUGGEST)
    return fmt::format("suggest-{}", p.first);
  if (p.type != INPUT)
    return fmt::format("type-{}", p.type);
  if (!p.count)
    return "ack";
  return fmt::format("{}-{}", p.first, u64{p.first} + p.count - 1);
}
}  // namespace

// OMC0 session.c packet(), send_inputs() and omc0_suggest_build(). Only the fixed prefix is
// needed. This is descriptive even for duplicates. The session alone decides what it accepts.
Packet Describe(std::span<const u8> b)
{
  if (b.size() < 24 || std::memcmp(b.data(), "OMC0", 4) != 0)
    return {};
  Packet p;
  p.type = b[5];
  p.seq = Common::swap32(b.data() + 16);
  if (p.type == INPUT && b.size() >= 37)
  {
    p.frame = Common::swap32(b.data() + 24);
    p.ack = Common::swap32(b.data() + 28);
    p.first = Common::swap32(b.data() + 32);
    p.count = b[36];
  }
  else if (p.type == SUGGEST && b.size() >= 33)
  {
    p.first = Common::swap32(b.data() + 24);
    p.seq = Common::swap32(b.data() + 28);
  }
  else if (p.type == INPUT || p.type == SUGGEST)
  {
    return {};
  }
  return p;
}

std::string FormatSend(const Send& s)
{
  const auto& p = s.packet;
  std::string line = fmt::format("omc input: stage={} us={} seq={} range={} frame={} ack={}",
                                 s.stage, s.at_us, p.seq, Range(p), p.frame, p.ack);
  if (s.sample_us)
    line += fmt::format(" sample_us={} new_from={}", s.sample_us, s.next_local);
  return line;
}

void NoteSend(const char* stage, const void* packet, size_t len, u64 sample_us, u32 next_local)
{
  const u64 now = omc0_now_us();
  const Packet p = Describe({static_cast<const u8*>(packet), len});
  if (p.type != INPUT)
    return;
  // An update may only resend old inputs, even after a fresh read. Never attribute them to it.
  const bool fresh = p.count && u64{p.first} + p.count > next_local;
  Push(Send{stage, p, now, fresh ? sample_us : 0, next_local});
}

void NoteRelay(const char* stage, std::string_view line, bool quoted)
{
  using namespace std::string_view_literals;
  const auto marker = quoted ? R"(\"d\":\")"sv : R"("d":")"sv;
  if (quoted && line.find(R"(\"t\":\"omc\")") == line.npos)
    return;
  const size_t at = line.find(marker);
  if (at == line.npos)
    return;
  const u64 now = omc0_now_us();
  // First 39 decoded bytes include the count. The room can escape '/' as '\/'.
  std::array<u8, 52> encoded;
  size_t n = 0;
  for (char c : line.substr(at + marker.size()))
  {
    if (c == '\\')
      continue;
    if (c == '"')
      return;
    encoded[n++] = static_cast<u8>(c);
    if (n == encoded.size())
      break;
  }
  std::array<u8, 39> prefix;
  size_t size = 0;
  if (n != encoded.size() ||
      mbedtls_base64_decode(prefix.data(), prefix.size(), &size, encoded.data(), n) != 0)
    return;
  const Packet p = Describe({prefix.data(), size});
  if (p.type == INPUT)
    Push(Send{stage, p, now});
}

std::string FormatWait(const Wait& w)
{
  const auto& v = w.window;
  const char* carrier = w.carrier == Carrier::Direct ? "direct_ring" :
                        w.carrier == Carrier::Relay ? "room_relay" : "udp";
  std::string line = fmt::format(
      "omc peer wait: carrier={} start_us={} wait_us={} frame={} need={} last={} window={} "
      "next_local={} acked={} polls=[",
      carrier, w.start_us, w.end_us - w.start_us, v.frame, v.next_remote,
      w.last_us ? fmt::format("{}@{}", v.next_remote - 1, w.last_us) : "-", v.prediction,
      v.next_local, v.acked);
  if (w.omitted_polls)
    line += fmt::format("skip={} ", w.omitted_polls);
  for (const auto& poll : w.polls)
    line += fmt::format("{}{}+{}={}{}", &poll == &w.polls.front() ? "" : " ",
                        poll.start_us - w.start_us, poll.end_us - poll.start_us, poll.drained,
                        poll.blocking ? "w" : "d");
  line += "] packets=[";
  if (w.omitted_packets)
    line += fmt::format("skip={} ", w.omitted_packets);
  for (const auto& a : w.packets)
  {
    const auto& p = a.packet;
    line += fmt::format("{}{}{}:{}@{}>{}", &a == &w.packets.front() ? "" : " ",
                        a.accepted ? "" : "!", p.seq, Range(p), a.at_us, a.next_remote);
  }
  line += "]";
  if (w.represent_us)
    line += fmt::format(" max_represent_us={}@{}", w.represent_us, w.represent_at);
  return line;
}

void Trace::Submitting(const void* packet, size_t len) const
{
  const char* stage = m_carrier == Carrier::Direct ? "direct_submit" :
                      m_carrier == Carrier::Relay ? "relay_submit" : "udp_send";
  NoteSend(stage, packet, len, m_sample_us, m_next_local);
}

void Trace::Begin(omc0_input_window window, u64 now)
{
  if (Waiting())
    return;
  m_wait.carrier = m_carrier;
  m_wait.window = window;
  m_wait.start_us = now;
  m_wait.last_us = window.next_remote == m_next_remote ? m_last_us : 0;
}

void Trace::Received(std::span<const u8> packet, u64 at_us, bool accepted, u32 next_remote)
{
  const Packet p = Describe(packet);
  if (next_remote != m_next_remote)
  {
    m_last_us = accepted && next_remote > m_next_remote && p.type == INPUT ? at_us : 0;
    m_next_remote = next_remote;
  }
  if (!Waiting())
    return;
  ++m_drained;
  // Keep the tail even if a dead link spins or floods us for seconds before timing out.
  if (m_wait.packets.size() == 512)
  {
    ++m_wait.omitted_packets;
    m_wait.packets.pop_front();
  }
  m_wait.packets.push_back({at_us, p, accepted, next_remote});
}

void Trace::Polled(u64 start_us, u64 end_us, bool blocking)
{
  if (m_wait.polls.size() == 4096)
  {
    ++m_wait.omitted_polls;
    m_wait.polls.pop_front();
  }
  m_wait.polls.push_back({start_us, end_us, std::exchange(m_drained, 0), blocking});
}

void Trace::Represented(u64 start_us, u64 end_us)
{
  if (end_us - start_us > m_wait.represent_us)
  {
    m_wait.represent_us = end_us - start_us;
    m_wait.represent_at = start_us;
  }
}

void Trace::End(u64 now)
{
  if (!Waiting())
    return;
  m_wait.end_us = now;
  if (now - m_wait.start_us > 20'000)
    Push(std::make_unique<Wait>(std::move(m_wait)));
  m_wait = {};
  m_drained = 0;
}

void NoteRollback(const RollbackRow& row)
{
  Push(row);
}

std::optional<std::string> TakeLine()
{
  if (const u64 lost = s_dropped.exchange(0, std::memory_order_relaxed))
    return fmt::format("omc peer diagnostics: dropped {} entries", lost);
  auto entry = Queue().Pop();
  if (!entry)
    return std::nullopt;
  if (const auto* send = std::get_if<Send>(&*entry))
    return FormatSend(*send);
  if (const auto* rollback = std::get_if<RollbackRow>(&*entry))
    return FormatRollback(*rollback);
  return FormatWait(*std::get<std::unique_ptr<Wait>>(*entry));
}
}  // namespace Omc::PeerWait
