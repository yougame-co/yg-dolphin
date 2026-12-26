// Copyright 2023 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
// Based on gtest_main.cc

#include "Common/MsgHandler.h"
#include "Core/Omc/RecordFolder.h"

#include "gtest/gtest.h"

namespace
{
bool TestMsgHandler(const char* caption, const char* text, bool yes_no, Common::MsgType style)
{
  fmt::print(stderr, "{}\n", text);
  ADD_FAILURE();
  // Return yes to any question (we don't need Dolphin to break on asserts)
  return true;
}

// No test may put match records into the folder of this computer's player.
class RecordFolderListener : public ::testing::EmptyTestEventListener
{
  void OnTestStart(const ::testing::TestInfo&) override { Omc::Test::RequireOwnRecordFolder(); }
};
}  // namespace

int main(int argc, char** argv)
{
  fmt::print(stderr, "Running main() from UnitTestsMain.cpp\n");
  Common::RegisterMsgAlertHandler(TestMsgHandler);

  ::testing::InitGoogleTest(&argc, argv);
  ::testing::UnitTest::GetInstance()->listeners().Append(new RecordFolderListener);
  return RUN_ALL_TESTS();
}
