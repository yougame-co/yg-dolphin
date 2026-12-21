// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <string>

#include <gtest/gtest.h>

#include "Core/Omc/PeerWait.h"

namespace Omc::PeerWait
{
namespace
{
// OMC0 INPUT, sequence 42, next frame 202, ack 203, carrying 198..202.
constexpr std::array<u8, 45> INPUT = {'O', 'M', 'C', '0', 0, 32, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                       0, 0, 0, 42, 0, 0, 0, 0, 0, 0, 0, 202, 0, 0, 0, 203,
                                       0, 0, 0, 198, 5};

TEST(OmcPeerWait, RollbackAdmissionAndLoadOutcome)
{
  using enum Rollback::EarlyAdmission;
  NoteRollback({{Full, 1}, 90, 91, 90, true});
  NoteRollback({{Split, 5}, 300, 305, 300, true, LoadResult::WholeRecovery});
  NoteRollback({{Wait, 2}, 400, 403, 400, false, LoadResult::Abort});
  NoteRollback({{}, 500, 502, std::nullopt, false});
  EXPECT_EQ(TakeLine(), "omc rollback: early=Full early_depth=1 depth=1 target=90 current=91 "
                        "tag=90 found=yes result=exact");
  EXPECT_EQ(TakeLine(), "omc rollback: early=Split early_depth=5 depth=5 target=300 current=305 "
                        "tag=300 found=yes result=Whole-recovery");
  EXPECT_EQ(TakeLine(), "omc rollback: early=Wait early_depth=2 depth=3 target=400 current=403 "
                        "tag=400 found=no result=abort");
  EXPECT_EQ(TakeLine(), "omc rollback: early=none early_depth=0 depth=2 target=500 current=502 "
                        "tag=none found=n/a result=exact");
  EXPECT_FALSE(TakeLine());
}

TEST(OmcPeerWait, SendAndResend)
{
  EXPECT_EQ(FormatSend({"direct_submit", Describe(INPUT), 12800, 12700, 201}),
            "omc input: stage=direct_submit us=12800 seq=42 range=198-202 frame=202 ack=203 "
            "sample_us=12700 new_from=201");
  NoteSend("relay_submit", INPUT.data(), INPUT.size(), 12345, 203);
  const auto resent = TakeLine();
  ASSERT_TRUE(resent);
  EXPECT_EQ(resent->find("sample_us"), std::string::npos);
  auto empty = INPUT;
  empty[36] = 0;
  EXPECT_EQ(FormatSend({"ring_publish", Describe(empty), 10}),
            "omc input: stage=ring_publish us=10 seq=42 range=ack frame=202 ack=203");
  EXPECT_EQ(Describe(std::span(INPUT).first(36)).type, 0);
}

TEST(OmcPeerWait, RelayAndQuotedBridgeFrameNameTheSamePacket)
{
  NoteRelay("relay_pump", R"({"t":"omc","d":"T01DMAAgAAAAAAAAAAAAAAAAACoAAAAAAAAAygAAAMsAAADGBQAAAAAAAAAA"})",
            false);
  NoteRelay("stdio_flush",
            R"(yg {"type":"netSend","data":"{\"t\":\"omc\",\"d\":\"T01DMAAgAAAAAAAAAAAAAAAAACoAAAAAAAAAygAAAMsAAADGBQAAAAAAAAAA\"}"})",
            true);
  for (const char* stage : {"relay_pump", "stdio_flush"})
  {
    const auto line = TakeLine();
    ASSERT_TRUE(line);
    EXPECT_TRUE(line->starts_with(std::string("omc input: stage=") + stage + " us="));
    EXPECT_TRUE(line->ends_with(" seq=42 range=198-202 frame=202 ack=203"));
  }
  NoteRelay("relay_recv", R"({"t":"omc","d":"T01D"})", false);
  NoteRelay("stdio_read", "unrelated", true);
  EXPECT_FALSE(TakeLine());
}

TEST(OmcPeerWait, StrictThresholdAndFinalBurst)
{
  Trace trace(Carrier::Direct);
  const omc0_input_window window{207, 208, 200, 205, 7};
  trace.Received(INPUT, 500, true, 200);
  trace.Received(INPUT, 600, false, 200);  // duplicate must not change last arrival
  trace.Begin(window, 1000);
  trace.Polled(1001, 3000, true);
  trace.End(21000);
  EXPECT_FALSE(TakeLine());
  trace.Begin(window, 22000);
  trace.Polled(22001, 24000, true);
  trace.Begin(window, 24001);  // retry does not restart the wait
  trace.Received(INPUT, 43000, true, 203);
  trace.Polled(24002, 43001, true);
  auto next = INPUT;
  next[19] = 43;
  next[35] = 203;
  trace.Received(next, 43003, true, 208);
  trace.Received(next, 43004, false, 208);
  trace.Polled(43002, 43005, false);
  trace.Represented(43001, 43002);
  trace.End(43006);
  EXPECT_EQ(TakeLine(), "omc peer wait: carrier=direct_ring start_us=22000 wait_us=21006 "
                        "frame=207 need=200 last=199@500 window=7 next_local=208 acked=205 "
                        "polls=[1+1999=0w 2002+18999=1w 21002+3=2d] "
                        "packets=[42:198-202@43000>203 43:203-207@43003>208 !43:203-207@43004>208]"
                        " max_represent_us=1@43001");
  EXPECT_FALSE(TakeLine());
}

TEST(OmcPeerWait, BoundedHistoryKeepsTheWake)
{
  Trace trace(Carrier::Relay);
  trace.Begin({120, 120, 120, 120, 7}, 100);
  for (u64 i = 0; i < 4100; ++i)
    trace.Polled(100 + i, 101 + i, true);
  trace.Received(INPUT, 30000, true, 203);
  trace.Polled(4200, 30001, true);
  trace.End(30002);
  const auto line = TakeLine();
  ASSERT_TRUE(line);
  EXPECT_NE(line->find("carrier=room_relay"), std::string::npos);
  EXPECT_NE(line->find("last=-"), std::string::npos);
  EXPECT_NE(line->find("polls=[skip=5 "), std::string::npos);
  EXPECT_TRUE(line->ends_with("4100+25801=1w] packets=[42:198-202@30000>203]"));
}
}  // namespace
}  // namespace Omc::PeerWait
