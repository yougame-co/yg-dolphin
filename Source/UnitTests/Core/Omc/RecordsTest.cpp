// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <string>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gtest/gtest.h>

#include "Common/FileUtil.h"
#include "Common/ScopeGuard.h"
#include "Common/StringUtil.h"
#include "Core/Omc/Records.h"
#include "Core/Orca/UX/ControllerSource.h"
#include "Core/Orca/UX/Controllers.h"
#include "InputCommon/GCPadStatus.h"

using namespace Omc::Records;

namespace
{
// 2026-12-08 01:02:03 UTC.
constexpr std::time_t WHEN = 1796691723;

struct Args
{
  explicit Args(std::vector<std::string> words) : strings(std::move(words))
  {
    for (std::string& s : strings)
      pointers.push_back(s.data());
  }
  std::vector<std::string> Left() const { return {pointers.begin(), pointers.end()}; }
  std::vector<std::string> strings;
  std::vector<char*> pointers;
};
}  // namespace

TEST(OmcRecords, DefaultPathIsBesideTheUserFolder)
{
  EXPECT_EQ(DefaultPath("/data/game/User/", "room-42_a", WHEN),
            "/data/game/Online/Records/20261208-010203-room-42_a.omr");
  EXPECT_EQ(DefaultPath("/data/game/User", "", WHEN),
            "/data/game/Online/Records/20261208-010203-local.omr");
  // Windows separators, and a room with characters no file name should carry.
  EXPECT_EQ(DefaultPath("C:\\Games\\P+\\User\\", "a/b..c d", WHEN),
            "C:\\Games\\P+/Online/Records/20261208-010203-a_b__c_d.omr");
  EXPECT_EQ(DefaultPath("User/", "", WHEN), "./Online/Records/20261208-010203-local.omr");
  EXPECT_EQ(DefaultPath("/User", "", WHEN), "/Online/Records/20261208-010203-local.omr");
  // At most 64 characters of the room.
  const std::string path = DefaultPath("/d/User", std::string(100, 'r'), WHEN);
  EXPECT_EQ(path, "/d/Online/Records/20261208-010203-" + std::string(64, 'r') + ".omr");
}

TEST(OmcRecords, ListingRecordsStayInsideTheWritableProfile)
{
  const std::string temp = File::CreateTempDir();
  ASSERT_FALSE(temp.empty());
  Common::ScopeGuard cleanup([&] { EXPECT_TRUE(File::DeleteDirRecursively(temp)); });
  constexpr std::string_view listing = "project-rollback@12345678-1234-1234-1234-123456789abc";
  for (const std::string_view root : {"agentud/x", "AppData/Roaming/YouGame Staging"})
  {
    const std::string parent = fmt::format("{}/{}/orca/user-listings", temp, root);
    const std::string profile = fmt::format("{}/{}", parent, listing);
    ASSERT_TRUE(File::CreateDirs(profile));
    // The launcher grants the listing only. Block the old destination without changing ACLs.
    ASSERT_TRUE(File::WriteStringToFile(parent + "/Online", "occupied"));
    std::vector<std::string> users{profile, profile + "/"};
#ifdef _WIN32
    users.push_back(ReplaceAll(profile, "/", "\\"));
    users.push_back(parent + "\\" + std::string(listing) + "\\");
#endif
    for (const auto& user : users)
    {
      const auto path = DefaultPath(user, "zdquebzk", WHEN);
      EXPECT_EQ(ReplaceAll(path, "\\", "/"),
                profile + "/Online/Records/20261208-010203-zdquebzk.omr");
      ASSERT_TRUE(File::CreateFullPath(path));
      ASSERT_TRUE(File::WriteStringToFile(path, "record"));
      EXPECT_TRUE(File::IsFile(path));
    }
  }
}

TEST(OmcRecords, TakesTheReplayArgument)
{
  std::string error;
  Args separate({"orca", "-u", "/x/User", "--omc-replay", "/r/a.omr", "-e", "boot.dol"});
  EXPECT_EQ(TakeReplayArgument(&separate.pointers, &error), "/r/a.omr");
  EXPECT_EQ(separate.Left(), (std::vector<std::string>{"orca", "-u", "/x/User", "-e", "boot.dol"}));

  Args joined({"orca", "--omc-replay=/r/b c.omr", "-e", "boot.dol"});
  EXPECT_EQ(TakeReplayArgument(&joined.pointers, &error), "/r/b c.omr");
  EXPECT_EQ(joined.Left(), (std::vector<std::string>{"orca", "-e", "boot.dol"}));

  Args none({"orca", "-e", "boot.dol", "--", "--omc-replay", "x.omr"});
  EXPECT_EQ(TakeReplayArgument(&none.pointers, &error), "");
  EXPECT_EQ(none.pointers.size(), 6u);

  // Not --omc-replayed or any other option that only starts the same.
  Args other({"orca", "--omc-replayed", "x"});
  EXPECT_EQ(TakeReplayArgument(&other.pointers, &error), "");
}

TEST(OmcRecords, RefusesAReplayArgumentWithoutOneFile)
{
  for (const std::vector<std::string>& words :
       {std::vector<std::string>{"orca", "--omc-replay"},
        std::vector<std::string>{"orca", "--omc-replay", "-e", "boot.dol"},
        std::vector<std::string>{"orca", "--omc-replay="},
        std::vector<std::string>{"orca", "--omc-replay", "a.omr", "--omc-replay=b.omr"}})
  {
    Args args(words);
    std::string error;
    EXPECT_FALSE(TakeReplayArgument(&args.pointers, &error).has_value());
    EXPECT_FALSE(error.empty());
  }
}

TEST(OmcRecords, ReplayMenusReachTheStageSelect)
{
  EXPECT_NE(REPLAY_MENUS.find("@scBoot"), std::string_view::npos);
  EXPECT_NE(REPLAY_MENUS.find("@scSelStage 60 63 1 A"), std::string_view::npos);
  EXPECT_EQ(REPLAY_MENUS.back(), '\n');
}

TEST(OmcRecords, ReadsTheAppsPadLines)
{
  using namespace Orca::UX;
  // Seat 2's pad first, as JSON may order it; A and Start held, stick up-right, L pulled all the way.
  const auto s = ParsePadsLine(
      R"(yg-pads {"seq":7,"t":1234,"hs":99.5,"pads":[)"
      R"({"slot":1,"id":"p2","name":"Pad","kind":"ps","b":8192,"lx":0,"ly":0,"rx":0,"ry":0,"lt":0,"rt":0,"familyIndex":0},)"
      R"({"slot":0,"id":"p1","name":"Pad","kind":"xbox","b":4112,"lx":32767,"ly":32767,"rx":0,"ry":-32768,"lt":255,"rt":0,"familyIndex":0}]})"
      "\r");
  ASSERT_TRUE(s.has_value());
  EXPECT_EQ(s->sequence, 7u);
  EXPECT_TRUE(s->held);
  EXPECT_FALSE(s->owned);
  ASSERT_EQ(s->pads.size(), 2u);
  EXPECT_EQ(s->pads[0].index, 0);
  EXPECT_EQ(s->pads[0].seat, 0);
  EXPECT_EQ(s->pads[1].index, 1);

  const GCPadStatus p1 = MapStandardPad(s->pads[0]);
  EXPECT_EQ(p1.button & (PAD_BUTTON_A | PAD_BUTTON_START | PAD_TRIGGER_L),
            PAD_BUTTON_A | PAD_BUTTON_START | PAD_TRIGGER_L);
  EXPECT_EQ(p1.button & PAD_BUTTON_B, 0);
  EXPECT_GT(p1.stickX, 250);
  EXPECT_GT(p1.stickY, 250);  // the relay's up is the GameCube's up
  EXPECT_LT(p1.substickY, 5);
  EXPECT_EQ(p1.triggerLeft, 255);
  // B on the relay (bit 0x2000, the east button) is the GameCube's X.
  EXPECT_NE(MapStandardPad(s->pads[1]).button & PAD_BUTTON_X, 0);

  // The first seat is the local player's, and a held line never goes stale.
  const auto choice = ChooseLocalPad(*s, 60'000);
  ASSERT_TRUE(choice.has_value());
  EXPECT_FALSE(choice->neutral);
  EXPECT_EQ(choice->index, 0);

  const auto none = ParsePadsLine(R"(yg-pads {"seq":8,"t":1300,"pads":[]})");
  ASSERT_TRUE(none.has_value());
  EXPECT_FALSE(ChooseLocalPad(*none, 0).has_value());
}

TEST(OmcRecords, RefusesBadPadLines)
{
  using Orca::UX::ParsePadsLine;
  constexpr const char* PAD = R"({"slot":0,"b":0,"lx":0,"ly":0,"rx":0,"ry":0,"lt":0,"rt":0})";
  EXPECT_TRUE(ParsePadsLine(std::string("yg-pads {\"seq\":1,\"pads\":[") + PAD + "]}").has_value());
  for (const std::string line :
       {std::string("yg-controls {\"seq\":1,\"pads\":[]}"), std::string("yg-pads {"),
        std::string("yg-pads {\"pads\":[]}"), std::string("yg-pads {\"seq\":1.5,\"pads\":[]}"),
        std::string("yg-pads {\"seq\":1,\"pads\":[") + PAD + "," + PAD + "]}",
        std::string(R"(yg-pads {"seq":1,"pads":[{"slot":4,"b":0,"lx":0,"ly":0,"rx":0,"ry":0,"lt":0,"rt":0}]})"),
        std::string(R"(yg-pads {"seq":1,"pads":[{"slot":0,"b":0,"lx":40000,"ly":0,"rx":0,"ry":0,"lt":0,"rt":0}]})"),
        std::string(R"(yg-pads {"seq":1,"pads":[{"slot":0,"b":0,"lx":0,"ly":0,"rx":0,"ry":0,"lt":256,"rt":0}]})"),
        std::string(R"(yg-pads {"seq":1,"pads":[{"slot":0,"b":0,"lx":0,"ly":0,"rx":0,"ry":0,"lt":0}]})")})
  {
    EXPECT_FALSE(ParsePadsLine(line).has_value()) << line;
  }
}

TEST(OmcRecords, TheControllerInUsePlaysFirst)
{
  using namespace Orca::UX;
  AppPadOrder order;
  int seq = 0;
  // One pad as the relay writes it; the local player's pick is the slot of the first.
  const auto pad = [](const char* id, int slot, int b, int lx = 0) {
    return fmt::format(
        R"({{"slot":{0},"id":"{1}","name":"Pad {1}","b":{2},"lx":{3},"ly":0,"rx":0,"ry":0,"lt":0,"rt":0}})",
        slot, id, b, lx);
  };
  const auto pick = [&](const std::vector<std::string>& pads) {
    auto s = ParsePadsLine(
        fmt::format(R"(yg-pads {{"seq":{},"pads":[{}]}})", ++seq, fmt::join(pads, ",")));
    EXPECT_TRUE(s.has_value());
    order.Arrange(&*s);
    for (const StandardPad& p : s->pads)
      EXPECT_EQ(p.seat, p.index);
    const auto choice = ChooseLocalPad(*s, 0);
    return choice ? choice->index : -1;
  };
  constexpr int A = 0x1000;

  // Nothing pressed yet: the lowest seat, though pad 2 was plugged in with its stick held.
  EXPECT_EQ(pick({pad("p1", 0, 0), pad("p2", 1, 0, 20000)}), 0);
  // A keyboard beside idle pads plays while a key or a direction is held, and only then.
  EXPECT_EQ(pick({pad("p1", 0, 0), pad("p2", 1, 0), pad("virtual", 2, A)}), 2);
  EXPECT_EQ(pick({pad("p1", 0, 0), pad("p2", 1, 0), pad("virtual", 2, 0, -32768)}), 2);
  EXPECT_EQ(pick({pad("p1", 0, 0), pad("p2", 1, 0), pad("virtual", 2, 0)}), 0);
  // The pad pressed last plays, and goes on playing once it is let go.
  EXPECT_EQ(pick({pad("p1", 0, 0), pad("p2", 1, A)}), 1);
  EXPECT_EQ(pick({pad("p1", 0, 0), pad("p2", 1, 0)}), 1);
  // A small drift of the other stick is not a press; a push is.
  EXPECT_EQ(pick({pad("p1", 0, 0, 5000), pad("p2", 1, 0)}), 1);
  EXPECT_EQ(pick({pad("p1", 0, 0, 20000), pad("p2", 1, 0)}), 0);
  EXPECT_EQ(pick({pad("p1", 0, 0), pad("p2", 1, A)}), 1);
  // Both pressed on one line: the one already playing keeps it.
  EXPECT_EQ(pick({pad("p1", 0, 0), pad("p2", 1, 0)}), 1);
  EXPECT_EQ(pick({pad("p1", 0, A), pad("p2", 1, A)}), 1);
  // A line with no pads, or only the keyboard, forgets nothing; a pad that left is forgotten.
  EXPECT_EQ(pick({}), -1);
  EXPECT_EQ(pick({pad("virtual", 0, 0)}), 0);
  EXPECT_EQ(pick({pad("p1", 0, 0), pad("p2", 1, 0)}), 1);
  EXPECT_EQ(pick({pad("p1", 0, 0)}), 0);
  EXPECT_EQ(pick({pad("p1", 0, 0), pad("p2", 1, 0)}), 0);

  // The pad the player put in seat 1 keeps playing once it has been pressed, whatever else is.
  order.ReadControls(R"x(yg-controls {"first":"Pad p2 (Vendor: 045e Product: 02ea)"})x");
  EXPECT_EQ(pick({pad("p1", 0, A), pad("p2", 1, 0)}), 0);
  EXPECT_EQ(pick({pad("p1", 0, 0), pad("p2", 1, A)}), 1);
  EXPECT_EQ(pick({pad("p1", 0, A), pad("p2", 1, 0)}), 1);
  // Unchosen again: the last press decides.
  order.ReadControls(R"(yg-controls {"first":null})");
  EXPECT_EQ(pick({pad("p1", 0, 0), pad("p2", 1, 0)}), 0);
}

TEST(OmcRecords, AppPadsAreReadTheMomentTheyAreTaken)
{
  using namespace Orca::UX;
  const auto line = [](int seq, int b) {
    return fmt::format(R"(yg-pads {{"seq":{},"pads":[{{"slot":0,"b":{},"lx":0,"ly":0,"rx":0,"ry":0,"lt":0,"rt":0}}]}})",
                       seq, b);
  };
  // What YouGameMatch's TakeLineNow does on libyg's reading thread. The CPU thread's read (the same
  // cache, through Orca::Events::LocalPad) sees each line straight away: no tick, update or wait
  // runs in between.
  AcceptAppPads(ParsePadsLine(line(1, 0x1000)));
  auto pad = LatestPad();
  ASSERT_TRUE(pad.has_value());
  EXPECT_NE(pad->button & PAD_BUTTON_A, 0);
  AcceptAppPads(ParsePadsLine(line(2, 0)));
  pad = LatestPad();
  ASSERT_TRUE(pad.has_value());
  EXPECT_EQ(pad->button & PAD_BUTTON_A, 0);

  // The app gone (YouGameMatch's Update): no pads, so input falls through to the adapter.
  Snapshot none;
  none.session = "yg-pads";
  none.held = true;
  AcceptAppPads(std::move(none));
  EXPECT_FALSE(LatestPad().has_value());
}
