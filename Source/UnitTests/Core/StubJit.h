// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <initializer_list>
#include <utility>

#include "Core/PowerPC/JitCommon/JitBase.h"
#include "Core/PowerPC/JitCommon/JitCache.h"
#include "Core/PowerPC/PPCAnalyst.h"

class StubJit : public JitBase
{
public:
  explicit StubJit(Core::System& system) : JitBase(system) {}

  // CPUCoreBase methods
  void Init() override {}
  void Shutdown() override {}
  void ClearCache() override {}
  void Run() override {}
  void SingleStep() override {}
  const char* GetName() const override { return nullptr; }
  // JitBase methods
  JitBaseBlockCache* GetBlockCache() override { return nullptr; }
  void Jit(u32) override {}
  void EraseSingleBlock(const JitBlock&) override {}
  std::vector<MemoryStats> GetMemoryStats() const override { return {}; }
  std::size_t DisassembleNearCode(const JitBlock&, std::ostream&) const override { return 0; }
  std::size_t DisassembleFarCode(const JitBlock&, std::ostream&) const override { return 0; }
  const CommonAsmRoutinesBase* GetAsmRoutines() override { return nullptr; }
  bool HandleFault(uintptr_t, SContext*) override { return false; }
};

class StubBlockCache : public JitBaseBlockCache
{
public:
  explicit StubBlockCache(JitBase& jit) : JitBaseBlockCache(jit) {}

  void WriteLinkBlock(const JitBlock::LinkData&, const JitBlock*) override {}
};

// A StubJit with a real block cache, whose blocks have no code: for tests of the cache's
// bookkeeping.
class StubJitWithCache : public StubJit
{
public:
  explicit StubJitWithCache(Core::System& system) : StubJit(system), m_block_cache(*this) {}

  JitBaseBlockCache* GetBlockCache() override { return &m_block_cache; }
  StubBlockCache& Cache() { return m_block_cache; }

  // A finished block starting at `address`, compiled from the words in `ranges` (physical
  // [from, to) pairs), as FinalizeBlock records it.
  JitBlock& AddBlock(u32 address, std::initializer_list<std::pair<u32, u32>> ranges)
  {
    JitBlock& block = *m_block_cache.AllocateBlock(address);
    block.near_begin = block.near_end = block.far_begin = block.far_end = nullptr;
    block.normalEntry = nullptr;
    PPCAnalyst::CodeBlock analyzed;
    for (const auto& [from, to] : ranges)
    {
      analyzed.m_physical_addresses.insert(from, to);
      analyzed.m_num_instructions += (to - from) / 4;
    }
    const PPCAnalyst::CodeBuffer code_buffer(analyzed.m_num_instructions);
    m_block_cache.FinalizeBlock(block, false, analyzed, code_buffer);
    return block;
  }

private:
  StubBlockCache m_block_cache;
};
