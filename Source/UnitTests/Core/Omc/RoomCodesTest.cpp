// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <string_view>

#include <gtest/gtest.h>

#include "Core/Omc/CodeMenu.h"
#include "Core/Omc/RoomCodes.h"
#include "Core/Omc/YouGameMatch.h"

namespace Omc::RoomCodes
{
TEST(OmcRoomCodes, PersonalMatchCodeTakesSixToTwelveLettersOnKeyboardAndPad)
{
  EXPECT_EQ(CupCode(" kFq-b Tx "), "KFQBTX");
  EXPECT_EQ(CupCode("kfqb-txwz"), "KFQBTXWZ");
  EXPECT_EQ(CupCode("KFQBTXW"), "KFQBTXW");
  EXPECT_EQ(CupCode("KFQB-TXWZ-BCDF"), "KFQBTXWZBCDF");
  for (const auto* bad : {"", "KFQB", "KFQBT", "KFQBTXWZBCDFG", "KFQBTXY", "KFQBTY", "KFQBT1",
                          "KFQ#TX", "KFQATX"})
    EXPECT_TRUE(CupCode(bad).empty());
  JoinPanel::CodeMenu field;
  field.cup = true;
  EXPECT_EQ(field.Keys(), CUP_LETTERS);
  EXPECT_EQ(field.Shown(), "___-___");
  const std::string_view whole = "KFQBTXWZBCDF";
  for (char c : whole)
  {
    EXPECT_FALSE(field.Append('-'));  // Pasted separators change nothing.
    EXPECT_FALSE(field.Append(' '));
    ASSERT_TRUE(field.Append(field.Keys()[field.Keys().find(c)]));
    EXPECT_EQ(field.Complete(),
              field.text.size() < CUP_MIN ? "" : whole.substr(0, field.text.size()));
  }
  EXPECT_FALSE(field.Append('Z'));
  for (const auto* shown : {"KFQB-TXWZ-BCDF", "KFQB-TXWZ-BCD", "KFQB-TXWZ-BC", "KFQB-TXWZ-B",
                            "KFQB-TXWZ", "KFQB-TXW", "KFQ-BTX", "KFQ-BT_", "KFQ-B__"})
  {
    EXPECT_EQ(field.Shown(), shown);
    field.Erase();
  }
  EXPECT_TRUE(field.Complete().empty());
}

TEST(OmcRoomCodes, BothRoomAlphabets)
{
  EXPECT_EQ(RoomCode("YKFB"), "YKFB");
  EXPECT_EQ(RoomCode("KFQB"), "KFQB");
  EXPECT_EQ(RoomCode(" yKfb "), "YKFB");
  EXPECT_EQ(RoomCode("kfqb"), "KFQB");
  for (const auto* text : {"", "    ", "KF7B", "KAFB", "KYFB", "KFB", "YKFBZ", "K FB",
                           "KFBZ\n", "abc123"})
  {
    EXPECT_TRUE(RoomCode(text).empty());
    EXPECT_EQ(Join(text), Result::InvalidRoom);
  }
  EXPECT_TRUE(RoomCode(std::string_view("KF\0B", 4)).empty());
}

TEST(OmcRoomCodes, WholeFriendCode)
{
  EXPECT_EQ(FriendCode("a#1"), "A#1");
  EXPECT_EQ(FriendCode(" name#123 "), "NAME#123");
  EXPECT_EQ(FriendCode("ABCD#1234"), "ABCD#1234");
  for (const auto* text : {"", "ABCD", "#123", "A#", "ABCDE#123", "ABCD#12345", "A#0",
                           "A#01", "AB#1#2", "AB 1", "A2#1", "A#1\n", "A#-1"})
  {
    EXPECT_TRUE(FriendCode(text).empty());
    EXPECT_EQ(Direct(text), Result::InvalidFriend);
  }
  EXPECT_TRUE(FriendCode(std::string_view("A#1\0", 4)).empty());
}

TEST(OmcRoomCodes, DirectKeypadChangesFromLettersToNumbersAndBack)
{
  JoinPanel::CodeMenu field;
  field.direct = true;
  EXPECT_FALSE(field.Append('#'));
  EXPECT_FALSE(field.Append('1'));
  for (char c : std::string_view("play"))
    ASSERT_TRUE(field.Append(c));
  EXPECT_FALSE(field.Append('A'));
  EXPECT_TRUE(field.Complete().empty());
  ASSERT_EQ(field.Keys()[field.cursor], '#');
  ASSERT_TRUE(field.Append(field.Keys()[field.cursor]));
  EXPECT_TRUE(field.Complete().empty());
  EXPECT_FALSE(field.Append('0'));
  EXPECT_FALSE(field.Append('P'));
  ASSERT_TRUE(field.Append(field.Keys()[field.cursor]));
  EXPECT_EQ(field.Complete(), "PLAY#1");
  for (char c : std::string_view("234"))
    ASSERT_TRUE(field.Append(c));
  EXPECT_EQ(field.Complete(), "PLAY#1234");
  EXPECT_FALSE(field.Append('5'));
  for (int i = 0; i < 5; ++i)
    field.Erase();
  EXPECT_EQ(field.Keys()[field.cursor], '#');
  EXPECT_TRUE(field.Complete().empty());
  EXPECT_EQ(Words(FromError("code_required")), "Open your connect code first.");
}

TEST(OmcRoomCodes, TheArrowsReachBackAboveTheFirstRow)
{
  using Menu = JoinPanel::CodeMenu;
  for (const bool cup : {false, true})
  {
    for (int column = 0; column < Menu::COLUMNS; ++column)
    {
      Menu field;
      field.cup = cup;
      field.cursor = column;
      field.Move(0, -1);
      EXPECT_EQ(field.cursor, -1);
      field.Move(0, 1);
      EXPECT_EQ(field.cursor, 0);
    }
  }
  Menu field;
  field.cursor = -1;
  field.Move(0, -1);
  EXPECT_EQ(field.cursor, field.OkKey());
  field.cursor = -1;
  field.Move(1, 0);
  EXPECT_EQ(field.cursor, 0);
  // From every key, Up alone gets there.
  for (int key = 0; key <= field.OkKey(); ++key)
  {
    field.cursor = key;
    for (int i = 0; i < 6 && field.cursor >= 0; ++i)
      field.Move(0, -1);
    EXPECT_EQ(field.cursor, -1) << key;
  }
  // Typing goes on with the code: the next Enter must not leave the page.
  ASSERT_TRUE(field.Append('K'));
  EXPECT_EQ(field.cursor, 0);
  field.cursor = -1;
  field.Erase();
  EXPECT_EQ(field.cursor, 0);
}

TEST(OmcRoomCodes, FinderMustConfirmTheTypedMeeting)
{
  const auto room = R"({"room":"abcd12","room_code":"YKFB","create_room":true})";
  EXPECT_TRUE(YouGame::MeetsForTests(OnlineMode::Room, {}, room));
  EXPECT_TRUE(YouGame::MeetsForTests(OnlineMode::Room, RoomCode("ykfb"), room));
  EXPECT_FALSE(YouGame::MeetsForTests(OnlineMode::Room, RoomCode("kfqb"), room));
  const auto code = FriendCode("abcd#1234");
  EXPECT_TRUE(YouGame::MeetsForTests(OnlineMode::Direct, code,
                                     R"({"room":"abcd12","mode":"unranked","direct_code":true})"));
  EXPECT_FALSE(YouGame::MeetsForTests(OnlineMode::Direct, code,
                                      R"({"room":"abcd12","mode":"unranked","direct":true})"));
}

TEST(OmcRoomCodes, NotFoundCanReturnToTyping)
{
  EXPECT_EQ(FromError("no_room"), Result::NotFound);
  EXPECT_EQ(Words(Result::NotFound), "Room not found.");
  EXPECT_EQ(FromError("room_full"), Result::Full);
  EXPECT_EQ(FromError("expired"), Result::Expired);
  EXPECT_EQ(FromError("search_unavailable"), Result::Unavailable);
  EXPECT_EQ(FromError("waiting"), Result::Waiting);
  EXPECT_EQ(FromError("own_code"), Result::Own);
  EXPECT_EQ(FromError("signedOut"), Result::SignIn);
  EXPECT_EQ(FromError("bad_code"), Result::InvalidFriend);
  EXPECT_EQ(FromError("unexpected"), Result::Unavailable);
}

TEST(OmcRoomCodes, NoApp)
{
  ResetOwnCode();
  EXPECT_TRUE(YouGame::OwnCode().empty());
  PollOwnCode();
  EXPECT_EQ(OwnStatus(), Result::Unavailable);
  ResetOwnCode();
  EXPECT_TRUE(YouGame::OwnCode().empty());
}
}  // namespace Omc::RoomCodes
