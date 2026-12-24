// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "Common/Config/Config.h"
#include "Core/Config/MainSettings.h"
#include "Core/HW/EXI/EXI_DeviceEthernet.h"
#include "Core/HW/Memmap.h"
#include "Core/System.h"

namespace ExpansionInterface
{
class EXIEthernetTest : public testing::Test
{
protected:
  void SetUp() override
  {
    Config::Init();
    Config::SetCurrent(Config::MAIN_BBA_MAC, std::string("02:00:00:00:00:01"));
  }

  void TearDown() override { Config::Shutdown(); }

  static constexpr size_t BUFFER_SIZE = BBA_MEM_SIZE + BBA_PAGE_SIZE;

  static u8* GuardMemory(CEXIETHERNET& bba)
  {
    // Back the first invalid page with a guard so a regression fails without corrupting the heap.
    auto memory = std::make_unique<u8[]>(BUFFER_SIZE);
    std::copy_n(bba.mBbaMem.get(), BBA_MEM_SIZE, memory.get());
    std::fill_n(memory.get() + BBA_MEM_SIZE, BBA_PAGE_SIZE, 0xcc);
    bba.mBbaMem = std::move(memory);
    return bba.mBbaMem.get();
  }

  static void StartRead(CEXIETHERNET& bba, u32 address)
  {
    bba.SetCS(1);
    bba.ImmWrite(0x80000000 | (address << 8), 4);
  }

  static void WriteMX(CEXIETHERNET& bba, u32 address, u32 value, u32 size)
  {
    bba.SetCS(1);
    bba.ImmWrite(0xc0000000 | (address << 8), 4);
    bba.ImmWrite(value, size);
  }

  static void WritePage(CEXIETHERNET& bba, u32 reg, u32 page)
  {
    WriteMX(bba, reg, page << 24, 1);
  }

  static void PreparePacket(CEXIETHERNET& bba, u32 length)
  {
    bba.mRecvBufferLength = length;
    std::fill_n(bba.mRecvBuffer.get(), length, 0x42);
    WritePage(bba, BBA_BP, 1);
    WritePage(bba, BBA_RRP, 3);
    WritePage(bba, BBA_RHBP, BBA_NUM_PAGES - 1);
    WritePage(bba, BBA_RWP, BBA_NUM_PAGES - 1);
  }

  static u16 TransferAddress(const CEXIETHERNET& bba) { return bba.transfer.address; }
  static u16 WritePointer(const CEXIETHERNET& bba) { return bba.page_ptr(BBA_RWP); }
  static void Receive(CEXIETHERNET& bba) { bba.RecvHandlePacket(); }
};

TEST_F(EXIEthernetTest, MXImmediateTransferBoundaries)
{
  CEXIETHERNET bba(Core::System::GetInstance(), BBADeviceType::BuiltIn);
  const u8* memory = GuardMemory(bba);
  WriteMX(bba, BBA_PAGE_SIZE, 0x12345678, 4);
  StartRead(bba, BBA_PAGE_SIZE);
  EXPECT_EQ(bba.ImmRead(4), 0x12345678u);

  WriteMX(bba, BBA_MEM_SIZE - 1, 0xab000000, 1);
  StartRead(bba, BBA_MEM_SIZE - 1);
  EXPECT_EQ(bba.ImmRead(1), 0xab000000u);
  EXPECT_EQ(bba.ImmRead(1), 0u);  // Sequential read now starts one byte past the end.
  StartRead(bba, BBA_MEM_SIZE - 1);
  EXPECT_EQ(bba.ImmRead(2), 0u);

  // Neither a straddling write nor one wholly outside memory may change any byte.
  WriteMX(bba, BBA_MEM_SIZE - 1, 0x12340000, 2);
  WriteMX(bba, BBA_MEM_SIZE, 0x56000000, 1);
  EXPECT_EQ(memory[BBA_MEM_SIZE - 1], 0xab);
  EXPECT_EQ(memory[BBA_MEM_SIZE], 0xcc);
}

TEST_F(EXIEthernetTest, MXDMAReadBoundaries)
{
  auto& system = Core::System::GetInstance();
  CEXIETHERNET bba(system, BBADeviceType::BuiltIn);
  u8* memory = GuardMemory(bba);
  std::fill_n(memory + BBA_MEM_SIZE - 4, 4, 0x42);
  auto& ram = system.GetMemory();
  ram.Init();
  constexpr u32 destination = 0x1000;
  StartRead(bba, BBA_MEM_SIZE - 4);
  bba.DMARead(destination, 4);
  EXPECT_EQ(ram.Read_U32(destination), 0x42424242u);

  ram.Write_U32(0x12345678, destination);
  StartRead(bba, BBA_MEM_SIZE - 1);
  bba.DMARead(destination, 1);
  EXPECT_EQ(ram.Read_U32(destination), 0x42345678u);
  bba.DMARead(destination, 1);
  EXPECT_EQ(ram.Read_U32(destination), 0x42345678u);
  StartRead(bba, BBA_MEM_SIZE - 1);
  bba.DMARead(destination + 1, 2);
  EXPECT_EQ(ram.Read_U32(destination), 0x42345678u);
  StartRead(bba, BBA_MEM_SIZE - 1);
  bba.DMARead(destination, std::numeric_limits<u32>::max());
  EXPECT_EQ(ram.Read_U32(destination), 0x42345678u);
  ram.Shutdown();
}

TEST_F(EXIEthernetTest, EmptyMXDMAReadAtEndLeavesRAMAndCursorUnchanged)
{
  auto& system = Core::System::GetInstance();
  // Keep the original allocation so BBA_MEM_SIZE is one past the end, without a guard page.
  CEXIETHERNET bba(system, BBADeviceType::BuiltIn);
  WriteMX(bba, BBA_MEM_SIZE - 1, 0xab000000, 1);
  auto& ram = system.GetMemory();
  ram.Init();
  constexpr u32 destination = 0x1000;
  ram.Write_U32(0x12345678, destination);
  StartRead(bba, BBA_MEM_SIZE - 1);
  bba.DMARead(destination, 1);
  EXPECT_EQ(ram.Read_U32(destination), 0xab345678u);
  EXPECT_EQ(TransferAddress(bba), BBA_MEM_SIZE);

  bba.DMARead(destination, 0);
  EXPECT_EQ(ram.Read_U32(destination), 0xab345678u);
  EXPECT_EQ(TransferAddress(bba), BBA_MEM_SIZE);
  ram.Shutdown();
}

TEST_F(EXIEthernetTest, RejectsOutOfRangeReceivePage)
{
  CEXIETHERNET bba(Core::System::GetInstance(), BBADeviceType::BuiltIn);
  const u8* memory = GuardMemory(bba);
  PreparePacket(bba, 64);
  WritePage(bba, BBA_RWP, BBA_NUM_PAGES);
  const std::vector<u8> before(memory, memory + BUFFER_SIZE);
  Receive(bba);
  EXPECT_TRUE(std::equal(before.begin(), before.end(), memory));

  // The same packet on the last valid page must be stored and the write pointer must wrap.
  WritePage(bba, BBA_RWP, BBA_NUM_PAGES - 1);
  Receive(bba);
  EXPECT_EQ(memory[BBA_MEM_SIZE - BBA_PAGE_SIZE + 4], 0x42);
  EXPECT_EQ(WritePointer(bba), 1);
}

TEST_F(EXIEthernetTest, WrapsDuringReceiveCopy)
{
  CEXIETHERNET bba(Core::System::GetInstance(), BBADeviceType::BuiltIn);
  const u8* memory = GuardMemory(bba);
  PreparePacket(bba, BBA_PAGE_SIZE);
  Receive(bba);

  // The descriptor leaves room for 252 bytes on page 15. The last four go on page 1.
  const u8* descriptor = memory + BBA_MEM_SIZE - BBA_PAGE_SIZE;
  EXPECT_EQ(descriptor[0] | ((descriptor[1] & 0xf) << 8), 2);
  EXPECT_TRUE(std::all_of(descriptor + 4, memory + BBA_MEM_SIZE, [](u8 x) { return x == 0x42; }));
  EXPECT_TRUE(std::all_of(memory + BBA_PAGE_SIZE, memory + BBA_PAGE_SIZE + 4,
                          [](u8 x) { return x == 0x42; }));
  EXPECT_EQ(WritePointer(bba), 2);
  EXPECT_TRUE(std::all_of(memory + BBA_MEM_SIZE, memory + BUFFER_SIZE,
                          [](u8 x) { return x == 0xcc; }));
}
}  // namespace ExpansionInterface
