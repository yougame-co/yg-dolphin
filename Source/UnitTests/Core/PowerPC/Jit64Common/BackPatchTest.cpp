// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Orca: Jit64 keeps an entry for every fastmem load and store it compiled, to patch the access if
// it faults. A block's entries must go when its code is given back. They used to stay until the
// cache cleared, and a game that loads its code again for every match added megabytes per match.

#include <string>

#include "Common/CommonTypes.h"
#include "Common/Config/Config.h"
#include "Common/FPURoundMode.h"
#include "Common/FileUtil.h"
#include "Core/Config/MainSettings.h"
#include "Core/ConfigManager.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/Memmap.h"
#include "Core/PowerPC/Jit64/Jit.h"
#include "Core/PowerPC/JitCommon/JitCache.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"
#include "UICommon/UICommon.h"

// After the JIT headers: x64Emitter declares a TEST member that gtest's macro would rewrite.
#include <gtest/gtest.h>

namespace
{
constexpr u32 LWZ_R3_0_R5 = 0x80650000;  // lwz r3, 0(r5)
constexpr u32 BRANCH_TO_SELF = 0x48000000;
constexpr u32 LOADS = 8;
constexpr u32 BLOCK_BYTES = (LOADS + 1) * 4;
constexpr u32 CODE_A = 0x00100000;
constexpr u32 CODE_B = 0x00200000;
constexpr u32 CODE_C = 0x00300000;

class OrcaJitBackPatch : public testing::Test
{
protected:
  void SetUp() override
  {
    m_user_dir = File::CreateTempDir();
    ASSERT_FALSE(m_user_dir.empty());
    Core::DeclareAsCPUThread();
    UICommon::SetUserDirectory(m_user_dir);
    Config::Init();
    SConfig::Init();
    Config::SetCurrent(Config::MAIN_FASTMEM, true);
    Config::SetCurrent(Config::MAIN_FASTMEM_ARENA, true);
    m_system.GetMemory().Init();
    m_system.GetPowerPC().Init(PowerPC::CPUCore::JIT64);
    m_system.GetCoreTiming().Init();
    m_system.GetPPCState().msr.Hex = 0;  // real mode: effective addresses are physical
    m_system.GetPowerPC().MSRUpdated();
    {
      const Core::CPUThreadGuard guard(m_system);
      m_system.GetJitInterface().ClearCache(guard);
    }
    for (const u32 address : {CODE_A, CODE_B, CODE_C})
    {
      for (u32 i = 0; i < LOADS; ++i)
        m_system.GetMemory().Write_U32(LWZ_R3_0_R5, address + i * 4);
      m_system.GetMemory().Write_U32(BRANCH_TO_SELF, address + LOADS * 4);
    }
  }

  void TearDown() override
  {
    SetMMU(false);
    m_system.GetCoreTiming().Shutdown();
    m_system.GetPowerPC().Shutdown();
    m_system.GetMemory().Shutdown();
    SConfig::Shutdown();
    Config::Shutdown();
    Common::FPU::LoadDefaultSIMDState();
    Core::UndeclareAsCPUThread();
    File::DeleteDirRecursively(m_user_dir);
  }

  Jit64& Jit() { return *static_cast<Jit64*>(m_system.GetJitInterface().GetCore()); }

  bool HasBlock(u32 address)
  {
    return Jit().GetBlockCache()->GetBlockFromStartAddress(
               address, m_system.GetPPCState().feature_flags) != nullptr;
  }

  // As the game does after it loads code over old code.
  void Invalidate(u32 address)
  {
    Jit().GetBlockCache()->InvalidateICache(address, BLOCK_BYTES, true);
  }

  // The system takes its modes from the config as a game boots; only this one changes.
  void SetMMU(bool on)
  {
    Config::SetCurrent(Config::MAIN_CPU_THREAD, m_system.IsDualCoreMode());
    Config::SetCurrent(Config::MAIN_PAUSE_ON_PANIC, m_system.IsPauseOnPanicMode());
    Config::SetCurrent(Config::MAIN_MMU, on);
    m_system.Initialize();
  }

  Core::System& m_system = Core::System::GetInstance();
  std::string m_user_dir;
};
}  // namespace

TEST_F(OrcaJitBackPatch, CodeLoadedAgainAddsNoEntries)
{
  EXPECT_EQ(Jit().BackPatchCount(), 0u);
  Jit().Jit(CODE_A);
  ASSERT_TRUE(HasBlock(CODE_A));
  ASSERT_EQ(Jit().BackPatchCount(), LOADS) << "the loads did not compile to fastmem";
  Jit().Jit(CODE_B);
  ASSERT_EQ(Jit().BackPatchCount(), 2 * LOADS);

  for (int match = 0; match < 20; ++match)
  {
    Invalidate(CODE_A);
    ASSERT_FALSE(HasBlock(CODE_A));
    Jit().Jit(CODE_A);
    ASSERT_TRUE(HasBlock(CODE_A));
    // A's new entries and B's, which was never dropped.
    ASSERT_EQ(Jit().BackPatchCount(), 2 * LOADS) << "after match " << match;
  }
}

// A block can drop itself and still run to its end, and the frame hook compiles from inside a
// block. Its accesses may still fault then, so its entries stay until the dispatcher compiles.
TEST_F(OrcaJitBackPatch, EntriesStayWhileTheDroppedBlockMayStillRun)
{
  Jit().Jit(CODE_A);
  ASSERT_EQ(Jit().BackPatchCount(), LOADS);
  Invalidate(CODE_A);
  EXPECT_EQ(Jit().BackPatchCount(), LOADS);
  ASSERT_TRUE(Jit().CanCompileFromHook());
  ASSERT_TRUE(Jit().CompileFromHook(CODE_B));
  EXPECT_EQ(Jit().BackPatchCount(), 2 * LOADS);
  Jit().Jit(CODE_C);
  EXPECT_EQ(Jit().BackPatchCount(), 2 * LOADS);  // B's and C's
}

// Every entry lies in its own block's code: none stays behind when that goes, and none of a
// neighbour's goes with it. With the MMU on, each access has an exception handler entry too.
TEST_F(OrcaJitBackPatch, ABlocksEntriesAreAllInItsOwnCode)
{
  constexpr u32 NO_LOADS = 0x00400000;
  for (u32 i = 0; i < 6; ++i)
    m_system.GetMemory().Write_U32(BRANCH_TO_SELF, NO_LOADS + i * 0x100);
  u32 next = NO_LOADS;
  for (const bool mmu : {false, true})
  {
    SCOPED_TRACE(mmu);
    SetMMU(mmu);
    {
      const Core::CPUThreadGuard guard(m_system);
      m_system.GetJitInterface().ClearCache(guard);
    }
    const std::size_t each = mmu ? 2 * LOADS : LOADS;
    for (const u32 address : {CODE_A, CODE_B, CODE_C})
      Jit().Jit(address);
    ASSERT_EQ(Jit().BackPatchCount(), 3 * LOADS);
    std::size_t left = 3 * LOADS;
    for (const u32 address : {CODE_B, CODE_A, CODE_C})
    {
      const JitBlock* const block = Jit().GetBlockCache()->GetBlockFromStartAddress(
          address, m_system.GetPPCState().feature_flags);
      ASSERT_NE(block, nullptr);
      u8* const near_begin = block->near_begin;
      u8* const near_end = block->near_end;
      EXPECT_EQ(Jit().BackPatchEntriesIn(near_begin, near_end), each);
      Invalidate(address);
      EXPECT_EQ(Jit().BackPatchEntriesIn(near_begin, near_end), each);
      Jit().Jit(next);  // gives the dropped code back
      next += 0x100;
      EXPECT_EQ(Jit().BackPatchEntriesIn(near_begin, near_end), 0u);
      left -= LOADS;
      EXPECT_EQ(Jit().BackPatchCount(), left);
    }
  }
}
