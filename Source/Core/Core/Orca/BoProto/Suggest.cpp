// Copyright 2026 YouGame
// Portions adapted from Brawl Online InputSuggest.cpp and GameplayRollback.cpp
// Copyright 2026 brawlonline.net
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BoProto/Suggest.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

#include "BrawlOnline/Rollback/PeerData.h"

namespace Orca::BoProto::Suggest
{
namespace
{
constexpr double FIELD_US = 1e6 * 1001 / 60000;
constexpr int LIGHT_PRESS = 45;

bool Reads(const Sample& sample, const PadContext& context)
{
  return context.channel >= 0 && context.channel < 4 && context.channel == sample.channel &&
         context.source == sample.source;
}

int ButtonBits(std::span<const u8> pad)
{
  return ((pad[2] << 8) | pad[3]) & 0x1f7f;
}

// P+ 3.2 action thresholds in gfPadStatus units. The main stick is capped
// radially before comparison. Y uses different thresholds above and below zero.
constexpr int X_LINES[] = {28, 30, 32, 34, 37, 47, 59, 61, 68, 71, 73, 78, 83, 92};
constexpr int UP[] = {28, 30, 54, 59, 62, 68, 71};
constexpr int DOWN[] = {28, 37, 54, 59, 61, 64, 65, 66, 68, 69, 71, 73, 78};

int Zone(int value, std::span<const int> lines)
{
  const auto count = std::upper_bound(lines.begin(), lines.end(), std::abs(value)) - lines.begin();
  return static_cast<int>(value < 0 ? -count : count);
}

int Side(int value, int line)
{
  return (value >= line) - (value <= -line);
}

std::array<int, 9> Zones(std::span<const u8> pad)
{
  int x = static_cast<s8>(pad[0x30]), y = static_cast<s8>(pad[0x31]);
  const int length2 = x * x + y * y;
  if (length2 > 10000)
  {
    const float scale = 100.0f / std::sqrt(static_cast<float>(length2));
    x = static_cast<int>(x * scale);
    y = static_cast<int>(y * scale);
  }
  const int cx = static_cast<s8>(pad[0x32]), cy = static_cast<s8>(pad[0x33]);
  const int c2 = cx * cx + cy * cy;
  // C-stick attacks use a 32-unit direction. Shield buffers also test each raw axis.
  const float k = c2 > 2500 ? 100.0f / std::sqrt(static_cast<float>(c2)) : 0.0f;
  return {Zone(x, X_LINES), y >= 0 ? Zone(y, UP) : Zone(y, DOWN), c2 > 2500,
          Side(static_cast<int>(cx * k * 0.32f), 28), Side(static_cast<int>(cy * k * 0.32f), 28),
          Side(cx, 51), Side(cy, 51), pad[0x34] >= LIGHT_PRESS, pad[0x35] >= LIGHT_PRESS};
}
}  // namespace

std::optional<Pad> DecodePad(const Sample& sample, const PadContext& context)
{
  const auto& st = sample.status;
  if (!Reads(sample, context) || !st.isConnected || (st.button & PAD_ERR_STATUS))
    return {};
  Pad pad{};
  const std::array<u8, 6> axes{st.stickX, st.stickY, st.substickX, st.substickY,
                               st.triggerLeft, st.triggerRight};
  for (size_t i = 0; i < axes.size(); ++i)
  {
    const int value = axes[i] - context.origin[i];
    pad[0x30 + i] = static_cast<u8>(i < 4 ? std::clamp(value, -128, 127) : std::max(value, 0));
  }
  int buttons = st.button & 0x1f7f;
  if (context.holds_start)
    buttons &= ~PAD_BUTTON_START;
  if (pad[0x34] >= LIGHT_PRESS)
    buttons |= context.light & PAD_TRIGGER_L;
  if (pad[0x35] >= LIGHT_PRESS)
    buttons |= context.light & PAD_TRIGGER_R;
  pad[2] = pad[6] = static_cast<u8>(buttons >> 8);
  pad[3] = pad[7] = static_cast<u8>(buttons);
  return pad;
}

bool Meaningful(const Pad& previous, const Pad& next)
{
  return ButtonBits(previous) != ButtonBits(next) || Zones(previous) != Zones(next);
}

unsigned WorseCost(const Pad& previous, const Pad& suggested, const Pad& real)
{
  const int before = ButtonBits(previous) ^ ButtonBits(real);
  const int after = ButtonBits(suggested) ^ ButtonBits(real);
  if (after & ~before)
    return 3;
  if (after != before)
    return 0;
  const auto p = Zones(previous), s = Zones(suggested), r = Zones(real);
  for (size_t i = 0; i < p.size(); ++i)
  {
    const int from = p[i] - r[i], to = s[i] - r[i];
    if (to != 0 && ((from > 0) != (to > 0) || std::abs(to) > std::abs(from)))
      return 1;
  }
  return 0;
}

bool Sender::Crosses(std::span<const u8> before, std::span<const u8> after)
{
  if (before.size() != PAD_BYTES || after.size() != PAD_BYTES)
    return false;
  return ButtonBits(before) != ButtonBits(after) || Zones(before) != Zones(after);
}

Sender::~Sender()
{
  if (m_stop)
    m_stop();
}

void Sender::SetContext(const PadContext& context)
{
  std::lock_guard lock(m_mutex);
  m_context = context;
}

void Sender::SetPeer(const Peer& peer, bool suggestions, bool expected, bool left)
{
  if (peer.slot < 0 || peer.slot >= 4)
    return;
  std::lock_guard lock(m_mutex);
  m_peers[peer.slot] = suggestions && expected && !left && !peer.local && !peer.ip.empty() &&
                       peer.port != 0;
}

void Sender::NoteLocalInput(int frame, u64 read_us, const Pad& input, double speed_factor)
{
  std::lock_guard lock(m_mutex);
  if (frame <= m_frame)
    return;
  if (m_frame >= 0 && input != m_local)
    ++m_stats.local_changes;
  m_frame = frame;
  m_read_us = read_us;
  m_field_us = FIELD_US / std::max(0.25, speed_factor);
  m_local = input;
  if (m_sent_frame <= frame)
  {
    m_known = input;
    // ChangeFilter retains its last emitted sample, which the frame read
    // may have superseded even when the controller has not moved again.
    if (m_reset)
      m_reset();
  }
}

SenderStats Sender::Stats() const
{
  std::lock_guard lock(m_mutex);
  return m_stats;
}

bool Sender::Prepare(const Sample& sample, Pad& pad)
{
  std::lock_guard lock(m_mutex);
  if (!Reads(sample, m_context))
    return false;
  if (sample.source == Source::Mapped)
    ++m_stats.samples;
  if (m_frame < 0 || std::ranges::find(m_peers, true) == m_peers.end())
    return false;
  ++m_stats.reports;
  const auto input = DecodePad(sample, m_context);
  if (!input)
  {
    ++m_stats.undecoded;
    return false;
  }
  pad = *input;
  // Count changes suppressed by the pure ChangeFilter as well as those
  // seen on the first (unfiltered) sample after Reset.
  if (m_rules == Rules::Cross && pad != m_known && !Meaningful(m_known, pad))
    ++m_stats.held_back;
  return true;
}

void Sender::Emit(const Pad& input, u64 at_us)
{
  std::lock_guard lock(m_mutex);
  if (at_us <= m_read_us || std::ranges::find(m_peers, true) == m_peers.end())
  {
    // Filter accepted a change that the peer did not see. Retry on the next read.
    m_reset();
    return;
  }
  const double elapsed = static_cast<double>(at_us - m_read_us);
  const int ahead = elapsed <= m_field_us ? 1 : 2;
  if (elapsed > 2 * m_field_us || m_frame > std::numeric_limits<int>::max() - ahead)
  {
    ++m_stats.too_late;
    return;
  }
  if (input == m_known)
    return;
  const int frame = m_frame + ahead;
  const bool buttons = input[2] != m_known[2] || input[3] != m_known[3];
  const int analog = m_sent_frame == frame ? m_analog_sent : 0;
  if (m_rules == Rules::All)
  {
    if (!buttons && analog >= 3)
    {
      ++m_stats.held_back;
      return;
    }
  }
  else if (Meaningful(m_known, input))
  {
    ++m_stats.crossings;
    m_cross_frame = frame;
  }
  else if (m_rules == Rules::Follow && m_cross_frame == frame &&
           at_us >= m_last_sent_us && at_us - m_last_sent_us >= 2000)
  {
    ++m_stats.follow_ups;
  }
  else
  {
    if (m_rules != Rules::Cross)
      ++m_stats.held_back;
    return;
  }
  const auto bytes = Wire::EncodeSuggestion({frame, m_seq++, input});
  for (int slot = 0; slot < 4; ++slot)
    if (m_peers[slot])
      m_send(slot, bytes);
  ++m_stats.sent;
  m_known = input;
  m_sent_frame = frame;
  m_last_sent_us = at_us;
  m_analog_sent = analog + !buttons;
}

// GekkoNet InputBuffer accepts up to half its 128-input ring ahead, even
// though the scheduler actually predicts at most seven frames.
bool Receiver::Receive(const Wire::Suggestion& suggestion)
{
  if (m_stats.ignored)
    return false;
  if (suggestion.frame <= m_received || s64{suggestion.frame} - m_received > 64)
  {
    ++m_stats.stale;
    return false;
  }
  auto* slot = &m_pending.front();
  for (auto& entry : m_pending)
  {
    if (entry && entry->seq == suggestion.seq)
      return false;
    if (*slot && (!entry || entry->seq < (*slot)->seq))
      slot = &entry;
  }
  *slot = suggestion;
  if (m_gone_enabled)
    Gprb::PeerData::ClearGoneMarkerBytes((*slot)->pad.data());
  ++m_stats.received;
  return true;
}

const Wire::Suggestion* Receiver::Best(int frame) const
{
  const Wire::Suggestion* best = nullptr;
  for (const auto& entry : m_pending)
    if (entry && entry->frame <= frame && (!best || entry->seq > best->seq))
      best = &*entry;
  return best;
}

std::optional<Pad> Receiver::PredictionFor(int frame, bool first)
{
  const auto* best = Best(frame);
  if (!best)
    return {};
  if (first && best->pad != m_last)
    ++m_stats.changed;
  return best->pad;
}

void Receiver::NoteRemoteInput(int frame, const Pad& real, const Pad* prediction)
{
  if (s64{frame} - m_received != 1)
    return;

  // Judge only the newest suggestion for exactly this frame, even if it
  // arrived after prediction. Each point decays over 200 actual inputs.
  if (m_received >= 0 && !m_stats.ignored)
  {
    if (m_cost)
      --m_cost;
    if (const auto* best = Best(frame))
    {
      const unsigned cost = WorseCost(m_last, best->pad, real);
      m_stats.worse += cost != 0;
      m_cost += cost * 200;
      if (m_cost > 15 * 200)
      {
        ++m_stats.ignored;
        m_pending = {};
      }
    }
  }
  if (prediction)
  {
    const bool right = *prediction == real;
    const bool last_right = m_last == real;
    ++m_stats.checked;
    m_stats.wrong += !right;
    m_stats.helped += right && !last_right;
    m_stats.hurt += !right && last_right;
  }
  m_last = real;
  m_received = frame;
  for (auto& entry : m_pending)
    if (entry && entry->frame <= frame)
      entry.reset();
}
}  // namespace Orca::BoProto::Suggest
