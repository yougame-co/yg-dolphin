// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdint>
#include <vector>

#include <gtest/gtest.h>

#include "Core/Rollback/Diag.h"
#include "Core/Rollback/RerunHide.h"

using namespace Rollback::RerunHide;

namespace
{
// 16 MB of MEM1 at 0x80000000, big-endian like the console's.
class FakeMemory final : public Memory
{
public:
  FakeMemory() : m_ram(16 << 20, 0) {}
  bool Valid(u32 address, u32 size) const override
  {
    return address >= BASE && u64{address} + size <= BASE + u64{m_ram.size()};
  }
  u8 Read8(u32 address) const override { return m_ram[address - BASE]; }
  u32 Read32(u32 address) const override
  {
    const u8* p = &m_ram[address - BASE];
    return u32{p[0]} << 24 | u32{p[1]} << 16 | u32{p[2]} << 8 | p[3];
  }
  void Write8(u32 address, u8 value) override
  {
    m_ram[address - BASE] = value;
    ++writes;
  }
  void Write32(u32 address, u32 value)
  {
    for (int i = 0; i < 4; ++i)
      m_ram[address - BASE + i] = static_cast<u8>(value >> (24 - 8 * i));
  }

  static constexpr u32 BASE = 0x80000000;
  int writes = 0;
  std::vector<u8> m_ram;
};

constexpr u32 ROOT = 0x80700000;

// A scene root like a match's: every layer drawn (with other flag bits beside the draw bit), the
// shadow pass on, and P+'s two EFB copies (slot 1 after layer 3, slot 0 after layer 7).
FakeMemory MatchScene()
{
  FakeMemory m;
  m.Write32(SCENE_ROOT, ROOT);
  for (int k = 0; k < LAYERS; ++k)
    m.Write8(ROOT + LAYER_FLAGS + LAYER_STRIDE * k, LAYER_DRAW | 0x20 | 0x01);
  m.Write8(ROOT + ROOT_SHADOW, SHADOW_ON | 0x02);
  for (int k = 0; k < LAYERS; ++k)
    m.Write8(ROOT + LAYER_COPY + 2 * k + 1, NO_COPY);
  m.Write8(ROOT + LAYER_COPY + 2 * 3, 1);
  m.Write8(ROOT + LAYER_COPY + 2 * 3 + 1, 1);
  m.Write8(ROOT + LAYER_COPY + 2 * 7, 1);
  m.Write8(ROOT + LAYER_COPY + 2 * 7 + 1, 0);
  m.writes = 0;
  return m;
}
}  // namespace

TEST(OmcRerunHide, HidesOnlyDrawingAndCopiesThenPutsEverythingBack)
{
  FakeMemory m = MatchScene();
  const std::vector<u8> before = m.m_ram;
  Hider hider;
  ASSERT_TRUE(hider.Hide(m));
  for (int k = 0; k < LAYERS; ++k)
  {
    // Only the draw bit: the effects (0x20) and anything else stay.
    EXPECT_EQ(m.Read8(ROOT + LAYER_FLAGS + LAYER_STRIDE * k), 0x21) << "layer " << k;
  }
  EXPECT_EQ(m.Read8(ROOT + ROOT_SHADOW), 0x02);
  EXPECT_EQ(m.Read8(ROOT + LAYER_COPY + 2 * 3 + 1), NO_COPY);
  EXPECT_EQ(m.Read8(ROOT + LAYER_COPY + 2 * 7 + 1), NO_COPY);
  // The copies' "on" bytes are the game's.
  EXPECT_EQ(m.Read8(ROOT + LAYER_COPY + 2 * 3), 1);
  EXPECT_EQ(hider.Pending(), LAYERS + 1 + 2);
  hider.Restore(m);
  EXPECT_EQ(m.m_ram, before);
  EXPECT_EQ(hider.Pending(), 0);
  EXPECT_EQ(hider.Passes(), 1u);
}

TEST(OmcRerunHide, ABitTheGameChangedInThePassKeepsTheGamesValue)
{
  FakeMemory m = MatchScene();
  Hider hider;
  ASSERT_TRUE(hider.Hide(m));
  // The game turned layer 2 off itself (another flag bit too), and picked another copy slot.
  m.Write8(ROOT + LAYER_FLAGS + LAYER_STRIDE * 2, 0x04);
  m.Write8(ROOT + LAYER_COPY + 2 * 7 + 1, 2);
  hider.Restore(m);
  EXPECT_EQ(m.Read8(ROOT + LAYER_FLAGS + LAYER_STRIDE * 2), 0x04);
  EXPECT_EQ(m.Read8(ROOT + LAYER_COPY + 2 * 7 + 1), 2);
  // The rest came back.
  EXPECT_EQ(m.Read8(ROOT + LAYER_FLAGS + LAYER_STRIDE * 1), LAYER_DRAW | 0x21);
  EXPECT_EQ(m.Read8(ROOT + LAYER_COPY + 2 * 3 + 1), 1);
  EXPECT_EQ(m.Read8(ROOT + ROOT_SHADOW), SHADOW_ON | 0x02);
}

TEST(OmcRerunHide, NothingWithoutASceneRootInRam)
{
  FakeMemory m;
  Hider hider;
  EXPECT_FALSE(hider.Hide(m));  // null pointer
  m.Write32(SCENE_ROOT, 0x81800000);  // past MEM1
  EXPECT_FALSE(hider.Hide(m));
  EXPECT_EQ(m.writes, 0);
  EXPECT_EQ(hider.Passes(), 0u);
}

TEST(OmcRerunHide, LayersAlreadyOffAreLeftAlone)
{
  FakeMemory m = MatchScene();
  m.Write8(ROOT + LAYER_FLAGS + LAYER_STRIDE * 5, 0x20);
  m.writes = 0;
  Hider hider;
  ASSERT_TRUE(hider.Hide(m));
  EXPECT_EQ(hider.Pending(), LAYERS - 1 + 1 + 2);
  EXPECT_EQ(m.Read8(ROOT + LAYER_FLAGS + LAYER_STRIDE * 5), 0x20);
}

// Two hidden passes in a row (a rollback of depth 3 or more) each start from the game's bits: the
// second hide puts the first's back before it records, so a restore never writes a cleared value.
TEST(OmcRerunHide, BackToBackHidesRestoreTheGamesBits)
{
  FakeMemory m = MatchScene();
  const std::vector<u8> before = m.m_ram;
  Hider hider;
  ASSERT_TRUE(hider.Hide(m));
  ASSERT_TRUE(hider.Hide(m));
  EXPECT_EQ(hider.Pending(), LAYERS + 1 + 2);
  hider.Restore(m);
  EXPECT_EQ(m.m_ram, before);
  EXPECT_EQ(hider.Passes(), 2u);
}

// The per-pass split's guest-code share: what the CPU-thread columns leave of the pass; the video
// thread's columns run alongside and are never taken out.
TEST(OmcRerunHide, PassSplitGuestCodeIsTheRestOfTheCpuThread)
{
  using Rollback::Diag::PassWork;
  u64 cpu[Rollback::Diag::PASS_WORKS]{};
  cpu[static_cast<int>(PassWork::EvGpu)] = 400;
  cpu[static_cast<int>(PassWork::GpuWait)] = 100;
  cpu[static_cast<int>(PassWork::Jit)] = 50;
  cpu[static_cast<int>(PassWork::VideoBusy)] = 5000;
  EXPECT_EQ(Rollback::Diag::PassGuestNs(1000, cpu), 450u);
  EXPECT_EQ(Rollback::Diag::PassGuestNs(500, cpu), 0u);
}
