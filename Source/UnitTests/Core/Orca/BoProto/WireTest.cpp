// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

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
