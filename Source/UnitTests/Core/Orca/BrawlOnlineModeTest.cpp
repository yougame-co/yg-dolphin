// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// ORCA_BRAWL_ONLINE builds only: Orca as the Brawl Online core's engine, and BO mode's FRAME_END
// hook, without a game.

#include <chrono>
#include <cstdlib>
#include <optional>
#include <string>

#include <gtest/gtest.h>

#include "BrawlOnline/Config/OnlineSettings.h"
#include "BrawlOnline/Engine.h"
#include "Common/CommonTypes.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/Version.h"
#include "Core/ConfigManager.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HLE/HLE.h"
#include "Core/HW/CPU.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/SystemTimers.h"
#include "Core/HW/VideoInterface.h"
#include "Core/Orca/BrawlOnline/BoMode.h"
#include "Core/Orca/BrawlOnline/OrcaEngine.h"
#include "Core/Orca/Profile.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/Rollback.h"
#include "Core/System.h"
#include "UICommon/UICommon.h"

namespace
{
void SetEnv(const char* name, const char* value)
{
#ifdef _WIN32
  _putenv_s(name, value);
#else
  if (*value)
    setenv(name, value, 1);
  else
    unsetenv(name);
#endif
}

// The core's server settings back to her defaults (brawlonline.net's).
void DefaultHosts()
{
  Config::SetCurrent(Config::ONLINE_MM_HOST, Config::ONLINE_MM_HOST.GetDefaultValue());
  Config::SetCurrent(Config::ONLINE_MM_HOST6, Config::ONLINE_MM_HOST6.GetDefaultValue());
  Config::SetCurrent(Config::ONLINE_ACCOUNTS_URL, Config::ONLINE_ACCOUNTS_URL.GetDefaultValue());
  Config::SetCurrent(Config::ONLINE_USE_DEV_SERVER,
                     Config::ONLINE_USE_DEV_SERVER.GetDefaultValue());
  Config::SetCurrent(Config::ONLINE_IPV6, Config::ONLINE_IPV6.GetDefaultValue());
}

// A server on this machine for matchmaking and accounts.
void LocalHosts()
{
  Config::SetCurrent(Config::ONLINE_MM_HOST, std::string("127.0.0.1"));
  Config::SetCurrent(Config::ONLINE_ACCOUNTS_URL, std::string("http://127.0.0.1:8080"));
}

int s_resets = 0;
void CountReset()
{
  ++s_resets;
}

class OrcaBrawlOnlineEngine : public testing::Test
{
protected:
  static void SetUpTestSuite()
  {
    s_user_dir = File::CreateTempDir();
    UICommon::SetUserDirectory(s_user_dir);
    Config::Init();
    SConfig::Init();
    Core::DeclareAsCPUThread();
    Core::System::GetInstance().GetCoreTiming().Init();
    Orca::BoMode::RegisterEngine();
  }

  static void TearDownTestSuite()
  {
    Core::System::GetInstance().GetCoreTiming().Shutdown();
    Core::UndeclareAsCPUThread();
    SConfig::Shutdown();
    Config::Shutdown();
    File::DeleteDirRecursively(s_user_dir);
  }

  static BrawlOnline::Engine& Engine() { return BrawlOnline::GetEngine(); }

  static inline std::string s_user_dir;
};
}  // namespace

// The servers learn the engine as "orca", with Orca's build.
TEST_F(OrcaBrawlOnlineEngine, Identity)
{
  const BrawlOnline::EngineIdentity identity = BrawlOnline::ThisEngine();
  EXPECT_EQ(identity.name, "orca");
  EXPECT_EQ(identity.version, Common::GetScmDescStr());
  EXPECT_EQ(Engine().Identity().name, "orca");
}

// The game bridge's mailbox is kept as a physical range, and cleared by a size of 0.
TEST_F(OrcaBrawlOnlineEngine, MailboxRegion)
{
  Engine().SetMailboxRegion(0, 0);
  EXPECT_FALSE(Engine().MailboxRegion().has_value());
  Engine().SetMailboxRegion(0x80123400, 0x180);
  const auto region = Engine().MailboxRegion();
  ASSERT_TRUE(region.has_value());
  EXPECT_EQ(region->phys_start, 0x00123400u);
  EXPECT_EQ(region->phys_end, 0x00123580u);
  Engine().SetMailboxRegion(0x90001000, 0x20);
  ASSERT_TRUE(Engine().MailboxRegion().has_value());
  EXPECT_EQ(Engine().MailboxRegion()->phys_start, 0x10001000u);
  Engine().SetMailboxRegion(0, 0);
  EXPECT_FALSE(Engine().MailboxRegion().has_value());
}

// The emulated time is Orca's own.
TEST_F(OrcaBrawlOnlineEngine, TimeIsOrcas)
{
  auto& system = Core::System::GetInstance();
  EXPECT_EQ(Engine().GetTicks(), system.GetCoreTiming().GetTicks());
  EXPECT_EQ(Engine().GetTicksPerSecond(), system.GetSystemTimers().GetTicksPerSecond());
  EXPECT_EQ(Engine().GetTicksPerField(), system.GetVideoInterface().GetTicksPerField());
  EXPECT_EQ(Engine().GetFakeTimeBase(), system.GetSystemTimers().GetFakeTimeBase());
  EXPECT_EQ(Engine().CpuRunning(), system.GetCPU().GetState() == CPU::State::Running);
  EXPECT_FALSE(Engine().CpuRunning());
}

// A re-run is Orca's rollback's re-run.
TEST_F(OrcaBrawlOnlineEngine, ResimulatingIsOrcas)
{
  Rollback::SetResimulating(true);
  EXPECT_TRUE(Engine().IsRollbackResimulating());
  Rollback::SetResimulating(false);
  EXPECT_FALSE(Engine().IsRollbackResimulating());
}

// The throttle calls are Orca's throttle's.
TEST_F(OrcaBrawlOnlineEngine, ThrottleIsOrcas)
{
  auto& timing = Core::System::GetInstance().GetCoreTiming();
  timing.SetThrottleReference({12345, Clock::now() - std::chrono::hours(1)});
  const auto before = Clock::now();
  Engine().ResetThrottleToNow();
  const auto [cycle, time] = timing.GetThrottleReference();
  EXPECT_EQ(cycle, static_cast<s64>(timing.GetTicks()));
  EXPECT_GE(time, before);

  const auto start = Clock::now();
  Engine().SleepUntil(start + std::chrono::milliseconds(20));
  EXPECT_GE(Clock::now() - start, std::chrono::milliseconds(15));
  // Already past: no wait.
  const auto late = Clock::now();
  Engine().SleepUntil(late - std::chrono::seconds(1));
  EXPECT_LT(Clock::now() - late, std::chrono::seconds(1));
}

// What only the core's gameplay session uses is inert.
TEST_F(OrcaBrawlOnlineEngine, SessionOnlyCallsAreInert)
{
  EXPECT_FALSE(Engine().LoadFrame(1));
  EXPECT_EQ(Engine().RingCount(), 0);
  EXPECT_EQ(Engine().SlotsBackForTag(7), 0);
  EXPECT_EQ(Engine().Gpr(24), 0u);
  EXPECT_FALSE(Engine().ScheduledHostTime().has_value());
  EXPECT_EQ(Engine().TakeMaxBehindSchedule(), BrawlOnline::Engine::DT::zero());
  EXPECT_TRUE(Engine().SnapshotStats().empty());
  EXPECT_TRUE(Engine().PartialGranuleSkips().empty());

  auto& ppc = Core::System::GetInstance().GetPPCState();
  const u32 npc = ppc.npc;
  const u32 r25 = ppc.gpr[25];
  const u32 r3 = ppc.gpr[3];
  Engine().ContinueFrame();
  Engine().SkipFrame();
  Engine().BackToLoopTop();
  Engine().CallFromLoopTop(0x80001234, {1, 2, 3});
  EXPECT_EQ(ppc.npc, npc);
  EXPECT_EQ(ppc.gpr[25], r25);
  EXPECT_EQ(ppc.gpr[3], r3);

  // Orca's own re-run flag is not the core's to set.
  Rollback::SetResimulating(false);
  Engine().SetRollbackResimulating(true);
  EXPECT_FALSE(Rollback::IsResimulating());
}

// BO mode is ORCA_BO_MODE=1 and nothing else, off by default.
TEST(OrcaBrawlOnlineMode, SwitchIsOffByDefault)
{
  const char* had = std::getenv("ORCA_BO_MODE");
  const std::string old = had ? had : "";
  SetEnv("ORCA_BO_MODE", "");
  Orca::BoMode::SetEnabledForTests(std::nullopt);
  EXPECT_FALSE(Orca::BoMode::Enabled());
  SetEnv("ORCA_BO_MODE", "0");
  Orca::BoMode::SetEnabledForTests(std::nullopt);
  EXPECT_FALSE(Orca::BoMode::Enabled());
  SetEnv("ORCA_BO_MODE", "1");
  Orca::BoMode::SetEnabledForTests(std::nullopt);
  EXPECT_TRUE(Orca::BoMode::Enabled());
  // Read once: a later change of the environment is not seen.
  SetEnv("ORCA_BO_MODE", "");
  EXPECT_TRUE(Orca::BoMode::Enabled());
  Orca::BoMode::SetEnabledForTests(false);
  EXPECT_FALSE(Orca::BoMode::Enabled());
  Orca::BoMode::SetEnabledForTests(true);
  EXPECT_TRUE(Orca::BoMode::Enabled());

  SetEnv("ORCA_BO_MODE", old.c_str());
  Orca::BoMode::SetEnabledForTests(std::nullopt);
}

// Off, the hardware's start and the video fields leave the core alone.
TEST(OrcaBrawlOnlineMode, OffLeavesTheCoreAlone)
{
  Orca::BoMode::SetEnabledForTests(false);
  Orca::BoMode::RegisterEngine();
  BrawlOnline::GetEngine().SetMailboxRegion(0x80123400, 0x180);
  // GameBridge::Reset would clear the mailbox (and start the core's online connection).
  Orca::BoMode::OnHardwareInit();
  Orca::BoMode::OnNewField();
  EXPECT_TRUE(BrawlOnline::GetEngine().MailboxRegion().has_value());
  BrawlOnline::GetEngine().SetMailboxRegion(0, 0);
  Orca::BoMode::SetEnabledForTests(std::nullopt);
}

namespace
{
// BO mode with the core's server settings as a test sets them; GameBridge::Reset counts instead of
// running. The rule for the core's own servers, whatever the build (the YouGame network's gate:
// BrawlOnlineYouGameTest.cpp).
class OrcaBrawlOnlineHosts : public OrcaBrawlOnlineEngine
{
protected:
  void SetUp() override
  {
    s_resets = 0;
    DefaultHosts();
    Orca::BoMode::SetResetCallForTests(CountReset);
    Orca::BoMode::SetYouGameNetForTests(false);
    Orca::BoMode::SetEnabledForTests(true);
  }

  void TearDown() override
  {
    DefaultHosts();
    Orca::BoMode::SetEnabledForTests(false);
    Orca::BoMode::OnHardwareInit();
    Orca::BoMode::SetResetCallForTests(nullptr);
    Orca::BoMode::SetYouGameNetForTests(std::nullopt);
    Orca::BoMode::SetEnabledForTests(std::nullopt);
  }
};
}  // namespace

// brawlonline.net and every name under it, however written; nothing else.
TEST(OrcaBrawlOnlineMode, HerHostNames)
{
  using Orca::BoMode::IsBrawlOnlineHost;
  EXPECT_TRUE(IsBrawlOnlineHost("brawlonline.net"));
  EXPECT_TRUE(IsBrawlOnlineHost("mm.brawlonline.net"));
  EXPECT_TRUE(IsBrawlOnlineHost("mm6.brawlonline.net"));
  EXPECT_TRUE(IsBrawlOnlineHost("MM.BrawlOnline.NET."));
  EXPECT_TRUE(IsBrawlOnlineHost("https://brawlonline.net"));
  EXPECT_TRUE(IsBrawlOnlineHost("https://brawlonline.net/"));
  EXPECT_TRUE(IsBrawlOnlineHost("https://staging.brawlonline.net:8443/user/1"));
  EXPECT_TRUE(IsBrawlOnlineHost("mm.brawlonline.net:43113"));
  EXPECT_FALSE(IsBrawlOnlineHost(""));
  EXPECT_FALSE(IsBrawlOnlineHost("127.0.0.1"));
  EXPECT_FALSE(IsBrawlOnlineHost("http://127.0.0.1:8080"));
  EXPECT_FALSE(IsBrawlOnlineHost("::1"));
  EXPECT_FALSE(IsBrawlOnlineHost("http://[::1]:8080"));
  EXPECT_FALSE(IsBrawlOnlineHost("notbrawlonline.net"));
  EXPECT_FALSE(IsBrawlOnlineHost("brawlonline.net.example.com"));
  EXPECT_FALSE(IsBrawlOnlineHost("localhost"));
}

// Her default settings: BO mode's boot stays offline. No GameBridge::Reset, so no connection.
TEST_F(OrcaBrawlOnlineHosts, DefaultsStayOffline)
{
  EXPECT_FALSE(Orca::BoMode::OnlineHostsAllowed());
  Orca::BoMode::OnHardwareInit();
  EXPECT_EQ(s_resets, 0);
  EXPECT_FALSE(Orca::BoMode::Online());
}

// A server set away from hers: the boot goes online.
TEST_F(OrcaBrawlOnlineHosts, ALocalServerGoesOnline)
{
  LocalHosts();
  EXPECT_TRUE(Orca::BoMode::OnlineHostsAllowed());
  Orca::BoMode::OnHardwareInit();
  EXPECT_EQ(s_resets, 1);
  EXPECT_TRUE(Orca::BoMode::Online());

  // The dev override is a server on this machine too.
  DefaultHosts();
  Config::SetCurrent(Config::ONLINE_USE_DEV_SERVER, true);
  EXPECT_TRUE(Orca::BoMode::OnlineHostsAllowed());
}

// Any one of the three still hers keeps the boot offline.
TEST_F(OrcaBrawlOnlineHosts, AnyOfHerHostsStaysOffline)
{
  LocalHosts();
  Config::SetCurrent(Config::ONLINE_ACCOUNTS_URL, Config::ONLINE_ACCOUNTS_URL.GetDefaultValue());
  EXPECT_FALSE(Orca::BoMode::OnlineHostsAllowed());

  LocalHosts();
  Config::SetCurrent(Config::ONLINE_MM_HOST6, std::string("mm6.brawlonline.net"));
  EXPECT_FALSE(Orca::BoMode::OnlineHostsAllowed());

  LocalHosts();
  Config::SetCurrent(Config::ONLINE_MM_HOST6, Config::ONLINE_MM_HOST6.GetDefaultValue());
  Config::SetCurrent(Config::ONLINE_MM_HOST, std::string("staging.brawlonline.net"));
  EXPECT_FALSE(Orca::BoMode::OnlineHostsAllowed());

  Config::SetCurrent(Config::ONLINE_MM_HOST, std::string(""));
  EXPECT_FALSE(Orca::BoMode::OnlineHostsAllowed());

  Orca::BoMode::OnHardwareInit();
  EXPECT_EQ(s_resets, 0);
  EXPECT_FALSE(Orca::BoMode::Online());
}

// An online boot, then one with her defaults: offline again.
TEST_F(OrcaBrawlOnlineHosts, EachBootDecides)
{
  LocalHosts();
  Orca::BoMode::OnHardwareInit();
  EXPECT_TRUE(Orca::BoMode::Online());
  DefaultHosts();
  Orca::BoMode::OnHardwareInit();
  EXPECT_FALSE(Orca::BoMode::Online());
  EXPECT_EQ(s_resets, 1);
}

namespace
{
int s_session_calls = 0;
int s_bridge_calls = 0;
// What a rollback's load does to the store's register, in the session's call.
std::optional<u32> s_session_puts_r0;

void CountSession(const Core::CPUThreadGuard& guard)
{
  ++s_session_calls;
  if (s_session_puts_r0)
    guard.GetSystem().GetPPCState().gpr[0] = *s_session_puts_r0;
}

void CountBridge(const Core::CPUThreadGuard&)
{
  ++s_bridge_calls;
}

constexpr u32 ADDI_R3_R3_1 = 0x38630001;
constexpr u32 FRAME_COUNTER_BASE = 0x80400000;  // r23: gfApplication, as the store sees it
constexpr u32 FRAME_COUNTER = FRAME_COUNTER_BASE + 0x100;

// A guest with MEM1 at 0x80000000 (the BAT a boot sets), an interpreter, and no game. The FRAME_END
// hook's two routes count instead of running Orca's frame boundary or the game bridge.
class OrcaBrawlOnlineFrameEnd : public testing::Test
{
protected:
  static void SetUpTestSuite()
  {
    const char* session = std::getenv("ORCA_SESSION");
    s_old_session = session ? session : "";
    s_user_dir = File::CreateTempDir();
    UICommon::SetUserDirectory(s_user_dir);
    Config::Init();
    SConfig::Init();
    Core::DeclareAsCPUThread();
    auto& system = Core::System::GetInstance();
    system.GetMemory().Init();
    system.GetPowerPC().Init(PowerPC::CPUCore::Interpreter);
    system.GetCoreTiming().Init();
    auto& ppc = system.GetPPCState();
    ppc.spr[SPR_DBAT0U] = 0x80001fff;
    ppc.spr[SPR_DBAT0L] = 0x00000002;
    system.GetMMU().DBATUpdated();
    ppc.msr.DR = 1;
    system.GetPowerPC().MSRUpdated();
  }

  static void TearDownTestSuite()
  {
    auto& system = Core::System::GetInstance();
    HLE::Clear();
    auto& ppc = system.GetPPCState();
    ppc.spr[SPR_DBAT0U] = 0;
    ppc.spr[SPR_DBAT0L] = 0;
    ppc.msr.DR = 0;
    system.GetPowerPC().MSRUpdated();
    system.GetMMU().DBATUpdated();
    system.GetCoreTiming().Shutdown();
    system.GetPowerPC().Shutdown();
    system.GetMemory().Shutdown();
    Core::UndeclareAsCPUThread();
    SConfig::Shutdown();
    Config::Shutdown();
    File::DeleteDirRecursively(s_user_dir);
  }

  void SetUp() override
  {
    s_session_calls = 0;
    s_bridge_calls = 0;
    s_session_puts_r0.reset();
    Orca::BoMode::SetFrameEndCallsForTests(CountSession, CountBridge);
    // The rule for the core's own servers, whatever the build (an ORCA_BO_YOUGAME build refuses
    // every host).
    Orca::BoMode::SetYouGameNetForTests(false);
    Orca::BoMode::SetEnabledForTests(true);
    // An online boot (a server on this machine), GameBridge::Reset counted.
    s_resets = 0;
    Orca::BoMode::SetResetCallForTests(CountReset);
    LocalHosts();
    Orca::BoMode::OnHardwareInit();
    SetSession(false);
    Write(Orca::BoMode::FRAME_END, Orca::BoMode::FRAME_END_WORD);
    Write(FRAME_COUNTER, 0);
    auto& ppc = Ppc();
    ppc.pc = Orca::BoMode::FRAME_END;
    ppc.npc = Orca::BoMode::FRAME_END;
    ppc.gpr[0] = 41;
    ppc.gpr[3] = 7;
    ppc.gpr[23] = FRAME_COUNTER_BASE;
  }

  void TearDown() override
  {
    Orca::BoMode::SetFrameEndCallsForTests(nullptr, nullptr);
    DefaultHosts();
    Orca::BoMode::SetEnabledForTests(false);
    Orca::BoMode::OnHardwareInit();
    Orca::BoMode::SetResetCallForTests(nullptr);
    Orca::BoMode::SetYouGameNetForTests(std::nullopt);
    Orca::BoMode::SetEnabledForTests(std::nullopt);
    SetSession(false);
    SetEnv("ORCA_SESSION", s_old_session.c_str());
    HLE::Clear();
  }

  // An Orca rollback session (ORCA_SESSION=1) under a profile whose frame boundary is `hook`, or
  // none.
  static void SetSession(bool on, u32 hook = Orca::BoMode::FRAME_END)
  {
    SetEnv("ORCA_SESSION", on ? "1" : "");
    if (!on)
    {
      Orca::SetActiveProfile(std::nullopt);
      return;
    }
    Orca::Profile profile;
    profile.game_id = "RSBE01";
    profile.frame_hook = hook;
    profile.frame_hook_word = Orca::BoMode::FRAME_END_WORD;
    Orca::SetActiveProfile(profile);
  }

  static PowerPC::PowerPCState& Ppc() { return Core::System::GetInstance().GetPPCState(); }
  static void Write(u32 address, u32 value)
  {
    const Core::CPUThreadGuard guard(Core::System::GetInstance());
    PowerPC::MMU::HostWrite<u32>(guard, value, address);
  }
  static u32 Read(u32 address)
  {
    const Core::CPUThreadGuard guard(Core::System::GetInstance());
    return PowerPC::MMU::HostRead<u32>(guard, address);
  }
  static void RunFrameEnd()
  {
    const Core::CPUThreadGuard guard(Core::System::GetInstance());
    Orca::BoMode::FrameEnd(guard);
  }

  static inline std::string s_user_dir;
  static inline std::string s_old_session;
};
}  // namespace

TEST_F(OrcaBrawlOnlineFrameEnd, Routes)
{
  using Orca::BoMode::FrameEndRoute;
  using Orca::BoMode::Route;
  EXPECT_EQ(Route(true, Orca::BoMode::FRAME_END_WORD), FrameEndRoute::OrcaSession);
  EXPECT_EQ(Route(true, ADDI_R3_R3_1), FrameEndRoute::OrcaSession);
  EXPECT_EQ(Route(false, Orca::BoMode::FRAME_END_WORD), FrameEndRoute::Bridge);
  EXPECT_EQ(Route(false, ADDI_R3_R3_1), FrameEndRoute::None);
  EXPECT_EQ(Route(false, 0), FrameEndRoute::None);
}

// A session counts only as ORCA_SESSION=1 under a profile whose boundary is FRAME_END.
TEST_F(OrcaBrawlOnlineFrameEnd, WhatCountsAsASession)
{
  EXPECT_FALSE(Orca::BoMode::OrcaSessionAtFrameEnd());
  SetSession(true);
  EXPECT_TRUE(Orca::BoMode::OrcaSessionAtFrameEnd());
  SetSession(true, 0x80001234);
  EXPECT_FALSE(Orca::BoMode::OrcaSessionAtFrameEnd());
  SetSession(true);
  SetEnv("ORCA_SESSION", "");
  EXPECT_FALSE(Orca::BoMode::OrcaSessionAtFrameEnd());
}

// No session: the game bridge, then Brawl's store, then on to the loop's end.
TEST_F(OrcaBrawlOnlineFrameEnd, OutsideASessionTheBridgeRuns)
{
  RunFrameEnd();
  EXPECT_EQ(s_bridge_calls, 1);
  EXPECT_EQ(s_session_calls, 0);
  EXPECT_EQ(Read(FRAME_COUNTER), 41u);
  EXPECT_EQ(Ppc().npc, Orca::BoMode::FRAME_END_NEXT);
}

// An offline boot (her default servers): no game bridge, whose searches would connect; Brawl's
// store still runs.
TEST_F(OrcaBrawlOnlineFrameEnd, OfflineTheBridgeNeverRuns)
{
  DefaultHosts();
  Orca::BoMode::OnHardwareInit();
  ASSERT_FALSE(Orca::BoMode::Online());
  RunFrameEnd();
  EXPECT_EQ(s_bridge_calls, 0);
  EXPECT_EQ(s_session_calls, 0);
  EXPECT_EQ(Read(FRAME_COUNTER), 41u);
  EXPECT_EQ(Ppc().npc, Orca::BoMode::FRAME_END_NEXT);
}

// A session: Orca's frame boundary instead of the bridge, then the same store and on.
TEST_F(OrcaBrawlOnlineFrameEnd, InASessionTheFrameBoundaryRuns)
{
  SetSession(true);
  RunFrameEnd();
  EXPECT_EQ(s_session_calls, 1);
  EXPECT_EQ(s_bridge_calls, 0);
  EXPECT_EQ(Read(FRAME_COUNTER), 41u);
  EXPECT_EQ(Ppc().npc, Orca::BoMode::FRAME_END_NEXT);
}

// The store runs after the frame boundary, on the registers a rollback's load put back.
TEST_F(OrcaBrawlOnlineFrameEnd, TheStoreRunsOnTheStateAfterTheBoundary)
{
  SetSession(true);
  s_session_puts_r0 = 99;
  RunFrameEnd();
  EXPECT_EQ(s_session_calls, 1);
  EXPECT_EQ(Read(FRAME_COUNTER), 99u);
  EXPECT_EQ(Ppc().npc, Orca::BoMode::FRAME_END_NEXT);
}

// A session under a profile whose boundary is elsewhere is not one here: the bridge runs.
TEST_F(OrcaBrawlOnlineFrameEnd, AProfileBoundaryElsewhereIsNotASessionHere)
{
  SetSession(true, 0x80001234);
  RunFrameEnd();
  EXPECT_EQ(s_session_calls, 0);
  EXPECT_EQ(s_bridge_calls, 1);
}

// Another word at FRAME_END (a launcher before its game is in RAM): no bridge, and that
// instruction runs instead of Brawl's store.
TEST_F(OrcaBrawlOnlineFrameEnd, AnotherInstructionRunsAsItIs)
{
  Write(Orca::BoMode::FRAME_END, ADDI_R3_R3_1);
  RunFrameEnd();
  EXPECT_EQ(s_session_calls, 0);
  EXPECT_EQ(s_bridge_calls, 0);
  EXPECT_EQ(Ppc().gpr[3], 8u);
  EXPECT_EQ(Read(FRAME_COUNTER), 0u);
  EXPECT_EQ(Ppc().npc, Orca::BoMode::FRAME_END + 4);

  // In a session the frame boundary still runs first (it ignores a frame that is not the game's).
  SetSession(true);
  RunFrameEnd();
  EXPECT_EQ(s_session_calls, 1);
  EXPECT_EQ(Ppc().gpr[3], 9u);
}

// BO mode on: the FRAME_END hook goes in, a Replace hook that settles the time first, and the
// profile's own hook does not. Off: the profile's hook, as before.
TEST_F(OrcaBrawlOnlineFrameEnd, OneHookAtFrameEnd)
{
  auto& system = Core::System::GetInstance();
  SetSession(true);

  Orca::BoMode::SetEnabledForTests(false);
  HLE::Clear();
  HLE::PatchFixedFunctions(system);
  u32 hook = HLE::GetHookByAddress(Orca::BoMode::FRAME_END);
  ASSERT_NE(hook, 0u);
  EXPECT_STREQ(HLE::GetHookNameByIndex(hook), "OrcaFrameBoundary");
  EXPECT_EQ(HLE::GetHookTypeByIndex(hook), HLE::HookType::Start);

  Orca::BoMode::SetEnabledForTests(true);
  HLE::Clear();
  HLE::PatchFixedFunctions(system);
  hook = HLE::GetHookByAddress(Orca::BoMode::FRAME_END);
  ASSERT_NE(hook, 0u);
  EXPECT_STREQ(HLE::GetHookNameByIndex(hook), Orca::BoMode::FRAME_END_HOOK);
  EXPECT_EQ(HLE::GetHookTypeByIndex(hook), HLE::HookType::Replace);
  EXPECT_TRUE(HLE::NeedsExactTime(hook));
  EXPECT_EQ(HLE::UnPatch(system, "OrcaFrameBoundary"), 0u);

  // No session: the same one hook (the bridge's route).
  SetSession(false);
  HLE::Clear();
  HLE::PatchFixedFunctions(system);
  hook = HLE::GetHookByAddress(Orca::BoMode::FRAME_END);
  ASSERT_NE(hook, 0u);
  EXPECT_STREQ(HLE::GetHookNameByIndex(hook), Orca::BoMode::FRAME_END_HOOK);
}

// BO mode with a profile whose boundary is not FRAME_END: neither hook (the log says why).
TEST_F(OrcaBrawlOnlineFrameEnd, NoHookForAProfileBoundaryElsewhere)
{
  auto& system = Core::System::GetInstance();
  SetSession(true, 0x80001234);
  EXPECT_FALSE(Orca::BoMode::HookFrameEnd());
  HLE::Clear();
  HLE::PatchFixedFunctions(system);
  EXPECT_EQ(HLE::GetHookByAddress(Orca::BoMode::FRAME_END), 0u);
  EXPECT_EQ(HLE::GetHookByAddress(0x80001234), 0u);
}
