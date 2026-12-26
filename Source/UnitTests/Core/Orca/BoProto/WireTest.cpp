// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <deque>
#include <optional>
#include <random>
#include <utility>

#include <gtest/gtest.h>

#include "Core/Orca/BoProto/Wire.h"

namespace Orca::BoProto::Wire
{
TEST(BoProtoWire, TruncatedAndInvalid)
{
  auto bytes = Encode(Gameplay{{{15, Inputs{0, {Pad{}, Pad{}}}}}});
  ASSERT_EQ(bytes.size(), 20u);
  for (size_t i = 0; i < bytes.size(); ++i)
    EXPECT_FALSE(Decode(std::span(bytes).first(i)));
  for (const auto [pos, value] : std::vector<std::pair<int, int>>{
           {1, 2}, {4, 6}, {9, 17}, {11, 3}, {13, 2}, {17, 255}, {18, 0}, {18, 129}})
  {
    auto bad = bytes;
    bad[pos] = static_cast<std::uint8_t>(value);
    EXPECT_FALSE(Decode(bad)) << pos;
  }
  bytes.push_back(0);
  EXPECT_FALSE(Decode(bytes));
  auto bad = Encode(Gameplay{{{1, Disconnect{}}, {1, InputAck{2, -5}}}, true});
  bad.pop_back();
  EXPECT_FALSE(Decode(bad));
  EXPECT_FALSE(Decode(Bytes{'F', 1, 0, 0, 0, 0, 2, 3}));
  EXPECT_FALSE(Decode(Bytes{'C', '{'}));
  EXPECT_FALSE(Decode(Bytes{'P', 0}));
  EXPECT_FALSE(Decode(Bytes{}));
  EXPECT_TRUE(Encode(Gameplay{{{1, Inputs{0, std::vector<Pad>(17)}}}}).empty());
}

TEST(BoProtoWire, FragmentsAndOtherPackets)
{
  for (const bool small : {false, true})
  {
    Reassembler r;
    const std::string json = "{\"value\":\"" + std::string(3000, 'a') + "\"}";
    const auto parts = EncodeControl(json, 99, small, 2);
    ASSERT_EQ(parts.size(), small ? 6u : 3u);
    for (size_t i = 0; i < parts.size(); ++i)
    {
      const auto d = Decode(parts[i]);
      ASSERT_TRUE(d);
      EXPECT_EQ(Encode(*d), parts[i]);
      const auto& f = std::get<Fragment>(*d);
      EXPECT_EQ(f.index, (i + 2) % parts.size());
      if (i == 0)
      {
        EXPECT_FALSE(r.Add(1, f));
        EXPECT_FALSE(r.Add(2, f));
      }
      if (i + 1 == parts.size())
        EXPECT_EQ(r.Add(1, f), json);
      else
        EXPECT_FALSE(r.Add(1, f));
    }
  }
  for (const Datagram& d : std::vector<Datagram>{
           PathNote{3}, Probe{}, Suggestion{2, 0xabcde, Pad{3}}, Ping{UINT64_MAX, true},
           Gameplay{{{1234, DisconnectClaim{1, 42, {Pad{1}, Pad{2}}}}, {1234, Disconnect{}}},
                    true}})
  {
    auto bytes = Encode(d);
    auto decoded = Decode(bytes);
    ASSERT_TRUE(decoded);
    EXPECT_EQ(Encode(*decoded), bytes);
  }
}

TEST(BoProtoWire, OneSidedSyncAndRetry)
{
  Sync a(113), b(74);
  auto msg = a.Poll(0);
  ASSERT_TRUE(msg);
  EXPECT_FALSE(b.Receive({99, SyncResponse{113}}, 1));
  ASSERT_TRUE(b.Receive(*msg, 1));  // lose response
  EXPECT_FALSE(a.Poll(199));
  msg = a.Poll(200);
  for (int i = 0; i < 10; ++i)
  {
    ASSERT_TRUE(msg);
    auto d = Decode(Encode(Gameplay{{*msg}}));
    ASSERT_TRUE(d);
    msg = (i % 2 ? a : b).Receive(std::get<Gameplay>(*d).messages[0], 201 + i);
  }
  EXPECT_FALSE(msg);
  EXPECT_TRUE(a.Synced());
  EXPECT_FALSE(b.Synced());
  EXPECT_FALSE(b.Poll(420));
  EXPECT_TRUE(b.Synced());
  EXPECT_EQ(a.RemoteMagic(), 74);
  EXPECT_EQ(b.RemoteMagic(), 113);
}

namespace
{
// A stock peer's side of the handshake: GekkoNet's MessageSystem (HandlePlayers, OnSyncRequest,
// OnSyncResponse), one remote player.
class StockSync
{
public:
  explicit StockSync(std::uint16_t magic) : m_local(magic) {}
  std::optional<Message> Poll(std::int64_t now)
  {
    if (synced || m_last + 200 >= now)
      return {};
    if (m_count == 4)
    {
      synced = true;
      return {};
    }
    m_last = now;
    return m_count ? Message{m_remote, SyncResponse{m_local}} : Message{0, SyncRequest{m_local}};
  }
  std::optional<Message> Receive(const Message& msg, std::int64_t now)
  {
    if (const auto* request = std::get_if<SyncRequest>(&msg.body))
    {
      m_remote = request->rng_data;
      if (m_count)
        return {};
      m_last = now;
      return Message{m_remote, SyncResponse{m_local}};
    }
    const auto* response = std::get_if<SyncResponse>(&msg.body);
    if (!response || msg.magic != m_local)
      return {};
    if (synced)
      return Message{response->rng_data, SyncResponse{m_local}};
    m_remote = response->rng_data;
    if (m_count == 4)
    {
      synced = true;
      return {};
    }
    ++m_count;
    m_last = now;
    return Message{m_remote, SyncResponse{m_local}};
  }
  bool synced = false;

private:
  std::uint16_t m_local, m_remote = 0;
  std::int64_t m_last = -1000;
  int m_count = 0;
};

// Our side finished with the peer at 74, whose own count is one short: our last answer was lost.
Sync FinishedSync()
{
  Sync sync(113);
  EXPECT_TRUE(sync.Poll(0));
  for (int i = 0; i < 4; ++i)
    EXPECT_TRUE(sync.Receive({113, SyncResponse{74}}, 10 + i));
  EXPECT_FALSE(sync.Receive({113, SyncResponse{74}}, 20));
  EXPECT_TRUE(sync.Synced());
  return sync;
}

// Starts that hang out of `starts`, over a line with 45-65 ms each way and this loss.
int HungStarts(int starts, double loss)
{
  int hung = 0;
  for (int seed = 0; seed < starts; ++seed)
  {
    std::mt19937 rng(seed);
    const auto chance = [&rng] { return rng() / 4294967296.0; };
    Sync ours(113);
    StockSync stock(74);
    // to ours, to stock: arrival time and message, in order
    std::array<std::deque<std::pair<std::int64_t, Message>>, 2> line;
    const auto send = [&](int to, const std::optional<Message>& msg, std::int64_t now) {
      if (!msg || chance() < loss)
        return;
      auto at = now + 45 + static_cast<std::int64_t>(chance() * 20);
      if (!line[to].empty())
        at = std::max(at, line[to].back().first);
      line[to].emplace_back(at, *msg);
    };
    // The sides reach the countdown up to 400 ms apart; datagrams before that are not read.
    const std::int64_t begin[2] = {static_cast<int>(chance() * 400),
                                   static_cast<int>(chance() * 400)};
    std::int64_t now = 0;
    for (; now < 10000 && !(ours.Synced() && stock.synced); now += 16)
    {
      for (int side = 0; side < 2; ++side)
      {
        while (!line[side].empty() && line[side].front().first <= now)
        {
          const Message msg = line[side].front().second;
          line[side].pop_front();
          if (now >= begin[side])
            send(1 - side, side ? stock.Receive(msg, now) : ours.Receive(msg, now), now);
        }
        if (now >= begin[side])
          send(1 - side, side ? stock.Poll(now) : ours.Poll(now), now);
      }
    }
    hung += !(ours.Synced() && stock.synced);
  }
  return hung;
}
}  // namespace

TEST(BoProtoWire, SyncAnswersAgainAfterTheLastAnswerWasLost)
{
  Sync ours = FinishedSync();
  // Lost once or many times: every further request gets the same answer, and nothing changes.
  for (int i = 0; i < 20; ++i)
  {
    const auto again = ours.Receive({113, SyncResponse{74}}, 300 + 200 * i);
    ASSERT_TRUE(again);
    EXPECT_EQ(again->magic, 74);
    const auto* body = std::get_if<SyncResponse>(&again->body);
    ASSERT_TRUE(body);
    EXPECT_EQ(body->rng_data, 113);
    EXPECT_TRUE(ours.Synced());
    EXPECT_EQ(ours.RemoteMagic(), 74);
    EXPECT_FALSE(ours.Poll(301 + 200 * i));  // never on its own
  }
}

TEST(BoProtoWire, SyncAnswersNobodyElseAfterTheStart)
{
  Sync ours = FinishedSync();
  EXPECT_FALSE(ours.Receive({112, SyncResponse{74}}, 300));  // not our session
  EXPECT_FALSE(ours.Receive({0, SyncResponse{74}}, 300));
  EXPECT_FALSE(ours.Receive({113, SyncResponse{75}}, 300));  // not this peer's
  EXPECT_FALSE(ours.Receive({113, SyncResponse{0}}, 300));
  EXPECT_FALSE(ours.Receive({0, SyncRequest{74}}, 300));  // late or repeated request
  EXPECT_FALSE(ours.Receive({0, SyncRequest{75}}, 300));
  EXPECT_FALSE(ours.Receive({113, InputAck{5, 0}}, 300));
  EXPECT_TRUE(ours.Synced());
  EXPECT_EQ(ours.RemoteMagic(), 74);
}

TEST(BoProtoWire, SyncAnswersAtMostEvery150MsAfterTheStart)
{
  Sync ours = FinishedSync();
  EXPECT_TRUE(ours.Receive({113, SyncResponse{74}}, 300));
  EXPECT_FALSE(ours.Receive({113, SyncResponse{74}}, 300));  // duplicated on the way
  EXPECT_FALSE(ours.Receive({113, SyncResponse{74}}, 449));
  EXPECT_TRUE(ours.Receive({113, SyncResponse{74}}, 450));
}

// Both sides have finished; a late answer must not go to and fro for the rest of the match.
TEST(BoProtoWire, SyncFallsSilentOnceBothSidesFinished)
{
  for (const int one_way : {10, 50})
  {
    Sync ours = FinishedSync();
    StockSync stock(74);
    stock.synced = true;
    std::deque<std::pair<std::int64_t, Message>> to_ours, to_stock;
    to_ours.emplace_back(1000, Message{113, SyncResponse{74}});
    int early = 0, late = 0;
    for (std::int64_t now = 1000; now < 6000; ++now)
    {
      const auto step = [&](auto& side, auto& in, auto& out) {
        while (!in.empty() && in.front().first <= now)
        {
          const Message msg = in.front().second;
          in.pop_front();
          if (const auto reply = side.Receive(msg, now))
          {
            out.emplace_back(now + one_way, *reply);
            ++(now < 3000 ? early : late);
          }
        }
        EXPECT_FALSE(side.Poll(now));
      };
      step(ours, to_ours, to_stock);
      step(stock, to_stock, to_ours);
    }
    EXPECT_GE(early, 2) << one_way;  // the model does pass it back
    EXPECT_EQ(late, 0) << one_way;
    EXPECT_TRUE(to_ours.empty() && to_stock.empty()) << one_way;
  }
}

TEST(BoProtoWire, SyncNeverHangsAStockPeerOnALossyLine)
{
  EXPECT_EQ(HungStarts(3000, 0), 0);
  EXPECT_EQ(HungStarts(3000, 0.015), 0);
  EXPECT_EQ(HungStarts(3000, 0.05), 0);
}

TEST(BoProtoWire, NetworkHealthCadence)
{
  Queue a(1, 2), b(2, 1);
  ASSERT_TRUE(a.Flush(499, 0, true).empty());
  auto packets = a.Flush(500, 0, true);
  ASSERT_EQ(packets.size(), 1u);
  ASSERT_TRUE(b.Receive(std::get<Gameplay>(Decode(packets[0]).value())).empty());
  packets = b.Flush(505, 0, true);
  ASSERT_EQ(packets.size(), 1u);
  auto events = a.Receive(std::get<Gameplay>(Decode(packets[0]).value()));
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(std::get<NetworkHealth>(events[0]).send_time, 500);
  EXPECT_TRUE(std::get<NetworkHealth>(events[0]).received);
  ASSERT_EQ(a.Flush(510, 0, true).size(), 1u);
  EXPECT_TRUE(a.Flush(999, 0, true).empty());
}

TEST(BoProtoWire, ContiguousFramesAckAndLoss)
{
  Queue a(1, 2), b(2, 1);
  for (int i = 0; i < 18; ++i)
  {
    Pad p{};
    for (size_t j = 0; j < p.size(); ++j)
      p[j] = static_cast<std::uint8_t>(i * 37 + j);
    ASSERT_TRUE(a.Push(i, p));
  }
  EXPECT_FALSE(a.Push(19, {}));
  EXPECT_TRUE(a.Receive({{{1, InputAck{5, 1}}}}).empty());  // never sent
  auto packets = a.Flush(0, 0, false);
  ASSERT_EQ(packets.size(), 2u);
  auto deliver = [](Queue& dest, const Bytes& bytes) {
    return dest.Receive(std::get<Gameplay>(Decode(bytes).value()));
  };
  deliver(b, packets[1]);
  EXPECT_EQ(b.Received(), -1);
  EXPECT_TRUE(b.Drain().pads.empty());
  EXPECT_TRUE(a.Flush(39, 0, false).empty());
  EXPECT_EQ(a.Flush(40, 0, false), packets);
  deliver(b, packets[0]);
  EXPECT_EQ(b.Received(), 17);
  auto in = b.Drain();
  EXPECT_EQ(in.start_frame, 0);
  ASSERT_EQ(in.pads.size(), 18u);
  EXPECT_EQ(in.pads[17][13], (17 * 37 + 13) % 256);
  deliver(b, packets[0]);
  EXPECT_TRUE(b.Drain().pads.empty());
  EXPECT_TRUE(a.Receive({{{1, InputAck{18, 0}}, {2, InputAck{17, 1}}}}).empty());
  ASSERT_TRUE(b.Push(0, {}));
  packets = b.Flush(50, -9, true, SessionHealth{0, 0x12345678});
  ASSERT_EQ(packets.size(), 1u);
  EXPECT_EQ(packets.front()[0], 'B');
  const auto events = deliver(a, packets[0]);
  ASSERT_EQ(events.size(), 2u);
  EXPECT_EQ(std::get<SessionHealth>(events[0]).checksum, 0x12345678u);
  EXPECT_EQ(std::get<InputAck>(events[1]).frame_advantage, -9);
  EXPECT_EQ(a.Acked(), 17);
  EXPECT_TRUE(a.Push(18, Pad{}));
  packets = a.Flush(60, 1, false);
  ASSERT_EQ(packets.size(), 2u);
  EXPECT_EQ(packets[1][0], 'G');
  deliver(b, packets[1]);
  EXPECT_EQ(b.Drain().start_frame, 18);
}
}  // namespace Orca::BoProto::Wire
