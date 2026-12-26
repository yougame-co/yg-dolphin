// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BoProto/Wire.h"

#include <algorithm>
#include <bit>
#include <climits>
#include <cstring>
#include <random>

#include "BrawlOnline/Rollback/PeerData.h"
#include "private/compression.h"
#include "private/net.h"
#include "zpp/zpp_bits.h"

namespace Orca::BoProto::Wire
{
namespace
{
namespace PD = Gprb::PeerData;
static_assert(std::endian::native == std::endian::little);
constexpr size_t MAX_MESSAGE = 16384;
constexpr int QUEUE_SIZE = 128;
constexpr int PER_MESSAGE = 1024 / PAD_BYTES;

template <typename T>
T Read(std::span<const u8> data, size_t pos)
{
  T value;
  std::memcpy(&value, data.data() + pos, sizeof(value));
  return value;
}

template <typename T>
void Append(Bytes& bytes, const T& value)
{
  const auto* p = reinterpret_cast<const u8*>(&value);
  bytes.insert(bytes.end(), p, p + sizeof(value));
}

Bytes Flatten(const std::vector<Pad>& pads)
{
  Bytes out(pads.size() * PAD_BYTES);
  std::memcpy(out.data(), pads.data(), out.size());
  return out;
}

std::vector<Pad> Unflatten(const Bytes& bytes)
{
  std::vector<Pad> pads(bytes.size() / PAD_BYTES);
  std::memcpy(pads.data(), bytes.data(), bytes.size());
  return pads;
}

bool ValidFrames(int start, size_t count, size_t limit)
{
  return start >= 0 && count && count <= limit && count <= static_cast<size_t>(INT_MAX - start);
}

// Only the message definitions, serialization and compression from GekkoNet. No
// MessageSystem, player state, clocks, prediction or rollback engine is linked.
Bytes Pack(const Message& msg)
{
  Gekko::NetPacket pkt{};
  auto& type = pkt.header.type;
  pkt.header.magic = msg.magic;
  if (const auto* input = std::get_if<Inputs>(&msg.body))
  {
    if (!ValidFrames(input->start_frame, input->pads.size(), PER_MESSAGE))
      return {};
    type = Gekko::Inputs;
    Gekko::InputMsg body{input->start_frame, static_cast<u16>(input->pads.size()), 0, false,
                         Flatten(input->pads)};
    if (input->compress)
    {
      const auto delta = Gekko::Compression::DeltaEncode(
          body.inputs.data(), static_cast<u32>(body.inputs.size()), PAD_BYTES);
      auto rle = Gekko::Compression::RLEEncode(delta.data(), static_cast<u32>(delta.size()));
      if (rle.size() < body.inputs.size())
      {
        body.compressed = true;
        body.inputs = std::move(rle);
      }
    }
    body.total_size = static_cast<u16>(body.inputs.size());
    pkt.body = std::move(body);
  }
  else if (const auto* ack = std::get_if<InputAck>(&msg.body))
  {
    type = Gekko::InputAck;
    pkt.body = Gekko::InputAckMsg{ack->ack_frame, ack->frame_advantage};
  }
  else if (const auto* req = std::get_if<SyncRequest>(&msg.body))
  {
    type = Gekko::SyncRequest;
    pkt.body = Gekko::SyncMsg{req->rng_data};
  }
  else if (const auto* resp = std::get_if<SyncResponse>(&msg.body))
  {
    type = Gekko::SyncResponse;
    pkt.body = Gekko::SyncMsg{resp->rng_data};
  }
  else if (const auto* health = std::get_if<SessionHealth>(&msg.body))
  {
    type = Gekko::SessionHealth;
    pkt.body = Gekko::SessionHealthMsg{health->frame, health->checksum};
  }
  else if (const auto* network = std::get_if<NetworkHealth>(&msg.body))
  {
    type = Gekko::NetworkHealth;
    pkt.body = Gekko::NetworkHealthMsg{network->send_time, network->received};
  }
  else if (const auto* claim = std::get_if<DisconnectClaim>(&msg.body))
  {
    if (claim->player < 0 || claim->player > 3 ||
        !ValidFrames(claim->start_frame, claim->pads.size(), QUEUE_SIZE))
      return {};
    type = Gekko::DisconnectClaim;
    pkt.body = Gekko::DisconnectClaimMsg{
        claim->player, claim->start_frame,
        claim->start_frame + static_cast<int>(claim->pads.size()) - 1, Flatten(claim->pads)};
  }
  else
  {
    type = Gekko::Disconnect;
    pkt.body = Gekko::DisconnectMsg{};
  }
  Bytes bytes;
  zpp::bits::out out(bytes);
  if (failure(out(pkt.header, pkt.body)))
    return {};
  return bytes;
}

std::optional<Message> Unpack(std::span<const u8> bytes)
{
  // Reject wrong variant tags and invalid boolean object representations before zpp reads them.
  constexpr u8 variants[] = {255, 0, 0, 1, 2, 2, 3, 4, 5, 6};
  if (bytes.size() < 4 || bytes.size() > MAX_MESSAGE || bytes[0] == 0 ||
      bytes[0] >= std::size(variants) || bytes[0] == Gekko::SpectatorInputs ||
      variants[bytes[0]] != bytes[3])
    return {};
  if ((bytes[0] == Gekko::Inputs || bytes[0] == Gekko::NetworkHealth) &&
      (bytes.size() < 13 || bytes[12] > 1))
    return {};

  Gekko::NetPacket pkt{};
  zpp::bits::in in(bytes, zpp::bits::alloc_limit<MAX_MESSAGE>{});
  if (failure(in(pkt.header, pkt.body)) || in.position() != bytes.size())
    return {};
  const auto magic = pkt.header.magic;
  switch (pkt.header.type)
  {
  case Gekko::Inputs:
  {
    auto& b = std::get<Gekko::InputMsg>(pkt.body);
    if (!ValidFrames(b.start_frame, b.input_count, PER_MESSAGE) || b.total_size != b.inputs.size())
      return {};
    const size_t size = b.input_count * PAD_BYTES;
    if (b.compressed)
    {
      if (b.inputs.size() % 2 || b.inputs.size() >= size)
        return {};
      for (size_t i = 0; i < b.inputs.size(); i += 2)
        if (!b.inputs[i])
          return {};
      const auto delta =
          Gekko::Compression::RLEDecode(b.inputs.data(), b.total_size, static_cast<u32>(size));
      if (delta.size() != size)
        return {};
      b.inputs = Gekko::Compression::DeltaDecode(delta.data(), static_cast<u32>(size), PAD_BYTES);
    }
    if (b.inputs.size() != size)
      return {};
    return Message{magic, Inputs{b.start_frame, Unflatten(b.inputs), b.compressed}};
  }
  case Gekko::InputAck:
  {
    const auto& b = std::get<Gekko::InputAckMsg>(pkt.body);
    return Message{magic, InputAck{b.ack_frame, b.frame_advantage}};
  }
  case Gekko::SyncRequest:
    return Message{magic, SyncRequest{std::get<Gekko::SyncMsg>(pkt.body).rng_data}};
  case Gekko::SyncResponse:
    return Message{magic, SyncResponse{std::get<Gekko::SyncMsg>(pkt.body).rng_data}};
  case Gekko::SessionHealth:
  {
    const auto& b = std::get<Gekko::SessionHealthMsg>(pkt.body);
    return Message{magic, SessionHealth{b.frame, b.checksum}};
  }
  case Gekko::NetworkHealth:
  {
    const auto& b = std::get<Gekko::NetworkHealthMsg>(pkt.body);
    return Message{magic, NetworkHealth{b.send_time, b.received}};
  }
  case Gekko::Disconnect:
    return Message{magic, Disconnect{}};
  case Gekko::DisconnectClaim:
  {
    const auto& b = std::get<Gekko::DisconnectClaimMsg>(pkt.body);
    const auto count = b.inputs.size() / PAD_BYTES;
    if (b.player < 0 || b.player > 3 || !ValidFrames(b.start_frame, count, QUEUE_SIZE) ||
        b.inputs.size() % PAD_BYTES || b.last_frame != b.start_frame + static_cast<int>(count) - 1)
      return {};
    return Message{magic, DisconnectClaim{b.player, b.start_frame, Unflatten(b.inputs)}};
  }
  default:
    return {};
  }
}

bool ValidPiece(u8 index, u8 count, size_t size)
{
  return count >= 2 && count <= PD::MAX_FRAGMENTS && index < count && size &&
         (index + 1 == count ? size <= PD::FRAGMENT_PIECE :
                               (size == PD::SMALL_FRAGMENT_PIECE || size == PD::FRAGMENT_PIECE) &&
                                   (count - 1) * size < PD::MAX_CONTROL_SIZE);
}
}  // namespace

SuggestionBytes EncodeSuggestion(const Suggestion& suggestion)
{
  static_assert(sizeof(suggestion.frame) == 4);
  SuggestionBytes bytes{'S', 1};
  std::memcpy(bytes.data() + 2, &suggestion.frame, 4);
  std::memcpy(bytes.data() + 6, &suggestion.seq, 4);
  std::copy(suggestion.pad.begin(), suggestion.pad.end(), bytes.begin() + 10);
  return bytes;
}

Bytes Encode(const Datagram& packet)
{
  if (std::holds_alternative<Probe>(packet))
    return {0};
  if (const auto* ping = std::get_if<Ping>(&packet))
  {
    Bytes data{static_cast<u8>(ping->pong ? 'Q' : 'P')};
    Append(data, ping->stamp_us);
    return data;
  }
  if (const auto* note = std::get_if<PathNote>(&packet))
    return {'K', note->bits};
  if (const auto* s = std::get_if<Suggestion>(&packet))
  {
    const auto data = EncodeSuggestion(*s);
    return {data.begin(), data.end()};
  }
  if (const auto* c = std::get_if<Control>(&packet))
  {
    if (c->json.size() >= PD::MAX_DATAGRAM || !PD::ParseControl(c->json))
      return {};
    Bytes data{'C'};
    data.insert(data.end(), c->json.begin(), c->json.end());
    return data;
  }
  if (const auto* f = std::get_if<Fragment>(&packet))
  {
    if (!ValidPiece(f->index, f->count, f->piece.size()))
      return {};
    Bytes data{'F'};
    Append(data, f->id);
    data.push_back(f->index);
    data.push_back(f->count);
    data.insert(data.end(), f->piece.begin(), f->piece.end());
    return data;
  }
  const auto& game = std::get<Gameplay>(packet);
  if (game.messages.empty() || (!game.bundled && game.messages.size() != 1))
    return {};
  Bytes data;
  for (const auto& msg : game.messages)
  {
    auto bytes = Pack(msg);
    if (bytes.empty())
      return {};
    if (game.bundled)
    {
      if (!PD::AppendGekkoBundle(data, bytes.data(), bytes.size()))
        return {};
    }
    else
    {
      bytes.insert(bytes.begin(), 'G');
      return bytes;
    }
  }
  return data;
}

std::optional<Datagram> Decode(std::span<const u8> bytes)
{
  if (bytes.empty())
    return {};
  const size_t n = bytes.size();
  switch (bytes.front())
  {
  case 0:
    if (n == 1)
      return Probe{};
    break;
  case 'P':
  case 'Q':
    if (n == 9)
      return Ping{Read<u64>(bytes, 1), bytes.front() == 'Q'};
    break;
  case 'K':
    if (n == 2)
      return PathNote{bytes[1]};
    break;
  case 'S':
    if (n == 10 + PAD_BYTES && bytes[1] == 1)
      return Suggestion{Read<int>(bytes, 2), Read<u32>(bytes, 6), Read<Pad>(bytes, 10)};
    break;
  case 'C':
    if (n <= PD::MAX_DATAGRAM)
    {
      std::string json(bytes.begin() + 1, bytes.end());
      if (PD::ParseControl(json))
        return Control{std::move(json)};
    }
    break;
  case 'F':
    if (n > PD::FRAGMENT_HEADER && ValidPiece(bytes[5], bytes[6], n - PD::FRAGMENT_HEADER))
      return Fragment{Read<u32>(bytes, 1), bytes[5], bytes[6],
                      std::string(bytes.begin() + PD::FRAGMENT_HEADER, bytes.end())};
    break;
  case 'G':
    if (auto msg = Unpack(bytes.subspan(1)))
      return Gameplay{{std::move(*msg)}, false};
    break;
  case 'B':
    if (n <= PD::MAX_GEKKO_BUNDLE)
    {
      auto split = PD::SplitGekkoBundle(bytes.data(), n);
      if (!split)
        return {};
      Gameplay game{{}, true};
      for (const auto& piece : *split)
      {
        auto msg = Unpack(piece);
        if (!msg)
          return {};
        game.messages.push_back(std::move(*msg));
      }
      return game;
    }
    break;
  }
  return {};
}

std::vector<Bytes> EncodeControl(std::string_view json, u32 id, bool small, size_t first)
{
  if (!PD::ParseControl(json))
    return {};
  return PD::ControlDatagrams(json, id, first, small ? PD::SMALL_DATAGRAM : PD::MAX_DATAGRAM);
}

struct Reassembler::State
{
  PD::ControlReassembler pieces;
};
Reassembler::Reassembler() : m_state(std::make_unique<State>())
{
}
Reassembler::~Reassembler() = default;
std::optional<std::string> Reassembler::Add(u64 source, const Fragment& fragment)
{
  const auto data = Encode(fragment);
  auto json = m_state->pieces.Add(source, data.data(), data.size());
  if (json && PD::ParseControl(*json))
    return json;
  return {};
}

u16 NewMagic()
{
  std::random_device rng;
  return static_cast<u16>(std::uniform_int_distribution<int>(1, 65535)(rng));
}

std::optional<Message> Sync::Poll(u64 now)
{
  if (m_synced || now < m_next)
    return {};
  m_next = now + 200;
  if (m_count == 4)
  {
    m_synced = true;
    m_next = now;  // from here on: when the next answer may go out, see Receive
    return {};
  }
  if (m_count == 0)
    return Message{0, SyncRequest{m_local}};
  return Message{m_remote, SyncResponse{m_local}};
}

std::optional<Message> Sync::Receive(const Message& msg, u64 now)
{
  if (const auto* req = std::get_if<SyncRequest>(&msg.body))
  {
    if (m_count || !req->rng_data || msg.magic)
      return {};
    m_remote = req->rng_data;
  }
  else if (const auto* response = std::get_if<SyncResponse>(&msg.body))
  {
    if (msg.magic != m_local || !response->rng_data ||
        (m_count && response->rng_data != m_remote))
      return {};
    // The peer still asks after we finished: our last answer was lost. GekkoNet answers again
    // (OnSyncResponse, status Connected); without it the peer waits at the start barrier for good.
    // Two finished sides would pass one late answer to and fro all match, so not more often than
    // every 150 ms: a peer that needs it asks every 200 ms.
    if (m_synced)
    {
      if (now < m_next)
        return {};
      m_next = now + 150;
      return Message{m_remote, SyncResponse{m_local}};
    }
    m_remote = response->rng_data;
    if (m_count == 4)
    {
      m_synced = true;
      m_next = now;
      return {};
    }
    ++m_count;
  }
  else
  {
    return {};
  }
  m_next = now + 200;
  return Message{m_remote, SyncResponse{m_local}};
}

bool Queue::InputWindow::Accept(std::span<const u8> bytes, int& attempts)
{
  if (!magic || !attempts)
    return false;
  const auto packet = Decode(bytes);
  const auto* game = packet ? std::get_if<Gameplay>(&*packet) : nullptr;
  if (!game || game->messages.empty())
    return false;
  const auto destination = game->messages.front().magic;
  int last = -1;
  for (const auto& msg : game->messages)
  {
    if (msg.magic != destination)
      return false;
    if (const auto* input = std::get_if<Inputs>(&msg.body))
      last = std::max(last, input->start_frame + static_cast<int>(input->pads.size()) - 1);
  }
  // Only fresh inputs that the queue can hold count. Never charge late copies
  // from the old route, or let them redirect replies back there.
  if (last <= newest || last - static_cast<s64>(drained) > QUEUE_SIZE)
    return false;
  if (destination != magic)
  {
    --attempts;
    return false;
  }
  newest = last;
  return true;
}

bool Queue::Push(int frame, const Pad& pad, bool trim_history)
{
  if (frame != m_first_out + static_cast<int>(m_out.size()) || frame == INT_MAX)
    return false;
  if (m_out.size() >= QUEUE_SIZE)
  {
    if (!trim_history)
      return false;
    m_out.pop_front();
    ++m_first_out;
  }
  m_out.push_back(pad);
  m_retry = 0;
  return true;
}

std::vector<Body> Queue::Receive(const Gameplay& packet)
{
  std::vector<Body> events;
  for (const auto& msg : packet.messages)
  {
    if (msg.magic != m_local)
      continue;
    if (const auto* inputs = std::get_if<Inputs>(&msg.body))
    {
      if (!ValidFrames(inputs->start_frame, inputs->pads.size(), PER_MESSAGE))
        continue;
      int frame = inputs->start_frame;
      for (const Pad& pad : inputs->pads)
      {
        if (frame > m_received && frame - static_cast<s64>(m_drained) <= QUEUE_SIZE)
          m_in.try_emplace(frame, pad);
        ++frame;
      }
      while (m_in.contains(m_received + 1))
        ++m_received;
      m_ack_due = true;  // repeat the ack for a retransmission too
      continue;
    }
    if (const auto* ack = std::get_if<InputAck>(&msg.body))
    {
      if (ack->ack_frame <= m_acked || ack->ack_frame > m_sent)
        continue;
      if (ack->ack_frame >= m_first_out)
      {
        m_out.erase(m_out.begin(), m_out.begin() + (ack->ack_frame + 1 - m_first_out));
        m_first_out = ack->ack_frame + 1;
      }
      m_acked = ack->ack_frame;
    }
    else if (const auto* ping = std::get_if<NetworkHealth>(&msg.body); ping && !ping->received)
    {
      m_echo = ping->send_time;
      continue;
    }
    else if (std::holds_alternative<SyncRequest>(msg.body) ||
             std::holds_alternative<SyncResponse>(msg.body))
    {
      continue;
    }
    events.push_back(msg.body);
  }
  return events;
}

Inputs Queue::Drain(int through)
{
  Inputs result{m_drained + 1, {}};
  while (m_drained < m_received && m_drained < through)
    result.pads.push_back(m_in.extract(++m_drained).mapped());
  if (!result.pads.empty())
    m_ack_due = true;  // the horizon may have advanced without a new datagram
  return result;
}

std::vector<Bytes> Queue::Flush(u64 now, int advantage, bool bundle,
                                std::optional<SessionHealth> health)
{
  std::vector<Bytes> result;
  Bytes batch;
  size_t count = 0;
  auto finish = [&] {
    if (count == 1)
    {
      batch.erase(batch.begin(), batch.begin() + 2);
      batch.front() = 'G';
    }
    if (count)
      result.push_back(std::move(batch));
    batch.clear();
    count = 0;
  };
  auto send = [&](Body body) {
    const auto bytes = Pack({m_remote, std::move(body)});
    if (!PD::AppendGekkoBundle(batch, bytes.data(), bytes.size()))
    {
      finish();
      PD::AppendGekkoBundle(batch, bytes.data(), bytes.size());
    }
    ++count;
    if (!bundle)
      finish();
  };

  if (m_echo)
  {
    send(NetworkHealth{*m_echo, true});
    m_echo.reset();
  }
  if (now >= m_next_ping)
  {
    send(NetworkHealth{now, false});
    m_next_ping = now + 500;
  }
  if (health)
    send(*health);
  if (m_ack_due)
  {
    send(InputAck{m_drained, static_cast<i8>(std::clamp(advantage, -128, 127))});
    m_ack_due = false;
  }
  if (!m_out.empty() && now >= m_retry)
  {
    for (auto begin = m_out.begin(); begin != m_out.end();)
    {
      const auto end = begin + std::min<std::ptrdiff_t>(PER_MESSAGE, m_out.end() - begin);
      send(Inputs{m_first_out + static_cast<int>(begin - m_out.begin()), {begin, end}});
      begin = end;
    }
    m_sent = m_first_out + static_cast<int>(m_out.size()) - 1;
    m_retry = now + 40;
  }
  finish();
  return result;
}
}  // namespace Orca::BoProto::Wire
