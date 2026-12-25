// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include <gtest/gtest.h>

#include "Core/Omc/BrawlMatch.h"
#include "Core/Omc/MeshMatch.h"
#include "Core/Omc/MeshSession.h"
#include "Core/Omc/TeamSetup.h"

namespace Omc::Test
{
// Drive the CPU side of the injected desktop, without a disc or emulated frames.
void PrepareHostedLive();
void MissHostedPick();
void WithSwitchGame(const std::function<void()>& run);
enum class SwitchStage
{
  Results,
  Characters,
  Unplugged,
  Ready
};
void PumpRoomSwitch(unsigned players, SwitchStage stop = SwitchStage::Ready);
// `results`: it failed while the finished match's results were still up.
void CheckFailedRoomSwitch(unsigned players, bool results = false);
void CheckPlatformTimeout(const std::string& command);
void CheckSwitchedSession(unsigned players, bool compare_boot = false);
void LoseHostedGuest();
void PlaySwitchedMesh(std::unique_ptr<MeshSession>& seat, const std::function<void()>& bind);
std::string PumpHostedLive();
// The app sent the tournament code KFQBTXWZ, not taken yet: when its box opens, and what it takes.
void CheckTheAppsCode();
// The card's fingerprint could not be read: the next match the CPU takes has none.
void DropHostedFingerprint();

// Drive peer zero through MakeLiveResults in the isolated fake desktop.
void PlayBridgedMesh(const char* lineup, bool desync, std::vector<u8>* expected);

// A committed OMC1 attempt's machines in memory, as MeshSessionTest plays them (a vector lineup
// such as "4x1"), for a test that drives one session itself through a hosted Live.
class MeshGroup
{
public:
  virtual ~MeshGroup() = default;
  // Peer zero's session, on this group's links: the group outlives it (MakeMeshGroup's).
  virtual std::unique_ptr<MeshSession> TakeFirst() { return nullptr; }
  // The local peer's attempt as the finder hands it to the CPU, its link on this group
  // (MakeAdmittedGroup's).
  virtual std::shared_ptr<YouGame::MeshMatch> Handoff() { return nullptr; }
  // The other machines' updates; true once each of them has connected.
  virtual bool Pump(u64 now) = 0;
  virtual void ProposePicks() {}
  // That machine's player leaves: its LEAVE goes to every peer.
  virtual void Leave(u8 peer, u64 now) = 0;
};
// `odd`: that peer's game is another release, which every other peer refuses at HELLO.
std::unique_ptr<MeshGroup> MakeMeshGroup(const char* lineup, int odd = -1);
// Four machines admitted by MeshFixture's signed tickets ("0123"), playing `release` at Live's
// frame time and prediction: the local attempt is handed off whole (Handoff), as a hosted
// friend room's (`settles`, MeshMatch::room_settles) or a queue room's.
std::unique_ptr<MeshGroup> MakeAdmittedGroup(const std::string& release, u32 frame_us,
                                             u8 prediction, bool settles, u8 local = 0);

// w5x4b (Orca 0.9.55): a 4-stock 2v2 Team Battle on Pokemon Stadium 2. Team 1 walked off on
// purpose in two rounds of falls. Each round cost each of its players two stocks (the HUD read
// 2 and 2 after the first), and the match ended in the second. In w5x4, one of the same team's
// players was out while the partner played on. Here team 1's knockouts land between
// checkpoints (every 30 frames from 120). `member` is the team's first (0) or second (1) port.
// The game raises its own game set (rule+0x74) only once the whole team is out, and a few
// frames after the last knockout.
struct TeamKnockout
{
  u8 member;
  u32 frame;
};
inline constexpr u32 W5X4B_STOCKS = 4;
inline constexpr std::array<TeamKnockout, 8> W5X4B_KNOCKOUTS{{
    {0, 135}, {1, 145},  // by 150: two stocks lost across the team's two players (3 and 3)
    {0, 160}, {1, 175},  // by 180: 2 and 2, as the HUD read after the first round
    {1, 190}, {0, 205},  // by 210: 1 and 1
    {0, 225},            // by 240: one player out, the partner plays on
    {1, 250},            // the team's last stock
}};
inline constexpr u32 W5X4B_GAME_SET = 253;

// The stocks of team 1's `member` once `frame` has run. Team 0 keeps W5X4B_STOCKS.
inline u32 W5x4bStocks(u8 member, u32 frame)
{
  u32 lost = 0;
  for (const auto& knockout : W5X4B_KNOCKOUTS)
    lost += knockout.member == member && frame >= knockout.frame;
  return W5X4B_STOCKS - lost;
}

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
