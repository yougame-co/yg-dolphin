// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <string>
#include <gtest/gtest.h>

#include "Core/Omc/BrawlMatch.h"
#include "Core/Omc/TeamSetup.h"

namespace Omc::Test
{
// Drive the CPU side of the injected desktop, without a disc or emulated frames.
void PrepareHostedLive();
std::string PumpHostedLive();
// The card's fingerprint could not be read: the next match the CPU takes has none.
void DropHostedFingerprint();

// Drive peer zero through MakeLiveResults in the isolated fake desktop.
void PlayBridgedMesh(const char* lineup, bool desync, std::vector<u8>* expected);

inline PortPicks Proposal(const Peers& peers, u8 peer)
{
  PortPicks picks;
  for (const auto& row : peers.PortsOf(peer))
  {
    auto& pick = picks[row.port];
    pick.ready = true;
    pick.character = row.port;
    pick.costume = row.local_seat;
    pick.layout[0] = row.port;
    pick.stage = static_cast<u16>(2 + row.port);
  }
  return picks;
}

inline std::vector<u8> Loaded(const TeamSetup& setup, auto mutate)
{
  auto match = std::make_unique<omc_bpp0_setup>();
  EXPECT_EQ(omc_bpp0_setup_decode(match.get(), setup.Record().data(), setup.Record().size()), 0);
  const auto add = [&](const char* name, u32 value) {
    EXPECT_EQ(omc_bpp0_add_value(match->start, &match->n_start, name, value), 0);
  };
  add("frame_delta", 0x3f800000);
  add("game_frame", 1);
  add(FEEDS_GPU, 1);
  for (const char* name : {"persistent_frame", "app_frame", "serial", "rng.0", "rng.1", "rng.2",
                           "start_point.0", "start_point.1", "start_point.2", "start_point.3",
                           "alt_costume.0", "alt_costume.1", "alt_costume.2", "alt_costume.3",
                           "stage_buttons"})
    add(name, 0);
  add("task_order.1.fighter", 0);
  add("task_order.1.fighter#2", 1);
  mutate(*match);
  std::vector<u8> bytes(OMC_BPP0_MAX_SETUP);
  bytes.resize(omc_bpp0_setup_encode(match.get(), bytes.data(), bytes.size()));
  EXPECT_FALSE(bytes.empty());
  return bytes;
}

inline std::vector<u8> Loaded(const TeamSetup& setup)
{
  return Loaded(setup, [](auto&) {});
}

}  // namespace Omc::Test
