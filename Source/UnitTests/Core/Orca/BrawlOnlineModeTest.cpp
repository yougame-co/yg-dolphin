// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// ORCA_BRAWL_ONLINE builds only: Orca as the Brawl Online core's engine, and BO mode's FRAME_END
// hook, without a game.

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iterator>
#include <memory>
#include <optional>
#include <string>

#include <gtest/gtest.h>

#include "BrawlOnline/Config/OnlineSettings.h"
#include "BrawlOnline/Engine.h"
#include "BrawlOnline/Online/GameBridge.h"
#include "Common/CommonTypes.h"
#include "Common/Config/Config.h"
#include "Common/Config/Layer.h"
#include "Common/FileUtil.h"
#include "Common/Hash.h"
#include "Common/IOFile.h"
#include "Common/NandPaths.h"
#include "Common/StringUtil.h"
#include "Common/Version.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Config/GraphicsSettings.h"
#include "Core/Config/MainSettings.h"
#include "Core/ConfigManager.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HLE/HLE.h"
#include "Core/HW/CPU.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/SystemTimers.h"
#include "Core/HW/VideoInterface.h"
#include "Core/Omc/Guest.h"
#include "Core/Orca/BoProto/Mm.h"
#include "Core/Orca/BrawlOnline/BoMode.h"
#include "Core/Orca/HiddenStart.h"
#include "Core/Orca/BrawlOnline/OrcaEngine.h"
#include "Core/Orca/BrawlOnline/ProtoHooks.h"
#include "Core/Orca/CardOverlay.h"
#include "Core/Orca/Profile.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/Rollback.h"
#include "Core/Rollback/SessionPort.h"
#include "Core/System.h"
#include "UICommon/UICommon.h"
#include "VideoCommon/VideoConfig.h"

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

// The core's server settings back to their defaults (hers in a LIVE build, none otherwise).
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
  // Orca's configured version, the same string every BO path reports (c187b23633).
  EXPECT_EQ(identity.version, Orca::BoProto::Mm::EngineVersion());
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

// With no session saved, nothing loads. The loop's control is the game's own registers.
TEST_F(OrcaBrawlOnlineEngine, SessionCallsWithoutASavedFrame)
{
  EXPECT_FALSE(Engine().LoadFrame(1));
  EXPECT_EQ(Engine().RingCount(), 0);
  EXPECT_LT(Engine().SlotsBackForTag(7), 0);
  EXPECT_FALSE(Engine().ScheduledHostTime().has_value());
  EXPECT_EQ(Engine().TakeMaxBehindSchedule(), BrawlOnline::Engine::DT::zero());
  EXPECT_TRUE(Engine().PartialGranuleSkips().empty());

  auto& ppc = Core::System::GetInstance().GetPPCState();
  Engine().ContinueFrame();
  EXPECT_EQ(ppc.gpr[25], 1u);
  EXPECT_EQ(ppc.npc, BrawlOnline::LOOP_TOP + 4);
  Engine().SkipFrame();
  EXPECT_EQ(ppc.npc, BrawlOnline::LOOP_END);
  Engine().BackToLoopTop();
  EXPECT_EQ(ppc.npc, BrawlOnline::LOOP_TOP);
  Engine().CallFromLoopTop(0x80001234, {1, 2, 3});
  EXPECT_EQ(ppc.npc, 0x80001234u);
  EXPECT_EQ(ppc.gpr[3], 1u);
  EXPECT_EQ(ppc.gpr[5], 3u);

  // The session's re-runs are Orca's own.
  Rollback::SetResimulating(false);
  Engine().SetRollbackResimulating(true);
  EXPECT_TRUE(Rollback::IsResimulating());
  Engine().SetRollbackResimulating(false);
  EXPECT_FALSE(Rollback::IsResimulating());
}

// Only the exact accesses are known: the same instruction elsewhere, or the other way, is reported.
TEST(OrcaBrawlOnlineMode, KnownAccessesAreExact)
{
  EXPECT_TRUE(Orca::BoMode::KnownAccess(0x801491E8, 0x3498, true));
  EXPECT_TRUE(Orca::BoMode::KnownAccess(0x80145BB8, 0x0020, false));
  // F5: the match-load read of the null network object's byte at +0x33f6.
  EXPECT_TRUE(Orca::BoMode::KnownAccess(0x800CCEBC, 0x33F6, false));
  EXPECT_FALSE(Orca::BoMode::KnownAccess(0x800CCEBC, 0x33F6, true));
  EXPECT_FALSE(Orca::BoMode::KnownAccess(0x800CCEBC, 0x33F7, false));
  EXPECT_FALSE(Orca::BoMode::KnownAccess(0x801491E8, 0x3498, false));
  EXPECT_FALSE(Orca::BoMode::KnownAccess(0x801491E8, 0x349C, true));
  EXPECT_FALSE(Orca::BoMode::KnownAccess(0x801491EC, 0x3498, true));
}

// BO mode is ORCA_BO_MODE=1 and nothing else, off by default but in its own engine.
TEST(OrcaBrawlOnlineMode, SwitchIsOffByDefault)
{
  const char* had = std::getenv("ORCA_BO_MODE");
  const std::string old = had ? had : "";
  SetEnv("ORCA_BO_MODE", "");
  Orca::BoMode::SetEnabledForTests(std::nullopt);
  EXPECT_EQ(Orca::BoMode::Enabled(), Orca::BoMode::OwnEngine());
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

// The app starts BO mode's own engine as any Orca, so there only ORCA_BO_MODE=0 turns it off.
TEST(OrcaBrawlOnlineMode, ItsOwnEngineIsOnByDefault)
{
  EXPECT_FALSE(Orca::BoMode::EnabledFor("", false));
  EXPECT_FALSE(Orca::BoMode::EnabledFor("0", false));
  EXPECT_TRUE(Orca::BoMode::EnabledFor("1", false));
  EXPECT_TRUE(Orca::BoMode::EnabledFor("", true));
  EXPECT_TRUE(Orca::BoMode::EnabledFor("1", true));
  EXPECT_FALSE(Orca::BoMode::EnabledFor("0", true));
}

namespace
{
// A command line that names one setting.
class OneSettingLoader final : public Config::ConfigLayerLoader
{
public:
  OneSettingLoader() : ConfigLayerLoader(Config::LayerType::CommandLine) {}
  void Load(Config::Layer* layer) override { layer->Set(Config::MAIN_TIMING_VARIANCE, 20); }
  void Save(Config::Layer*) override {}
};
}  // namespace

// The own engine's settings fill in what the command line left out, and never replace what it names.
TEST_F(OrcaBrawlOnlineEngine, OwnEngineSettingsYieldToTheCommandLine)
{
  ASSERT_EQ(Config::GetLayer(Config::LayerType::CommandLine), nullptr);
  Config::AddLayer(std::make_unique<OneSettingLoader>());
  const std::string folder = s_user_dir + "/Launcher/";
  ASSERT_TRUE(File::CreateFullPath(folder));

  // No card beside the loader: no path is set.
  Orca::BoMode::ApplyEngineSettings(folder + "loader.dol");
  Config::OnConfigChanged();  // The app starts Config after these.
  EXPECT_FALSE(Config::GetLayer(Config::LayerType::CommandLine)
                   ->Exists(Config::MAIN_WII_SD_CARD_IMAGE_PATH.GetLocation()));
  EXPECT_EQ(Config::Get(Config::MAIN_TIMING_VARIANCE), 20);
  EXPECT_TRUE(Config::Get(Config::MAIN_CPU_THREAD));
  EXPECT_TRUE(Config::Get(Config::MAIN_RUSH_FRAME_PRESENTATION));
  EXPECT_FALSE(Config::Get(Config::MAIN_ALLOW_SD_WRITES));
  EXPECT_EQ(Config::Get(Config::GFX_SHADER_COMPILATION_MODE),
            ShaderCompilationMode::AsynchronousSkipRendering);

  ASSERT_TRUE(File::WriteStringToFile(folder + "sd.raw", "card"));
  Orca::BoMode::ApplyEngineSettings(folder + "loader.dol");
  Config::OnConfigChanged();  // The app starts Config after these.
  EXPECT_EQ(Config::Get(Config::MAIN_WII_SD_CARD_IMAGE_PATH), folder + "sd.raw");
#ifdef _WIN32
  // The app's loader path has Windows' own separators.
  Config::RemoveLayer(Config::LayerType::CommandLine);
  Config::AddLayer(std::make_unique<OneSettingLoader>());
  std::string native = folder + "loader.dol";
  std::replace(native.begin(), native.end(), '/', '\\');
  Orca::BoMode::ApplyEngineSettings(native);
  Config::OnConfigChanged();
  EXPECT_EQ(Config::Get(Config::MAIN_WII_SD_CARD_IMAGE_PATH),
            WithUnifiedPathSeparators(folder) + "sd.raw");
#endif

  Config::RemoveLayer(Config::LayerType::CommandLine);
}

// The overlay: its sectors over any read, only on the card it was made from (or makes).
TEST(OrcaBrawlOnlineMode, CardOverlay)
{
  const std::string dir = File::CreateTempDir();
  const auto le32 = [](u32 v) {
    return std::string{char(v & 0xff), char(v >> 8 & 0xff), char(v >> 16 & 0xff), char(v >> 24)};
  };
  const std::string base(4 * 512, 'a');
  const std::string patch(512, 'B');
  const std::string sector(512, 'a');
  std::string file = "ORCACARD" + le32(1) + le32(2) + le32(u32(base.size())) + le32(0);
  for (const u32 number : {1u, 3u})
    file += le32(number) + le32(Common::ComputeCRC32(sector)) + patch;
  ASSERT_TRUE(File::WriteStringToFile(dir + "/o.bin", file));
  ASSERT_TRUE(File::WriteStringToFile(dir + "/base", base));
  std::string other = base;
  other[512 * 3] = 'x';
  ASSERT_TRUE(File::WriteStringToFile(dir + "/other", other));

  Orca::CardOverlay overlay;
  ASSERT_TRUE(overlay.Load(dir + "/o.bin"));
  EXPECT_EQ(overlay.SectorCount(), 2u);
  {
    File::IOFile card(dir + "/base", "rb");
    EXPECT_TRUE(overlay.Fits(card));
    File::IOFile wrong(dir + "/other", "rb");
    EXPECT_FALSE(overlay.Fits(wrong));
  }
  // A read from inside sector 0 to inside sector 1, then the whole card.
  std::string part = base.substr(500, 100);
  overlay.Apply(500, {reinterpret_cast<u8*>(part.data()), part.size()});
  EXPECT_EQ(part, std::string(12, 'a') + std::string(88, 'B'));
  std::string all = base;
  overlay.Apply(0, {reinterpret_cast<u8*>(all.data()), all.size()});
  EXPECT_EQ(all, sector + patch + sector + patch);

  file.pop_back();
  ASSERT_TRUE(File::WriteStringToFile(dir + "/o.bin", file));
  EXPECT_FALSE(overlay.Load(dir + "/o.bin"));
  EXPECT_TRUE(overlay.Empty());
  File::DeleteDirRecursively(dir);
}

// BO mode prepares a match's shaders as a session does, though it is never a session.
TEST(OrcaBrawlOnlineMode, PreparesMatchShaders)
{
  if (Orca::SessionActive())
    GTEST_SKIP() << "this environment is an Orca session";
  Orca::BoMode::SetEnabledForTests(false);
  EXPECT_FALSE(Orca::PreparesMatchShaders());
  Orca::BoMode::SetEnabledForTests(true);
  EXPECT_TRUE(Orca::PreparesMatchShaders());
  EXPECT_FALSE(Orca::SessionActive());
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
    Orca::BoProto::Hooks::SetSelectedForTests(false);
  }

  void TearDown() override
  {
    DefaultHosts();
    Orca::BoMode::SetEnabledForTests(false);
    Orca::BoMode::OnHardwareInit();
    Orca::BoMode::SetResetCallForTests(nullptr);
    Orca::BoMode::SetYouGameNetForTests(std::nullopt);
    Orca::BoMode::SetEnabledForTests(std::nullopt);
    Orca::BoProto::Hooks::SetSelectedForTests(std::nullopt);
  }
};
}  // namespace

// brawlonline.net and every name under it, however written; nothing else.
#ifdef ORCA_BO_LIVE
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
#endif

// Who may use her servers, for every flavour (the same rule compiled into each of them).
TEST(OrcaBrawlOnlineMode, WhoMayUseHerServers)
{
  using Orca::BoMode::MayUseHerServers;
  for (const bool file : {false, true})
  {
    // An agent or test seat: never without a stand-in, in any flavour, file or not.
    EXPECT_FALSE(MayUseHerServers(true, file, true, false));
    EXPECT_FALSE(MayUseHerServers(false, file, true, false));
    // hers-full: every player, no file.
    EXPECT_TRUE(MayUseHerServers(true, file, false, false));
    EXPECT_TRUE(MayUseHerServers(true, file, true, true));
    // hers: still only with the file.
    EXPECT_EQ(MayUseHerServers(false, file, false, false), file);
    EXPECT_EQ(MayUseHerServers(false, file, true, true), file);
  }
}

// Each mark the YouGame app puts on an agent copy makes an agent seat on its own (no label), and
// that seat refuses her hosts before anything connects.
TEST_F(OrcaBrawlOnlineHosts, AnAgentCopysMarkKeepsHerHostsOut)
{
  constexpr const char* MARKS[] = {"YOUGAME_AGENT_TEST", "YOUGAME_AGENT_COPY",
                                   "YOUGAME_TEST_LABEL"};
  std::string old[std::size(MARKS)];
  for (size_t i = 0; i < std::size(MARKS); ++i)
  {
    old[i] = Orca::GetEnv(MARKS[i]);
    SetEnv(MARKS[i], "");
  }
  const bool other_agent_mark = Orca::AgentSeat();  // scripted input or a test override in this shell
  for (const char* mark : MARKS)
  {
    SetEnv(mark, "1");
    EXPECT_TRUE(Orca::AgentSeat()) << mark;
    LocalHosts();
    EXPECT_FALSE(Orca::BoMode::AgentSeatWouldReachHers()) << mark;
    Config::SetCurrent(Config::ONLINE_MM_HOST, std::string("mm.brawlonline.net"));
    EXPECT_TRUE(Orca::BoMode::AgentSeatWouldReachHers()) << mark;
    EXPECT_FALSE(Orca::BoMode::OnlineHostsAllowed()) << mark;
    SetEnv(mark, "");
    EXPECT_EQ(Orca::AgentSeat(), other_agent_mark) << mark;
  }
  for (size_t i = 0; i < std::size(MARKS); ++i)
    SetEnv(MARKS[i], old[i].c_str());
}

// Her default settings: BO mode's boot stays offline. No GameBridge::Reset, so no connection. (A
// live hers-full build goes online with them instead, for a player: WhoMayUseHerServers.)
#if !(defined(ORCA_BO_LIVE) && defined(ORCA_BO_SERVERS_HERS_FULL))
TEST_F(OrcaBrawlOnlineHosts, DefaultsStayOffline)
{
  EXPECT_FALSE(Orca::BoMode::OnlineHostsAllowed());
  Orca::BoMode::OnHardwareInit();
  EXPECT_EQ(s_resets, 0);
  EXPECT_FALSE(Orca::BoMode::Online());
}
#endif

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

#ifndef ORCA_BO_LIVE
// The test panel keeps BO offline even with an allowed server and no panel left on screen.
TEST_F(OrcaBrawlOnlineHosts, TestSignInPanelKeepsLocalServerOffline)
{
  LocalHosts();
  const auto old_switch = Orca::GetEnv("ORCA_TEST_BO_SIGNIN_PANEL");
  const auto old_label = Orca::GetEnv("YOUGAME_TEST_LABEL");
  SetEnv("YOUGAME_TEST_LABEL", "offline-panel");
  SetEnv("ORCA_TEST_BO_SIGNIN_PANEL", "1");
  Orca::BoMode::OnHardwareInit();
  EXPECT_EQ(s_resets, 0);
  EXPECT_FALSE(Orca::BoMode::Online());
  SetEnv("ORCA_TEST_BO_SIGNIN_PANEL", old_switch.c_str());
  SetEnv("YOUGAME_TEST_LABEL", old_label.c_str());
}
#endif

// Not in a live hers-full build: there a player's boot uses her hosts.
#if !(defined(ORCA_BO_LIVE) && defined(ORCA_BO_SERVERS_HERS_FULL))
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
#endif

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
    s_wii = system.IsWii();
    system.SetIsWii(true);
    system.GetMemory().Init();
    system.GetPowerPC().Init(PowerPC::CPUCore::Interpreter);
    system.GetCoreTiming().Init();
    auto& ppc = system.GetPPCState();
    ppc.spr[SPR_DBAT0U] = 0x80001fff;
    ppc.spr[SPR_DBAT0L] = 0x00000002;
    ppc.spr[SPR_DBAT1U] = 0x900007ff;  // Wii MEM2, including the item defaults.
    ppc.spr[SPR_DBAT1L] = 0x10000002;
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
    ppc.spr[SPR_DBAT1U] = 0;
    ppc.spr[SPR_DBAT1L] = 0;
    ppc.msr.DR = 0;
    system.GetPowerPC().MSRUpdated();
    system.GetMMU().DBATUpdated();
    system.GetCoreTiming().Shutdown();
    system.GetPowerPC().Shutdown();
    system.GetMemory().Shutdown();
    system.SetIsWii(s_wii);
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
    // These cover the legacy frame end: BO's own engine would default to the bo backend.
    Orca::BoProto::Hooks::SetSelectedForTests(false);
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
    Orca::BoProto::Hooks::SetSelectedForTests(std::nullopt);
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
  static inline bool s_wii;
  static inline std::string s_old_session;
};
}  // namespace

namespace Orca::BoProto
{
namespace
{
// Real MEM1 and SI ring, with only the two network endpoints scripted.
struct SparseGuest final : IMachine
{
  static constexpr u32 SESSION = 0x80500000;
  Core::System& system = Core::System::GetInstance();
  Omc::Guest guest{system};
  Rollback::RingPort ring{system, PREDICTION_WINDOW};
  MatchFound match{3, false, 2, 0, {{0}, {2, {}, 0, {}, {}, true}, {3}}, {}, {}, 0};
  Control control{match};
  TimeSync::Clock::time_point now{};
  std::deque<Mm::Client::Packet> inbox;
  std::array<Wire::Sync, 4> peers{Wire::Sync(10), Wire::Sync(11), Wire::Sync(12), Wire::Sync(13)};
  Transport transport{control, match,
                      [this](int port, const auto& bytes) {
                        const auto packet = Wire::Decode(bytes);
                        if (packet)
                          if (const auto* game = std::get_if<Wire::Gameplay>(&*packet))
                            for (const auto& message : game->messages)
                              if (auto reply = peers[port].Receive(message, 0))
                                inbox.push_back({port, Wire::Encode(Wire::Gameplay{{*reply}})});
                        return true;
                      },
                      [this]() -> std::optional<Mm::Client::Packet> {
                        if (inbox.empty())
                          return {};
                        auto packet = std::move(inbox.front());
                        inbox.pop_front();
                        return packet;
                      }};
  Scheduler scheduler{*this, transport, {}, 2, RulesForGame(control, 0xd)};

  void Start()
  {
    guest.Set32(SESSION + ::Online::GameBridge::SESSION_GONE, 0xffffffff);
    guest.Set8(SESSION + ::Online::GameBridge::SESSION_QUIT_PORTS, 0);
    guest.Set8(SESSION + ::Online::GameBridge::SESSION_QUIT_STAYS, 0);
    transport.BeginGame(42);
    for (int i = 0; i < 10 && !transport.Synced(); ++i)
      ASSERT_TRUE(transport.Poll(now));
    ASSERT_TRUE(transport.Synced());
  }
  void Send(int port, Wire::Body body)
  {
    inbox.push_back({port, Wire::Encode(Wire::Gameplay{{{42, std::move(body)}}})});
  }
  Step Next()
  {
    now += std::chrono::milliseconds(17);
    return scheduler.Update(now);
  }
  bool Save(int) override { return true; }
  bool Load(int) override { return true; }
  Observation Observe() override
  {
    Observation obs;
    obs.local_quit = Hooks::LocalPauseQuit(guest, SESSION, control.Ports(), match.local_slot);
    return obs;
  }
  Pad Sample() override { return {}; }
  void Resimulate(bool) override {}
  bool Late() override { return false; }
  void Adjust(Pace) override {}
  void Apply(int frame, const AppliedPads& pads) override
  {
    Hooks::ApplyGuestPads(guest, ring, SESSION, control.Ports(), frame, pads);
  }
};

TEST_F(OrcaBrawlOnlineFrameEnd, SparseP3PauseQuitWaitsForConfirmedTail)
{
  namespace GB = ::Online::GameBridge;
  SparseGuest room;
  room.Start();
  const u32 quit = room.SESSION + GB::SESSION_QUIT_PORTS;
  const u32 stays = room.SESSION + GB::SESSION_QUIT_STAYS;
  room.guest.Set8(quit, 4);
  room.guest.Set8(stays, 4);
  EXPECT_FALSE(room.Observe().local_quit);
  room.guest.Set8(stays, 0);
  EXPECT_TRUE(room.Observe().local_quit);
  EXPECT_FALSE(Hooks::LocalPauseQuit(room.guest, room.SESSION, 0x5, 2));
  room.guest.Set8(quit, 8);
  EXPECT_FALSE(room.Observe().local_quit);
  for (int frame = 0; frame <= 4 + END_TAIL_FRAMES; ++frame)
  {
    for (int port : {0, 3})
      room.Send(port, Wire::Inputs{frame, {Pad{}}});
    // The guest sets the bit while executing frame four, before the next poll.
    room.guest.Set8(quit, frame == 5 ? 4 : 0);
    ASSERT_EQ(room.Next(), frame == 4 + END_TAIL_FRAMES ? Step::Ended : Step::Run);
  }
  ASSERT_TRUE(room.scheduler.Result());
  EXPECT_TRUE(room.scheduler.Result()->quit_left);
  EXPECT_LT(room.scheduler.Result()->set_frame, 0);
}

TEST_F(OrcaBrawlOnlineFrameEnd, SparseP4DropRewritesGuestAndRingOnReplay)
{
  SparseGuest room;
  room.Start();
  Pad held{};
  held[3] = 4;
  room.Send(0, Wire::Inputs{0, {held, held, held}});
  room.Send(3, Wire::Inputs{0, {held}});
  ASSERT_EQ(room.Next(), Step::Run);
  ASSERT_EQ(room.Next(), Step::Run);  // P4 predicted
  const u32 gone = room.SESSION + ::Online::GameBridge::SESSION_GONE;
  EXPECT_EQ(room.guest.U32(gone), 0u);
  EXPECT_EQ(room.ring.Pad(3).button, 4);
  room.Send(3, Wire::Disconnect{});
  ASSERT_EQ(room.Next(), Step::Resimulate);
  EXPECT_EQ(room.guest.U32(gone), 1u);  // big-endian, only P4
  EXPECT_EQ(Hooks::GonePorts(room.guest, room.SESSION, 0xd), 8);
  EXPECT_EQ(room.ring.Pad(0).button, 4);
  EXPECT_FALSE(room.ring.Pad(1).isConnected);
  EXPECT_EQ(room.ring.Pad(3).button, 0);
  room.guest.Set32(gone, 0);
  ASSERT_EQ(room.Next(), Step::Run);
  EXPECT_EQ(room.guest.U32(gone), 1u);

  // P1's longer claim restores a real frame from P4 before the new cutoff.
  room.Send(0, Wire::DisconnectClaim{2, 0, {held, held}});
  ASSERT_EQ(room.Next(), Step::Resimulate);
  EXPECT_EQ(room.guest.U32(gone), 0u);
  EXPECT_EQ(room.ring.Pad(3).button, 4);
  ASSERT_EQ(room.Next(), Step::Resimulate);
  EXPECT_EQ(room.guest.U32(gone), 1u);
  EXPECT_EQ(room.ring.Pad(3).button, 0);
}
}  // namespace
}  // namespace Orca::BoProto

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

TEST_F(OrcaBrawlOnlineFrameEnd, ExistingOrLateHostEntryCancelsFirstSave)
{
  const auto folder = Common::GetTitleDataPath(Orca::BoMode::SAVE_TITLE,
                                               Common::FromWhichRoot::Configured);
  ASSERT_TRUE(File::CreateDirs(folder));
  Orca::BoMode::ArmFirstSave();
  ASSERT_TRUE(Orca::BoMode::FirstSaveAhead());
  const auto partial = folder + "/partial.bin";
  ASSERT_TRUE(File::CreateEmptyFile(partial));
  Write(0x805A0060, 0x80410000);
  Write(0x80410004, 0x80410010);
  Write(0x80410010, 0x80410020);
  Write(0x80410020, 0x7363426F);
  Write(0x80410024, 0x6F740000);
  RunFrameEnd();
  EXPECT_FALSE(Orca::BoMode::FirstSaveAhead());
  EXPECT_FALSE(Orca::HiddenStart::Active());
  EXPECT_FALSE(Orca::BoMode::FirstSaveInput().has_value());
  Orca::BoMode::ArmFirstSave();
  EXPECT_FALSE(Orca::BoMode::FirstSaveAhead());
  EXPECT_TRUE(File::Delete(partial));
}

TEST_F(OrcaBrawlOnlineFrameEnd, BarrierEndsHiddenBootBeforeAnotherLocalFrame)
{
  Orca::BoMode::ArmFirstSave();
  ASSERT_TRUE(Orca::BoMode::FirstSaveAhead());
  Orca::HiddenStart::Begin();
  Orca::BoProto::Hooks::SetInMatchForTests();
  RunFrameEnd();
  Orca::BoProto::Hooks::Stop();
  EXPECT_FALSE(Orca::BoMode::FirstSaveAhead());
  EXPECT_FALSE(Orca::HiddenStart::Active());
  EXPECT_FALSE(Orca::BoMode::FirstSaveInput());
}

TEST_F(OrcaBrawlOnlineFrameEnd, FirstSaveOnlyOwnsTheUnpatchedBootSceneOnce)
{
  using Orca::BoMode::FirstSaveInput;
  Write(0x805A0060, 0x80410000);
  Write(0x80410004, 0x80410010);
  Write(0x80410010, 0x80410020);
  Write(0x80410020, 0x7363426F);  // scBo
  Write(0x80410024, 0x6F740000);  // ot
  Write(0x811A6430, 0x80030068);
  Write(0x811A6434, 0x83E3005C);
  Write(0x811A6438, 0x2C000000);
  Write(0x811A643C, 0x4182001C);
  Write(0x811A6440, 0x7C030378);
  Write(0x811A6444, 0x4AF193ED);
  RunFrameEnd();
  EXPECT_FALSE(FirstSaveInput().has_value());  // Existing save, never armed.
  Write(0x9017BE50, 0x02000000);  // the game's item defaults: Medium
  Write(0x9017BE54, 0);
  Write(0x9017BE58, 0xFFE7FFFF);
  Write(0x9017BE5C, 0xFFFFFFFF);
  RunFrameEnd();
  EXPECT_EQ(Read(0x9017BE50), 0x02000000u);  // an existing save keeps its items
  Orca::BoMode::ArmFirstSave();
  Write(0x811A6444, 0);
  RunFrameEnd();
  EXPECT_FALSE(FirstSaveInput().has_value());  // Module not loaded yet.
  EXPECT_TRUE(Orca::BoMode::FirstSaveAhead());
  EXPECT_TRUE(Orca::HiddenStart::Active());
  EXPECT_EQ(Read(0x9017BE50), 0u);  // off before the save is written
  EXPECT_EQ(Read(0x9017BE58), 0xFFE7FFFFu);
  Write(0x9017BE50, 0x02000000);
  RunFrameEnd();
  EXPECT_EQ(Read(0x9017BE50), 0x02000000u);  // once: a choice stays
  Write(0x811A6444, 0x4AF193ED);
  for (int frame = 1; frame <= 31; ++frame)
  {
    RunFrameEnd();
    EXPECT_EQ(FirstSaveInput(), std::optional<bool>(frame == 30));
  }
  // Between two scenes nobody's buttons count.
  Write(0x80410020, 0);
  RunFrameEnd();
  EXPECT_EQ(FirstSaveInput(), std::optional<bool>(false));
  Write(0x80410020, 0x6D754D65);  // muMe
  Write(0x80410024, 0x6E754D61);  // nuMa
  Write(0x80410028, 0x696E0000);  // in
  RunFrameEnd();
  EXPECT_FALSE(FirstSaveInput().has_value());
  EXPECT_FALSE(Orca::BoMode::FirstSaveAhead());
  EXPECT_FALSE(Orca::HiddenStart::Active());
  Write(0x80410028, 0);
  Write(0x80410024, 0x6F740000);
  Write(0x80410020, 0x7363426F);
  RunFrameEnd();
  EXPECT_FALSE(FirstSaveInput().has_value());
  Write(0x805A0060, 0);
  EXPECT_EQ(s_session_calls, 0);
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

// The Game tab's "delay" values in BO mode, as her launcher stores them in [Online] InputDelay.
TEST(OrcaBrawlOnlineMode, GameTabDelayValuesAreHerSettings)
{
  using Orca::Online::BoDelaySettingFor;
  EXPECT_EQ(BoDelaySettingFor("normal"), 0);
  EXPECT_EQ(BoDelaySettingFor("auto"), 0);
  EXPECT_EQ(BoDelaySettingFor("aggressive"), -1);
  EXPECT_EQ(BoDelaySettingFor("smooth"), -2);
  EXPECT_EQ(BoDelaySettingFor("0"), -3);
  EXPECT_EQ(BoDelaySettingFor("1"), 1);
  EXPECT_EQ(BoDelaySettingFor("9"), 9);
  EXPECT_EQ(BoDelaySettingFor("10"), std::nullopt);
  EXPECT_EQ(BoDelaySettingFor("-1"), std::nullopt);
  EXPECT_EQ(BoDelaySettingFor("fast"), std::nullopt);
}
