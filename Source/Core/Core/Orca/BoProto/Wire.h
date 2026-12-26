// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <span>
#include <string_view>
#include <variant>

#include "Core/Orca/BoProto/Types.h"

namespace Orca::BoProto::Wire
{
using Bytes = std::vector<std::uint8_t>;

struct Inputs
{
  int start_frame;
  std::vector<Pad> pads;
  bool compress = true;  // use XOR + RLE only if smaller
};
struct InputAck
{
  int ack_frame;
  std::int8_t frame_advantage;
};
struct SyncRequest
{
  std::uint16_t rng_data;
};
struct SyncResponse
{
  std::uint16_t rng_data;
};
struct SessionHealth
{
  int frame;
  std::uint32_t checksum;
};
struct NetworkHealth
{
  std::uint64_t send_time;
  bool received;
};
struct Disconnect
{
};
struct DisconnectClaim
{
  int player;
  int start_frame;
  std::vector<Pad> pads;
};
using Body = std::variant<Inputs, InputAck, SyncRequest, SyncResponse, SessionHealth, NetworkHealth,
                          Disconnect, DisconnectClaim>;
struct Message
{
  std::uint16_t magic;  // destination's magic, zero for SyncRequest
  Body body;
};

struct Probe
{
};
struct Ping
{
  std::uint64_t stamp_us;
  bool pong = false;
};
struct PathNote
{
  std::uint8_t bits;
};
struct Suggestion
{
  int frame;
  std::uint32_t seq;
  Pad pad;
};
// Fixed-size encoding for sends directly from the controller callback.
using SuggestionBytes = std::array<std::uint8_t, 10 + PAD_BYTES>;
SuggestionBytes EncodeSuggestion(const Suggestion& suggestion);

struct Gameplay
{
  std::vector<Message> messages;
  bool bundled = false;
};
struct Control
{
  std::string json;
};
struct Fragment
{
  std::uint32_t id;
  std::uint8_t index;
  std::uint8_t count;
  std::string piece;
};
using Datagram = std::variant<Probe, Ping, PathNote, Suggestion, Gameplay, Control, Fragment>;

// Invalid encodings return no bytes. A malformed bundle is discarded as a unit.
Bytes Encode(const Datagram& packet);
std::optional<Datagram> Decode(std::span<const std::uint8_t> bytes);
std::vector<Bytes> EncodeControl(std::string_view json, std::uint32_t id, bool small,
                                 std::size_t first = 0);
class Reassembler
{
public:
  Reassembler();
  ~Reassembler();
  // Source identifies the UDP endpoint. Returns a validated JSON object once complete.
  std::optional<std::string> Add(std::uint64_t source, const Fragment& fragment);

private:
  struct State;
  std::unique_ptr<State> m_state;
};

// One per confirmed peer per game. Use one local magic across peers. Poll and Receive
// return messages to transmit immediately. Times are monotonic milliseconds.
std::uint16_t NewMagic();
class Sync
{
public:
  explicit Sync(std::uint16_t magic) : m_local(magic) {}
  std::optional<Message> Poll(std::uint64_t now);
  std::optional<Message> Receive(const Message& message, std::uint64_t now);
  bool Synced() const { return m_synced; }
  std::uint16_t RemoteMagic() const { return m_remote; }

private:
  std::uint16_t m_local;
  std::uint16_t m_remote = 0;
  std::uint64_t m_next = 0;
  int m_count = 0;
  bool m_synced = false;
};

// The scheduler supplies the delay frames too. Drain contiguous remote inputs once per
// poll, then include one ack in Flush (advantage includes delay). No prediction here.
class Queue
{
public:
  Queue(std::uint16_t local_magic, std::uint16_t remote_magic)
      : m_local(local_magic), m_remote(remote_magic)
  {
  }
  // In a larger game the unacked suffix is bounded by retained history.
  // Evicting old data must not advance this recipient's actual ACK.
  bool Push(int frame, const Pad& pad, bool trim_history = false);
  // Returns accepted health, disconnect and advancing ack messages to the caller.
  std::vector<Body> Receive(const Gameplay& packet);
  // Retain contiguous frames beyond the scheduler's horizon. Only drained frames are acked.
  Inputs Drain(int through = std::numeric_limits<int>::max());
  int Received() const { return m_received; }
  // Snapshot for checking a foreign source without advancing the queue. Include
  // out-of-order inputs already buffered, even if a gap holds Received() back.
  struct InputWindow
  {
    std::uint16_t magic = 0;
    int newest = -1;
    int drained = -1;
    bool Accept(std::span<const std::uint8_t> bytes, int& attempts);
  };
  InputWindow Window() const
  {
    return {m_local, m_in.empty() ? m_drained : m_in.rbegin()->first, m_drained};
  }
  int Acked() const { return m_acked; }
  std::vector<Bytes> Flush(std::uint64_t now, int advantage, bool bundle,
                           std::optional<SessionHealth> health = {});

private:
  std::uint16_t m_local;
  std::uint16_t m_remote;
  int m_acked = -1;
  int m_first_out = 0;
  int m_sent = -1;
  int m_received = -1;
  int m_drained = -1;
  std::deque<Pad> m_out;
  std::map<int, Pad> m_in;
  std::uint64_t m_retry = 0;
  bool m_ack_due = false;
  std::optional<std::uint64_t> m_echo;
  std::uint64_t m_next_ping = 500;
};
}  // namespace Orca::BoProto::Wire
