// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdlib>
#include <filesystem>
#include <iterator>
#include <string>

#include <gtest/gtest.h>

#include "Common/ScopeGuard.h"

// Drive the finder's private queue and the SDK's output FIFO. This translation unit
// supplies the implementation normally pulled from the static core library.
#include "Core/Omc/YouGameMatch.cpp"
#include "omc/record.h"

namespace
{
void SetOption(const char* name, const char* value)
{
#ifdef _WIN32
  _putenv_s(name, value);
#else
  setenv(name, value, 1);
#endif
}

std::string NextLine()
{
  auto* out = yg__take_out();
  if (!out)
    return {};
  const std::string line(out->line, out->len);
  free(out->line);
  free(out);
  return line;
}

void CheckStandaloneRecords()
{
  using namespace Omc::Records;
  using namespace Omc::YouGame;
  using namespace std::chrono_literals;
  auto& state = Omc::YouGame::Common();
  state.started = true;
  const std::string dir = File::CreateTempDir();
  ASSERT_FALSE(dir.empty());
  ::Common::ScopeGuard cleanup([&] { EXPECT_TRUE(File::DeleteDirRecursively(dir)); });
  File::SetUserPath(D_USER_IDX, dir + "/User/");
  for (const char* name : {"OMC_OUT", "ORCA_BO_MODE", "OMC_REPLAY", "OMC_RECORD",
                           "ORCA_TEST_COMMANDS", "YOUGAME_STDIO"})
    SetOption(name, "");
  auto* record = omc_record_new();
  ASSERT_TRUE(record);
  SetOption("ORCA_BO_MODE", "1");
  ASSERT_FALSE(KeepEveryMatch());
  SetOption("ORCA_BO_MODE", "");
  SetOption("YG_INPUT", "script");
  ASSERT_FALSE(KeepEveryMatch());
  SetOption("YOUGAME_STDIO", "1");
  state.by_app = true;
  ASSERT_TRUE(KeepEveryMatch());
  const auto app = ForMatchEndingNow("app");
  ASSERT_TRUE(!File::Exists(app) && Save(record, app) && File::GetSize(app));
  DrainRecords(Core::State::Uninitialized);
  ASSERT_TRUE(state.calls.empty() && !state.saved && !CanRecord());
  const auto folder = std::filesystem::path(app).parent_path();
  ASSERT_EQ(std::distance(std::filesystem::directory_iterator(folder),
                          std::filesystem::directory_iterator{}),
            1);
  const std::string listing = dir + "/orca/user-listings/project-rollback";
  ASSERT_TRUE(File::CreateDirs(listing));
  File::SetUserPath(D_USER_IDX, listing);
  ASSERT_TRUE(File::WriteStringToFile(listing + "/Online", "occupied"));
  ASSERT_TRUE(ForMatchEndingNow("room").empty());
  ASSERT_TRUE(File::Delete(listing + "/Online"));
  const auto match = ForMatchEndingNow("room");
  ASSERT_TRUE(match.starts_with(listing + "/Online/Records/"));
  ASSERT_TRUE(File::WriteStringToFile(match + ".receipt", "signed"));
  ASSERT_TRUE(Save(record, match));
  auto* replay = Load(match);
  ASSERT_TRUE(replay);
  omc_record_free(replay);
  ASSERT_FALSE(File::Exists(dir + "/orca/user-listings/Online"));
  File::SetUserPath(D_USER_IDX, dir + "/User/");
  state.by_app = false;
  SetOption("YOUGAME_STDIO", "");
  SetOption("YG_INPUT", "");
  ASSERT_TRUE(KeepEveryMatch());
  state.can_sign_out = true;
  state.can_record_match = true;
  state.seat_asked = true;
  state.seat_deadline = Clock::now();
  ASSERT_FALSE(MatchSeat());
  // A late test guest delegation cannot change the fallback already handed out.
  const std::string reply = fmt::format(
      R"({{"player":"{}","delegation":"{}","notAfter":{},"testReplaySeat":true}})",
      std::string(64, '1'), std::string(128, '2'), Unix() + 3600);
  yg_result result{};
  result.ok = 1;
  result.result_json = reply.c_str();
  Finder finder;
  finder.HandlePrepared(&result);
  ASSERT_TRUE(ForMatchEndingNow("").empty());
  DrainRecords(Core::State::Uninitialized);
  ASSERT_TRUE(state.calls.empty());

  const auto renewed = MatchSeat();
  ASSERT_TRUE(renewed && CanRecord());
  ASSERT_EQ(renewed->seats[0].n_vouchers, 0);
  finder.ForgetSeat();
  ASSERT_FALSE(CanRecord());
  ASSERT_TRUE(RecordingSeat(R"({"accountSeat":true})"));
  ASSERT_FALSE(RecordingSeat(R"({"testReplaySeat":false})"));
  News matched{News::Kind::Matched};
  state.recording_seat = renewed;
  matched.me = std::make_shared<omc_identity>();
  state.news.push_back(matched);
  Take();
  ASSERT_FALSE(CanRecord());
  matched.me = renewed;
  state.news.push_back(matched);
  Take();
  state.can_sign_out = false;
  ASSERT_FALSE(CanRecord());
  state.can_sign_out = true;
  ASSERT_TRUE(CanRecord());
  auto now = std::time(nullptr);
  for (int i = 0; i < 5; ++i)
  {
    const auto path = DefaultPath(File::GetUserPath(D_USER_IDX), "", now + i);
    ASSERT_TRUE(File::WriteStringToFile(path, "other"));
    ASSERT_TRUE(File::WriteStringToFile(path.substr(0, path.size() - 4) + "-1.omr.receipt", "prior"));
  }
  SayMatch(true);
  SayMatch(false);
  const auto path = ForMatchEndingNow("");
  ASSERT_TRUE(path.ends_with("-local-2.omr") && File::Exists(path));
  const auto stem = path.substr(0, path.size() - 6);
  ASSERT_TRUE(File::GetSize(stem + ".omr") == 5);
  ASSERT_TRUE(File::GetSize(stem + "-1.omr.receipt") == 5);
  ASSERT_FALSE(File::Exists(stem + "-1.omr"));
  ASSERT_TRUE(File::WriteStringToFile(path + ".receipt", "signed"));
  ASSERT_TRUE(Save(record, path));
  omc_record_free(record);
  ASSERT_TRUE(state.calls.size() == 3 && !yg__take_out());
  const auto start = Clock::now();
  DrainRecords(Core::State::Uninitialized);  // A blocked finder cannot hang quit.
  const auto elapsed = Clock::now() - start;
  ASSERT_TRUE(elapsed >= 240ms && elapsed < 500ms && state.calls.size() == 4);

  // Run the queued finder work after the original record has been destroyed.
  yg__g.inited = yg__g.hello_done = 1;
  yg__g.next_id = 1;
  yg__g.transport = YG_TRANSPORT_LOCAL;
  yg__g.local_state = YG__CONNECTED;
#ifndef _WIN32
  yg__g.wake_w = -1;
#endif
  for (auto& call : state.calls)
    call();
  ASSERT_TRUE(NextLine() == "yg {\"match\":1}\n");
  ASSERT_TRUE(NextLine() == "yg {\"match\":0}\n");
  std::string bytes;
  ASSERT_TRUE(File::ReadFileToString(path, bytes));
  u8 sha[32];
  omc_sha256(bytes.data(), bytes.size(), sha);
  const auto notice = NextLine();
  ASSERT_TRUE(notice.contains(PathToFileName(path)));
  ASSERT_TRUE(notice.contains(::Common::BytesToHexString(sha)));
  ASSERT_TRUE(NextLine().contains("replayDrain") && !yg__take_out());
  // A contended journal can outlast the SDK request. The timeout must let
  // the finder finish without starting a second capture or exit wait.
  ASSERT_TRUE(!state.drained && yg__g.calls && !yg__g.calls->next);
  yg__g.calls->deadline = 0;
  yg__expire();
  ASSERT_TRUE(state.drained && !yg__g.calls);
  DrainRecords(Core::State::Uninitialized);
  ASSERT_TRUE(state.calls.size() == 4 && !yg__take_out());
}
}  // namespace

TEST(OmcStandaloneRecordsDeathTest, SavesAndDrainsOffline)
{
  // Keep the simulated account, SDK state, environment and paths out of the other tests.
  ASSERT_EXIT(
      {
        CheckStandaloneRecords();
        std::_Exit(::testing::Test::HasFailure() ? 1 : 0);
      },
      ::testing::ExitedWithCode(0), "");
}
