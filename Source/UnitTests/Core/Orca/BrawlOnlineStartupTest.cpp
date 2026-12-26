// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// ORCA_BRAWL_ONLINE builds only: BO mode's start (Core/Orca/BrawlOnline/BoMode.h): Orca's session,
// profile and pack switches off, and the core's session backend as configured, which Orca leaves
// empty, so a match is kept.

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <thread>

#include <gtest/gtest.h>

#ifdef _WIN32
#include <chrono>
#include <winsock2.h>
#include <windows.h>
#endif

#if defined(__linux__) && GTEST_HAS_DEATH_TEST
#include <csignal>
#include <sys/resource.h>
#include <unistd.h>
#endif

#include "BrawlOnline/Config/OnlineSettings.h"
#include "BrawlOnline/Online/OnlineSession.h"
#include "Common/CommonPaths.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/Hash.h"
#include "Common/NandPaths.h"
#include "Common/ScopeGuard.h"
#include "Common/StringUtil.h"
#include "Common/Swap.h"
#include "Core/Boot/Boot.h"
#include "Core/Config/MainSettings.h"
#include "Core/ConfigManager.h"
#include "Core/HW/Memmap.h"
#include "Core/IOS/FS/FileSystem.h"
#include "Core/IOS/IOS.h"
#include "Core/Omc/Hooks.h"
#include "Core/Orca/BrawlOnline/BoMode.h"
#include "Core/Orca/BrawlOnline/ProtoBackend.h"
#include "Core/Orca/BrawlOnline/ProtoHooks.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/Status.h"
#include "Core/System.h"
#include "Core/WiiRoot.h"
#include "UICommon/UICommon.h"

namespace
{
constexpr std::array<const char*, 4> ORCA_SWITCHES = {
    "ORCA_SESSION", "ORCA_PROFILE", "ORCA_MOD_DIR", "ORCA_BO_SHELL"};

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
    // The legacy path unless a test picks the bo backend (BO's own engine defaults to bo).
    Orca::BoProto::Hooks::SetSelectedForTests(false);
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
    Orca::BoProto::Hooks::SetSelectedForTests(std::nullopt);
  }

  static void CountShutdown() { ++s_shutdowns; }

  static void SetOrcaSwitches()
  {
    SetEnv("ORCA_SESSION", "1");
    SetEnv("ORCA_PROFILE", "PPLUS32");
    SetEnv("ORCA_MOD_DIR", s_user_dir);
  }

  std::array<std::string, ORCA_SWITCHES.size()> m_saved;
  static inline std::string s_user_dir;
  static inline int s_shutdowns = 0;
};
}  // namespace

TEST_F(OrcaBrawlOnlineStartup, BoKeepsOnlyTheShellByDefault)
{
  Orca::BoMode::SetEnabledForTests(true);
  SetOrcaSwitches();
  SetEnv("ORCA_BO_SHELL", "");
  Orca::BoMode::TurnOffOrcaSession();
  EXPECT_TRUE(Orca::ShellActive());
  EXPECT_EQ(Orca::GetOnlineBackend(), Orca::OnlineBackend::LegacyBo);
  EXPECT_FALSE(Omc::Hooks::Enabled());
  EXPECT_FALSE(Omc::Hooks::MenuAvailable());
  Orca::Online::SetChosenDelay(3);
  EXPECT_EQ(Config::Get(Config::ONLINE_INPUT_DELAY), 3);
  Orca::Online::SetChosenDelay(std::nullopt);
  EXPECT_EQ(Config::Get(Config::ONLINE_INPUT_DELAY), 0);
  EXPECT_FALSE(Orca::SessionActive());
  EXPECT_FALSE(Orca::BoMode::OrcaSessionAtFrameEnd());
  const auto caps = " " + Orca::Status::OfferedCaps() + " ";
  for (const char* cap : {" gfx ", " hostui ", " delay ", " pause ", " yougame "})
    EXPECT_NE(caps.find(cap), std::string::npos);
  for (const char* cap : {" join ", " host ", " direct ", " record ", " qdoubles "})
    EXPECT_EQ(caps.find(cap), std::string::npos);
  // Her delay settings in the Game tab are the bo backend's only.
  EXPECT_NE(caps.find(" boaccount "), std::string::npos);
  EXPECT_EQ(caps.find(" delayprofiles "), std::string::npos);
  SetEnv("ORCA_BO_SHELL", "0");
  EXPECT_FALSE(Orca::ShellActive());
  EXPECT_FALSE(Orca::SessionActive());
}

// ORCA_BO_BACKEND: bo or hers by name; unset, BO's own engine (BO mode left on) defaults to bo,
// and every other build stays on the legacy path.
TEST(OrcaBrawlOnlineBackend, SelectedForDefaultsToBoOnlyInBosOwnEngine)
{
  EXPECT_TRUE(Orca::BoProto::Hooks::SelectedFor("", true));
  EXPECT_FALSE(Orca::BoProto::Hooks::SelectedFor("", false));
  EXPECT_TRUE(Orca::BoProto::Hooks::SelectedFor("bo", false));
  EXPECT_TRUE(Orca::BoProto::Hooks::SelectedFor("bo", true));
  EXPECT_FALSE(Orca::BoProto::Hooks::SelectedFor("hers", true));
  EXPECT_FALSE(Orca::BoProto::Hooks::SelectedFor("hers", false));
  EXPECT_FALSE(Orca::BoProto::Hooks::SelectedFor("Bo", true));
}

// The bo backend keeps Orca's session shell (the app's pads, overlay and Game tab, embedding),
// while the profile, OMC's room and menus and Orca's own online session stay off: only the bo
// backend plays online.
TEST_F(OrcaBrawlOnlineStartup, BoBackendKeepsOrcasSessionShell)
{
  Orca::BoProto::Hooks::SetSelectedForTests(true);
  Orca::BoMode::SetEnabledForTests(true);
  SetOrcaSwitches();
  SetEnv("ORCA_BO_SHELL", "");
  Orca::BoMode::TurnOffOrcaSession();
  EXPECT_TRUE(Orca::ShellActive());
  EXPECT_FALSE(Orca::SessionActive());
  EXPECT_EQ(Orca::LauncherProfileName(), "");
  EXPECT_EQ(Orca::GetOnlineBackend(), Orca::OnlineBackend::Bo);
  EXPECT_FALSE(Omc::Hooks::Enabled());
  EXPECT_FALSE(Omc::Hooks::MenuAvailable());
  EXPECT_FALSE(Orca::BoMode::OrcaSessionAtFrameEnd());
  const auto caps = " " + Orca::Status::OfferedCaps() + " ";
  for (const char* cap : {" gfx ", " hostui ", " delay ", " pause ", " yougame "})
    EXPECT_NE(caps.find(cap), std::string::npos);
  for (const char* cap : {" join ", " host ", " direct ", " record ", " qdoubles "})
    EXPECT_EQ(caps.find(cap), std::string::npos);
  // The bo backend offers her delay settings to the Game tab, last.
  EXPECT_TRUE(caps.ends_with(" escfree boaccount delayprofiles "));
  // The Game tab's input delay is the bo backend's match delay (ProtoBackend reads it).
  Orca::Online::SetChosenDelay(4);
  EXPECT_EQ(Config::Get(Config::ONLINE_INPUT_DELAY), 4);
  Orca::Online::SetChosenDelay(std::nullopt);
  EXPECT_EQ(Config::Get(Config::ONLINE_INPUT_DELAY), 0);
  Orca::BoMode::SelectSessionBackend();
  EXPECT_TRUE(Online::Session::HasBackend());
}

// BO mode off: Orca's session, launcher profile and pack folder stay as the environment set them,
// and Orca looks for its pack as before.
TEST_F(OrcaBrawlOnlineStartup, OffLeavesOrcaAsItIs)
{
  Orca::BoMode::SetEnabledForTests(false);
  SetOrcaSwitches();
  Orca::BoMode::TurnOffOrcaSession();
  EXPECT_TRUE(Orca::SessionActive());
  EXPECT_EQ(Orca::Status::OfferedCaps().find("boaccount"), std::string::npos);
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
#ifdef ORCA_BO_SERVERS_HERS_FULL
  // hers-full registers and selects the core's own gameplay session itself.
  EXPECT_TRUE(Online::Session::HasBackend());
#else
  EXPECT_FALSE(Online::Session::HasBackend());
#endif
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

// The core's Rooms thread ends a room game 90 s after its start unless it sees a session
// (Rooms.cpp START_GUARD, saw_session). Its build copy reads Orca::BoProto::Backend::GetLobby,
// which on any thread but the CPU thread is the CPU thread's last view of the Bo session.
TEST_F(OrcaBrawlOnlineStartup, RoomsThreadSeesTheBoSession)
{
  const auto from_rooms_thread = [] {
    Gprb::Session::Lobby seen;
    std::thread rooms([&seen] { seen = Orca::BoProto::Backend::GetLobby(); });
    rooms.join();
    return seen;
  };
  Orca::BoProto::Hooks::SetSelectedForTests(true);
  Orca::BoProto::Backend::SetSeenLobbyForTests(std::nullopt);
  EXPECT_FALSE(from_rooms_thread().active);
  EXPECT_FALSE(Orca::BoProto::Backend::Active());

  Gprb::Session::Lobby lobby;
  lobby.active = true;
  lobby.connected = true;
  lobby.game = 1;
  Orca::BoProto::Backend::SetSeenLobbyForTests(lobby);
  const auto seen = from_rooms_thread();
  EXPECT_TRUE(seen.active);  // saw_session: no START_GUARD
  EXPECT_TRUE(seen.connected);
  EXPECT_FALSE(seen.in_match);  // no barrier armed
  EXPECT_TRUE(Orca::BoProto::Backend::Active());

  // The legacy path reads the core's own session and never reports a Bo one.
  Orca::BoProto::Hooks::SetSelectedForTests(false);
  EXPECT_FALSE(Orca::BoProto::Backend::Active());
  EXPECT_FALSE(from_rooms_thread().active);
  Orca::BoProto::Backend::SetSeenLobbyForTests(std::nullopt);
}

// A 1v1 room game of slots 1 and 2 with `pickers` from the game before.
static Orca::BoProto::MatchFound RoomGame(u8 pickers)
{
  Orca::BoProto::MatchFound match;
  match.mode = 3;
  match.match_id = "room";
  match.is_host = true;
  match.local_slot = match.room_host = 0;
  match.peers.resize(2);
  match.peers[0].slot = 0;
  match.peers[0].local = true;
  match.peers[1].slot = 1;
  match.room_pickers = pickers;
  return match;
}

// What the Rooms thread sees first once the match is over: it polls while the CPU thread
// finishes the game and takes the match flag down (ProtoHooks LoopTop's order).
static Gprb::Session::Lobby FirstViewAfterTheMatch(const Orca::BoProto::Outcome& outcome, int winner)
{
  namespace BoProto = Orca::BoProto;
  BoProto::Hooks::SetInMatchForTests();
  Gprb::Session::Lobby seen;
  std::atomic<bool> polling = false;
  std::thread rooms([&] {
    do
    {
      seen = BoProto::Backend::GetLobby();
      polling = true;
    } while (seen.in_match);
  });
  while (!polling)
    std::this_thread::yield();
  BoProto::Checksum final{};
  final.game_frame = outcome.guest_frame;
  BoProto::Backend::FinishGame(outcome, final, winner, 0, false, nullptr);
  BoProto::Hooks::Stop();
  rooms.join();
  return seen;
}

// The core's Rooms thread takes the next stage's pickers the first time it sees the match over
// (Rooms.cpp SuperviseGame) and sends them to the server, which goes by the last report. It must
// see this game's loser then, never the pickers this game started with.
TEST_F(OrcaBrawlOnlineStartup, RoomsThreadSeesTheGamesOutcomeAsSoonAsTheMatchIsOver)
{
  namespace BoProto = Orca::BoProto;
  BoProto::Hooks::SetSelectedForTests(true);
  int wrong = 0;
  for (int round = 0; round < 500; ++round)
  {
    const int winner = round % 2;
    const u8 loser = winner == 0 ? 2 : 1;
    const u8 before = 3 - loser;
    BoProto::Backend::SetActiveForTests(RoomGame(before));
    ASSERT_EQ(BoProto::Backend::GetLobby().stage_pickers, before);
    const auto seen = FirstViewAfterTheMatch({{1045}, 1152, 919, false, -1}, winner);
    ASSERT_TRUE(seen.active);
    wrong += seen.stage_pickers != loser || seen.last_winner != winner ||
             seen.session_wins[winner] != 1 || seen.session_wins[1 - winner] != 0;
  }
  EXPECT_EQ(wrong, 0) << "of 500 games";
  BoProto::Backend::SetActiveForTests(std::nullopt);
  BoProto::Hooks::SetSelectedForTests(std::nullopt);
}

// A game without a result (the other player left) changes the lobby too, and not the pickers.
TEST_F(OrcaBrawlOnlineStartup, RoomsThreadSeesTheLobbyOfAGameWithoutAResult)
{
  namespace BoProto = Orca::BoProto;
  BoProto::Hooks::SetSelectedForTests(true);
  BoProto::Backend::SetActiveForTests(RoomGame(1));
  EXPECT_TRUE(BoProto::Backend::GetLobby().early);
  const auto seen = FirstViewAfterTheMatch({{3000, -1, false, true}, 3107, -1, false, -1}, -1);
  EXPECT_FALSE(seen.early);  // past the first match's early seconds
  EXPECT_EQ(seen.stage_pickers, 1);
  EXPECT_EQ(seen.last_winner, 0xFF);
  BoProto::Backend::SetActiveForTests(std::nullopt);
  BoProto::Hooks::SetSelectedForTests(std::nullopt);
}

// Only a LIVE build defaults to her matchmaking and accounts hosts: any other
// build names none of hers, so an agent's card boots offline unless a stand-in is configured.
TEST_F(OrcaBrawlOnlineStartup, OnlyALiveBuildDefaultsToHerHosts)
{
#ifdef ORCA_BO_LIVE
  EXPECT_EQ(Config::ONLINE_MM_HOST.GetDefaultValue(), "mm.brawlonline.net");
  EXPECT_EQ(Config::ONLINE_ACCOUNTS_URL.GetDefaultValue(), "https://brawlonline.net");
#else
  EXPECT_EQ(Config::ONLINE_MM_HOST.GetDefaultValue(), "");
  EXPECT_EQ(Config::ONLINE_ACCOUNTS_URL.GetDefaultValue(), "");
  EXPECT_EQ(Config::ONLINE_MM_HOST6.GetDefaultValue(), "");
  // With the defaults: no host at all, and an agent seat boots offline instead of exiting 3.
  Config::SetCurrent(Config::ONLINE_MM_HOST, Config::ONLINE_MM_HOST.GetDefaultValue());
  Config::SetCurrent(Config::ONLINE_MM_HOST6, Config::ONLINE_MM_HOST6.GetDefaultValue());
  Config::SetCurrent(Config::ONLINE_ACCOUNTS_URL, Config::ONLINE_ACCOUNTS_URL.GetDefaultValue());
  Config::SetCurrent(Config::ONLINE_USE_DEV_SERVER, false);
  EXPECT_EQ(Config::GetMatchmakingHost(), "");
  EXPECT_EQ(Config::GetMatchmakingHost6(), "");
  EXPECT_EQ(Config::GetAccountsUrl(), "");
  const auto old_label = Orca::GetEnv("YOUGAME_TEST_LABEL");
  SetEnv("YOUGAME_TEST_LABEL", "AGENT TEST defaults");
  Orca::BoMode::SetEnabledForTests(true);
  EXPECT_FALSE(Orca::BoMode::AgentSeatWouldReachHers());
  SetEnv("YOUGAME_TEST_LABEL", old_label);
#endif
}

namespace
{
class OrcaBoSaveFolder : public testing::Test
{
protected:
  void SetUp() override
  {
    root = File::CreateTempDir();
    ASSERT_FALSE(root.empty());
    Orca::BoMode::SetEnabledForTests(true);
  }

  void TearDown() override
  {
    Orca::BoMode::SetEnabledForTests(std::nullopt);
    if (!root.empty())
      File::DeleteDirRecursively(root);
  }

  static std::string Record(char progress = 'A', bool marked = false)
  {
    std::string bytes(50816, '\0');
    auto* data = reinterpret_cast<u8*>(bytes.data());
    Common::WriteSwap32(data, 0x14);
    Common::WriteSwap32(data + 4, 0xc660);
    bytes[0x3000] = progress;
    if (marked)
    {
      Common::WriteSwap32(data + 8, 0xffffffff);
      Common::WriteSwap32(data + 12, 0x3ff);
#ifndef ORCA_BO_LIVE
      Common::WriteSwap32(data + 8 + 0x18, 0xfff);
#endif
      std::fill_n(data + 8 + 0x24c, 24, u8{0xff});
      Common::WriteSwap32(data + 8 + 0x264, 0xfff);
      std::fill_n(data + 8 + 0x1528, 128, u8{2});
    }
    const size_t end = bytes.size() - 4;
    Common::WriteSwap32(data + end, Common::ComputeCRC32(std::string_view(bytes).substr(0, end)));
    return bytes;
  }

  static std::string Banner()
  {
    return "WIBN" + std::string(0x72a0 - 4, '\0');
  }

  static void MakeSave(const std::string& data)
  {
    ASSERT_TRUE(File::CreateDirs(data));
    ASSERT_TRUE(File::WriteStringToFile(data + "/banner.bin", Banner()));
    ASSERT_TRUE(File::WriteStringToFile(data + "/autosv0.bin", Record()));
    ASSERT_TRUE(File::WriteStringToFile(data + "/autosv1.bin", Record()));
  }

  static std::string Data()
  {
    return Common::GetTitleDataPath(Orca::BoMode::SAVE_TITLE, Common::FromWhichRoot::Configured);
  }

  static std::string Read(const std::string& name)
  {
    std::string bytes;
    EXPECT_TRUE(File::ReadFileToString(name, bytes));
    return bytes;
  }

  std::string root;
};
}  // namespace

TEST_F(OrcaBoSaveFolder, OnlyAListingsOwnFolderKeepsItsWiiRoot)
{
  const auto own = [&](const std::string& name) {
    EXPECT_TRUE(File::CreateFullPath(root + name + '/')) << name;
    return Orca::BoMode::OwnListingFolder(root + name);
  };
  const std::string pack = "/user-listings/pack_" + std::string(64, 'a');
  const std::string branch = "/user-listings/project-plus@00000000-0000-4000-8000-000000000001";
  EXPECT_TRUE(own(pack));
  EXPECT_TRUE(own(branch));
  EXPECT_TRUE(own("/user-listings/user"));
  EXPECT_TRUE(Orca::BoMode::OwnListingFolder(root + pack + '/'));  // as File keeps it
  for (const char* name :
       {"/user", "/user-jailed", "/user-jailed/one", "/user-listings-old/one",
        "/user-listings.old/one", "/old-user-listings/one", "/user-listing/one",
        "/user-listings/one/two", "/user-listings/one/Wii", "/user-listings/.revoked",
        "/user-listings/.revoked/one"})
    EXPECT_FALSE(own(name)) << name;
  for (const std::string& name :
       {std::string("/user-listings"), std::string("/user-listings/"),
        std::string("/user-listings/nothing-there"), std::string("/user-listings/../user"),
        pack + "/..", pack + "/../../user-listings/user"})
    EXPECT_FALSE(Orca::BoMode::OwnListingFolder(root + name)) << name;
  EXPECT_FALSE(Orca::BoMode::OwnListingFolder(""));
  EXPECT_FALSE(Orca::BoMode::OwnListingFolder("user-listings/user"));
  ASSERT_TRUE(File::WriteStringToFile(root + "/user-listings/file", "x"));
  EXPECT_FALSE(Orca::BoMode::OwnListingFolder(root + "/user-listings/file"));
  // The app writes it in lower case, on every system.
  EXPECT_FALSE(Orca::BoMode::OwnListingFolder(root + "/User-Listings/user"));

  std::string windows = root + pack;
  std::ranges::replace(windows, '/', '\\');
#ifdef _WIN32
  EXPECT_TRUE(Orca::BoMode::OwnListingFolder(windows));
  EXPECT_TRUE(Orca::BoMode::OwnListingFolder(windows + '\\'));
  EXPECT_FALSE(Orca::BoMode::OwnListingFolder(windows + "\\Wii"));
#else
  EXPECT_FALSE(Orca::BoMode::OwnListingFolder(windows));
  // A link to the shared folder, or to the folder it is in.
  const auto link = [&](const std::string& to, const std::string& name) {
    std::filesystem::create_directory_symlink(StringToPath(root + to), StringToPath(root + name));
  };
  link("/user", "/user-listings/link");
  EXPECT_FALSE(Orca::BoMode::OwnListingFolder(root + "/user-listings/link"));
  EXPECT_FALSE(Orca::BoMode::OwnListingFolder(root + "/user-listings/link/"));
  ASSERT_TRUE(File::CreateFullPath(root + "/other/"));
  link("", "/other/user-listings");
  EXPECT_FALSE(Orca::BoMode::OwnListingFolder(root + "/other/user-listings/user"));
#endif
}

TEST_F(OrcaBoSaveFolder, SharedSaveSurvivesStartupConfigChangeWriteAndShutdown)
{
  namespace FS = IOS::HLE::FS;
  const std::string user = root + "/user";
  const std::string data = Common::GetTitleDataPath(Orca::BoMode::SAVE_TITLE);
  const std::string record = data + "/autosv0.bin";
  const std::string shared = user + "/Wii";
  const std::string own = user + "/BrawlOnlineWii";
  const std::string original(50816, 'A');
  ASSERT_TRUE(File::CreateDirs(shared + data));
  ASSERT_TRUE(File::WriteStringToFile(shared + record, original));
  ASSERT_TRUE(File::CreateDirs(user + "/Backup"));
  ASSERT_TRUE(File::WriteStringToFile(user + "/Backup/SYSCONF", "untouched"));
  const auto unchanged = [&] {
    std::string bytes;
    EXPECT_TRUE(File::ReadFileToString(shared + record, bytes));
    EXPECT_TRUE(bytes == original);
    EXPECT_TRUE(File::ReadFileToString(user + "/Backup/SYSCONF", bytes));
    EXPECT_EQ(bytes, "untouched");
    EXPECT_FALSE(File::Exists(shared + "/shared2"));
    EXPECT_FALSE(File::Exists(shared + "/fst.bin"));
  };
  ASSERT_TRUE(UICommon::SetUserDirectory(user));
  UICommon::CreateDirectories();
  ASSERT_TRUE(File::WriteStringToFile(File::GetUserPath(F_DOLPHINCONFIG_IDX),
                                      "[General]\nUseDiscordPresence = False\nNANDRootPath = " +
                                          shared + "\n"));
  {
    UICommon::Init();
    Common::ScopeGuard shutdown([] { UICommon::Shutdown(); });
    ASSERT_EQ(File::GetUserPath(D_WIIROOT_IDX), own + '/');
    EXPECT_EQ(File::GetUserPath(F_WIISYSCONF_IDX), own + "/shared2/sys/SYSCONF");
    unchanged();
    Config::SetCurrent(Config::MAIN_FS_PATH, shared + "/");
    ASSERT_EQ(File::GetUserPath(D_WIIROOT_IDX), own + '/');
    unchanged();
    Core::InitializeWiiRoot(false);
    Common::ScopeGuard close([] { Core::ShutdownWiiRoot(); });
    ASSERT_EQ(Common::RootUserPath(Common::FromWhichRoot::Session), own);
    auto fs = FS::MakeFileSystem(FS::Location::Session);
    constexpr FS::Modes modes{FS::Mode::ReadWrite, FS::Mode::ReadWrite, FS::Mode::ReadWrite};
    EXPECT_FALSE(fs->GetMetadata(0, 0, record));
    ASSERT_EQ(fs->CreateFullPath(0, 0, data + '/', 0, modes), FS::ResultCode::Success);
    const auto file = fs->CreateAndOpenFile(0, 0, record, modes);
    ASSERT_TRUE(file);
    const std::string fresh(50816, 'B');
    ASSERT_TRUE(file->Write(fresh.data(), fresh.size()));
    unchanged();
  }
  unchanged();
  std::string bytes;
  ASSERT_TRUE(File::ReadFileToString(own + record, bytes));
  EXPECT_TRUE(bytes == std::string(50816, 'B'));
  ASSERT_TRUE(UICommon::SetUserDirectory(user));
  EXPECT_EQ(Common::RootUserPath(Common::FromWhichRoot::Configured), own);
}

TEST_F(OrcaBoSaveFolder, ListingKeepsItsExistingSave)
{
  const auto user = root + "/user-listings/brawl-online";
  const auto data = Common::GetTitleDataPath(Orca::BoMode::SAVE_TITLE);
  ASSERT_TRUE(File::CreateDirs(user + "/Wii" + data));
  ASSERT_TRUE(File::WriteStringToFile(user + "/Wii" + data + "/autosv0.bin", "existing"));
  ASSERT_TRUE(UICommon::SetUserDirectory(user));
  const auto configured =
      Common::GetTitleDataPath(Orca::BoMode::SAVE_TITLE, Common::FromWhichRoot::Configured);
  EXPECT_EQ(configured, user + "/Wii" + data);
  std::string bytes;
  ASSERT_TRUE(File::ReadFileToString(configured + "/autosv0.bin", bytes));
  EXPECT_EQ(bytes, "existing");
  EXPECT_FALSE(File::Exists(user + "/BrawlOnlineWii"));
}

TEST_F(OrcaBoSaveFolder, BlockedPrivateRootRefusesStartup)
{
  ASSERT_TRUE(File::WriteStringToFile(root + "/BrawlOnlineWii", "occupied"));
  EXPECT_FALSE(UICommon::SetUserDirectory(root));
  // The sandbox probe can continue with private paths even when the game cannot start.
  EXPECT_EQ(File::GetUserPath(D_WIIROOT_IDX), root + "/BrawlOnlineWii/");
  EXPECT_EQ(File::GetUserPath(F_WIISYSCONF_IDX), root + "/BrawlOnlineWii/shared2/sys/SYSCONF");
  // The verifier selects its temporary NAND next.
  File::SetUserPath(D_WIIROOT_IDX, root + "/verify");
  EXPECT_EQ(Common::RootUserPath(Common::FromWhichRoot::Configured), root + "/verify");
  EXPECT_FALSE(File::Exists(root + "/Wii"));
  Orca::BoMode::SetEnabledForTests(false);
  ASSERT_TRUE(UICommon::SetUserDirectory(root));
  EXPECT_EQ(File::GetUserPath(D_WIIROOT_IDX), root + "/Wii/");
}

#ifndef _WIN32
TEST_F(OrcaBoSaveFolder, PrivateRootCannotRedirectToSharedSave)
{
  ASSERT_TRUE(File::CreateDirs(root + "/Wii"));
  ASSERT_TRUE(File::CreateDirs(root + "/BrawlOnlineWii"));
  std::error_code ec;
  std::filesystem::create_directory_symlink(StringToPath(root + "/Wii"),
                                            StringToPath(root + "/BrawlOnlineWii/title"), ec);
  ASSERT_FALSE(ec);
  EXPECT_FALSE(UICommon::SetUserDirectory(root));
  EXPECT_TRUE(std::filesystem::remove(StringToPath(root + "/BrawlOnlineWii/title"), ec));
}
#endif

TEST_F(OrcaBoSaveFolder, BootSettingsCannotSwitchAwayFromTheBackedUpSave)
{
  for (const bool listing : {true, false})
  {
    const auto user = root + (listing ? "/user-listings/card" : "/shared");
    const auto own = user + (listing ? "/Wii" : "/BrawlOnlineWii");
    const auto other = root + "/other";
    ASSERT_TRUE(File::CreateDirs(user));
    ASSERT_TRUE(File::CreateDirs(other));
    ASSERT_TRUE(UICommon::SetUserDirectory(user));
    UICommon::CreateDirectories();
    ASSERT_TRUE(File::WriteStringToFile(File::GetUserPath(F_DOLPHINCONFIG_IDX),
                                        "[General]\nUseDiscordPresence = False\nNANDRootPath = " +
                                            other + "/base\n"));
    ASSERT_TRUE(File::WriteStringToFile(File::GetUserPath(D_GAMESETTINGS_IDX) + "ID-boot.ini",
                                        "[Dolphin.General]\nNANDRootPath = " + other + "\n"));
    UICommon::Init();
    Common::ScopeGuard shutdown([] { UICommon::Shutdown(); });
    ASSERT_EQ(Common::RootUserPath(Common::FromWhichRoot::Configured), own);
    MakeSave(Data());
    ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
    SConfig::GetInstance().SetRunningGameMetadata("ID-boot");
    ASSERT_EQ(Config::Get(Config::MAIN_FS_PATH), other);
    ASSERT_EQ(Common::RootUserPath(Common::FromWhichRoot::Configured), own);
    Core::InitializeWiiRoot(false);
    Common::ScopeGuard close([] { Core::ShutdownWiiRoot(); });
    EXPECT_EQ(Common::RootUserPath(Common::FromWhichRoot::Session), own);
    EXPECT_TRUE(Read(user + "/BrawlOnlineBackup/first-save/autosv0.bin") == Record());
    EXPECT_FALSE(File::Exists(other + "/title"));
  }
}

TEST_F(OrcaBoSaveFolder, IncompleteSourcesAreCheckedAgainOnTheNextStart)
{
  ASSERT_TRUE(UICommon::SetUserDirectory(root));
  const auto data = Data();
  const auto copy = root + "/BrawlOnlineBackup/first-save";
  const auto incomplete = [&] {
    EXPECT_TRUE(Orca::BoMode::KeepFirstCopy());
    EXPECT_TRUE(File::Exists(root + "/BrawlOnlineBackup/incomplete-save.json"));
    EXPECT_FALSE(File::Exists(copy));
  };
  ASSERT_TRUE(File::CreateDirs(data));
  ASSERT_TRUE(File::WriteStringToFile(data + "/banner.bin", Banner()));
  incomplete();
  ASSERT_TRUE(File::WriteStringToFile(data + "/autosv0.bin", Record()));
  ASSERT_TRUE(File::WriteStringToFile(data + "/autosv1.bin", Record().substr(0, 50815)));
  incomplete();
  ASSERT_TRUE(File::WriteStringToFile(data + "/autosv1.bin", std::string(50816, '\0')));
  incomplete();
  ASSERT_TRUE(File::WriteStringToFile(data + "/autosv1.bin", Record()));
  ASSERT_TRUE(File::WriteStringToFile(data + "/banner.bin", std::string(0x72a0, 'X')));
  incomplete();
  ASSERT_TRUE(File::WriteStringToFile(data + "/banner.bin", "WIBN"));
  incomplete();
  ASSERT_TRUE(File::WriteStringToFile(data + "/banner.bin", Banner()));
  ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
  EXPECT_TRUE(Read(copy + "/autosv1.bin") == Record());
}

TEST_F(OrcaBoSaveFolder, IncompleteCopiesPreserveSurvivorsButNeverCoverACompleteSave)
{
  ASSERT_TRUE(UICommon::SetUserDirectory(root));
  const auto data = Data();
  const auto backup = root + "/BrawlOnlineBackup/";
  const auto partial = backup + "incomplete-save";
  MakeSave(data);
  ASSERT_TRUE(File::WriteStringToFile(data + "/banner.bin", ""));
  Orca::BoMode::BackupError error;
  EXPECT_FALSE(Orca::BoMode::KeepFirstCopy(&error, 0));
  EXPECT_EQ(error, Orca::BoMode::BackupError::NoSpace);
  EXPECT_FALSE(File::Exists(partial));
  ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
  EXPECT_EQ(Read(partial + "/banner.bin"), "");
  EXPECT_TRUE(Read(partial + "/autosv0.bin") == Record());
  EXPECT_TRUE(Read(partial + "/autosv1.bin") == Record());
  EXPECT_NE(Read(partial + ".json").find("\"incomplete\":true"), std::string::npos);
  ASSERT_TRUE(Orca::BoMode::KeepFirstCopy(&error, 0));
  EXPECT_FALSE(File::Exists(partial + "-2"));

  ASSERT_TRUE(File::WriteStringToFile(data + "/banner.bin", Banner()));
  ASSERT_TRUE(File::WriteStringToFile(data + "/autosv1.bin", "short"));
  ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
  EXPECT_TRUE(Read(partial + "-2/autosv0.bin") == Record());
  EXPECT_EQ(Read(partial + "-2/autosv1.bin"), "short");
  ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
  EXPECT_FALSE(File::Exists(partial + "-3"));
  EXPECT_FALSE(File::Exists(backup + "first-save"));

  ASSERT_TRUE(File::WriteStringToFile(data + "/autosv1.bin", Record()));
  ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
  EXPECT_TRUE(Read(backup + "first-save/autosv1.bin") == Record());
  EXPECT_EQ(Read(partial + "/banner.bin"), "");
  EXPECT_EQ(Read(partial + "-2/autosv1.bin"), "short");
}

TEST_F(OrcaBoSaveFolder, AFileWithContentAloneIsWorthKeeping)
{
  ASSERT_TRUE(UICommon::SetUserDirectory(root));
  const auto data = Data();
  const auto partial = root + "/BrawlOnlineBackup/incomplete-save";
  ASSERT_TRUE(File::CreateDirs(data));
  ASSERT_TRUE(File::WriteStringToFile(data + "/autosv0.bin", ""));
  ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
  EXPECT_FALSE(File::Exists(partial));
  ASSERT_TRUE(File::WriteStringToFile(data + "/autosv0.bin", Record()));
  ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
  EXPECT_TRUE(Read(partial + "/autosv0.bin") == Record());
  ASSERT_TRUE(File::WriteStringToFile(partial + "/autosv0.bin", "damaged"));
  ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
  EXPECT_TRUE(Read(partial + "-2/autosv0.bin") == Record());
  EXPECT_EQ(Read(partial + "/autosv0.bin"), "damaged");
}

TEST_F(OrcaBoSaveFolder, ImportedNamesKeepTheirSpelling)
{
  ASSERT_TRUE(UICommon::SetUserDirectory(root));
  const auto data = Data();
  ASSERT_TRUE(File::CreateDirs(data));
  ASSERT_TRUE(File::WriteStringToFile(data + "/Banner.bin", Banner()));
  ASSERT_TRUE(File::WriteStringToFile(data + "/AUTOSV0.BIN", Record()));
  ASSERT_TRUE(File::WriteStringToFile(data + "/Autosv1.Bin", Record()));
  ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
#if defined(_WIN32) || defined(__APPLE__)
  const auto copy = root + "/BrawlOnlineBackup/first-save";
#else
  const auto copy = root + "/BrawlOnlineBackup/incomplete-save";
#endif
  EXPECT_TRUE(Read(copy + "/AUTOSV0.BIN") == Record());
  const auto list = Read(copy + ".json");
  for (const char* name : {"Banner.bin", "AUTOSV0.BIN", "Autosv1.Bin"})
    EXPECT_NE(list.find(name), std::string::npos);
}

#ifndef _WIN32
TEST_F(OrcaBoSaveFolder, UnreadableSubfolderReportsFolderAccess)
{
  const auto user = root + "/user-listings/card";
  ASSERT_TRUE(File::CreateDirs(user));
  ASSERT_TRUE(UICommon::SetUserDirectory(user));
  MakeSave(Data());
  namespace fs = std::filesystem;
  const auto sub = StringToPath(Data() + "/extra");
  ASSERT_TRUE(fs::create_directory(sub));
  const auto original = fs::status(sub).permissions();
  Common::ScopeGuard restore([&] { fs::permissions(sub, original); });
  fs::permissions(sub, fs::perms::none);
  std::error_code ec;
  (void)fs::directory_iterator(sub, ec);
  if (!ec)
    GTEST_SKIP() << "The test user can still open this directory";
  Orca::BoMode::BackupError error;
  EXPECT_FALSE(Orca::BoMode::KeepFirstCopy(&error));
  EXPECT_EQ(error, Orca::BoMode::BackupError::Folder);
  EXPECT_FALSE(File::Exists(user + "/BrawlOnlineBackup/first-save"));
}
#endif

TEST_F(OrcaBoSaveFolder, SessionShutdownNeverReplacesRecordsBehindAnEmptyBanner)
{
  ASSERT_TRUE(UICommon::SetUserDirectory(root));
  UICommon::CreateDirectories();
  ASSERT_TRUE(File::WriteStringToFile(File::GetUserPath(F_DOLPHINCONFIG_IDX),
                                      "[General]\nUseDiscordPresence = False\n"));
  UICommon::Init();
  Common::ScopeGuard shutdown([] { UICommon::Shutdown(); });
  auto& system = Core::System::GetInstance();
  ASSERT_FALSE(system.GetIOS());
  ASSERT_FALSE(Core::WiiRootIsInitialized());
  system.Initialize();
  const bool was_wii = system.IsWii();
  system.SetIsWii(true);
  system.GetMemory().Init();
  Core::InitializeWiiRoot(true);
  const auto session = Orca::GetEnv("ORCA_SESSION");
  const bool seed = Orca::SeedSessionSave();
  Common::ScopeGuard close([&] {
    system.SetIOS(nullptr);
    Orca::SetActiveProfile(std::nullopt);
    SetEnv("ORCA_SESSION", session);
    Orca::SetSeedSessionSave(seed);
    Core::ShutdownWiiRoot();
    system.GetMemory().Shutdown();
    system.SetIsWii(was_wii);
  });
  SetEnv("ORCA_SESSION", "1");
  Orca::SetSeedSessionSave(true);
  Orca::Profile profile;
  profile.game_id = "PPLUS321";
  profile.save_title = Orca::BoMode::SAVE_TITLE;
  Orca::SetActiveProfile(profile);
  ASSERT_TRUE(Orca::SessionActive() && Orca::SeedSessionSave());
  const auto player = Data();
  const auto temporary =
      Common::GetTitleDataPath(Orca::BoMode::SAVE_TITLE, Common::FromWhichRoot::Session);
  ASSERT_NE(player, temporary);
  MakeSave(player);
  ASSERT_TRUE(File::WriteStringToFile(player + "/banner.bin", ""));
  MakeSave(temporary);
  ASSERT_TRUE(File::WriteStringToFile(temporary + "/autosv0.bin", Record('B')));
  ASSERT_TRUE(File::WriteStringToFile(temporary + "/autosv1.bin", Record('B')));
  // IOS4 has no background network service. No game or physical device is opened.
  Config::SetCurrent(Config::MAIN_BLUETOOTH_PASSTHROUGH_ENABLED, true);
  system.SetIOS(std::make_unique<IOS::HLE::EmulationKernel>(system, 0x0000000100000004));
  Core::CleanUpWiiFileSystemContents(BootSessionData{});
  EXPECT_EQ(Read(player + "/banner.bin"), "");
  EXPECT_TRUE(Read(player + "/autosv0.bin") == Record());
  EXPECT_TRUE(Read(player + "/autosv1.bin") == Record());
  // Positive control. Without BO the same session really can replace this synthetic title.
  Orca::BoMode::SetEnabledForTests(false);
  EXPECT_TRUE(Core::KeepFirstSessionSave("test control"));
  EXPECT_TRUE(Read(player + "/autosv0.bin") == Record('B'));
}

TEST_F(OrcaBoSaveFolder, EmptyTruncatedOrChangedCopiesDoNotCountAndArePreserved)
{
  ASSERT_TRUE(UICommon::SetUserDirectory(root));
  MakeSave(Data());
  const auto copy = root + "/BrawlOnlineBackup/first-save";
  ASSERT_TRUE(File::CreateDirs(copy));
  ASSERT_TRUE(File::CreateDirs(copy + "-2"));
  ASSERT_TRUE(File::WriteStringToFile(copy + "-2/banner.bin", Banner()));
  ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
  ASSERT_TRUE(File::WriteStringToFile(copy + "-3/autosv0.bin", "short"));
  ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
  ASSERT_TRUE(File::WriteStringToFile(copy + "-4/autosv1.bin", Record('B')));
  ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
  ASSERT_TRUE(File::WriteStringToFile(copy + "-5.json", "cut off"));
  ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
  EXPECT_TRUE(std::filesystem::is_empty(StringToPath(copy)));
  EXPECT_FALSE(File::Exists(copy + "-2/autosv0.bin"));
  EXPECT_EQ(Read(copy + "-3/autosv0.bin"), "short");
  EXPECT_TRUE(Read(copy + "-4/autosv1.bin") == Record('B'));
  EXPECT_EQ(Read(copy + "-5.json"), "cut off");
  EXPECT_TRUE(Read(copy + "-6/autosv1.bin") == Record());
  EXPECT_TRUE(File::Exists(copy + "-6.json"));
  ASSERT_TRUE(std::filesystem::remove(StringToPath(copy)));
  ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
  EXPECT_FALSE(File::Exists(copy));
}

TEST_F(OrcaBoSaveFolder, IdenticalSaveInAnotherListingNeedsItsOwnCopy)
{
  const auto user = root + "/user-listings/next";
  ASSERT_TRUE(UICommon::SetUserDirectory(root));
  MakeSave(Data());
  ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
  const auto previous = Read(root + "/BrawlOnlineBackup/first-save.json");
  ASSERT_TRUE(File::CreateDirs(user));
  ASSERT_TRUE(UICommon::SetUserDirectory(user));
  MakeSave(Data());
  const auto backup = user + "/BrawlOnlineBackup";
  std::filesystem::copy(StringToPath(root + "/BrawlOnlineBackup"), StringToPath(backup),
                        std::filesystem::copy_options::recursive);
  ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
  EXPECT_EQ(Read(backup + "/first-save.json"), previous);
  EXPECT_NE(Read(backup + "/first-save-2.json"), previous);
  EXPECT_TRUE(Read(backup + "/first-save-2/autosv0.bin") == Record());
  ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
  EXPECT_FALSE(File::Exists(backup + "/first-save-3"));
}

TEST_F(OrcaBoSaveFolder, EachRecordMustBeMarkedOrCoveredByAnIntactCopy)
{
  ASSERT_TRUE(UICommon::SetUserDirectory(root));
  const auto data = Data();
  const auto copy = root + "/BrawlOnlineBackup/first-save";
  MakeSave(data);
  ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
  ASSERT_TRUE(File::WriteStringToFile(data + "/autosv0.bin", Record('B', true)));
  ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
  EXPECT_FALSE(File::Exists(copy + "-2"));
  ASSERT_TRUE(File::WriteStringToFile(data + "/autosv1.bin", Record('C')));
  ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
  EXPECT_TRUE(Read(copy + "-2/autosv1.bin") == Record('C'));
  ASSERT_TRUE(File::WriteStringToFile(data + "/autosv1.bin", Record('D', true)));
  ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
  EXPECT_FALSE(File::Exists(copy + "-3"));
  ASSERT_TRUE(File::WriteStringToFile(data + "/autosv0.bin", Record('E')));
  ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
  EXPECT_TRUE(Read(copy + "-3/autosv0.bin") == Record('E'));
  EXPECT_TRUE(Read(copy + "/autosv0.bin") == Record());
}

TEST_F(OrcaBoSaveFolder, ReserveAppliesOnlyWhenANewCopyIsNeeded)
{
  ASSERT_TRUE(UICommon::SetUserDirectory(root));
  MakeSave(Data());
  Orca::BoMode::BackupError error;
  constexpr u64 reserve = 128 * 1024 * 1024;
  EXPECT_FALSE(Orca::BoMode::KeepFirstCopy(&error, reserve + 2 * 50816 + 0x72a0 - 1));
  EXPECT_EQ(error, Orca::BoMode::BackupError::NoSpace);
  EXPECT_FALSE(File::Exists(root + "/BrawlOnlineBackup/first-save"));
  ASSERT_TRUE(Orca::BoMode::KeepFirstCopy(&error, reserve + 1024 * 1024));
  EXPECT_NE(error, Orca::BoMode::BackupError::NoSpace);
  EXPECT_TRUE(Orca::BoMode::KeepFirstCopy(&error, 0));
  EXPECT_NE(error, Orca::BoMode::BackupError::NoSpace);
}

TEST_F(OrcaBoSaveFolder, SimultaneousStartsShareOneVerifiedCopy)
{
  ASSERT_TRUE(UICommon::SetUserDirectory(root));
  MakeSave(Data());
  std::atomic<bool> ready = false;
  bool other = false;
  std::thread start([&] {
    ready.store(true);
    other = Orca::BoMode::KeepFirstCopy();
  });
  while (!ready.load())
    std::this_thread::yield();
  const bool first = Orca::BoMode::KeepFirstCopy();
  start.join();
  EXPECT_TRUE(first);
  EXPECT_TRUE(other);
  const auto copy = root + "/BrawlOnlineBackup/first-save";
  EXPECT_TRUE(Read(copy + "/autosv0.bin") == Record());
  EXPECT_TRUE(File::Exists(copy + ".json"));
  EXPECT_FALSE(File::Exists(copy + "-2"));
}

TEST_F(OrcaBoSaveFolder, FirstCopyUsesOnlyTheSelectedNandAndNeverRotates)
{
  const auto title = Common::GetTitleDataPath(Orca::BoMode::SAVE_TITLE);
  for (const bool listing : {true, false})
  {
    const auto user = root + (listing ? "/user-listings/card" : "/shared");
    const auto backup = user + "/BrawlOnlineBackup/first-save";
    const auto source = user + (listing ? "/Wii" : "/BrawlOnlineWii") + title;
    ASSERT_TRUE(File::CreateDirs(user + "/Wii" + title));
    ASSERT_TRUE(File::WriteStringToFile(user + "/Wii" + title + "/other", "not ours"));
    ASSERT_TRUE(UICommon::SetUserDirectory(user));
    if (!listing)
    {
      ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
      EXPECT_FALSE(File::Exists(backup));
    }
    ASSERT_TRUE(File::CreateDirs(source + "/nested/empty"));
    const std::string original = std::string(65536, '\0') + "tail";
    ASSERT_TRUE(File::WriteStringToFile(source + "/nested/record", original));
    MakeSave(source);
    ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
    EXPECT_EQ(File::Exists(backup + "/other"), listing);
    EXPECT_TRUE(File::IsDirectory(backup + "/nested/empty"));
    EXPECT_TRUE(File::Exists(backup + "/banner.bin"));
    EXPECT_TRUE(Read(backup + "/banner.bin") == Banner());
    EXPECT_TRUE(File::Exists(backup + ".json"));
    std::string bytes;
    ASSERT_TRUE(File::ReadFileToString(backup + "/nested/record", bytes));
    EXPECT_TRUE(bytes == original);
    ASSERT_TRUE(File::WriteStringToFile(source + "/nested/record", "later"));
    ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
    ASSERT_TRUE(File::ReadFileToString(backup + "/nested/record", bytes));
    EXPECT_TRUE(bytes == original);
    ASSERT_TRUE(File::ReadFileToString(source + "/nested/record", bytes));
    EXPECT_EQ(bytes, "later");
  }
}

TEST_F(OrcaBoSaveFolder, NoFirstCopyOfAnAbsentOrEmptySave)
{
  ASSERT_TRUE(UICommon::SetUserDirectory(root));
  const auto data =
      Common::GetTitleDataPath(Orca::BoMode::SAVE_TITLE, Common::FromWhichRoot::Configured);
  ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
  EXPECT_FALSE(File::Exists(data));
  ASSERT_TRUE(File::CreateDirs(data));
  EXPECT_TRUE(Orca::BoMode::KeepFirstCopy());
  EXPECT_FALSE(File::Exists(root + "/BrawlOnlineBackup/first-save"));
}

TEST_F(OrcaBoSaveFolder, InterruptedFirstCopyDoesNotCount)
{
  ASSERT_TRUE(UICommon::SetUserDirectory(root));
  const auto source =
      Common::GetTitleDataPath(Orca::BoMode::SAVE_TITLE, Common::FromWhichRoot::Configured);
  MakeSave(source);
  ASSERT_TRUE(File::WriteStringToFile(source + "/record", "complete"));
  const auto backup = root + "/BrawlOnlineBackup/";
  ASSERT_TRUE(File::CreateDirs(backup + "first-save-0000000000000001.tmp"));
  ASSERT_TRUE(File::WriteStringToFile(backup + "first-save-0000000000000001.tmp/record", "cut"));
  ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
  std::string bytes;
  ASSERT_TRUE(File::ReadFileToString(backup + "first-save/record", bytes));
  EXPECT_EQ(bytes, "complete");
}

TEST_F(OrcaBoSaveFolder, CannotWriteFirstCopyStopsPlay)
{
  const auto user = root + "/user-listings/card";
  const auto data = user + "/Wii" + Common::GetTitleDataPath(Orca::BoMode::SAVE_TITLE);
  MakeSave(data);
  ASSERT_TRUE(File::WriteStringToFile(data + "/record", "original"));
  ASSERT_TRUE(UICommon::SetUserDirectory(user));
  ASSERT_TRUE(File::WriteStringToFile(user + "/BrawlOnlineBackup", "occupied"));
  EXPECT_FALSE(Orca::BoMode::KeepFirstCopy());
  std::string bytes;
  ASSERT_TRUE(File::ReadFileToString(data + "/record", bytes));
  EXPECT_EQ(bytes, "original");
  ASSERT_TRUE(File::ReadFileToString(user + "/BrawlOnlineBackup", bytes));
  EXPECT_EQ(bytes, "occupied");
}

#if defined(__linux__) && GTEST_HAS_DEATH_TEST
TEST_F(OrcaBoSaveFolder, FailedFirstCopyWriteLeavesNoFinishedBackupAndCanRetry)
{
  ASSERT_TRUE(UICommon::SetUserDirectory(root));
  const auto data =
      Common::GetTitleDataPath(Orca::BoMode::SAVE_TITLE, Common::FromWhichRoot::Configured);
  MakeSave(data);
  ASSERT_TRUE(File::WriteStringToFile(data + "/record", std::string(65536, 'A')));
  // Only the child gets a one-byte file limit. The write or its flush must fail.
  ASSERT_EXIT(
      {
        struct rlimit limit{};
        if (getrlimit(RLIMIT_FSIZE, &limit) || std::signal(SIGXFSZ, SIG_IGN) == SIG_ERR)
          _exit(2);
        limit.rlim_cur = 1;
        if (setrlimit(RLIMIT_FSIZE, &limit))
          _exit(3);
        _exit(Orca::BoMode::KeepFirstCopy() ? 1 : 0);
      },
      testing::ExitedWithCode(0), "");
  const auto backup = root + "/BrawlOnlineBackup/first-save";
  EXPECT_FALSE(File::Exists(backup));
  EXPECT_EQ(File::GetSize(data + "/record"), 65536u);
  ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
  EXPECT_EQ(File::GetSize(backup + "/record"), 65536u);
}
#endif

TEST_F(OrcaBoSaveFolder, FirstCopyRejectsLinks)
{
  ASSERT_TRUE(UICommon::SetUserDirectory(root));
  const auto data = Data();
  MakeSave(data);
  ASSERT_TRUE(File::WriteStringToFile(root + "/outside", Record()));
  const auto link = StringToPath(data + "/autosv1.bin");
  ASSERT_TRUE(std::filesystem::remove(link));
  const auto refused = [&] {
    Orca::BoMode::BackupError error;
    EXPECT_FALSE(Orca::BoMode::KeepFirstCopy(&error));
    EXPECT_NE(error, Orca::BoMode::BackupError::NoSpace);
    EXPECT_FALSE(File::Exists(root + "/BrawlOnlineBackup/first-save"));
    EXPECT_TRUE(std::filesystem::remove(link));
  };
  std::filesystem::create_hard_link(StringToPath(root + "/outside"), link);
  refused();
#ifndef _WIN32
  std::filesystem::create_symlink(StringToPath(root + "/outside"), link);
  refused();
  std::filesystem::create_directory_symlink(StringToPath(root), link);
  refused();
#endif
}

TEST_F(OrcaBoSaveFolder, UnreadableExtrasDoNotBlockTheRecords)
{
  const auto user = root + "/user-listings/card";
  ASSERT_TRUE(File::CreateDirs(user));
  ASSERT_TRUE(UICommon::SetUserDirectory(user));
  const auto data = Data();
  MakeSave(data);
  ASSERT_TRUE(File::WriteStringToFile(root + "/outside", "unrelated"));
  const auto extra = StringToPath(data + "/extra");
  std::filesystem::create_hard_link(StringToPath(root + "/outside"), extra);
#ifdef _WIN32
  const auto locked = StringToPath(data + "/locked");
  const HANDLE file = CreateFileW(locked.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
  ASSERT_NE(file, INVALID_HANDLE_VALUE);
  Common::ScopeGuard release([&] { CloseHandle(file); });
#else
  std::filesystem::create_directory_symlink(StringToPath(root), StringToPath(data + "/locked"));
#endif
  ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
  const auto copy = user + "/BrawlOnlineBackup/first-save";
  EXPECT_FALSE(File::Exists(copy + "/extra"));
  EXPECT_FALSE(File::Exists(copy + "/locked"));
  EXPECT_TRUE(Read(copy + "/autosv0.bin") == Record());
  EXPECT_TRUE(Read(copy + "/autosv1.bin") == Record());
  EXPECT_TRUE(std::filesystem::remove(extra));
#ifndef _WIN32
  EXPECT_TRUE(std::filesystem::remove(StringToPath(data + "/locked")));
#endif
}

TEST_F(OrcaBoSaveFolder, OnlyAPlayerBootMakesTheFirstCopy)
{
  ASSERT_TRUE(UICommon::SetUserDirectory(root));
  const auto data =
      Common::GetTitleDataPath(Orca::BoMode::SAVE_TITLE, Common::FromWhichRoot::Configured);
  MakeSave(data);
  ASSERT_TRUE(File::WriteStringToFile(data + "/record", "existing"));
  const auto backup = root + "/BrawlOnlineBackup/first-save";
  Orca::BoMode::SetEnabledForTests(false);
  EXPECT_TRUE(Orca::BoMode::KeepFirstCopy());
  EXPECT_FALSE(File::Exists(backup));
  Orca::BoMode::SetEnabledForTests(true);
  for (const char* name : {"YOUGAME_AGENT_COPY", "YOUGAME_AGENT_TEST", "YOUGAME_TEST_LABEL",
                           "ORCA_SESSION", "OMC_REPLAY", "ORCA_REPLAY_SOURCE"})
  {
    const auto previous = Orca::GetEnv(name);
    Common::ScopeGuard restore([&] { SetEnv(name, previous); });
    SetEnv(name, "1");
    EXPECT_TRUE(Orca::BoMode::KeepFirstCopy());
    EXPECT_FALSE(File::Exists(backup)) << name;
  }
  ASSERT_TRUE(Orca::BoMode::KeepFirstCopy());
  EXPECT_TRUE(File::Exists(backup + "/record"));
}

#ifdef _WIN32
TEST_F(OrcaBoSaveFolder, FirstCopyWaitsForScannerAndNeverReplacesAnExistingCopy)
{
  using namespace std::chrono_literals;
  const auto stage = StringToPath(root) / "first-save.tmp";
  const auto target = StringToPath(root) / "first-save";
  ASSERT_TRUE(std::filesystem::create_directory(stage));
  ASSERT_TRUE(File::WriteStringToFile(PathToString(stage / "record"), "original"));
  const HANDLE file = CreateFileW((stage / "record").c_str(), GENERIC_READ, 0, nullptr,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  ASSERT_NE(file, INVALID_HANDLE_VALUE);
  // Also deny delete sharing on the folder if the file system allows opening it.
  const HANDLE folder = CreateFileW(stage.c_str(), GENERIC_READ,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  std::thread scanner([=] {
    std::this_thread::sleep_for(300ms);
    CloseHandle(file);
    if (folder != INVALID_HANDLE_VALUE)
      CloseHandle(folder);
  });
  const auto start = std::chrono::steady_clock::now();
  const bool published = Orca::BoMode::PublishFirstCopy(stage, target);
  const auto elapsed = std::chrono::steady_clock::now() - start;
  scanner.join();
  ASSERT_TRUE(published);
  EXPECT_TRUE(elapsed >= 200ms);
  ASSERT_TRUE(std::filesystem::create_directory(stage));
  ASSERT_TRUE(File::WriteStringToFile(PathToString(stage / "record"), "newer"));
  EXPECT_FALSE(Orca::BoMode::PublishFirstCopy(stage, target));
  std::string bytes;
  ASSERT_TRUE(File::ReadFileToString(PathToString(target / "record"), bytes));
  EXPECT_EQ(bytes, "original");
}

TEST_F(OrcaBoSaveFolder, FailedFirstCopyRenameKeepsTheStageAndCanRetry)
{
  const auto stage = StringToPath(root) / "first-save.tmp";
  const auto target = StringToPath(root) / "first-save";
  ASSERT_TRUE(std::filesystem::create_directory(stage));
  ASSERT_TRUE(File::WriteStringToFile(PathToString(stage / "record"), "complete"));
  ASSERT_TRUE(File::WriteStringToFile(PathToString(stage / "banner"), "beside"));
  {
    const HANDLE hold = CreateFileW((stage / "record").c_str(), GENERIC_READ, 0, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(hold, INVALID_HANDLE_VALUE);
    Common::ScopeGuard release([&] { CloseHandle(hold); });
    EXPECT_FALSE(Orca::BoMode::PublishFirstCopy(stage, target));
  }
  EXPECT_FALSE(std::filesystem::exists(target));
  EXPECT_TRUE(std::filesystem::exists(stage / "record"));
  EXPECT_TRUE(std::filesystem::exists(stage / "banner"));
  ASSERT_TRUE(Orca::BoMode::PublishFirstCopy(stage, target));
  EXPECT_EQ(Read(PathToString(target / "record")), "complete");
  EXPECT_FALSE(std::filesystem::exists(stage));
  EXPECT_EQ(Read(PathToString(target / "banner")), "beside");
}
#endif
