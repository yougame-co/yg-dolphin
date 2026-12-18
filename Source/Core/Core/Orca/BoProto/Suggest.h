// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <functional>
#include <mutex>
#include <optional>
#include <utility>

#include "Core/Orca/BoProto/Wire.h"
#include "InputCommon/GCPadStatus.h"

namespace Orca::BoProto::Suggest
{
enum class Source
{
  Mapped,
  Adapter
};

struct Sample
{
  int channel;
  Source source;
  GCPadStatus status;
};

// Snapshot from the real pad decoder. Use channel -1 if host decoding is unavailable.
struct PadContext
{
  int channel = -1;
  Source source = Source::Mapped;
  std::array<u8, 6> origin{128, 128, 128, 128, 0, 0};
  u16 light = 0;  // PAD_TRIGGER_L/R enabled by this player's layout
  bool holds_start = false;
};

std::optional<Pad> DecodePad(const Sample& sample, const PadContext& context);
bool Meaningful(const Pad& previous, const Pad& next);
unsigned WorseCost(const Pad& previous, const Pad& suggested, const Pad& real);

enum class Rules
{
  Cross,   // P+ default
  Follow,  // allow analog updates after a crossing
  All      // at most three analog-only changes per frame
};

struct SenderStats
{
  u64 local_changes = 0, samples = 0, reports = 0, sent = 0, held_back = 0;
  u64 crossings = 0, follow_ups = 0, too_late = 0, undecoded = 0;
};

// One per game. The shared Omc::PadSampler must outlive Sender. Read and Send
// run on its thread. Send must enqueue immediately and never reenter Sender.
class Sender
{
public:
  using Send = std::function<void(int slot, const Wire::SuggestionBytes&)>;
  using Read = std::function<std::optional<Sample>()>;
  explicit Sender(Send send, Rules rules = Rules::Cross) : m_send(std::move(send)), m_rules(rules) {}
  ~Sender();
  // Pass Omc::PadSampler in the backend. The standalone tests also instantiate
  // this with a synchronous sampler to script identical reads and timestamps.
  template <class Sampler>
  bool Start(Sampler& sampler, Read read, typename Sampler::Clock clock = {})
  {
    if (m_stop || !read || !m_send || sampler.Running())
      return false;
    typename Sampler::Options options;
    options.clock = std::move(clock);
    options.meaningful = [rules = m_rules](auto before, auto after) {
      // Follow and All need repeats: a previously suppressed sample may now be due.
      return rules != Rules::Cross || Crosses(before, after);
    };
    sampler.Reset();
    m_reset = [&sampler] { sampler.Reset(); };
    if (!sampler.Start(
            [this, read = std::move(read)](auto* out) {
              const auto sample = read();
              if (!sample || !Prepare(*sample, out->bytes))
                return false;
              out->size = PAD_BYTES;
              return true;
            },
            [this](const auto& change) { Emit(change.bytes, change.at_us); }, std::move(options)))
    {
      m_reset = {};
      return false;
    }
    m_stop = [&sampler] { sampler.Stop(); };
    return true;
  }

  void SetContext(const PadContext& context);
  void SetPeer(const Peer& peer, bool suggestions, bool expected = true, bool left = false);
  // Only actual accepted reads, tagged with the already delayed GekkoNet target.
  void NoteLocalInput(int frame, u64 read_us, const Pad& input, double speed_factor = 1.0);
  SenderStats Stats() const;

private:
  static bool Crosses(std::span<const u8> before, std::span<const u8> after);
  bool Prepare(const Sample& sample, Pad& pad);
  void Emit(const Pad& input, u64 at_us);
  std::function<void()> m_reset, m_stop;
  Send m_send;
  Rules m_rules;
  mutable std::mutex m_mutex;
  PadContext m_context;
  std::array<bool, 4> m_peers{};
  int m_frame = -1;
  u64 m_read_us = 0;
  double m_field_us = 0;
  Pad m_local{}, m_known{};
  int m_sent_frame = -1, m_cross_frame = -1, m_analog_sent = 0;
  u64 m_last_sent_us = 0;
  u32 m_seq = 0;
  SenderStats m_stats;
};

struct ReceiverStats
{
  u64 received = 0, stale = 0, changed = 0, checked = 0, wrong = 0;
  u64 helped = 0, hurt = 0, worse = 0, ignored = 0;
};

// One per confirmed remote port per game, scheduler thread only. Transport
// filters inactive games, departed peers and disconnect holds before Receive.
class Receiver
{
public:
  explicit Receiver(bool gone_enabled = true) : m_gone_enabled(gone_enabled) {}
  bool Receive(const Wire::Suggestion& suggestion);
  // Only for missing inputs inside the scheduler's prediction window. A miss
  // repeats the last REAL input. Re-predictions during rollback use first=false.
  std::optional<Pad> PredictionFor(int frame, bool first = true);
  // Feed each contiguous real input including delay fill. Supply the actual
  // prediction from the scheduler ring before replacing it, or nullptr if none.
  void NoteRemoteInput(int frame, const Pad& real, const Pad* prediction = nullptr);
  const ReceiverStats& Stats() const { return m_stats; }

private:
  const Wire::Suggestion* Best(int frame) const;
  bool m_gone_enabled;
  int m_received = -1;
  Pad m_last{};
  std::array<std::optional<Wire::Suggestion>, 8> m_pending{};
  unsigned m_cost = 0;
  ReceiverStats m_stats;
};
}  // namespace Orca::BoProto::Suggest
