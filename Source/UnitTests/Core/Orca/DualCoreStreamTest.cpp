// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "AudioCommon/NullSoundStream.h"
#include "Common/ChunkFile.h"
#include "Common/CommonTypes.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Core/Config/MainSettings.h"
#include "Core/ConfigManager.h"
#include "Core/Core.h"
#include "Core/HW/HW.h"
#include "Core/HW/Memmap.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/VideoWait.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/Rollback.h"
#include "Core/System.h"
#include "UICommon/UICommon.h"
#include "VideoBackends/Null/VideoBackend.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/CPMemory.h"
#include "VideoCommon/CommandProcessor.h"
#include "VideoCommon/Fifo.h"
#include "VideoCommon/OpcodeDecoding.h"
#include "VideoCommon/VideoConfig.h"
#include "VideoCommon/VideoEvents.h"
#include "VideoCommon/VideoState.h"

namespace
{
constexpr u32 FIFO_BASE = 0x00100000;
constexpr u32 FIFO_END = FIFO_BASE + 0x1000 - 32;

// Dual core with the deterministic GPU thread on real GC hardware state and null graphics, with
// the video thread running on its own thread as in a session.
class OrcaDualCoreStream : public testing::Test
{
protected:
  void SetUp() override
  {
    m_dir = File::CreateTempDir();
    ASSERT_FALSE(m_dir.empty());
    UICommon::SetUserDirectory(m_dir);
    Config::Init();
    SConfig::Init();
    // A session's settings: no memory cards or other EXI devices, so no region folder is needed.
    Orca::Profile profile;
    profile.game_id = "GALE01";
    Config::AddLayer(Orca::GenerateConfigLoader(profile));
    Config::SetCurrent(Config::MAIN_CPU_CORE, PowerPC::CPUCore::Interpreter);
    Config::SetCurrent(Config::MAIN_CPU_THREAD, true);
    Config::SetCurrent(Config::MAIN_GPU_DETERMINISM_MODE, std::string("fake-completion"));
    Core::DeclareAsCPUThread();
    m_system.Initialize();
    ASSERT_TRUE(m_system.IsDualCoreMode());
    m_wii = m_system.IsWii();
    m_system.SetIsWii(false);
    m_system.SetSoundStream(std::make_unique<NullSound>());
    HW::Init(m_system, Orca::SessionSram());
    m_hw = true;
    g_video_backend = &m_backend;
    m_backend.InitBackendInfo({});
    g_Config.Refresh();
    ASSERT_TRUE(m_backend.Initialize({}));
    m_video = true;
    auto& fifo = m_system.GetFifo();
    fifo.Prepare();
    fifo.UpdateWantDeterminism(true);
    ASSERT_TRUE(fifo.UseDeterministicGPUThread());
    fifo.EmulatorState(true);
    m_gpu = std::thread([this] { m_system.GetFifo().RunGpuLoop(); });

    auto& cp = m_system.GetCommandProcessor().GetFifo();
    cp.CPBase.store(FIFO_BASE);
    cp.CPEnd.store(FIFO_END);
    cp.CPReadPointer.store(FIFO_BASE);
    cp.CPWritePointer.store(FIFO_BASE);
    cp.CPReadWriteDistance.store(0);
    cp.bFF_GPReadEnable.store(1);
  }

  void TearDown() override
  {
    if (m_gpu.joinable())
    {
      m_system.GetFifo().ExitGpuLoop();
      m_gpu.join();
    }
    m_system.GetFifo().UpdateWantDeterminism(false);
    if (m_video)
      m_backend.Shutdown();
    g_video_backend = nullptr;
    if (m_hw)
      HW::Shutdown(m_system);
    m_system.SetSoundStream(nullptr);
    m_system.SetIsWii(m_wii);
    Core::UndeclareAsCPUThread();
    Config::SetCurrent(Config::MAIN_CPU_THREAD, false);
    Config::SetCurrent(Config::MAIN_GPU_DETERMINISM_MODE, std::string("auto"));
    m_system.Initialize();
    SConfig::Shutdown();
    Config::Shutdown();
    File::DeleteDirRecursively(m_dir);
  }

  static constexpr u8 LOAD_BP = static_cast<u8>(OpcodeDecoder::Opcode::GX_LOAD_BP_REG);

  // Writes one 32-byte FIFO chunk that sets BP TEV KSEL 0 to `value` (after a full BP mask), as
  // the game would through the gather pipe, and lets the CPU thread preprocess it.
  void SendKsel(u32 value)
  {
    std::array<u8, 32> chunk{};  // the rest is GX NOPs
    const std::array<u8, 10> commands{LOAD_BP,
                                      static_cast<u8>(BPMEM_BP_MASK),
                                      0xff,
                                      0xff,
                                      0xff,
                                      LOAD_BP,
                                      static_cast<u8>(BPMEM_TEV_KSEL),
                                      static_cast<u8>(value >> 16),
                                      static_cast<u8>(value >> 8),
                                      static_cast<u8>(value)};
    std::copy(commands.begin(), commands.end(), chunk.begin());
    SendChunk(chunk);
  }

  // Writes one 32-byte FIFO chunk and lets the CPU thread preprocess it.
  void SendChunk(const std::array<u8, 32>& chunk)
  {
    auto& cp = m_system.GetCommandProcessor().GetFifo();
    const u32 at = cp.CPWritePointer.load();
    m_system.GetMemory().CopyToEmu(at, chunk.data(), chunk.size());
    cp.CPWritePointer.store(at + 32);
    cp.CPReadWriteDistance.fetch_add(32);
    // A CP register read preprocesses what the game has written.
    m_system.GetFifo().SyncGPUForRegisterAccess();
    ASSERT_EQ(cp.CPReadWriteDistance.load(), 0u);
  }

  // Copies an 8x8 block of the EFB as an RGBA8 texture to `dest` in guest RAM, through the FIFO
  // as the game does, and waits until the video thread has run the copy.
  void SendEfbCopy(u32 dest)
  {
    auto bp = [](u8 reg, u32 value) {
      return std::array<u8, 5>{LOAD_BP, reg, static_cast<u8>(value >> 16),
                               static_cast<u8>(value >> 8), static_cast<u8>(value)};
    };
    const std::array<std::array<u8, 5>, 5> commands{
        bp(BPMEM_EFB_TL, 0),
        bp(BPMEM_EFB_WH, 7 | (7 << 10)),
        bp(BPMEM_EFB_ADDR, dest >> 5),
        bp(BPMEM_EFB_STRIDE, EFB_COPY_BYTES_PER_ROW >> 5),
        // RGBA8 (target format 12), copied to a texture, not to the XFB.
        bp(BPMEM_TRIGGER_EFB_COPY, 12 << 3),
    };
    std::array<u8, 32> chunk{};
    for (std::size_t i = 0; i < commands.size(); ++i)
      std::copy(commands[i].begin(), commands[i].end(), chunk.begin() + i * 5);
    SendChunk(chunk);
    m_system.GetFifo().SyncGPU(Fifo::SyncGPUReason::Other);
  }

  // Copies an 8x8 block of the EFB to the XFB, which shows it with Immediate XFB.
  void SendXfbCopy(u32 dest)
  {
    auto bp = [](u8 reg, u32 value) {
      return std::array<u8, 5>{LOAD_BP, reg, static_cast<u8>(value >> 16),
                               static_cast<u8>(value >> 8), static_cast<u8>(value)};
    };
    const std::array<std::array<u8, 5>, 6> commands{
        bp(BPMEM_EFB_TL, 0),
        bp(BPMEM_EFB_WH, 7 | (7 << 10)),
        bp(BPMEM_EFB_ADDR, dest >> 5),
        bp(BPMEM_EFB_STRIDE, 1),
        bp(BPMEM_COPYYSCALE, 256),
        bp(BPMEM_TRIGGER_EFB_COPY, 1 << 14),
    };
    std::array<u8, 32> chunk{};
    for (std::size_t i = 0; i < commands.size(); ++i)
      std::copy(commands[i].begin(), commands[i].end(), chunk.begin() + i * 5);
    SendChunk(chunk);
  }

  std::vector<u8> ReadRam(u32 at, std::size_t size)
  {
    std::vector<u8> bytes(size);
    m_system.GetMemory().CopyFromEmu(bytes.data(), at, size);
    return bytes;
  }

  // An 8x8 RGBA8 copy: two rows of two 64-byte 4x4 blocks.
  static constexpr u32 EFB_COPY_BYTES_PER_ROW = 128;
  static constexpr u32 EFB_COPY_SIZE = 256;

  // A rollback ring snapshot of `slot`, as SnapshotRing saves and loads it.
  std::vector<u8> SaveStreamSnapshot(const void* slot)
  {
    VideoCommon_SetStreamSnapshotSlot(slot);
    u8* ptr = nullptr;
    PointerWrap measure(&ptr, 0, PointerWrap::Mode::Measure);
    VideoCommon_DoState(measure);
    std::vector<u8> state(reinterpret_cast<std::size_t>(ptr));
    ptr = state.data();
    PointerWrap p(&ptr, state.size(), PointerWrap::Mode::Write);
    VideoCommon_DoState(p);
    VideoCommon_SetStreamSnapshotSlot(nullptr);
    EXPECT_TRUE(p.IsWriteMode());
    return state;
  }

  void LoadStreamSnapshot(const void* slot, std::vector<u8>& state)
  {
    VideoCommon_SetStreamSnapshotSlot(slot);
    u8* ptr = state.data();
    PointerWrap p(&ptr, state.size(), PointerWrap::Mode::Read);
    VideoCommon_DoState(p);
    VideoCommon_SetStreamSnapshotSlot(nullptr);
    EXPECT_TRUE(p.IsReadMode());
  }

  Core::System& m_system = Core::System::GetInstance();
  Null::VideoBackend m_backend;
  std::thread m_gpu;
  std::string m_dir;
  bool m_wii = false, m_hw = false, m_video = false;
};
}  // namespace

// An action queued between two commands runs on the video thread after the first one and before
// the second, whenever the video thread gets to them.
TEST_F(OrcaDualCoreStream, ActionRunsBetweenTheCommandsAroundIt)
{
  auto& fifo = m_system.GetFifo();
  std::atomic<u32> seen = 0;
  SendKsel(0x123);
  fifo.QueueAtStreamPosition([&seen] { seen = bpmem.tevksel.ksel[0].hex; });
  SendKsel(0x456);
  fifo.SyncGPU(Fifo::SyncGPUReason::Other);
  EXPECT_EQ(seen.load(), 0x123u);
  EXPECT_EQ(bpmem.tevksel.ksel[0].hex, 0x456u);
}

// Stop inside a batch, with another present at the same position and more commands behind it.
// Pausing while we fill the FIFO makes the entire batch visible to the first decoder pass.
TEST_F(OrcaDualCoreStream, ExitDiscardsRemainingPresentsAndCommands)
{
  auto& fifo = m_system.GetFifo();
  fifo.SetDualCoreNGForTest(true);
  fifo.EmulatorState(false);
  fifo.SyncGPU(Fifo::SyncGPUReason::Other);
  std::atomic<bool> stopped = false;
  std::atomic<bool> presented = false;
  SendKsel(0x123);
  fifo.QueueAtStreamPosition([&] {
    fifo.ExitGpuLoop();
    stopped = true;
  });
  fifo.QueueSwap([&] { presented = true; });
  SendKsel(0x456);
  fifo.EmulatorState(true);
  fifo.SyncGPU(Fifo::SyncGPUReason::Other);
  EXPECT_TRUE(stopped);
  EXPECT_FALSE(presented);
  EXPECT_EQ(bpmem.tevksel.ksel[0].hex, 0x123u);
  fifo.SetDualCoreNGForTest(false);
}

// The video buffer moves down when the CPU thread compacts it. Here emulation is paused, so the
// video thread has not reached the action yet: the action moves with the buffer and still runs
// once, before the commands queued after it.
TEST_F(OrcaDualCoreStream, ActionKeepsItsPlaceWhenTheBufferMoves)
{
  auto& fifo = m_system.GetFifo();
  std::atomic<u32> seen = 0;
  std::atomic<int> runs = 0;
  SendKsel(0x111);
  fifo.SyncGPU(Fifo::SyncGPUReason::Other);
  fifo.EmulatorState(false);
  SendKsel(0x222);
  fifo.QueueAtStreamPosition([&] {
    seen = bpmem.tevksel.ksel[0].hex;
    ++runs;
  });
  fifo.SyncGPU(Fifo::SyncGPUReason::Other);  // compacts with the action still queued
  EXPECT_EQ(runs.load(), 0);
  SendKsel(0x333);
  fifo.EmulatorState(true);
  fifo.SyncGPU(Fifo::SyncGPUReason::Other);
  EXPECT_EQ(runs.load(), 1);
  EXPECT_EQ(bpmem.tevksel.ksel[0].hex, 0x333u);
  // It ran before the commands queued after it. (The compaction drops what a paused video thread
  // has not decoded, as it always has, so 0x222 never reaches it.)
  EXPECT_EQ(seen.load(), 0x111u);
}

// A rollback ring snapshot in next-gen dual core: the save leaves the video thread alone and it
// captures its side when it gets there; the load drops what came after and the video thread is back
// at the saved point, including a command the snapshot cut in half.
TEST_F(OrcaDualCoreStream, StreamSnapshotRestoresTheVideoThreadAtItsPosition)
{
  auto& fifo = m_system.GetFifo();
  fifo.SetDualCoreNGForTest(true);
  ASSERT_TRUE(fifo.DualCoreNG());
  const int slot = 0;

  SendKsel(0x111);
  // The first half of a KSEL load: the preprocessor stops in front of it.
  std::array<u8, 32> first{};
  first[29] = LOAD_BP;
  first[30] = static_cast<u8>(BPMEM_TEV_KSEL);
  first[31] = 0x00;
  SendChunk(first);
  std::vector<u8> state = SaveStreamSnapshot(&slot);

  // The timeline the load abandons ends the command one way...
  std::array<u8, 32> abandoned{};
  abandoned[0] = 0x02;
  abandoned[1] = 0x22;
  SendChunk(abandoned);
  fifo.SyncGPU(Fifo::SyncGPUReason::Other);
  EXPECT_EQ(bpmem.tevksel.ksel[0].hex, 0x000222u);

  LoadStreamSnapshot(&slot, state);
  fifo.SyncGPU(Fifo::SyncGPUReason::Other);
  EXPECT_EQ(bpmem.tevksel.ksel[0].hex, 0x111u);

  // ...and the loaded one another.
  std::array<u8, 32> second{};
  second[0] = 0x04;
  second[1] = 0x44;
  SendChunk(second);
  fifo.SyncGPU(Fifo::SyncGPUReason::Other);
  EXPECT_EQ(bpmem.tevksel.ksel[0].hex, 0x000444u);
  fifo.SetDualCoreNGForTest(false);
}

// Every match has a rollback ring of its own. The video thread's captures go when the ring ends, and
// another ring's stay.
TEST_F(OrcaDualCoreStream, AnEndedRingLeavesNoVideoCaptures)
{
  auto& fifo = m_system.GetFifo();
  fifo.SetDualCoreNGForTest(true);
  ASSERT_TRUE(fifo.DualCoreNG());
  // An earlier test may have left a capture under this address.
  const int live = 0;
  const void* const live_slot = &live;
  VideoCommon_ForgetStreamSnapshots({&live_slot, 1});
  fifo.SyncGPU(Fifo::SyncGPUReason::Other);
  const std::size_t before = VideoCommon_StreamCaptureCount();

  SendKsel(0x111);
  std::vector<u8> state = SaveStreamSnapshot(&live);

  // Kept until the end, so no ring gets an earlier one's addresses.
  std::vector<std::unique_ptr<Rollback::SnapshotRing>> matches;
  for (int match = 0; match < 3; ++match)
  {
    auto& ring = *matches.emplace_back(std::make_unique<Rollback::SnapshotRing>(2));
    for (const s64 frame : {0, 1})
      ASSERT_NE(ring.Save(m_system, frame), Rollback::SnapshotRing::SaveResult::Failed);
    fifo.SyncGPU(Fifo::SyncGPUReason::Other);
    EXPECT_EQ(VideoCommon_StreamCaptureCount(), before + 3);
    ring.Reset(m_system);
    fifo.SyncGPU(Fifo::SyncGPUReason::Other);
    EXPECT_EQ(VideoCommon_StreamCaptureCount(), before + 1) << "after match " << match;
  }

  // A new save at the same address before the video thread ran the removal: the new one stays.
  VideoCommon_ForgetStreamSnapshots({&live_slot, 1});
  state = SaveStreamSnapshot(&live);
  fifo.SyncGPU(Fifo::SyncGPUReason::Other);
  EXPECT_EQ(VideoCommon_StreamCaptureCount(), before + 1);

  SendKsel(0x222);
  LoadStreamSnapshot(&live, state);
  fifo.SyncGPU(Fifo::SyncGPUReason::Other);
  EXPECT_EQ(bpmem.tevksel.ksel[0].hex, 0x111u);

  VideoCommon_ForgetStreamSnapshots({&live_slot, 1});
  fifo.SyncGPU(Fifo::SyncGPUReason::Other);
  EXPECT_EQ(VideoCommon_StreamCaptureCount(), before);
  fifo.SetDualCoreNGForTest(false);
}

// A present queued between two commands runs after the first; waiting for it returns once the
// video thread has run it, while later commands may still be pending.
TEST_F(OrcaDualCoreStream, PresentRunsInStreamOrderAndCanBeWaitedFor)
{
  auto& fifo = m_system.GetFifo();
  std::atomic<u32> seen = 0;
  SendKsel(0x123);
  const u64 swap = fifo.QueueSwap([&seen] { seen = bpmem.tevksel.ksel[0].hex; });
  SendKsel(0x456);
  fifo.WaitForSwap(swap);
  EXPECT_EQ(seen.load(), 0x123u);
  EXPECT_GE(fifo.SwapsPresented(), swap);
  fifo.SyncGPU(Fifo::SyncGPUReason::Other);
  EXPECT_EQ(bpmem.tevksel.ksel[0].hex, 0x456u);
}

// In next-gen dual core a PE token is a sync point: once the CPU thread has waited for it, the
// video thread has run every command up to the token.
TEST_F(OrcaDualCoreStream, WaitForSyncPointsCoversTheCommandsBeforeAToken)
{
  auto& fifo = m_system.GetFifo();
  fifo.SetDualCoreNGForTest(true);
  std::array<u8, 32> chunk{};
  const std::array<u8, 15> commands{LOAD_BP, static_cast<u8>(BPMEM_BP_MASK), 0xff, 0xff, 0xff,
                                    LOAD_BP, static_cast<u8>(BPMEM_TEV_KSEL), 0x00, 0x07, 0x89,
                                    LOAD_BP, static_cast<u8>(BPMEM_PE_TOKEN_ID), 0x00, 0x00, 0x42};
  std::copy(commands.begin(), commands.end(), chunk.begin());
  fifo.EmulatorState(false);  // the video thread holds still until the wait
  SendChunk(chunk);
  fifo.EmulatorState(true);
  fifo.WaitForSyncPoints();
  EXPECT_EQ(bpmem.tevksel.ksel[0].hex, 0x000789u);
  fifo.SetDualCoreNGForTest(false);
}

TEST(OrcaGpuIdle, MacDefaultsToSpinningAndKeepsTheShortPresentTimeout)
{
  const auto policy = Orca::ParseGpuIdlePolicy("");
#ifdef __APPLE__
  EXPECT_FALSE(policy.sleep_on_catch_up);
#else
  EXPECT_TRUE(policy.sleep_on_catch_up);
#endif
  EXPECT_TRUE(policy.short_timeout);
  EXPECT_TRUE(Orca::ParseGpuIdlePolicy("1").sleep_on_catch_up);
  EXPECT_TRUE(Orca::ParseGpuIdlePolicy("1").short_timeout);
  EXPECT_FALSE(Orca::ParseGpuIdlePolicy("0").sleep_on_catch_up);
  EXPECT_FALSE(Orca::ParseGpuIdlePolicy("0").short_timeout);
}

TEST(OrcaReadWait, DefaultsToOff)
{
  using Orca::ParseReadWaitMode;
  using Orca::ReadWaitMode;
  EXPECT_EQ(ParseReadWaitMode(""), ReadWaitMode::Off);
  EXPECT_EQ(ParseReadWaitMode("unknown"), ReadWaitMode::Off);
  EXPECT_EQ(ParseReadWaitMode("0"), ReadWaitMode::Off);
}

TEST(OrcaReadWait, ExplicitModesEnableWaits)
{
  using Orca::ParseReadWaitMode;
  using Orca::ReadWaitMode;
  EXPECT_EQ(ParseReadWaitMode("1"), ReadWaitMode::On);
  EXPECT_EQ(ParseReadWaitMode("on"), ReadWaitMode::On);
  EXPECT_EQ(ParseReadWaitMode("narrow"), ReadWaitMode::Narrow);
}

TEST_F(OrcaDualCoreStream, NarrowTracksTheLastTokenWithReadsEvenWhenEventsCoalesce)
{
  auto& fifo = m_system.GetFifo();
  fifo.SetDualCoreNGForTest(true, Orca::ReadWaitMode::Narrow);
  const u64 start = fifo.ReadWaitTargetForTest();
  fifo.EmulatorState(false);
  SendKsel(0x111);
  // The preload follows the token in the same gather chunk. It belongs to the next token.
  SendChunk({LOAD_BP, BPMEM_PE_TOKEN_ID, 0, 0, 1, LOAD_BP, BPMEM_PRELOAD_MODE, 0, 0, 1});
  EXPECT_EQ(fifo.ReadWaitTargetForTest(), start);
  const auto before = Orca::VideoWait::Read();
  fifo.WaitForSyncPoints();
  if (Orca::VideoWait::On())
  {
    const auto elapsed = Orca::VideoWait::Read().Since(before);
    EXPECT_EQ(elapsed.skipped, 1u);
    EXPECT_EQ(elapsed.Of(Orca::VideoWait::Cause::ReadWait).waits, 0u);
  }
  SendKsel(0x222);
  SendChunk({LOAD_BP, BPMEM_PE_TOKEN_INT_ID, 0, 0, 2});
  EXPECT_EQ(fifo.ReadWaitTargetForTest(), start + 2);
  SendChunk({LOAD_BP, BPMEM_SETDRAWDONE, 0, 0, 2});
  EXPECT_EQ(fifo.ReadWaitTargetForTest(), start + 2);
  fifo.EmulatorState(true);
  fifo.WaitForSyncPoints();
  EXPECT_EQ(bpmem.tevksel.ksel[0].hex, 0x222u);
  fifo.SyncGPU(Fifo::SyncGPUReason::Other);
  fifo.SetDualCoreNGForTest(false);
}

TEST_F(OrcaDualCoreStream, NarrowDistinguishesInlineIndexedAndTexturedDraws)
{
  auto& fifo = m_system.GetFifo();
  fifo.SetDualCoreNGForTest(true, Orca::ReadWaitMode::Narrow);
  const u64 start = fifo.ReadWaitTargetForTest();
  constexpr u8 cp = static_cast<u8>(OpcodeDecoder::Opcode::GX_LOAD_CP_REG);
  constexpr u8 point = 0xb8;  // GX_DRAW_POINTS, VAT 0
  // No indirect stages, one disabled TEV texture. XY bytes are inline despite a RAM array base.
  SendKsel(0);
  SendChunk({LOAD_BP, BPMEM_GENMODE, 0, 0, 0, LOAD_BP, BPMEM_TREF, 0, 0, 0,
             cp, ARRAY_BASE, 0, 0x20, 0, 0, cp, VCD_LO, 0, 0, 2, 0, cp, VCD_HI, 0, 0, 0, 0});
  SendChunk({cp, CP_VAT_REG_A, 0, 0, 0, 0, point, 0, 1, 1, 2, LOAD_BP, BPMEM_PE_TOKEN_ID, 0, 0, 1});
  EXPECT_EQ(fifo.ReadWaitTargetForTest(), start);
  // The same position as an 8-bit index.
  SendChunk({cp, VCD_LO, 0, 0, 4, 0, point, 0, 1, 0, LOAD_BP, BPMEM_PE_TOKEN_ID, 0, 0, 2});
  EXPECT_EQ(fifo.ReadWaitTargetForTest(), start + 2);
  // Enabling a texture alone doesn't fetch it. The next direct draw can, even across a token.
  SendChunk({cp, VCD_LO, 0, 0, 2, 0, LOAD_BP, BPMEM_TREF, 0, 0, 0x40,
             LOAD_BP, BPMEM_PE_TOKEN_ID, 0, 0, 3});
  EXPECT_EQ(fifo.ReadWaitTargetForTest(), start + 2);
  SendChunk({point, 0, 1, 1, 2, LOAD_BP, BPMEM_SETDRAWDONE, 0, 0, 2});
  EXPECT_EQ(fifo.ReadWaitTargetForTest(), start + 4);
  // A masked clear can leave the texture enabled.
  SendChunk({LOAD_BP, BPMEM_BP_MASK, 0, 0, 0, LOAD_BP, BPMEM_TREF, 0, 0, 0,
             point, 0, 1, 1, 2, LOAD_BP, BPMEM_PE_TOKEN_ID, 0, 0, 5});
  EXPECT_EQ(fifo.ReadWaitTargetForTest(), start + 5);
  // Even with no regular TEV texture enabled, indirect stages can sample.
  SendChunk({LOAD_BP, BPMEM_TREF, 0, 0, 0, LOAD_BP, BPMEM_GENMODE, 1, 0, 0,
             point, 0, 1, 1, 2, LOAD_BP, BPMEM_PE_TOKEN_ID, 0, 0, 6});
  EXPECT_EQ(fifo.ReadWaitTargetForTest(), start + 6);
  fifo.WaitForSyncPoints();
  fifo.SetDualCoreNGForTest(false);
}

TEST_F(OrcaDualCoreStream, NarrowForgetsDiscardedTextureState)
{
  auto& fifo = m_system.GetFifo();
  fifo.SetDualCoreNGForTest(true, Orca::ReadWaitMode::Narrow);
  const u64 start = fifo.ReadWaitTargetForTest();
  SendChunk({LOAD_BP, BPMEM_GENMODE, 0, 0, 0, LOAD_BP, BPMEM_TREF, 0, 0, 0x40});
  fifo.SyncGPU(Fifo::SyncGPUReason::Other);
  fifo.EmulatorState(false);
  SendChunk({LOAD_BP, BPMEM_TREF, 0, 0, 0});
  fifo.SyncGPU(Fifo::SyncGPUReason::Other);  // drops the write that disabled texture 0
  fifo.EmulatorState(true);
  SendChunk({LOAD_BP, BPMEM_PE_TOKEN_ID, 0, 0, 1});
  constexpr u8 cp = static_cast<u8>(OpcodeDecoder::Opcode::GX_LOAD_CP_REG);
  SendChunk({cp, VCD_LO, 0, 0, 2, 0, cp, VCD_HI, 0, 0, 0, 0, cp, CP_VAT_REG_A, 0, 0, 0, 0,
             0xb8, 0, 1, 1, 2, LOAD_BP, BPMEM_PE_TOKEN_ID, 0, 0, 2});
  EXPECT_EQ(fifo.ReadWaitTargetForTest(), start + 2);
  fifo.WaitForSyncPoints();
  fifo.SetDualCoreNGForTest(false);
}

TEST_F(OrcaDualCoreStream, NarrowLooksInsideCopiedListsAndHonorsMaskedPreloads)
{
  auto& fifo = m_system.GetFifo();
  fifo.SetDualCoreNGForTest(true, Orca::ReadWaitMode::Narrow);
  const u64 start = fifo.ReadWaitTargetForTest();
  constexpr u8 call = static_cast<u8>(OpcodeDecoder::Opcode::GX_CMD_CALL_DL);
  constexpr u8 xf = static_cast<u8>(OpcodeDecoder::Opcode::GX_LOAD_INDX_A);
  const std::array<u8, 32> clean{xf, 0, 0, 0, 0, LOAD_BP, BPMEM_PRELOAD_MODE, 0, 0, 0};
  const std::array<u8, 32> load{LOAD_BP, BPMEM_LOADTLUT1, 0, 4, 0};
  SendKsel(0);
  m_system.GetMemory().CopyToEmu(0x200000, clean.data(), clean.size());
  m_system.GetMemory().CopyToEmu(0x200020, load.data(), load.size());
  SendChunk({call, 0, 0x20, 0, 0, 0, 0, 0, 32, LOAD_BP, BPMEM_PE_TOKEN_ID, 0, 0, 1});
  EXPECT_EQ(fifo.ReadWaitTargetForTest(), start);
  SendChunk({call, 0, 0x20, 0, 32, 0, 0, 0, 32, LOAD_BP, BPMEM_PE_TOKEN_ID, 0, 0, 2});
  EXPECT_EQ(fifo.ReadWaitTargetForTest(), start + 2);
  SendChunk({LOAD_BP, BPMEM_PRELOAD_MODE, 0, 0, 1, LOAD_BP, BPMEM_PE_TOKEN_ID, 0, 0, 3});
  SendChunk({LOAD_BP, BPMEM_BP_MASK, 0, 0, 0, LOAD_BP, BPMEM_PRELOAD_MODE, 0, 0, 0,
             LOAD_BP, BPMEM_PE_TOKEN_ID, 0, 0, 4});
  EXPECT_EQ(fifo.ReadWaitTargetForTest(), start + 4);
  fifo.WaitForSyncPoints();
  fifo.SetDualCoreNGForTest(false);
}

TEST_F(OrcaDualCoreStream, NarrowHiddenPassSkipsVerticesButStillLoadsTmemAndCleansTheCache)
{
  auto& fifo = m_system.GetFifo();
  fifo.SetDualCoreNGForTest(true, Orca::ReadWaitMode::Narrow);
  const u64 start = fifo.ReadWaitTargetForTest();
  VideoCommon_SetSkipRender(true);
  constexpr u8 cp = static_cast<u8>(OpcodeDecoder::Opcode::GX_LOAD_CP_REG);
  SendChunk({cp, VCD_LO, 0, 0, 4, 0, cp, VCD_HI, 0, 0, 0, 0, 0xb8, 0, 1, 0,
             LOAD_BP, BPMEM_PE_TOKEN_ID, 0, 0, 1});
  EXPECT_EQ(fifo.ReadWaitTargetForTest(), start);
  SendChunk({LOAD_BP, BPMEM_LOADTLUT1, 0, 4, 0, LOAD_BP, BPMEM_PE_TOKEN_ID, 0, 0, 2});
  EXPECT_EQ(fifo.ReadWaitTargetForTest(), start + 2);
  SendXfbCopy(0x200000);
  SendChunk({LOAD_BP, BPMEM_PE_TOKEN_ID, 0, 0, 3});
  EXPECT_EQ(fifo.ReadWaitTargetForTest(), start + 3);
  VideoCommon_SetSkipRender(false);
  fifo.SyncGPU(Fifo::SyncGPUReason::Other);
  fifo.SetDualCoreNGForTest(false);
}

TEST_F(OrcaDualCoreStream, NarrowCoversCopyHashesAndOffNeverWaits)
{
  auto& fifo = m_system.GetFifo();
  fifo.SetDualCoreNGForTest(true, Orca::ReadWaitMode::Narrow);
  const u64 start = fifo.ReadWaitTargetForTest();
  SendEfbCopy(0x200000);
  SendChunk({LOAD_BP, BPMEM_SETDRAWDONE, 0, 0, 2});
  EXPECT_EQ(fifo.ReadWaitTargetForTest(), start + 1);
  fifo.WaitForSyncPoints();
  fifo.SetDualCoreNGForTest(true, Orca::ReadWaitMode::Off);
  SendChunk({LOAD_BP, BPMEM_LOADTLUT1, 0, 4, 0, LOAD_BP, BPMEM_PE_TOKEN_ID, 0, 0, 1});
  EXPECT_EQ(fifo.ReadWaitTargetForTest(), start + 1);
  fifo.SyncGPU(Fifo::SyncGPUReason::Other);
  fifo.SetDualCoreNGForTest(false);
}

// In next-gen dual core the video thread never writes guest RAM: an EFB copy leaves the
// destination as the game left it. The older dual core writes it (here null graphics' blank
// pixels), which shows the copy did run.
TEST_F(OrcaDualCoreStream, EfbCopyLeavesGuestRamAloneInNextGen)
{
  auto& fifo = m_system.GetFifo();
  constexpr u32 dest = 0x00200000;
  const std::vector<u8> game(EFB_COPY_SIZE, 0xab);

  fifo.SetDualCoreNGForTest(true);
  ASSERT_TRUE(fifo.DualCoreNG());
  m_system.GetMemory().CopyToEmu(dest, game.data(), game.size());
  SendEfbCopy(dest);
  EXPECT_EQ(ReadRam(dest, EFB_COPY_SIZE), game);

  fifo.SetDualCoreNGForTest(false);
  m_system.GetMemory().CopyToEmu(dest, game.data(), game.size());
  SendEfbCopy(dest);
  EXPECT_NE(ReadRam(dest, EFB_COPY_SIZE), game);
}

// With Immediate XFB, a load still shows the frame the CPU thread finished last, with its own time,
// when the video thread has not got to it yet.
TEST_F(OrcaDualCoreStream, LoadShowsTheLastImmediateFrame)
{
  auto& fifo = m_system.GetFifo();
  fifo.SetDualCoreNGForTest(true);
  ASSERT_TRUE(fifo.DualCoreNG());
  const bool immediate = g_ActiveConfig.bImmediateXFB;
  // Both: a frame's end takes over g_Config.
  g_Config.bImmediateXFB = g_ActiveConfig.bImmediateXFB = true;

  std::atomic<int> shown = 0;
  std::atomic<u64> ticks = 0;
  const auto hook = GetVideoEvents().after_present_event.Register([&](const PresentInfo& info) {
    ticks = info.emulated_timestamp;
    ++shown;
  });

  const int slot = 0;
  std::vector<u8> state = SaveStreamSnapshot(&slot);
  // The video thread is behind when the load comes.
  fifo.QueueAtStreamPosition([] { std::this_thread::sleep_for(std::chrono::milliseconds(50)); });
  fifo.SetNextFieldTicks(1234);
  const u64 queued = fifo.SwapsQueued();
  SendXfbCopy(0x00200000);
  EXPECT_EQ(fifo.SwapsQueued(), queued + 1);
  EXPECT_EQ(shown.load(), 0);
  LoadStreamSnapshot(&slot, state);
  EXPECT_EQ(shown.load(), 1);
  EXPECT_EQ(ticks.load(), 1234u);

  // Frames re-run after the load are not shown or counted.
  VideoCommon_SetSkipRender(true);
  SendXfbCopy(0x00200000);
  fifo.SyncGPU(Fifo::SyncGPUReason::Other);
  EXPECT_EQ(fifo.SwapsQueued(), queued + 1);
  EXPECT_EQ(shown.load(), 1);
  VideoCommon_SetSkipRender(false);
  fifo.SyncGPU(Fifo::SyncGPUReason::Other);

  g_Config.bImmediateXFB = g_ActiveConfig.bImmediateXFB = immediate;
  fifo.SetDualCoreNGForTest(false);
}
