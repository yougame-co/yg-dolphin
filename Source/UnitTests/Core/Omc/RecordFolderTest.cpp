// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>

#include <gtest/gtest.h>

#include "RecordFolder.h"
#include "omc/session.h"

namespace
{
namespace fs = std::filesystem;
using namespace Omc::Test;

std::string PlayersFolder()
{
  char path[512];
  return omc_data_root(path, nullptr) ? std::string{} : std::string{path};
}
}  // namespace

TEST(OmcRecordFolder, ThisProgramHasAFreshFolderOfItsOwn)
{
  const char* const set = std::getenv("OMC_DATA_DIR");
  ASSERT_NE(set, nullptr);
  EXPECT_EQ(fs::path(set), own_record_folder.Path());
  std::error_code error;
  EXPECT_TRUE(fs::is_directory(own_record_folder.Path(), error));
  EXPECT_EQ(WhyNotThisRecordFolder(set), "");
}

TEST(OmcRecordFolder, ThePlayersFolderIsRefusedInEveryForm)
{
  EXPECT_NE(WhyNotThisRecordFolder(nullptr), "");
  EXPECT_NE(WhyNotThisRecordFolder(""), "");
  EXPECT_NE(WhyNotThisRecordFolder("records"), "");
  const std::string players = PlayersFolder();
  if (players.empty())
    GTEST_SKIP() << "no player's folder on this computer";
  // Only the names are compared. Nothing in the folder is opened or made.
  for (const char* const tail : {"", "/", "/Matches", "/Matches/../", "/../omc", "/a/b"})
    EXPECT_NE(WhyNotThisRecordFolder((players + tail).c_str()), "") << tail;
  EXPECT_EQ(WhyNotThisRecordFolder((players + "-tests").c_str()), "");
}

#ifndef _WIN32  // Making a link needs extra rights on Windows.
TEST(OmcRecordFolder, ALinkToThePlayersFolderIsRefused)
{
  const std::string players = PlayersFolder();
  std::error_code error;
  if (players.empty() || !fs::exists(players, error))
    GTEST_SKIP() << "no player's folder on this computer";
  const fs::path link = own_record_folder.Path() / "link";
  fs::create_directory_symlink(players, link, error);
  ASSERT_FALSE(error);
  EXPECT_NE(WhyNotThisRecordFolder(link.string().c_str()), "");
  EXPECT_TRUE(fs::remove(link, error));  // the link, not what it leads to
}
#endif

TEST(OmcRecordFolderDeathTest, StopsBeforeASessionInThePlayersFolder)
{
  EXPECT_EXIT(
      {
        OwnRecordFolder::Set("");
        RequireOwnRecordFolder();
        std::_Exit(0);
      },
      ::testing::ExitedWithCode(NO_OWN_RECORD_FOLDER), "Stopped before any match session");
  const std::string players = PlayersFolder();
  if (players.empty())
    return;
  EXPECT_EXIT(
      {
        OwnRecordFolder::Set(players);
        RequireOwnRecordFolder();
        std::_Exit(0);
      },
      ::testing::ExitedWithCode(NO_OWN_RECORD_FOLDER), "the player's own record folder");
}

// The real library, not only the variable: what a session saves lands in the program's own folder.
TEST(OmcRecordFolder, ASessionSavesItsRecordsThere)
{
  RequireOwnRecordFolder();
  const fs::path matches = own_record_folder.Path() / "Matches";
  const auto logs = [&] {
    int count = 0;
    std::error_code error;
    for (fs::recursive_directory_iterator at(matches, error), end; !error && at != end;
         at.increment(error))
    {
      count += at->path().filename() == "match.log";
    }
    return count;
  };
  const int before = logs();
  omc_config c{};
  c.struct_size = sizeof(c);
  c.host = 1;
  c.secret = "loopback only";
  c.secret_len = 13;
  c.profile = "test@0";
  c.build = "record folder test";
  c.input_bytes = 4;
  c.hash_every = 10;
  c.frame_us = 16683;
  c.max_prediction = 8;
  c.send = [](void*, const void*, size_t) {};
  omc_session* const session = omc_session_new(&c);
  ASSERT_NE(session, nullptr);
  omc_leave(session, "quit");
  omc_session_free(session);  // saves, and waits until the records are written
  EXPECT_EQ(logs(), before + 1);
}
