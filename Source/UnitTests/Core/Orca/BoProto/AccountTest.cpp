// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BoProto/Account.h"

#include <chrono>
#include <regex>
#include <string>

#include <gtest/gtest.h>

#ifdef ORCA_BRAWL_ONLINE
#include "BrawlOnline/Online/User.h"
#include "Common/FileUtil.h"
#endif

namespace
{
using namespace std::chrono_literals;
using Orca::BoProto::Account;
constexpr Account::Clock::time_point START{};
// Synthetic Node base64url, with an extra nested field and no padding.
constexpr char GOOD[] =
    "boaccount eyJ1aWQiOiJzeW50aGV0aWMiLCJwbGF5S2V5IjoiZmFrZS1vbmx5IiwiY29ubmVjdENvZGUiOiJBQSMw"
    "MCIsImRpc3BsYXlOYW1lIjoidGVzdD9-fn4iLCJsYXRlc3RWZXJzaW9uIjoiMS4yLjMiLCJleHRyYSI6eyJuYW1lIjoi"
    "YWRkZWQifX0";

void Request(Account& account)
{
  account.Begin();
  EXPECT_TRUE(account.Waiting());
  account.Offered(START);
  EXPECT_EQ(account.Agree(true, START), "orca need boaccount");
  EXPECT_TRUE(account.Agree(true, START).empty());
}

// The handoff ended without an account: back on the linked sign-in file (Legacy).
void CheckFileLogin(const Account& account)
{
  EXPECT_FALSE(account.InMemory());
  EXPECT_FALSE(account.Waiting());
  EXPECT_FALSE(account.SignedIn());
  EXPECT_TRUE(account.FellBack());
}

void CheckError(std::string_view reply, std::string_view reason)
{
  EXPECT_TRUE(std::regex_match(std::string(reply),
                               std::regex("orca boaccount error [a-z][a-z0-9_-]{0,63}")));
  EXPECT_EQ(reply, "orca boaccount error " + std::string(reason));
}

TEST(BoAccount, ExactObjectOnceAndRedactedEcho)
{
  Account account;
  Request(account);
  std::string line = GOOD;
  EXPECT_EQ(account.Command(line, START + 9500ms), "orca boaccount ok");
  EXPECT_EQ(line, "boaccount <redacted>");
  EXPECT_FALSE(account.Waiting());
  picojson::value root;
  ASSERT_TRUE(account.Take(root));
  EXPECT_EQ(root.get("extra").get("name").get<std::string>(), "added");
  EXPECT_EQ(root.get("displayName").get<std::string>(), "test?~~~");
  EXPECT_FALSE(account.Take(root));
}

TEST(BoAccount, BadBase64)
{
  for (const char* input : {"", "a", "e30=", "e3+", "e3/", "e31", "e30 more"})
  {
    Account account;
    Request(account);
    std::string line = std::string("boaccount ") + input;
    CheckError(account.Command(line, START), "bad_base64");
    EXPECT_EQ(line, "boaccount <redacted>");
    CheckFileLogin(account);
  }
}

TEST(BoAccount, BadJson)
{
  for (const char* input : {
           "eyJ1aWQiOiJtYWxmb3JtZWQi", "W10", "e30",
           "eyJ1aWQiOiJzeW50aGV0aWMiLCJwbGF5S2V5IjoiIiwiY29ubmVjdENvZGUiOiJBQSMwMCJ9",
           "eyJ1aWQiOiJzeW50aGV0aWMiLCJwbGF5S2V5IjoiZmFrZS1vbmx5IiwiY29ubmVjdENvZGUiOiJBQSMw"
           "MCJ9Z2FyYmFnZQ"})
  {
    Account account;
    Request(account);
    std::string line = std::string("boaccount ") + input;
    CheckError(account.Command(line, START), "bad_json");
    EXPECT_EQ(line, "boaccount <redacted>");
    CheckFileLogin(account);
    picojson::value root;
    EXPECT_FALSE(account.Take(root));
  }
}

TEST(BoAccount, DropAndWithdrawalPreventLateLogin)
{
  for (bool withdraw : {false, true})
  {
    Account account;
    Request(account);
    std::string line = GOOD;
    EXPECT_EQ(account.Command(line, START), "orca boaccount ok");
    if (withdraw)
      EXPECT_TRUE(account.Agree(false, START).empty());
    else
    {
      line = "boaccount -";
      EXPECT_EQ(account.Command(line, START), "orca boaccount ok");
    }
    line = "boaccount -";
    EXPECT_EQ(account.Command(line, START), "orca boaccount ok");
    EXPECT_EQ(line, "boaccount <redacted>");
    EXPECT_TRUE(account.InMemory());  // A sign-out after an account came never reads the file.
    EXPECT_FALSE(account.SignedIn());
    EXPECT_FALSE(account.FellBack());
    picojson::value root;
    EXPECT_FALSE(account.Take(root));
    line = GOOD;
    CheckError(account.Command(line, START), "not_requested");
    EXPECT_TRUE(account.InMemory());
  }
}

TEST(BoAccount, ReceivedStillSignsInFromMemory)
{
  Account account;
  Request(account);
  std::string line = GOOD;
  EXPECT_EQ(account.Command(line, START + 1s), "orca boaccount ok");
  EXPECT_TRUE(account.SignedIn());
  EXPECT_TRUE(account.InMemory());
  EXPECT_FALSE(account.Waiting());
  EXPECT_FALSE(account.FellBack());
  EXPECT_TRUE(account.Tick(START + 30s).empty());  // No timeout once it arrived.
  EXPECT_TRUE(account.SignedIn());
}

TEST(BoAccount, DropOrWithdrawalBeforeAccountUsesFile)
{
  for (bool withdraw : {false, true})
  {
    Account account;
    Request(account);
    std::string line = "boaccount -";
    if (withdraw)
      EXPECT_TRUE(account.Agree(false, START).empty());
    else
      EXPECT_EQ(account.Command(line, START), "orca boaccount ok");
    CheckFileLogin(account);
    line = GOOD;
    CheckError(account.Command(line, START), "not_requested");
    CheckFileLogin(account);
  }
}

TEST(BoAccount, NoAgreementKeepsFileLogin)
{
  Account account;
  account.Begin();
  std::string line = GOOD;
  CheckError(account.Command(line, START), "not_requested");
  EXPECT_EQ(line, "boaccount <redacted>");
  account.Offered(START);
  EXPECT_TRUE(account.Agree(false, START).empty());
  line = "boaccount -";
  EXPECT_EQ(account.Command(line, START), "orca boaccount ok");
  line = GOOD;
  CheckError(account.Command(line, START), "not_requested");
  EXPECT_FALSE(account.InMemory());
  EXPECT_FALSE(account.Waiting());
  account.Begin();
  account.Offered(START);
  EXPECT_TRUE(account.Tick(START + 2s).empty());
  EXPECT_FALSE(account.Waiting());
  EXPECT_FALSE(account.InMemory());
}

TEST(BoAccount, TimeoutFallsBackToFileLogin)
{
  Account account;
  Request(account);
  EXPECT_TRUE(account.Tick(START + 9999ms).empty());
  EXPECT_TRUE(account.Waiting());
  EXPECT_FALSE(account.FellBack());
  CheckError(account.Tick(START + 10s), "timeout");
  EXPECT_TRUE(account.Tick(START + 11s).empty());
  CheckFileLogin(account);
  std::string line = GOOD;
  CheckError(account.Command(line, START + 11s), "not_requested");
  CheckFileLogin(account);
  // A late drop (quit or sign-out after the fallback) changes nothing.
  line = "boaccount -";
  EXPECT_EQ(account.Command(line, START + 12s), "orca boaccount ok");
  CheckFileLogin(account);
  // The next launch's exchange starts clean.
  account.Begin();
  EXPECT_FALSE(account.FellBack());
  EXPECT_TRUE(account.Waiting());
}

#ifdef ORCA_BRAWL_ONLINE
TEST(BoAccount, CoreLoginAndLogoutLeaveNoFileOrOutput)
{
  const std::string dir = File::CreateTempDir();
  ASSERT_FALSE(dir.empty());
  const std::string path = dir + "/synthetic.json";
  auto& account = Orca::BoProto::AppAccount();
  Request(account);
  std::string line = GOOD;
  ::testing::internal::CaptureStdout();
  ::testing::internal::CaptureStderr();
  {
    Online::User user(path, "");  // Empty accounts URL: no HTTP.
    EXPECT_EQ(account.Command(line, START), "orca boaccount ok");
    user.ListenForLogIn();
    EXPECT_TRUE(user.IsLoggedIn());
    EXPECT_FALSE(user.IsWatching());
    EXPECT_EQ(user.GetUserInfo().uid, "synthetic");
    EXPECT_EQ(user.GetUserInfo().display_name, "test?~~~");
    EXPECT_EQ(user.GetUserInfo().latest_version, "1.2.3");
    EXPECT_TRUE(user.GetUserInfo().file_contents.empty());
    EXPECT_FALSE(File::Exists(path));
    line = "boaccount -";
    EXPECT_EQ(account.Command(line, START), "orca boaccount ok");
    user.LogOut();
    EXPECT_FALSE(user.IsLoggedIn());
    EXPECT_TRUE(user.GetUserInfo().play_key.empty());
    EXPECT_FALSE(user.AttemptLogin());
  }
  Request(account);
  CheckError(account.Tick(START + 10s), "timeout");
  EXPECT_FALSE(account.InMemory());
  EXPECT_TRUE(::testing::internal::GetCapturedStderr().empty());
  EXPECT_TRUE(::testing::internal::GetCapturedStdout().empty());
  EXPECT_FALSE(File::Exists(path));
  {
    // The handoff timed out: the core reads the linked sign-in file again (synthetic here).
    ASSERT_TRUE(File::WriteStringToFile(
        path, R"({"uid":"filed","playKey":"fake-file","connectCode":"BB#11"})"));
    Online::User user(path, "");  // Empty accounts URL: no HTTP.
    EXPECT_TRUE(user.AttemptLogin());
    EXPECT_TRUE(user.IsLoggedIn());
    EXPECT_EQ(user.GetUserInfo().uid, "filed");
    EXPECT_TRUE(File::Delete(path));
  }
  File::DeleteDirRecursively(dir);
  account.Begin();
  account.Offered(START);
  account.Agree(false, START);
}
#endif
}  // namespace
