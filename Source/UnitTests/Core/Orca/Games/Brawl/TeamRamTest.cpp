// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "Common/Config/Config.h"
#include "Core/HW/Memmap.h"
#include "Core/Omc/BrawlMatch.h"
#include "Core/Omc/Guest.h"
#include "Core/Omc/Match.h"
#include "Core/Omc/SecondSeat.h"
#include "Core/Omc/TeamSetup.h"
#include "Core/System.h"
#include "../../../Omc/RosterVectors.h"
#include "omc/brawl_pplus0_addr.h"

namespace Omc::Test
{
namespace
{
class TeamRam : public testing::Test
{
protected:
  Core::System& system = Core::System::GetInstance();
  Memory::MemoryManager& memory = system.GetMemory();
  const bool was_wii = system.IsWii();

  void SetUp() override
  {
    Config::Init();
    system.SetIsWii(true);
    memory.Init();
  }

  void SetFiles(u8 character, std::initializer_list<u8> files)
  {
    const Guest g(system);
    const u32 slot = 0x80585b00 + 0x10 * character;
    const u32 list = 0x80590000 + 0x100 * character;
    g.Set8(slot, character);
    g.Set32(slot + 8, list);
    u8 colour = 0;
    for (const auto file : files)
    {
      g.Set8(list + 2 * colour, colour);
      g.Set8(list + 2 * colour + 1, file);
      ++colour;
    }
    g.Set8(list + 2 * colour, 0x0c);
  }

  void CheckCostumes(bool duplicate)
  {
    const auto receipt = ReadReceipt("4x1", "COMPLETE ");
    const auto agreement = Field(receipt, 1);
    std::vector<u8> host, mem1, mem2;
    const Guest g(system);
    for (u8 local = 0; local < 4; ++local)
    {
      SCOPED_TRACE(local);
      memory.Clear();
      const auto peers = Peers::Parse(Field(agreement, 4), Field(agreement, 5), local);
      ASSERT_TRUE(peers);
      TeamSetup setup(*peers);
      const std::array<Picks, 4> picks{
          duplicate ? Picks{true, 1, 0} : Picks{true, 1, 7},
          duplicate ? Picks{true, 1, 0} : Picks{true, 2, 0}, Picks{true, 3, 0}, Picks{true, 4, 0}};
      for (u8 port = 0; port < 4; ++port)
        ASSERT_TRUE(setup.Commit(port, {{port, picks[port]}}));
      if (local == 0)
        SetFiles(1, {0, 7, 5});
      else if (local == 1)
        SetFiles(1, {0, 5, 7});
      else if (local == 2)
        SetFiles(1, {1, 5, 7, 0});
      else if (duplicate)
        SetFiles(1, {5, 0});
      else
        SetFiles(1, {7});
      for (u8 character = 2; character <= 4; ++character)
        SetFiles(character, {0});
      const auto original = CostumeFiles(g, 1);
      ASSERT_TRUE(setup.Freeze(0, 7, {}, host, &g));
      if (!local)
        host = setup.SetupBytes();
      EXPECT_EQ(setup.SetupBytes(), host);
      auto match = std::make_unique<omc_bpp0_setup>();
      ASSERT_EQ(omc_bpp0_setup_decode(match.get(), setup.Record().data(), setup.Record().size()), 0);
      constexpr u32 global = 0x90181300, select = 0x90180b40, melee = 0x90180f20;
      g.Set32(OMC_BPP0_GLOBAL, global);
      g.Set32(global + 8, melee);
      g.Set32(global + 0x10, select);
      g.Set32(global + 0x14, 0x9017f000);
      g.Set32(global + 0x1c, 0x9017f360);
      g.Set32(global + 0x24, 0x9017b640);
      CostumeTables saved;
      ASSERT_TRUE(WriteMatchSetup(g, *match, &saved));
      WriteMatchStart(g, *match);
      for (u8 port = 0; port < 4; ++port)
      {
        const u8 file = duplicate && port == 1 ? 5 : picks[port].costume;
        const u8 colour = duplicate && port == 1 ? 1 : 0;
        const u32 css = select + 0xb8 + PLAYER_SIZE * port;
        const u32 player = melee + OMC_BPP0_MODE_PLAYERS + PLAYER_SIZE * port;
        EXPECT_EQ(g.U8(css + 5), colour);
        EXPECT_EQ(g.U8(css + 6), colour);
        EXPECT_EQ(SelectedPlayer(g, port).costume, file);
        EXPECT_EQ(g.U8(player + 5), file);
        EXPECT_EQ(g.U8(player + 6), colour);
      }
      EXPECT_EQ(SetupDifference(g, *match), "");
      if (!local)
      {
        mem1.assign(memory.GetRAM(), memory.GetRAM() + memory.GetRamSizeReal());
        mem2.assign(memory.GetEXRAM(), memory.GetEXRAM() + memory.GetExRamSizeReal());
      }
      else
      {
        EXPECT_TRUE(std::equal(mem1.begin(), mem1.end(), memory.GetRAM()));
        EXPECT_TRUE(std::equal(mem2.begin(), mem2.end(), memory.GetEXRAM()));
      }
      RestoreCostumes(g, saved);
      EXPECT_EQ(CostumeFiles(g, 1), original);
    }
  }

  void TearDown() override
  {
    memory.Shutdown();
    system.SetIsWii(was_wii);
    Config::Shutdown();
  }
};

TEST_F(TeamRam, WornLayoutsFollowOwnedPortsAndEdits)
{
  memory.Clear();
  const Guest g(system);
  constexpr u32 global = 0x90181300, select = 0x90180b40, records = 0x90172d40;
  g.Set32(OMC_BPP0_GLOBAL, global);
  g.Set32(global + 0x10, select);
  g.Set32(global + 0x28, records);
  const auto wear = [](u32 port) { return select + 0xb8 + port * PLAYER_SIZE + 0x18; };
  const auto tag = [](u32 i) { return records + i * 0x124 + 0xe0; };
  g.Set8(wear(0), 0);
  g.Set8(wear(2), 119);
  EXPECT_EQ(SelectedLayout(g, 0, true), DEFAULT_LAYOUT);  // empty slot
  for (u32 i : {0, 119})
  {
    g.Set16(tag(i), 'A');
    g.Write(tag(i) + 0x14, DEFAULT_LAYOUT.data(), 12);
    g.Set8(tag(i) + 0x14 + (i == 0 ? 0 : 1), 2);
    g.Set8(tag(i) + 0x14 + 11, 0x71);
  }
  EXPECT_EQ(SelectedLayout(g, 0, false), DEFAULT_LAYOUT);
  EXPECT_EQ(SelectedLayout(g, 0, true)[0], 2);
  EXPECT_EQ(SelectedLayout(g, 2, true)[1], 2);
  EXPECT_EQ(SelectedLayout(g, 2, true)[11], 0x70);
  g.Set8(tag(0) + 0x14, 4);
  EXPECT_EQ(SelectedLayout(g, 0, true)[0], 4);
  g.Set8(wear(0), 119);  // same fighter, new tag in the rematch
  EXPECT_EQ(SelectedLayout(g, 0, true), SelectedLayout(g, 2, true));
  for (u8 invalid : {120, 255})
  {
    g.Set8(wear(0), invalid);
    EXPECT_EQ(SelectedLayout(g, 0, true), DEFAULT_LAYOUT);
  }
  EXPECT_EQ(SelectedLayout(g, 4, true), DEFAULT_LAYOUT);
  g.Set32(global + 0x28, 0xfffffffc);
  EXPECT_EQ(SelectedLayout(g, 2, true), DEFAULT_LAYOUT);
}

TEST_F(TeamRam, LayoutWritesAreBoundedAndCleanEvenForRecordings)
{
  memory.Clear();
  const Guest g(system);
  auto setup = std::make_unique<omc_bpp0_setup>();
  for (auto& layout : setup->pad_layout)
    std::ranges::fill(layout, 0xff);
  g.Set8(OMC_BPP0_PAD_CONFIG - 1, 42);
  g.Set8(OMC_BPP0_PAD_CONFIG + 48, 43);
  ASSERT_TRUE(WritePadLayouts(g, *setup));
  EXPECT_EQ(g.U8(OMC_BPP0_PAD_CONFIG - 1), 42);
  EXPECT_EQ(g.U8(OMC_BPP0_PAD_CONFIG + 48), 43);
  for (u32 i = 0; i < 48; ++i)
    EXPECT_EQ(g.U8(OMC_BPP0_PAD_CONFIG + i), i % 12 == 11 ? 0xf0 : DEFAULT_LAYOUT[i % 12]);
}

TEST_F(TeamRam, ControlsAreRestoredBeforeSamplingEachStart)
{
  class Probe final : public Match
  {
  public:
    u8 jump = 0;
    int samples = 0;
    bool Prepare(Core::System&, const Guest&, u32) override
    {
      Picks own{true, 1}, other{true, 2};
      other.layout[jump] = 2;
      const auto bytes = BuildSetup({own, other}, 0x13);
      return omc_bpp0_setup_decode(&m_setup, bytes.data(), bytes.size()) == 0;
    }
    bool AtStart(Core::System&, const Guest& g) override
    {
      ++samples;
      for (u32 port = 0; port < 4; ++port)
        for (u32 i = 0; i < 12; ++i)
          EXPECT_EQ(g.U8(OMC_BPP0_PAD_CONFIG + port * 12 + i), m_setup.pad_layout[port][i]);
      return false;  // Back to Waiting so we can set up another game.
    }
    void NextFrame(Core::System&, const Guest&) override {}
    void Left() override {}
  };
  memory.Clear();
  const Guest g(system);
  constexpr u32 global = 0x90181300, manager = 0x80010000, scene = 0x80011000;
  g.Set32(OMC_BPP0_GLOBAL, global);
  g.Set32(global + 8, 0x90180f20);
  g.Set32(global + 0x10, 0x90180b40);
  g.Set32(global + 0x14, 0x9017f000);
  g.Set32(global + 0x1c, 0x9017f360);
  g.Set32(global + 0x24, 0x9017b640);
  g.Set32(0x805a0060, manager);
  g.Set32(manager + 4, scene);
  g.Set32(scene, scene + 0x100);
  constexpr char melee[] = "scMelee";
  g.Write(scene + 0x100, melee, sizeof(melee));
  g.Set32(OMC_BPP0_GAME_FRAME + 4, 1);
  g.Set32(OMC_BPP0_GAME_FRAME + 0x14, 2);
  auto match = std::make_unique<Probe>();
  for (u8 trigger : {0, 1})
  {
    match->jump = trigger;
    match->OnMatchSetup(system, g, 0x13);
    match->OnStageCreate(g);
    ASSERT_EQ(g.U8(OMC_BPP0_PAD_CONFIG + 12 + trigger), 2);
    g.Write(OMC_BPP0_PAD_CONFIG + 12, DEFAULT_LAYOUT.data(), 12);
    match->OnLoopTop(system, g);
    EXPECT_EQ(match->samples, trigger + 1);
  }
}

TEST_F(TeamRam, PairingKeepsAgreementThenRestoresLocalMenuAndAllFourLayouts)
{
  class Probe final : public Match
  {
  public:
    bool paired = true, mesh = false;
    bool HasMenu() const override { return true; }
    bool KeepMatchMenu() const override { return paired; }
    bool Prepare(Core::System&, const Guest&, u32) override
    {
      if (mesh)
      {
        constexpr u8 roster[]{2, 4, 3, 12, 0, 0, 0, 0, 1, 0, 1, 0, 2, 1, 0, 1, 3, 1, 1, 1};
        constexpr u8 policy[]{0, 0, 1, 0};
        const auto peers = Peers::Parse(roster, policy, 0);
        if (!peers)
          return false;
        TeamSetup setup(*peers);
        if (!setup.Commit(0, {{0, Picks{true, 1}}, {1, Picks{true, 2}}}) ||
            !setup.Commit(1, {{2, Picks{true, 3}}, {3, Picks{true, 4}}}) ||
            !setup.Freeze(0, 7, {}))
          return false;
        return omc_bpp0_setup_decode(&m_setup, setup.Record().data(), setup.Record().size()) == 0;
      }
      Picks mine{true, 1}, other{true, 2};
      other.layout[1] = 2;
      const auto bytes = BuildSetup({mine, other}, 0x13);
      return omc_bpp0_setup_decode(&m_setup, bytes.data(), bytes.size()) == 0;
    }
    bool AtStart(Core::System&, const Guest&) override { return false; }
    void NextFrame(Core::System&, const Guest&) override {}
    void Left() override {}
    void Results() { End(); }
  };
  const Guest g(system);
  constexpr u32 global = 0x90181300, manager = 0x80010000, scene = 0x80011000;
  constexpr u32 menu = 0x804e0000, activation = menu + 0xc30, a = menu + 0x1000, b = menu + 0x1100;
  const auto line = [&](u32 address, const std::string& label, u32 value) {
    g.Set16(address, 0x60);
    g.Set8(address + 2, 1);
    g.Set8(address + 6, 0x20);
    g.Set32(address + 8, value);
    g.Write(address + 0x20, label.c_str(), static_cast<u32>(label.size() + 1));
  };
  const auto show = [&](const std::string& name) {
    g.Write(scene + 0x100, name.c_str(), static_cast<u32>(name.size() + 1));
  };
  for (const auto exit : {"results", "decline", "opponent gone", "broken load",
                          "mesh leave", "mesh peer gone", "mesh void before start"})
  {
    const std::string_view path = exit;
    SCOPED_TRACE(exit);
    memory.Clear();
    g.Set32(OMC_BPP0_GLOBAL, global);
    g.Set32(global + 8, 0x90180f20);
    g.Set32(global + 0x10, 0x90180b40);
    g.Set32(global + 0x14, 0x9017f000);
    g.Set32(global + 0x1c, 0x9017f360);
    g.Set32(global + 0x24, 0x9017b640);
    g.Set32(0x805a0060, manager);
    g.Set32(manager + 4, scene);
    g.Set32(scene, scene + 0x100);
    line(activation, "Code Menu Activation:  %s", 0);
    line(a, "Input Buffer:  %d", 3);
    line(b, "Input Buffer:  %d", 7);
    line(b + 0x100, "Player Character Select:  %s", 5);
    for (u32 i = 0; i < 48; ++i)
      g.Set8(OMC_BPP0_PAD_CONFIG + i, i % 12 == 11 ? 0x71 : i % 11);
    g.Set8(OMC_BPP0_PAD_CONFIG + 48, 42);

    auto match = std::make_unique<Probe>();
    match->mesh = path.starts_with("mesh");
    if (match->mesh)
      for (u8 character = 1; character <= 4; ++character)
        SetFiles(character, {0});
    const auto agreed = [&] {
      EXPECT_EQ(g.U32(activation + 8), 2);
      EXPECT_EQ(g.U32(a + 8), 0);
      EXPECT_EQ(g.U32(b + 8), 0);
      EXPECT_EQ(g.U8(menu + 8), 1);
      EXPECT_EQ(g.U8(menu + 12), 1);
      if (match->mesh)
      {
        for (u32 i = 0; i < 48; ++i)
          EXPECT_EQ(g.U8(OMC_BPP0_PAD_CONFIG + i), DEFAULT_LAYOUT[i % 12]);
      }
      else
      {
        EXPECT_EQ(g.U8(OMC_BPP0_PAD_CONFIG + 13), 2);
      }
    };
    const auto start = [&] {
      show("scSelStage");
      match->OnMatchSetup(system, g, 0x13);
      match->OnStageCreate(g);
      agreed();
    };
    start();
    if (match->mesh)
    {
      // Live::Close ends even a pre-barrier attempt. The room can remain open.
      match->Results();
    }
    else if (path != "broken load")
    {
      match->Results();
      show("scVsResult");
      match->OnLoopTop(system, g);
      agreed();
      if (path != "results")
      {
        show("scSelctCharacter");
        match->OnLoopTop(system, g);
        agreed();
        if (path == "decline")
        {
          start();  // a second game must not recapture the first game's settings
          match->Results();
        }
      }
    }
    g.Set32(b + 0x108, 9);
    match->paired = false;
    const bool main = path == "broken load" || path == "opponent gone" || path == "mesh leave";
    show(main ? "muMenuMain" : path == "mesh void before start" ? "scSelStage" : "scSelctCharacter");
    match->OnLoopTop(system, g);
    EXPECT_EQ(g.U32(activation + 8), 0);
    EXPECT_EQ(g.U32(a + 8), 3);
    EXPECT_EQ(g.U32(b + 8), 7);
    EXPECT_EQ(g.U32(b + 0x108), 9);
    EXPECT_EQ(g.U8(menu + 8), 0);
    EXPECT_EQ(g.U8(menu + 12), 0);
    for (u32 i = 0; i < 48; ++i)
      EXPECT_EQ(g.U8(OMC_BPP0_PAD_CONFIG + i), i % 12 == 11 ? 0x71 : i % 11);
    EXPECT_EQ(g.U8(OMC_BPP0_PAD_CONFIG + 48), 42);
    g.Set32(a + 8, 8);
    match->OnLoopTop(system, g);
    EXPECT_EQ(g.U32(a + 8), 8);
  }
}

TEST_F(TeamRam, RestoreFourThreeWithoutChangingOtherScreenFlags)
{
  memory.Clear();
  const Guest g(system);
  constexpr u32 global = 0x90181300, record = 0x9017b640, screen = record + 0x838;
  g.Set32(OMC_BPP0_GLOBAL, global);
  g.Set32(global + 0x14, 0x9017f000);
  g.Set32(global + 0x1c, 0x9017f360);
  g.Set32(global + 0x24, record);
  g.Set8(screen, 0x05);
  const auto own = ReadOwnRules(g, true);
  ASSERT_TRUE(own);
  g.Set8(screen, 0xc7);
  WriteOwnRules(g, *own);
  EXPECT_EQ(g.U8(screen), 0x07);
}

TEST_F(TeamRam, DuplicatesAgreeAcrossCosmeticLists)
{
  CheckCostumes(true);
}

TEST_F(TeamRam, UniqueFileHasOneColourAcrossCosmeticLists)
{
  CheckCostumes(false);
}

TEST_F(TeamRam, MissingFilesRefuseAdmissionWithoutSubstitution)
{
  const auto receipt = ReadReceipt("4x1", "COMPLETE ");
  const auto agreement = Field(receipt, 1);
  const Guest g(system);
  std::vector<u8> host;
  for (u8 local = 0; local < 4; ++local)
  {
    const auto peers = Peers::Parse(Field(agreement, 4), Field(agreement, 5), local);
    ASSERT_TRUE(peers);
    TeamSetup setup(*peers);
    for (u8 port = 0; port < 4; ++port)
      ASSERT_TRUE(setup.Commit(port, {{port, Picks{true, 1, 7}}}));
    memory.Clear();
    EXPECT_FALSE(setup.Freeze(0, 7, {}, host, &g));
    SetFiles(1, {0, 1, 2, 3});
    EXPECT_FALSE(setup.Freeze(0, 7, {}, host, &g));
    SetFiles(1, {0, 7, 5, 2});
    if (!local)
    {
      ASSERT_TRUE(setup.Freeze(0, 7, {}, {}, &g));
      host = setup.SetupBytes();
    }
    else
    {
      SetFiles(1, {0, 7, 6, 2});
      EXPECT_FALSE(setup.Freeze(0, 7, {}, host, &g));
      EXPECT_TRUE(setup.Record().empty());
    }
  }
}

TEST_F(TeamRam, FourIdenticalPicksUseDistinctFilesInPortOrder)
{
  const auto receipt = ReadReceipt("4x1", "COMPLETE ");
  const auto agreement = Field(receipt, 1);
  const auto peers = Peers::Parse(Field(agreement, 4), Field(agreement, 5), 0);
  ASSERT_TRUE(peers);
  TeamSetup setup(*peers);
  for (u8 port = 0; port < 4; ++port)
    ASSERT_TRUE(setup.Commit(port, {{port, Picks{true, 1, 7}}}));
  const Guest g(system);
  g.Set8(0x80585b00, 1);
  g.Set32(0x80585b08, 0x80590000);
  constexpr u8 files[]{0, 0, 1, 7, 2, 5, 3, 2, 0x0c};
  g.Write(0x80590000, files, sizeof(files));
  ASSERT_TRUE(setup.Freeze(0, 7, {}, {}, &g));
  auto match = std::make_unique<omc_bpp0_setup>();
  ASSERT_EQ(omc_bpp0_setup_decode(match.get(), setup.Record().data(), setup.Record().size()), 0);
  constexpr u8 expected[]{7, 0, 2, 5};
  for (u8 port = 0; port < 4; ++port)
    EXPECT_EQ(match->ports[port].costume, expected[port]);
}

TEST_F(TeamRam, FourMachinesWriteIdenticalWiiMemory)
{
  const auto receipt = ReadReceipt("4x1", "COMPLETE ");
  const auto agreement = Field(receipt, 1);
  std::vector<u8> mem1, mem2, host, barrier;
  std::optional<SetupDigest> digest;
  const Guest g(system);
  for (u8 local = 0; local < 4; ++local)
  {
    SCOPED_TRACE(local);
    memory.Clear();
    const auto peers = Peers::Parse(Field(agreement, 4), Field(agreement, 5), local);
    ASSERT_TRUE(peers);
    TeamSetup setup(*peers);
    for (u8 port = 0; port < 4; ++port)
    {
      Picks pick{true, port, static_cast<u8>(port + 1)};
      pick.layout[0] = port;
      pick.stage = 0x13;
      ASSERT_TRUE(setup.Commit(port, {{port, pick}}));
    }
    ASSERT_TRUE(setup.Freeze(0, 12345, {}, host));
    if (!local)
      host = setup.SetupBytes();
    auto match = std::make_unique<omc_bpp0_setup>();
    ASSERT_EQ(omc_bpp0_setup_decode(match.get(), setup.Record().data(), setup.Record().size()), 0);

    constexpr u32 global = 0x90181300, select = 0x90180B40, melee = 0x90180F20;
    constexpr u32 rule = 0x9017F360;
    g.Set32(OMC_BPP0_GLOBAL, global);
    g.Set32(global + 8, melee);
    g.Set32(global + 0x10, select);
    g.Set32(global + 0x14, 0x9017F000);
    g.Set32(global + 0x1c, rule);
    g.Set32(global + 0x24, 0x9017B640);
    // Different previous local menu and controller state on each machine.
    g.Set8(select + 0x33, local);
    g.Set8(rule + 9, local);
    g.Set32(OMC_BPP0_PAD_CONFIG + 0xb5, local);
    for (u8 port = 0; port < 4; ++port)
    {
      const u32 slot = 0x80585B00 + 0x10 * port;
      const u32 list = 0x80590000 + 0x10 * port;
      g.Set8(slot, port);
      g.Set32(slot + 8, list);
      g.Set8(list + 3, port + 1);
      g.Set8(list + 4, 0x0c);
      g.Set8(select + 0xb8 + PLAYER_SIZE * port + 0xb, local);
    }
    constexpr u32 manager = 0x80010000, scene = 0x80011000, task = 0x80012000;
    constexpr char css[] = "scSelctCharacter";
    g.Set32(0x805a0060, manager);
    g.Set32(manager + 4, scene);
    g.Set32(scene, scene + 0x100);
    g.Write(scene + 0x100, css, sizeof(css));
    g.Set32(scene + 0x400, task);
    for (u32 port = 0; port < 4; ++port)
      g.Set32(task + 0x44 + 4 * port, 0x80020000 + 0x1000 * port);
    const auto pads = SecondSeat::TeamSelect(*peers).Frame(g, {}, false);
    EXPECT_EQ(g.U8(task + 0x5c8), 1);
    EXPECT_EQ(g.U8(task + 0x5cb), 1);
    for (u8 port = 0; port < 4; ++port)
    {
      EXPECT_EQ(g.U32(0x80020000 + 0x1000 * port + 0x1c0), peers->TeamOf(port));
      EXPECT_EQ(pads[port].has_value(), port != local);
    }
    ASSERT_TRUE(WriteMatchSetup(g, *match));
    WriteMatchStart(g, *match);
    EXPECT_EQ(g.U8(select + 0x33), 1);
    EXPECT_EQ(g.U8(melee + OMC_BPP0_MODE_TEAMS), 1);
    EXPECT_EQ(g.U8(rule + 9), 1);
    EXPECT_EQ(g.U16(melee + OMC_BPP0_MODE_INIT + 0x12), 0x13);
    EXPECT_EQ(g.U8(melee + OMC_BPP0_MODE_INIT + 0x14), 4);
    u32 seeds[3];
    omc_bpp0_match_seeds(12345, 0, seeds);
    EXPECT_EQ(g.U32(OMC_BPP0_RNG_DEFAULT), seeds[0]);
    EXPECT_EQ(g.U32(OMC_BPP0_RNG_OTHER), seeds[1]);
    EXPECT_EQ(g.U32(OMC_BPP0_RNG_LIBC), seeds[2]);
    for (u8 port = 0; port < 4; ++port)
    {
      const u32 player = melee + OMC_BPP0_MODE_PLAYERS + PLAYER_SIZE * port;
      EXPECT_EQ(g.U8(select + 0xb8 + PLAYER_SIZE * port + 0xb), peers->TeamOf(port));
      EXPECT_EQ(g.U8(player + 0xb), peers->TeamOf(port));
      EXPECT_EQ(g.U8(player + 5), port + 1);
      EXPECT_EQ(g.U8(player + 6), 0);
      EXPECT_EQ(g.U8(OMC_BPP0_PAD_CONFIG + port * 12), port);
      EXPECT_EQ(g.U8(OMC_BPP0_PAD_CONFIG + 0xb5 + port), port);
    }
    EXPECT_EQ(SetupDifference(g, *match), "");
    g.Set8(melee + OMC_BPP0_MODE_PLAYERS + 6, 1);
    EXPECT_NE(SetupDifference(g, *match), "");
    g.Set8(melee + OMC_BPP0_MODE_PLAYERS + 6, 0);
    g.Set32(OMC_BPP0_APPLICATION, 0x80030000);
    g.Set32(OMC_BPP0_STAGE, 0x80031000);
    constexpr u32 scheduler = 0x80032000, fighter = 0x80033000, stage = 0x80034000;
    g.Set32(0x805a0068, scheduler);
    g.Set32(scheduler + 0x14, fighter);
    g.Set32(fighter, fighter + 0x100);
    g.Write(fighter + 0x100, "fighter", 8);
    g.Set32(stage, stage + 0x100);
    g.Write(stage + 0x100, "stage", 6);
    g.Set32(OMC_BPP0_GAME_FRAME + 0x0c, 0x3f800000);
    g.Set32(OMC_BPP0_GAME_FRAME + 4, 1);
    if (local == 0)
    {
      barrier = setup.CaptureBarrier(g);
      ASSERT_FALSE(barrier.empty());
      digest = setup.BarrierHash(barrier);
      ASSERT_TRUE(digest);
      EXPECT_FALSE(setup.BarrierHash(setup.Record()));
    }
    EXPECT_EQ(setup.BarrierHash(barrier), digest);
    // A valid digest still cannot omit a local task, even in a trailing list.
    g.Set32(scheduler + 0xf8, stage);
    g.Set32(OMC_BPP0_GAME_FRAME + 0x14, 42);
    EXPECT_FALSE(setup.ApplyBarrier(g, barrier, *digest));
    EXPECT_EQ(g.U32(OMC_BPP0_GAME_FRAME + 0x14), 42u);
    g.Set32(scheduler + 0xf8, 0);
    g.Set8(rule + 9, 0);
    EXPECT_FALSE(setup.ApplyBarrier(g, barrier, *digest));
    g.Set8(rule + 9, 1);
    ASSERT_TRUE(setup.ApplyBarrier(g, barrier, *digest));
    if (local == 0)
    {
      mem1.assign(memory.GetRAM(), memory.GetRAM() + memory.GetRamSizeReal());
      mem2.assign(memory.GetEXRAM(), memory.GetEXRAM() + memory.GetExRamSizeReal());
    }
    else
    {
      EXPECT_TRUE(std::equal(mem1.begin(), mem1.end(), memory.GetRAM()));
      EXPECT_TRUE(std::equal(mem2.begin(), mem2.end(), memory.GetEXRAM()));
    }
  }
}

// A screen KO places the fighter from the running camera, which Options > Screen or a Wii set to
// 4:3 leaves at 4:3 whatever the setting says at the match's start.
TEST_F(TeamRam, EveryMatchStartsWithTheSameCamera)
{
  constexpr u32 global = 0x90181300, melee = 0x90180f20, record = 0x9017b640;
  constexpr u32 manager = 0x805b6d20, manager_size = 0x740, mode = 0x80500000, mode_size = 0x60;
  constexpr u32 table = 0x80423488;
  // The game's 4:3 and 16:9 rows for one video mode: the picture's width and scale.
  constexpr std::array<std::array<u32, 2>, 2> rows{{{670, 0x3f73a2e9}, {686, 0x3f79745d}}};
  const Guest g(system);
  // As the game's aspect setter leaves them.
  const auto boot = [&](bool wide) {
    memory.Clear();
    g.Set32(OMC_BPP0_GLOBAL, global);
    g.Set32(global + 8, melee);
    g.Set32(global + 0x24, record);
    g.Set8(record + 0x838, wide ? 0xe5 : 0x25);
    g.Set32(0x8059ffc0, manager);
    g.Set32(0x805a0098, mode);
    for (u32 row = 0; row < 2; ++row)
    {
      g.Set16(table + 3 * 16 + row * 8, static_cast<u16>(rows[row][0]));
      g.Set32(table + 3 * 16 + row * 8 + 4, rows[row][1]);
    }
    for (u32 i = 0; i < manager_size; i += 4)
      g.Set32(manager + i, 0x11110000 + i);
    for (u32 i = 0; i < mode_size; i += 4)
      g.Set32(mode + i, 0x22220000 + i);
    const auto& [width, scale] = rows[wide];
    const float shape = wide ? 16.0f / 9.0f : 4.0f / 3.0f;
    g.Set32(mode + 0x50, 3);
    g.Set8(mode + 0x4c, wide ? 0xa5 : 0x85);
    g.Set32(mode + 0x44, scale);
    g.Set16(mode + 0x0e, static_cast<u16>(width));
    g.Set16(mode + 0x0a, static_cast<u16>((720 - width) / 2));
    g.Set32(manager + 0x738, std::bit_cast<u32>(shape));
    g.Set32(manager + 0x73c, scale);
    for (u32 camera = 0; camera < 6; ++camera)
      g.Set32(manager + 0x134 * camera + 0xe4,
              std::bit_cast<u32>(shape * std::bit_cast<float>(scale)));
  };
  const auto read = [&] {
    std::vector<u8> out(manager_size + mode_size + 1);
    EXPECT_TRUE(g.Read(manager, out.data(), manager_size));
    EXPECT_TRUE(g.Read(mode, out.data() + manager_size, mode_size));
    out.back() = g.U8(record + 0x838);
    return out;
  };
  const auto setup = std::make_unique<omc_bpp0_setup>();
  boot(true);
  const auto wide = read();
  WriteMatchStart(g, *setup);
  EXPECT_EQ(read(), wide) << "a game on 16:9 is left as it is";
  boot(false);
  EXPECT_NE(read(), wide);
  WriteMatchStart(g, *setup);
  EXPECT_EQ(read(), wide);

  // Nothing is written through a pointer or a table row that isn't there.
  boot(false);
  g.Set32(mode + 0x50, 6);
  const auto unknown = g.U32(manager + 0x738);
  WriteMatchStart(g, *setup);
  EXPECT_EQ(g.U32(manager + 0x738), unknown);
}
}  // namespace
}  // namespace Omc::Test
