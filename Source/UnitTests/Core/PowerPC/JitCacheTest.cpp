// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// The block cache's loss count and HasCodeAt, which a rollback load reads to decide whether its
// compiled code can stay (Rollback.h DecideJitKeep).

#include <memory>

#include "Common/CommonTypes.h"
#include "Core/ConfigManager.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"

#include "../StubJit.h"

// After StubJit.h: gtest's TEST macro would break the x64 emitter's TEST.
#include <gtest/gtest.h>  // NOLINT

namespace
{
// Untranslated (MSR.IR off), so a block's effective address is its physical one.
class OrcaJitCache : public testing::Test
{
protected:
  void SetUp() override
  {
    SConfig::Init();
    auto& ppc = m_system.GetPPCState();
    m_msr = ppc.msr.Hex;
    m_pc = ppc.pc;
    ppc.msr.IR = 0;
    m_jit = std::make_unique<StubJitWithCache>(m_system);
  }

  void TearDown() override
  {
    m_system.GetJitInterface().SetJit(nullptr);
    m_jit.reset();
    auto& ppc = m_system.GetPPCState();
    ppc.msr.Hex = m_msr;
    ppc.pc = m_pc;
    SConfig::Shutdown();
  }

  static u64 Losses() { return JitBaseBlockCache::LossCount(); }

  Core::System& m_system = Core::System::GetInstance();
  std::unique_ptr<StubJitWithCache> m_jit;
  u32 m_msr = 0;
  u32 m_pc = 0;
};
}  // namespace

TEST_F(OrcaJitCache, CountsOnlyLostCodeAndFacts)
{
  StubBlockCache& cache = m_jit->Cache();
  u64 before = Losses();
  m_jit->AddBlock(0x1000, {{0x1000, 0x1010}});
  JitBlock& second = m_jit->AddBlock(0x2000, {{0x2000, 0x2020}});
  EXPECT_EQ(Losses(), before) << "a compile only adds";

  // Flushes where no code is destroy nothing, whatever their length.
  cache.InvalidateICacheLine(0x3000);
  cache.InvalidateICache(0x3000, 64, false);
  cache.InvalidateICache(0x3000, 4096, true);
  EXPECT_EQ(Losses(), before);
  EXPECT_EQ(cache.GetBlockCount(), 2u);

  // A flush of a line with code destroys its block.
  cache.InvalidateICacheLine(0x1004);
  EXPECT_GT(Losses(), before);
  EXPECT_EQ(cache.GetBlockCount(), 1u);

  // A guest flush forgets the facts learned in its range, with or without code there.
  m_jit->js.pairedQuantizeAddresses.insert(0x1004);
  before = Losses();
  cache.InvalidateICache(0x1000, 64, false);
  EXPECT_GT(Losses(), before);
  EXPECT_FALSE(m_jit->js.pairedQuantizeAddresses.contains(0x1004));
  // A forced one (a rollback load's own) keeps them, and with no code there counts nothing.
  m_jit->js.noSpeculativeConstantsAddresses.insert(0x1008);
  before = Losses();
  cache.InvalidateICache(0x1000, 64, true);
  EXPECT_EQ(Losses(), before);
  EXPECT_TRUE(m_jit->js.noSpeculativeConstantsAddresses.contains(0x1008));

  before = Losses();
  cache.EraseSingleBlock(second);
  EXPECT_GT(Losses(), before);
  EXPECT_EQ(cache.GetBlockCount(), 0u);

  // A clear counts even with no blocks: it also forgets every fact.
  before = Losses();
  cache.Clear();
  EXPECT_GT(Losses(), before);
  EXPECT_TRUE(m_jit->js.noSpeculativeConstantsAddresses.empty());
}

TEST_F(OrcaJitCache, LearningAFactCounts)
{
  StubJitWithCache& jit = *m_jit;
  JitInterface& jit_interface = m_system.GetJitInterface();
  jit_interface.SetJit(std::move(m_jit));
  auto& ppc = m_system.GetPPCState();

  // No block at pc: the fact alone counts.
  ppc.pc = 0x5000;
  u64 before = Losses();
  jit_interface.CompileExceptionCheck(JitInterface::ExceptionType::PairedQuantize);
  EXPECT_GT(Losses(), before);
  EXPECT_TRUE(jit.js.pairedQuantizeAddresses.contains(0x5000));

  // A fact already known changes nothing.
  before = Losses();
  jit_interface.CompileExceptionCheck(JitInterface::ExceptionType::PairedQuantize);
  EXPECT_EQ(Losses(), before);

  // With a block at pc, the block goes too.
  jit.AddBlock(0x6000, {{0x6000, 0x6010}});
  ppc.pc = 0x6008;
  before = Losses();
  jit_interface.CompileExceptionCheck(JitInterface::ExceptionType::SpeculativeConstants);
  EXPECT_GT(Losses(), before);
  EXPECT_TRUE(jit.js.noSpeculativeConstantsAddresses.contains(0x6008));
  EXPECT_FALSE(jit_interface.HasCodeAt(0x6000, 16));
}

TEST_F(OrcaJitCache, HasCodeAtIsExact)
{
  StubBlockCache& cache = m_jit->Cache();
  m_jit->AddBlock(0x1000, {{0x1000, 0x1010}});
  EXPECT_TRUE(cache.HasCodeAt(0x1000, 4));
  EXPECT_TRUE(cache.HasCodeAt(0x100C, 4));
  EXPECT_TRUE(cache.HasCodeAt(0x0FFC, 8));
  EXPECT_FALSE(cache.HasCodeAt(0x0FFC, 4));
  EXPECT_FALSE(cache.HasCodeAt(0x1000, 0));
  // The same 32-byte line, past the block's last word: the line is marked, but holds no code.
  EXPECT_FALSE(cache.HasCodeAt(0x1010, 16));

  // A block that follows a branch: two ranges, nothing between them.
  m_jit->AddBlock(0x2000, {{0x2000, 0x2008}, {0x2400, 0x2410}});
  EXPECT_TRUE(cache.HasCodeAt(0x2004, 4));
  EXPECT_FALSE(cache.HasCodeAt(0x2008, 0x3F8));
  EXPECT_TRUE(cache.HasCodeAt(0x2008, 0x3FC));
  EXPECT_TRUE(cache.HasCodeAt(0x2400, 32));
  EXPECT_FALSE(cache.HasCodeAt(0x2410, 0x100));

  // Across the cache's 256-byte range buckets.
  m_jit->AddBlock(0x30F8, {{0x30F8, 0x3108}});
  EXPECT_TRUE(cache.HasCodeAt(0x3100, 4));
  EXPECT_TRUE(cache.HasCodeAt(0x30F8, 4));
  EXPECT_FALSE(cache.HasCodeAt(0x30E0, 0x18));
  EXPECT_FALSE(cache.HasCodeAt(0x3108, 0x18));

  // MEM2.
  m_jit->AddBlock(0x10000040, {{0x10000040, 0x10000060}});
  EXPECT_TRUE(cache.HasCodeAt(0x10000000, 0x1000));
  EXPECT_FALSE(cache.HasCodeAt(0x10000060, 32));
  EXPECT_FALSE(cache.HasCodeAt(0x00000040, 32));

  // A 4-byte flush leaves the line marked but destroys the block: no code there any more.
  cache.InvalidateICache(0x1000, 4, true);
  EXPECT_FALSE(cache.HasCodeAt(0x1000, 32));
  EXPECT_FALSE(cache.HasCodeAt(0x8000, 0x1000));
}
