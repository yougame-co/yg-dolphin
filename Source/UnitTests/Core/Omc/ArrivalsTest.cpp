// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <thread>

#include <gtest/gtest.h>

#include "Core/Omc/OMC0/slack.h"

#include "Core/Omc/Arrivals.h"
#include "Core/Omc/TimeTrim.h"

using Omc::Arrival;
using Omc::ArrivalQueue;

namespace
{
Arrival Made(u8 first, u64 at_us)
{
  Arrival a;
  a.bytes[0] = first;
  a.size = 1;
  a.at_us = at_us;
  return a;
}
}  // namespace

// Packets come out in the order they arrived, each with its own arrival stamp.
TEST(OmcArrivals, QueueKeepsOrderAndStamps)
{
  ArrivalQueue q;
  q.Push(Made(1, 100));
  q.Push(Made(2, 250));
  auto a = q.Pop(0);
  ASSERT_TRUE(a);
  EXPECT_EQ(a->bytes[0], 1);
  EXPECT_EQ(a->at_us, 100u);
  a = q.Pop(0);
  ASSERT_TRUE(a);
  EXPECT_EQ(a->bytes[0], 2);
  EXPECT_EQ(a->at_us, 250u);
  EXPECT_FALSE(q.Pop(0));
}

// Full, it drops the oldest (a late input is worth nothing) and counts it.
TEST(OmcArrivals, QueueDropsTheOldestWhenFull)
{
  ArrivalQueue q;
  for (std::size_t i = 0; i < ArrivalQueue::MOST + 3; ++i)
    q.Push(Made(static_cast<u8>(i), i));
  EXPECT_EQ(q.Dropped(), 3u);
  const auto a = q.Pop(0);
  ASSERT_TRUE(a);
  EXPECT_EQ(a->at_us, 3u);
}

// An empty queue waits up to wait_us, and wakes as soon as a packet comes.
TEST(OmcArrivals, QueueWaitsForAPacket)
{
  ArrivalQueue q;
  const auto t0 = std::chrono::steady_clock::now();
  EXPECT_FALSE(q.Pop(20'000));
  EXPECT_GE(std::chrono::steady_clock::now() - t0, std::chrono::milliseconds(15));
  std::thread other([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    q.Push(Made(7, 1));
  });
  const auto a = q.Pop(2'000'000);
  other.join();
  ASSERT_TRUE(a);
  EXPECT_EQ(a->bytes[0], 7);
}

// Slack: positive arrived in time, negative late; percentiles from half-millisecond bins.
TEST(OmcArrivals, SlackCountsLateAndPercentiles)
{
  omc0_slack h{};
  EXPECT_EQ(omc0_slack_pct(&h, 50), 0);
  for (int i = 0; i < 70; ++i)
    omc0_slack_add(&h, 5'000);   // 5 ms in time
  for (int i = 0; i < 30; ++i)
    omc0_slack_add(&h, -2'000);  // 2 ms late
  EXPECT_EQ(h.n, 100u);
  EXPECT_EQ(h.late, 30u);
  EXPECT_NEAR(omc0_slack_pct(&h, 10), -2'000, 500);
  EXPECT_NEAR(omc0_slack_pct(&h, 50), 5'000, 500);
  EXPECT_NEAR(omc0_slack_pct(&h, 90), 5'000, 500);
  // Outside the range: counted, at the ends.
  omc0_slack_add(&h, -250'000);
  omc0_slack_add(&h, 250'000);
  EXPECT_EQ(h.under, 1u);
  EXPECT_EQ(h.over, 1u);
  EXPECT_EQ(omc0_slack_pct(&h, 0), OMC_SLACK_LOW_US);
  EXPECT_EQ(omc0_slack_pct(&h, 100), OMC_SLACK_LOW_US + OMC_SLACK_BINS * OMC_SLACK_BIN_US);
}

// The phase line: last, mean and spread of the lead over the windows.
TEST(OmcArrivals, PhaseMeanAndSpread)
{
  Omc::TimeTrimLog log;
  EXPECT_EQ(log.MeanAhead(), 0);
  EXPECT_EQ(log.SpreadAhead(), 0);
  log.Add(1.0, 0);
  log.Add(-1.0, 0);
  log.Add(1.0, 0);
  log.Add(-1.0, 0);
  EXPECT_DOUBLE_EQ(log.MeanAhead(), 0);
  EXPECT_DOUBLE_EQ(log.SpreadAhead(), 1);
  EXPECT_DOUBLE_EQ(log.last_ahead, -1.0);
}
