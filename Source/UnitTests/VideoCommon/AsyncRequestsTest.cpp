// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "Common/ChunkFile.h"
#include "Common/CommonTypes.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Core/Config/MainSettings.h"
#include "Core/ConfigManager.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"
#include "UICommon/UICommon.h"
#include "VideoCommon/AsyncRequests.h"
#include "VideoCommon/Fifo.h"

namespace
{
std::vector<u8> SaveTiming(Core::System& system)
{
  std::vector<u8> buffer(1 << 16);
  u8* ptr = buffer.data();
  PointerWrap p(&ptr, buffer.size(), PointerWrap::Mode::Write);
  system.GetCoreTiming().DoState(p);
  buffer.resize(ptr - buffer.data());
  return buffer;
}

// Dual core with the deterministic GPU thread, as Orca's dual-core sessions run it. No video thread
// is started: requests only queue.
class DeterministicDualCore
{
public:
  explicit DeterministicDualCore(Core::System& system)
      : m_system(system), m_profile_path(File::CreateTempDir())
  {
    if (m_profile_path.empty())
      return;
    Core::DeclareAsCPUThread();
    UICommon::SetUserDirectory(m_profile_path);
    Config::Init();
    SConfig::Init();
    Config::SetCurrent(Config::MAIN_CPU_THREAD, true);
    Config::SetCurrent(Config::MAIN_GPU_DETERMINISM_MODE, std::string("fake-completion"));
    system.Initialize();
    system.GetPowerPC().Init(PowerPC::CPUCore::Interpreter);
    system.GetCoreTiming().Init();
    auto& fifo = system.GetFifo();
    fifo.Init();
    fifo.Prepare();
    fifo.UpdateWantDeterminism(true);
    AsyncRequests::GetInstance()->SetPassthrough(false);
  }

  ~DeterministicDualCore()
  {
    if (m_profile_path.empty())
      return;
    AsyncRequests::GetInstance()->DropEvents();
    AsyncRequests::GetInstance()->SetPassthrough(true);
    Config::SetCurrent(Config::MAIN_CPU_THREAD, false);
    Config::SetCurrent(Config::MAIN_GPU_DETERMINISM_MODE, std::string("auto"));
    m_system.Initialize();
    auto& fifo = m_system.GetFifo();
    fifo.UpdateWantDeterminism(false);
    // Init prepared the video thread's loop, which never ran: stop it so Shutdown sees it idle.
    fifo.ExitGpuLoop();
    fifo.RunGpuLoop();
    fifo.Shutdown();
    m_system.GetCoreTiming().Shutdown();
    m_system.GetPowerPC().Shutdown();
    SConfig::Shutdown();
    Config::Shutdown();
    Core::UndeclareAsCPUThread();
    File::DeleteDirRecursively(m_profile_path);
  }

  bool Ready() const { return !m_profile_path.empty(); }

private:
  Core::System& m_system;
  std::string m_profile_path;
};
}  // namespace

// A request pushed from a host timer (the overlay redrawing while a session stalls) must not
// change emulated timing: only the peer whose host pushed it would have the extra GPU-sync event.
TEST(AsyncRequests, HostRequestLeavesTimingAloneInDeterministicDualCore)
{
  auto& system = Core::System::GetInstance();
  DeterministicDualCore guard(system);
  ASSERT_TRUE(guard.Ready());
  ASSERT_TRUE(system.IsDualCoreMode());
  ASSERT_TRUE(system.GetFifo().UseDeterministicGPUThread());

  const std::vector<u8> before = SaveTiming(system);
  AsyncRequests::GetInstance()->PushEvent([] {});
  AsyncRequests::GetInstance()->PushEvent([] {});
  EXPECT_EQ(before, SaveTiming(system));

  // The CPU thread's own FIFO writes still start the GPU-sync event, so the check above can see
  // a scheduled event.
  system.GetFifo().RunGpu();
  EXPECT_NE(before, SaveTiming(system));
}
