// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// ORCA_BRAWL_ONLINE builds only: BO mode on the YouGame network. The yougame-net gate, the YouGame
// identity as the core's user.json (code derivation, file contents, sign-out), and, in an
// ORCA_BO_YOUGAME build, Orca's matchmaking and rooms stubs in place of the core's.

#include <optional>
#include <string>

#include <gtest/gtest.h>
#include <picojson.h>

#include "BrawlOnline/Config/OnlineSettings.h"
#include "BrawlOnline/Online/RoomMessages.h"
#include "BrawlOnline/Online/User.h"
#include "Common/CommonPaths.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Core/ConfigManager.h"
#include "Core/Orca/BrawlOnline/BoMode.h"
#include "UICommon/UICommon.h"

#ifdef ORCA_BO_YOUGAME
#include "BrawlOnline/Online/Matchmaking.h"
#include "BrawlOnline/Online/Rooms.h"
#endif

namespace
{
picojson::object Parse(const std::string& json)
{
  picojson::value v;
  const std::string error = picojson::parse(v, json);
  EXPECT_TRUE(error.empty()) << error;
  return v.is<picojson::object>() ? v.get<picojson::object>() : picojson::object{};
}

std::string Str(const picojson::object& o, const char* key)
{
  const auto it = o.find(key);
  return it != o.end() && it->second.is<std::string>() ? it->second.get<std::string>() :
                                                         std::string("<missing>");
}

// A hello's result as the app sends it: player {id, name}, account (null when signed out).
picojson::object HelloResult(const std::string& id, const std::string& name,
                             std::optional<std::string> account)
{
  picojson::object player;
  player["id"] = picojson::value(id);
  player["name"] = picojson::value(name);
  picojson::object result;
  result["player"] = picojson::value(player);
  result["account"] = account ? picojson::value(*account) : picojson::value();
  result["nameShared"] = picojson::value(true);
  return result;
}

// Unused in a hers build (ORCA_BO_SERVERS_HERS), like SetHosts.
[[maybe_unused]] picojson::object OkReply(picojson::object result)
{
  picojson::object reply;
  reply["re"] = picojson::value(1.0);
  reply["ok"] = picojson::value(true);
  reply["result"] = picojson::value(std::move(result));
  return reply;
}

// What the test's hello answers (nullopt: no answer).
std::optional<picojson::object> s_reply;
std::optional<picojson::object> FakeHello()
{
  return s_reply;
}

[[maybe_unused]] void SetHosts(const std::string& mm, const std::string& accounts)
{
  Config::SetCurrent(Config::ONLINE_MM_HOST, mm);
  Config::SetCurrent(Config::ONLINE_ACCOUNTS_URL, accounts);
}

void DefaultHosts()
{
  Config::SetCurrent(Config::ONLINE_MM_HOST, Config::ONLINE_MM_HOST.GetDefaultValue());
  Config::SetCurrent(Config::ONLINE_MM_HOST6, Config::ONLINE_MM_HOST6.GetDefaultValue());
  Config::SetCurrent(Config::ONLINE_ACCOUNTS_URL, Config::ONLINE_ACCOUNTS_URL.GetDefaultValue());
  Config::SetCurrent(Config::ONLINE_USE_DEV_SERVER,
                     Config::ONLINE_USE_DEV_SERVER.GetDefaultValue());
  Config::SetCurrent(Config::ONLINE_IPV6, Config::ONLINE_IPV6.GetDefaultValue());
}

int s_resets = 0;
void CountReset()
{
  ++s_resets;
}

class OrcaBrawlOnlineYouGame : public testing::Test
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
    s_resets = 0;
    s_reply.reset();
    DefaultHosts();
    Orca::BoMode::SetResetCallForTests(CountReset);
    Orca::BoMode::SetHelloCallForTests(FakeHello);
    Orca::BoMode::SetYouGameNetForTests(true);
    Orca::BoMode::SetEnabledForTests(true);
    File::Delete(UserJson(), File::IfAbsentBehavior::NoConsoleWarning);
  }

  void TearDown() override
  {
    DefaultHosts();
    Orca::BoMode::SetEnabledForTests(false);
    Orca::BoMode::OnHardwareInit();
    Orca::BoMode::SetResetCallForTests(nullptr);
    Orca::BoMode::SetHelloCallForTests(nullptr);
    Orca::BoMode::SetYouGameNetForTests(std::nullopt);
    Orca::BoMode::SetEnabledForTests(std::nullopt);
    File::Delete(UserJson(), File::IfAbsentBehavior::NoConsoleWarning);
  }

  static std::string UserJson() { return File::GetUserPath(D_ONLINE_IDX) + "user.json"; }

  static std::string ReadUserJson()
  {
    std::string contents;
    EXPECT_TRUE(File::ReadFileToString(UserJson(), contents));
    return contents;
  }

  static inline std::string s_user_dir;
};
}  // namespace

#ifndef ORCA_BO_SERVERS_HERS
// YouGame's services (ORCA_BO_SERVERS=yougame). A hers build compiles these tests out: its gate is
// the rule for the core's servers, and its user.json is the launcher's.
// ---- The gate ----

// Only empty hosts go online on the YouGame network.
TEST_F(OrcaBrawlOnlineYouGame, EmptyHostsGoOnline)
{
  SetHosts("", "");
  EXPECT_TRUE(Orca::BoMode::YouGameHostsAllowed());
  EXPECT_TRUE(Orca::BoMode::OnlineHostsAllowed());
  Orca::BoMode::OnHardwareInit();
  EXPECT_EQ(s_resets, 1);
  EXPECT_TRUE(Orca::BoMode::Online());
}

// Her defaults, her other hosts, and any other server: refused, the boot stays offline.
TEST_F(OrcaBrawlOnlineYouGame, AnyHostStaysOffline)
{
  // Her hosts (a LIVE build's defaults; other builds default to none).
  SetHosts("mm.brawlonline.net", "https://brawlonline.net");
  EXPECT_FALSE(Orca::BoMode::YouGameHostsAllowed());
  EXPECT_FALSE(Orca::BoMode::OnlineHostsAllowed());

  // A server of anyone's, even one the rule for her servers takes.
  SetHosts("127.0.0.1", "http://127.0.0.1:8080");
  EXPECT_FALSE(Orca::BoMode::YouGameHostsAllowed());

  // Either one set.
  SetHosts("", "https://brawlonline.net");
  EXPECT_FALSE(Orca::BoMode::YouGameHostsAllowed());
  SetHosts("mm.brawlonline.net", "");
  EXPECT_FALSE(Orca::BoMode::YouGameHostsAllowed());
  SetHosts("example.com", "");
  EXPECT_FALSE(Orca::BoMode::YouGameHostsAllowed());
  SetHosts("", "http://localhost:8080");
  EXPECT_FALSE(Orca::BoMode::YouGameHostsAllowed());

  // The IPv6 listener set on its own.
  SetHosts("", "");
  Config::SetCurrent(Config::ONLINE_MM_HOST6, std::string("mm6.brawlonline.net"));
  EXPECT_FALSE(Orca::BoMode::YouGameHostsAllowed());
  Config::SetCurrent(Config::ONLINE_MM_HOST6, std::string(""));
  EXPECT_TRUE(Orca::BoMode::YouGameHostsAllowed());

  // The dev server is a host too.
  Config::SetCurrent(Config::ONLINE_USE_DEV_SERVER, true);
  EXPECT_FALSE(Orca::BoMode::YouGameHostsAllowed());
  Config::SetCurrent(Config::ONLINE_USE_DEV_SERVER, false);

  SetHosts("127.0.0.1", "");
  Orca::BoMode::OnHardwareInit();
  EXPECT_EQ(s_resets, 0);
  EXPECT_FALSE(Orca::BoMode::Online());
}

// Off the YouGame network, empty hosts are what they always were: not set, offline.
TEST_F(OrcaBrawlOnlineYouGame, OffTheNetworkEmptyHostsStayOffline)
{
  Orca::BoMode::SetYouGameNetForTests(false);
  SetHosts("", "");
  EXPECT_FALSE(Orca::BoMode::OnlineHostsAllowed());
  Orca::BoMode::OnHardwareInit();
  EXPECT_EQ(s_resets, 0);
}

#endif  // ORCA_BO_SERVERS_HERS

// The build decides when tests don't.
TEST(OrcaBrawlOnlineYouGameBuild, NetworkFollowsTheBuild)
{
  Orca::BoMode::SetYouGameNetForTests(std::nullopt);
#ifdef ORCA_BO_YOUGAME
  EXPECT_TRUE(Orca::BoMode::YouGameNet());
#else
  EXPECT_FALSE(Orca::BoMode::YouGameNet());
#endif
  Orca::BoMode::SetYouGameNetForTests(true);
  EXPECT_TRUE(Orca::BoMode::YouGameNet());
#ifndef ORCA_BO_SERVERS_HERS
  // ORCA_BO_SERVERS=yougame: accounts, rooms, spectating and friends follow the network.
  EXPECT_TRUE(Orca::BoMode::YouGameServices());
#endif
  Orca::BoMode::SetYouGameNetForTests(false);
  EXPECT_FALSE(Orca::BoMode::YouGameNet());
  EXPECT_FALSE(Orca::BoMode::YouGameServices());
  Orca::BoMode::SetYouGameNetForTests(std::nullopt);
}

// ---- The code and the name ----

// Fixed values: the hash is FNV-1a-64, the same on every platform and build.
TEST(OrcaBrawlOnlineYouGameIdentity, ConnectCodeIsStable)
{
  using Orca::BoMode::YouGameConnectCode;
  EXPECT_EQ(YouGameConnectCode("Ada", "p_123"), "ADAX#112");
  EXPECT_EQ(YouGameConnectCode("Player", "p_00000001"), "PLAY#883");
  // Only ASCII letters count: the digits, the space and the e with diaeresis are skipped.
  EXPECT_EQ(YouGameConnectCode("Zo\xc3\xab 99", "abc"), "ZOXX#931");
  EXPECT_EQ(YouGameConnectCode("", "x"), "XXXX#271");
  EXPECT_EQ(YouGameConnectCode("bob", ""), "BOBX#37");
  EXPECT_EQ(YouGameConnectCode("abcdefgh", "p_123"), "ABCD#112");
  // The same id, the same number; the name only picks the letters.
  EXPECT_EQ(YouGameConnectCode("Grace", "p_123"), "GRAC#112");
}

// mod 1000 = 0 is not a code the core takes: another number from the same hash.
TEST(OrcaBrawlOnlineYouGameIdentity, ConnectCodeNeverEndsInZero)
{
  // FNV-1a-64("p191") = 13270333556461851000.
  EXPECT_EQ(Orca::BoMode::YouGameConnectCode("Ada", "p191"), "ADAX#487");
}

// Every code is already canonical under the core's own rule.
TEST(OrcaBrawlOnlineYouGameIdentity, ConnectCodePassesNormalizeConnectCode)
{
  const char* const names[] = {"", "a", "Ada", "Zo\xc3\xab", "1234", "abcdefgh", "\xe5\xa4\xaa"};
  for (const char* name : names)
  {
    for (int i = 0; i < 3000; ++i)
    {
      const std::string id = "p" + std::to_string(i);
      const std::string code = Orca::BoMode::YouGameConnectCode(name, id);
      const auto canon = Online::Rooms::NormalizeConnectCode(code);
      ASSERT_TRUE(canon.has_value()) << code;
      EXPECT_EQ(*canon, code);
      EXPECT_LE(code.size(), Online::Rooms::MAX_CONNECT_CODE_LEN);
    }
  }
}

TEST(OrcaBrawlOnlineYouGameIdentity, DisplayName)
{
  using Orca::BoMode::YouGameDisplayName;
  EXPECT_EQ(YouGameDisplayName("Ada"), "Ada");
  EXPECT_EQ(YouGameDisplayName("  Ada  "), "Ada");
  EXPECT_EQ(YouGameDisplayName(""), "Player");
  EXPECT_EQ(YouGameDisplayName("   "), "Player");
  // At most 15.
  EXPECT_EQ(YouGameDisplayName("abcdefghijklmnopqrstuvwxyz"), "abcdefghijklmno");
  EXPECT_EQ(YouGameDisplayName("abcdefghijklmn o"), "abcdefghijklmn");
  // Characters, not bytes: 15 three-byte characters fit, the 16th does not.
  std::string jp;
  for (int i = 0; i < 16; ++i)
    jp += "\xe5\xa4\xaa";
  EXPECT_EQ(YouGameDisplayName(jp), jp.substr(0, 45));
  // A character outside the BMP takes two of the game's units, and is never cut in half.
  EXPECT_EQ(YouGameDisplayName("abcdefghijklmn\xf0\x9f\x98\x80"), "abcdefghijklmn");
  EXPECT_EQ(YouGameDisplayName("abcdefghijklm\xf0\x9f\x98\x80z"), "abcdefghijklm\xf0\x9f\x98\x80");
  // Control characters and bytes that are not UTF-8 go.
  EXPECT_EQ(YouGameDisplayName("A\nd\x01" "a\x7f"), "Ada");
  EXPECT_EQ(YouGameDisplayName("A\xff" "d\xc3" "a"), "Ada");
  EXPECT_EQ(YouGameDisplayName("\xc0\x80" "Ada"), "Ada");
}

// ---- The hello ----

TEST(OrcaBrawlOnlineYouGameIdentity, UserFromHello)
{
  const auto user = Orca::BoMode::YouGameUserFromHello(HelloResult("p_123", "Ada", "acc_9"));
  ASSERT_TRUE(user.has_value());
  EXPECT_EQ(user->uid, "yg:p_123");
  EXPECT_EQ(user->display_name, "Ada");
  EXPECT_EQ(user->connect_code, "ADAX#112");

  // Signed out: no account (null, empty, or none at all).
  EXPECT_FALSE(Orca::BoMode::YouGameUserFromHello(HelloResult("p_123", "Ada", std::nullopt)));
  EXPECT_FALSE(Orca::BoMode::YouGameUserFromHello(HelloResult("p_123", "Ada", std::string())));
  picojson::object no_account = HelloResult("p_123", "Ada", "acc_9");
  no_account.erase("account");
  EXPECT_FALSE(Orca::BoMode::YouGameUserFromHello(no_account));
  // What the Orca runtime's gate leaves of a hello: the room only.
  picojson::object room_only;
  room_only["room"] = picojson::value("abcdef12");
  EXPECT_FALSE(Orca::BoMode::YouGameUserFromHello(room_only));

  // No usable id.
  EXPECT_FALSE(Orca::BoMode::YouGameUserFromHello(HelloResult("", "Ada", "acc_9")));
  EXPECT_FALSE(Orca::BoMode::YouGameUserFromHello(HelloResult("p 1", "Ada", "acc_9")));
  EXPECT_FALSE(Orca::BoMode::YouGameUserFromHello(HelloResult("p\xc3\xab", "Ada", "acc_9")));
  EXPECT_FALSE(Orca::BoMode::YouGameUserFromHello(
      HelloResult(std::string(Orca::BoMode::YOUGAME_ID_MAX + 1, 'a'), "Ada", "acc_9")));
  EXPECT_TRUE(Orca::BoMode::YouGameUserFromHello(
      HelloResult(std::string(Orca::BoMode::YOUGAME_ID_MAX, 'a'), "Ada", "acc_9")));

  // No name: "Player", and the code's letters are XXXX.
  picojson::object nameless = HelloResult("p_123", "", "acc_9");
  nameless["player"].get<picojson::object>().erase("name");
  const auto anon = Orca::BoMode::YouGameUserFromHello(nameless);
  ASSERT_TRUE(anon.has_value());
  EXPECT_EQ(anon->display_name, "Player");
  EXPECT_EQ(anon->connect_code, "XXXX#112");
}

// ---- user.json ----

TEST(OrcaBrawlOnlineYouGameIdentity, UserJsonContents)
{
  Orca::BoMode::YouGameUser user;
  user.uid = "yg:p_123";
  user.display_name = "Ada";
  user.connect_code = "ADAX#112";
  const std::string json = Orca::BoMode::YouGameUserJson(user);
  EXPECT_EQ(json, R"({"connectCode":"ADAX#112","displayName":"Ada","latestVersion":"",)"
                  R"("playKey":"","uid":"yg:p_123"})");
  const picojson::object o = Parse(json);
  EXPECT_EQ(o.size(), 5u);
  EXPECT_EQ(Str(o, "uid"), "yg:p_123");
  EXPECT_EQ(Str(o, "displayName"), "Ada");
  EXPECT_EQ(Str(o, "connectCode"), "ADAX#112");
  EXPECT_EQ(Str(o, "playKey"), "");
  EXPECT_EQ(Str(o, "latestVersion"), "");
}

#ifndef ORCA_BO_SERVERS_HERS
// YouGame's services (ORCA_BO_SERVERS=yougame). A hers build compiles these tests out: its gate is
// the rule for the core's servers, and its user.json is the launcher's.
// The hello writes user.json, which the core's User reads as a logged-in player with no lookup.
TEST_F(OrcaBrawlOnlineYouGame, HelloWritesUserJson)
{
  s_reply = OkReply(HelloResult("p_123", "Ada Lovelace-Byron", "acc_9"));
  Orca::BoMode::YouGameIdentity();
  const picojson::object o = Parse(ReadUserJson());
  EXPECT_EQ(Str(o, "uid"), "yg:p_123");
  EXPECT_EQ(Str(o, "displayName"), "Ada Lovelace-By");
  EXPECT_EQ(Str(o, "connectCode"), "ADAL#112");
  EXPECT_EQ(Str(o, "playKey"), "");
  EXPECT_EQ(Str(o, "latestVersion"), "");
  // No temporary file left beside it.
  EXPECT_FALSE(File::Exists(File::GetTempFilenameForAtomicWrite(UserJson())));

  // With AccountsUrl empty (the gate's), User takes the file as it is and looks nothing up.
  SetHosts("", "");
  ASSERT_EQ(Config::GetAccountsUrl(), "");
  Online::User offline_user(UserJson(), Config::GetAccountsUrl());
  ASSERT_TRUE(offline_user.AttemptLogin());
  EXPECT_EQ(offline_user.GetUserInfo().uid, "yg:p_123");
  EXPECT_EQ(offline_user.GetUserInfo().connect_code, "ADAL#112");
  EXPECT_EQ(offline_user.GetAppState(), Online::AppState::LoggedIn);
  EXPECT_EQ(offline_user.GetFetchStatus(), Online::UserFetchStatus::NotFetched);

  // Another player's hello replaces it whole.
  s_reply = OkReply(HelloResult("q_7", "Grace", "acc_2"));
  Orca::BoMode::YouGameIdentity();
  const picojson::object again = Parse(ReadUserJson());
  EXPECT_EQ(Str(again, "uid"), "yg:q_7");
  EXPECT_EQ(Str(again, "displayName"), "Grace");
}

// Signed out, refused or unanswered: no user.json.
TEST_F(OrcaBrawlOnlineYouGame, SignedOutHelloDeletesUserJson)
{
  s_reply = OkReply(HelloResult("p_123", "Ada", "acc_9"));
  Orca::BoMode::YouGameIdentity();
  ASSERT_TRUE(File::Exists(UserJson()));
  s_reply = OkReply(HelloResult("p_123", "Ada", std::nullopt));
  Orca::BoMode::YouGameIdentity();
  EXPECT_FALSE(File::Exists(UserJson()));
  // Already gone: still fine.
  Orca::BoMode::YouGameIdentity();
  EXPECT_FALSE(File::Exists(UserJson()));

  s_reply = OkReply(HelloResult("p_123", "Ada", "acc_9"));
  Orca::BoMode::YouGameIdentity();
  ASSERT_TRUE(File::Exists(UserJson()));
  picojson::object refused;
  refused["ok"] = picojson::value(false);
  refused["error"] = picojson::value("refused");
  s_reply = refused;
  Orca::BoMode::YouGameIdentity();
  EXPECT_FALSE(File::Exists(UserJson()));

  s_reply = OkReply(HelloResult("p_123", "Ada", "acc_9"));
  Orca::BoMode::YouGameIdentity();
  ASSERT_TRUE(File::Exists(UserJson()));
  s_reply.reset();
  Orca::BoMode::YouGameIdentity();
  EXPECT_FALSE(File::Exists(UserJson()));
}

// Off BO mode or off the YouGame network the file is not Orca's to touch.
TEST_F(OrcaBrawlOnlineYouGame, IdentityOnlyOnTheNetwork)
{
  ASSERT_TRUE(File::CreateFullPath(File::GetUserPath(D_ONLINE_IDX)));
  ASSERT_TRUE(File::WriteStringToFile(UserJson(), "{}"));
  s_reply = OkReply(HelloResult("p_123", "Ada", std::nullopt));
  Orca::BoMode::SetYouGameNetForTests(false);
  Orca::BoMode::YouGameIdentity();
  EXPECT_EQ(ReadUserJson(), "{}");
  Orca::BoMode::SetYouGameNetForTests(true);
  Orca::BoMode::SetEnabledForTests(false);
  Orca::BoMode::YouGameIdentity();
  EXPECT_EQ(ReadUserJson(), "{}");
  // No bridge in a test without the fake: left as it is.
  Orca::BoMode::SetEnabledForTests(true);
  Orca::BoMode::SetHelloCallForTests(nullptr);
  Orca::BoMode::YouGameIdentity();
  EXPECT_EQ(ReadUserJson(), "{}");
}

#endif  // ORCA_BO_SERVERS_HERS

#ifdef ORCA_BO_YOUGAME
// ---- The stubs in place of the core's matchmaking and rooms ----

// The modes this build doesn't queue end at once, from the client side (the queue itself:
// BrawlOnlineYgNetTest.cpp), and so does Direct with no code. Nothing is sent to the app.
TEST(OrcaBrawlOnlineYouGameStubs, MatchmakingEndsModesNotInThisBuild)
{
  using Online::Matchmaking;
  for (const auto mode : {Matchmaking::Mode::Teams, Matchmaking::Mode::Party,
                          Matchmaking::Mode::Twos, Matchmaking::Mode::Direct})
  {
    Matchmaking mm(nullptr);
    EXPECT_EQ(mm.GetState(), Matchmaking::State::Idle);
    Matchmaking::SearchSettings settings;
    settings.mode = mode;
    mm.FindMatch(settings);
    EXPECT_EQ(mm.GetState(), Matchmaking::State::ErrorEncountered);
    EXPECT_FALSE(mm.IsSearching());
    EXPECT_EQ(mm.GetErrorSource(), Matchmaking::ErrorSource::Client);
    EXPECT_EQ(mm.GetErrorMessage(), mode == Matchmaking::Mode::Direct ?
                                        "Enter the other player's code" :
                                        "Not in this test build");
    EXPECT_FALSE(mm.GetMatch().has_value());
    EXPECT_FALSE(mm.TakeLink().IsOpen());
    EXPECT_EQ(mm.GetSearchSettings().mode, mode);
  }
  // The core's own helpers, unchanged.
  EXPECT_STREQ(Matchmaking::ModeName(Matchmaking::Mode::Ranked), "ranked");
  EXPECT_STREQ(Matchmaking::StateName(Matchmaking::State::ErrorEncountered), "error");
  EXPECT_TRUE(Matchmaking::IsFixedRulesMode(Matchmaking::Mode::Unranked));
  EXPECT_FALSE(Matchmaking::IsFixedRulesMode(Matchmaking::Mode::Direct));
  const std::vector<u8> encoded = Matchmaking::EncodeConnectCode("A#1");
  EXPECT_EQ(encoded, (std::vector<u8>{0x82, 0x60, 0x81, 0x94, 0x82, 0x50}));
}

#ifndef ORCA_BO_SERVERS_HERS
// Orca's rooms (YgRooms.cpp): an ORCA_BO_SERVERS=yougame build only.
// No room is ever joined; create and join say why, locally.
TEST(OrcaBrawlOnlineYouGameStubs, RoomsAreLocalOnly)
{
  namespace Rooms = Online::Rooms;
  Rooms::Start();
  Rooms::Request create;
  create.op = Rooms::Op::Create;
  Rooms::Submit(create);
  Rooms::Snapshot snap = Rooms::GetSnapshot();
  EXPECT_EQ(snap.phase, Rooms::Phase::None);
  EXPECT_FALSE(snap.view.has_value());
  EXPECT_TRUE(snap.error);
  EXPECT_EQ(snap.text, "Rooms aren't in this test build");

  Rooms::Request leave;
  leave.op = Rooms::Op::Leave;
  Rooms::Submit(leave);
  snap = Rooms::GetSnapshot();
  EXPECT_FALSE(snap.error);
  EXPECT_EQ(snap.text, "");

  Rooms::Request join;
  join.op = Rooms::Op::Join;
  join.code = "abcdef";
  Rooms::Submit(join);
  const u32 serial = Rooms::GetSnapshot().serial;
  snap = Rooms::GetSnapshot();
  EXPECT_EQ(snap.phase, Rooms::Phase::None);
  EXPECT_EQ(snap.text, "Rooms aren't in this test build");
  EXPECT_EQ(snap.serial, serial);

  EXPECT_EQ(Rooms::RulesetList().state, Rooms::ListState::Failed);
  EXPECT_TRUE(Rooms::GetEmissaryUpdate().version.empty());

  Rooms::SetScreen(static_cast<u8>(Rooms::Screen::OnlineCss));
  EXPECT_EQ(Rooms::GetScreen(), Rooms::Screen::OnlineCss);
  Rooms::SetLocalLock(true, 1, 5, 2, 3);
  const picojson::object status = Rooms::Status();
  EXPECT_TRUE(status.at("reached_menus").get<bool>());
  EXPECT_EQ(status.at("lock").get<picojson::object>().at("char_kind").get<double>(), 5.0);
  EXPECT_TRUE(status.at("view").is<picojson::null>());

  picojson::object args;
  args["op"] = picojson::value("slot");
  EXPECT_EQ(Rooms::HarnessRequest(args),
            std::optional<std::string>("Rooms aren't in this test build"));
  Rooms::Submit(leave);
  Rooms::OnBoot();
  EXPECT_EQ(Rooms::GetScreen(), Rooms::Screen::Unknown);
  Rooms::Shutdown();
}
#endif  // ORCA_BO_SERVERS_HERS
#endif
