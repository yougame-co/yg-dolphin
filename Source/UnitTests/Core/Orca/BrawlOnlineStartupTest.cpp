// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// ORCA_BRAWL_ONLINE builds only: BO mode's start (Core/Orca/BrawlOnline/BoMode.h): Orca's session,
// profile and pack switches off, and the core's session backend as configured, which Orca leaves
// empty, so a match is kept.

#include <array>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>

#include <gtest/gtest.h>

#include "BrawlOnline/Config/OnlineSettings.h"
#include "BrawlOnline/Online/OnlineSession.h"
#include "Common/CommonPaths.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Core/ConfigManager.h"
#include "Core/Orca/BrawlOnline/BoMode.h"
#include "Core/Orca/Profile.h"
#include "UICommon/UICommon.h"

namespace
{
constexpr std::array<const char*, 3> ORCA_SWITCHES = {"ORCA_SESSION", "ORCA_PROFILE",
                                                      "ORCA_MOD_DIR"};

void SetEnv(const char* name, const std::string& value)
{
#ifdef _WIN32
  _putenv_s(name, value.c_str());
#else
  if (!value.empty())
    setenv(name, value.c_str(), 1);
  else
    unsetenv(name);
#endif
}

// A backend that only says it is there.
class TestBackend final : public Online::SessionBackend
{
public:
  const char* Name() const override { return "bo-startup-test"; }
  std::optional<std::string> Start(const Online::Match&, Online::P2PLink,
                                   const picojson::object&) override
  {
    return std::nullopt;
  }
  void Stop() override {}
  Online::SessionStatus Status() const override { return {}; }
};

class OrcaBrawlOnlineStartup : public testing::Test
{
protected:
  static void SetUpTestSuite()
  {
    s_user_dir = File::CreateTempDir();
    UICommon::SetUserDirectory(s_user_dir);
    Config::Init();
    SConfig::Init();
  }

  static void TearDownTestSuite()
  {
    SConfig::Shutdown();
    Config::Shutdown();
    File::DeleteDirRecursively(s_user_dir);
  }

  void SetUp() override
  {
    for (size_t i = 0; i < ORCA_SWITCHES.size(); ++i)
      m_saved[i] = Orca::GetEnv(ORCA_SWITCHES[i]);
    Online::Session::SetBackend(nullptr);
  }

  void TearDown() override
  {
    for (size_t i = 0; i < ORCA_SWITCHES.size(); ++i)
      SetEnv(ORCA_SWITCHES[i], m_saved[i]);
    Online::Session::SetBackend(nullptr);
    Config::SetCurrent(Config::ONLINE_SESSION_BACKEND,
                       Config::ONLINE_SESSION_BACKEND.GetDefaultValue());
    Orca::BoMode::SetShutdownCallForTests(nullptr);
    Orca::BoMode::SetEnabledForTests(std::nullopt);
  }

  static void CountShutdown() { ++s_shutdowns; }

  static void SetOrcaSwitches()
  {
    SetEnv("ORCA_SESSION", "1");
    SetEnv("ORCA_PROFILE", "PPLUS32");
    SetEnv("ORCA_MOD_DIR", s_user_dir);
  }

  std::array<std::string, 3> m_saved;
  static inline std::string s_user_dir;
  static inline int s_shutdowns = 0;
};
}  // namespace

// BO mode off: Orca's session, launcher profile and pack folder stay as the environment set them,
// and Orca looks for its pack as before.
TEST_F(OrcaBrawlOnlineStartup, OffLeavesOrcaAsItIs)
{
  Orca::BoMode::SetEnabledForTests(false);
  SetOrcaSwitches();
  Orca::BoMode::TurnOffOrcaSession();
  EXPECT_TRUE(Orca::SessionActive());
  EXPECT_EQ(Orca::LauncherProfileName(), "PPLUS32");
  EXPECT_EQ(Orca::GetEnv("ORCA_MOD_DIR"), s_user_dir);
  EXPECT_TRUE(Orca::BoMode::ResolvesOrcaBundle());
}

// On: no Orca session (so no profile, in-game menus or game patches), no launcher profile, no pack
// folder, and no pack looked for next to the boot file.
TEST_F(OrcaBrawlOnlineStartup, OnTurnsOffOrcasSession)
{
  Orca::BoMode::SetEnabledForTests(true);
  SetOrcaSwitches();
  Orca::BoMode::TurnOffOrcaSession();
  EXPECT_FALSE(Orca::SessionActive());
  EXPECT_EQ(Orca::LauncherProfileName(), "");
  EXPECT_EQ(Orca::GetEnv("ORCA_MOD_DIR"), "");
  EXPECT_FALSE(Orca::BoMode::ResolvesOrcaBundle());
  // Nothing set: still nothing, and no error.
  Orca::BoMode::TurnOffOrcaSession();
  EXPECT_FALSE(Orca::SessionActive());
}

// On, with the core's default backend ("gameplay"), which Orca does not register: no backend, so
// the core keeps a match (its link open, the games in the core's menus).
TEST_F(OrcaBrawlOnlineStartup, NoGameplayBackendKeepsTheMatch)
{
  EXPECT_EQ(Config::Get(Config::ONLINE_SESSION_BACKEND), "gameplay");
  for (const std::string& name : Online::Session::FactoryNames())
    EXPECT_NE(name, "gameplay");
  Orca::BoMode::SetEnabledForTests(true);
  Orca::BoMode::SelectSessionBackend();
  EXPECT_FALSE(Online::Session::HasBackend());
}

// The backend comes from [Online] SessionBackend (SelectConfigured): a registered one is used. Off,
// none is selected.
TEST_F(OrcaBrawlOnlineStartup, TheConfiguredBackendIsSelected)
{
  Online::Session::RegisterFactory("bo-startup-test",
                                   [] { return std::make_unique<TestBackend>(); });
  Config::SetCurrent(Config::ONLINE_SESSION_BACKEND, std::string("bo-startup-test"));

  Orca::BoMode::SetEnabledForTests(false);
  Orca::BoMode::SelectSessionBackend();
  EXPECT_FALSE(Online::Session::HasBackend());

  Orca::BoMode::SetEnabledForTests(true);
  Orca::BoMode::SelectSessionBackend();
  EXPECT_TRUE(Online::Session::HasBackend());
}

// The core's user folder is Orca's User/Online, where the launcher writes user.json.
TEST_F(OrcaBrawlOnlineStartup, UserFolderIsUserOnline)
{
  const std::string online = File::GetUserPath(D_ONLINE_IDX);
  EXPECT_EQ(online, File::GetUserPath(D_USER_IDX) + "Online" DIR_SEP);
}

// Off, the exit stops none of the core's threads: Orca never started them.
TEST_F(OrcaBrawlOnlineStartup, OffShutsNothingDown)
{
  s_shutdowns = 0;
  Orca::BoMode::SetShutdownCallForTests(CountShutdown);
  Orca::BoMode::SetEnabledForTests(false);
  Orca::BoMode::Shutdown();
  EXPECT_EQ(s_shutdowns, 0);
}

// On, the exit stops the core's online threads (Online::Client::Shutdown) before the process ends,
// and a second call (another exit path) only asks again.
TEST_F(OrcaBrawlOnlineStartup, OnStopsTheCoresOnlineThreadsOnEachCall)
{
  s_shutdowns = 0;
  Orca::BoMode::SetShutdownCallForTests(CountShutdown);
  Orca::BoMode::SetEnabledForTests(true);
  Orca::BoMode::Shutdown();
  EXPECT_EQ(s_shutdowns, 1);
  Orca::BoMode::Shutdown();
  EXPECT_EQ(s_shutdowns, 2);
}
