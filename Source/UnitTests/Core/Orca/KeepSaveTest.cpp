// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "Common/CommonTypes.h"
#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/NandPaths.h"
#include "Common/ScopeGuard.h"
#include "Common/StringUtil.h"
#include "Core/IOS/FS/FileSystem.h"
#include "Core/IOS/FS/HostBackend/FS.h"
#include "Core/Omc/FirstSave.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/PPlusSave.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/SoloSave.h"
#include "Core/WiiRoot.h"
#include "UICommon/UICommon.h"

// Core::KeepSessionSave: the first save the game makes in a session NAND goes to the player's
// own NAND, whole and with its owner, or not at all.
namespace
{
using namespace IOS::HLE::FS;
using Outcome = Core::KeepSaveResult::Outcome;

constexpr u64 TITLE = 0x0001000052534245;  // Brawl (RSBE)
// What ES gives the title in a session NAND, and what the game gives its files.
constexpr Uid TITLE_UID = 0x1001;
constexpr Gid TITLE_GID = 0x5253;
constexpr Modes DATA_MODES{Mode::ReadWrite, Mode::None, Mode::None};
constexpr Modes FILE_MODES{Mode::ReadWrite, Mode::ReadWrite, Mode::Read};
constexpr Modes ALL_RW{Mode::ReadWrite, Mode::ReadWrite, Mode::ReadWrite};

std::vector<u8> Pattern(size_t size, u8 seed)
{
  std::vector<u8> data(size);
  for (size_t i = 0; i < size; ++i)
    data[i] = static_cast<u8>(seed + i * 7);
  return data;
}

class OrcaKeepSave : public testing::Test
{
protected:
  void SetUp() override
  {
    m_root = File::CreateTempDir();
    ASSERT_FALSE(m_root.empty());
    UICommon::SetUserDirectory(m_root);
    m_session = std::make_unique<HostFileSystem>(m_root + "/session");
    MakePlayer(0);
    m_data = Common::GetTitleDataPath(TITLE);
  }
  void TearDown() override
  {
    m_session.reset();
    m_player.reset();
    File::DeleteDirRecursively(m_root);
  }
  void MakePlayer(u64 cluster_quota)
  {
    m_player.reset();
    m_player = std::make_unique<HostFileSystem>(m_root + "/player", std::vector<NandRedirect>{},
                                                cluster_quota);
  }

  // The save folder as ES makes it at boot: owned by the title, closed to others.
  static void MakeDataDir(FileSystem* fs, const std::string& data)
  {
    ASSERT_EQ(fs->CreateFullPath(0, 0, data + '/', 0, ALL_RW), ResultCode::Success);
    ASSERT_EQ(fs->SetMetadata(0, data, TITLE_UID, TITLE_GID, 0, DATA_MODES), ResultCode::Success);
  }
  // A file the game writes as the title, as Brawl's save does.
  static void WriteAsTitle(FileSystem* fs, const std::string& path, const std::vector<u8>& data)
  {
    ASSERT_EQ(fs->CreateFile(TITLE_UID, TITLE_GID, path, 0, FILE_MODES), ResultCode::Success);
    if (data.empty())
      return;
    const auto file = fs->OpenFile(TITLE_UID, TITLE_GID, path, Mode::Write);
    ASSERT_TRUE(file);
    const auto written = file->Write(data.data(), data.size());
    ASSERT_TRUE(written);
    ASSERT_EQ(*written, data.size());
  }
  static std::vector<u8> ReadAll(FileSystem* fs, const std::string& path)
  {
    const auto meta = fs->GetMetadata(0, 0, path);
    if (!meta || !meta->is_file)
      return {};
    std::vector<u8> data(meta->size);
    if (data.empty())
      return data;
    const auto file = fs->OpenFile(0, 0, path, Mode::Read);
    if (!file)
      return {};
    const auto read = file->Read(data.data(), data.size());
    if (!read || *read != data.size())
      return {};
    return data;
  }

  // banner.bin, two files, an empty one and a sub-folder with one more.
  void MakeSessionSave()
  {
    MakeDataDir(m_session.get(), m_data);
    WriteAsTitle(m_session.get(), m_data + "/banner.bin", m_banner);
    WriteAsTitle(m_session.get(), m_data + "/rsbe.dat", m_save);
    WriteAsTitle(m_session.get(), m_data + "/empty.dat", {});
    ASSERT_EQ(m_session->CreateDirectory(TITLE_UID, TITLE_GID, m_data + "/sub", 0, FILE_MODES),
              ResultCode::Success);
    WriteAsTitle(m_session.get(), m_data + "/sub/replay.bin", m_extra);
  }

  void ExpectPlayerHasTheSave(FileSystem* player)
  {
    for (const auto& [name, contents] :
         {std::pair{"/banner.bin", &m_banner}, std::pair{"/rsbe.dat", &m_save},
          std::pair{"/sub/replay.bin", &m_extra}})
    {
      SCOPED_TRACE(name);
      EXPECT_EQ(ReadAll(player, m_data + name), *contents);
      const auto meta = player->GetMetadata(0, 0, m_data + name);
      ASSERT_TRUE(meta);
      EXPECT_TRUE(meta->is_file);
      EXPECT_EQ(meta->uid, TITLE_UID);
      EXPECT_EQ(meta->gid, TITLE_GID);
      EXPECT_EQ(meta->modes, FILE_MODES);
    }
    const auto empty = player->GetMetadata(0, 0, m_data + "/empty.dat");
    ASSERT_TRUE(empty);
    EXPECT_TRUE(empty->is_file);
    EXPECT_EQ(empty->size, 0u);
    EXPECT_EQ(empty->uid, TITLE_UID);
    const auto data_meta = player->GetMetadata(0, 0, m_data);
    ASSERT_TRUE(data_meta);
    EXPECT_FALSE(data_meta->is_file);
    EXPECT_EQ(data_meta->uid, TITLE_UID);
    EXPECT_EQ(data_meta->gid, TITLE_GID);
    EXPECT_EQ(data_meta->modes, DATA_MODES);
    const auto sub = player->GetMetadata(0, 0, m_data + "/sub");
    ASSERT_TRUE(sub);
    EXPECT_FALSE(sub->is_file);
    EXPECT_EQ(sub->uid, TITLE_UID);
  }
  bool PlayerHasKeepFolder()
  {
    const std::string parent = m_data.substr(0, m_data.rfind('/'));
    return m_player->GetMetadata(0, 0, parent + "/orcakeep").has_value();
  }

  std::string m_root;
  std::string m_data;
  std::unique_ptr<HostFileSystem> m_session;
  std::unique_ptr<HostFileSystem> m_player;
  const std::vector<u8> m_banner = Pattern(0x60A0, 1);
  const std::vector<u8> m_save = Pattern(3 * CLUSTER_SIZE + 123, 2);
  const std::vector<u8> m_extra = Pattern(777, 3);
};
}  // namespace

// The QA failure on .36x: a brand-new player NAND, a save written by the game (owned by the
// title). The old copy gave each file its owner after writing it, which IOS refuses
// (FileNotEmpty), so nothing was ever kept.
TEST_F(OrcaKeepSave, KeepsTheFirstSaveWholeIntoABrandNewNand)
{
  MakeSessionSave();
  const Core::KeepSaveResult result = Core::KeepSessionSave(m_session.get(), m_player.get(), TITLE);
  ASSERT_EQ(result.outcome, Outcome::Kept) << result.detail;
  ExpectPlayerHasTheSave(m_player.get());
  EXPECT_FALSE(PlayerHasKeepFolder());

  // It is on disk with its FST, as the next session's seed reads it.
  MakePlayer(0);
  ExpectPlayerHasTheSave(m_player.get());
  EXPECT_FALSE(PlayerHasKeepFolder());

  // Kept once: the next keep finds the player's save and leaves it.
  const Core::KeepSaveResult again = Core::KeepSessionSave(m_session.get(), m_player.get(), TITLE);
  EXPECT_EQ(again.outcome, Outcome::NothingToKeep);
  EXPECT_EQ(again.detail, "session has one, player has one");
}

TEST_F(OrcaKeepSave, NeverReplacesAUsableSave)
{
  MakeSessionSave();
  MakeDataDir(m_player.get(), m_data);
  const std::vector<u8> players_banner = Pattern(64, 9);
  WriteAsTitle(m_player.get(), m_data + "/banner.bin", players_banner);

  const Core::KeepSaveResult result = Core::KeepSessionSave(m_session.get(), m_player.get(), TITLE);
  EXPECT_EQ(result.outcome, Outcome::NothingToKeep);
  EXPECT_EQ(ReadAll(m_player.get(), m_data + "/banner.bin"), players_banner);
  EXPECT_FALSE(m_player->GetMetadata(0, 0, m_data + "/rsbe.dat"));
}

TEST_F(OrcaKeepSave, NothingToKeepWithoutAUsableSessionSave)
{
  // No save at all.
  EXPECT_EQ(Core::KeepSessionSave(m_session.get(), m_player.get(), TITLE).outcome,
            Outcome::NothingToKeep);
  // A save whose banner the game never wrote.
  MakeDataDir(m_session.get(), m_data);
  WriteAsTitle(m_session.get(), m_data + "/banner.bin", {});
  WriteAsTitle(m_session.get(), m_data + "/rsbe.dat", Pattern(100, 4));
  const Core::KeepSaveResult result = Core::KeepSessionSave(m_session.get(), m_player.get(), TITLE);
  EXPECT_EQ(result.outcome, Outcome::NothingToKeep);
  EXPECT_EQ(result.detail, "session has none, player has none");
  EXPECT_FALSE(m_player->GetMetadata(0, 0, m_data));
}

// A keep cut short left its folder, and the player's save folder holds a save with an empty
// banner: both are replaced by the whole save.
TEST_F(OrcaKeepSave, ReplacesAnUnusableSaveAndALeftoverKeepFolder)
{
  MakeSessionSave();
  MakeDataDir(m_player.get(), m_data);
  WriteAsTitle(m_player.get(), m_data + "/banner.bin", {});
  WriteAsTitle(m_player.get(), m_data + "/stale.dat", Pattern(50, 5));
  const std::string parent = m_data.substr(0, m_data.rfind('/'));
  ASSERT_EQ(m_player->CreateDirectory(0, 0, parent + "/orcakeep", 0, ALL_RW), ResultCode::Success);
  ASSERT_EQ(m_player->CreateFile(0, 0, parent + "/orcakeep/banner.bin", 0, ALL_RW),
            ResultCode::Success);

  const Core::KeepSaveResult result = Core::KeepSessionSave(m_session.get(), m_player.get(), TITLE);
  ASSERT_EQ(result.outcome, Outcome::Kept) << result.detail;
  ExpectPlayerHasTheSave(m_player.get());
  EXPECT_FALSE(m_player->GetMetadata(0, 0, m_data + "/stale.dat"));
  EXPECT_FALSE(PlayerHasKeepFolder());
  MakePlayer(0);
  EXPECT_EQ(ReadAll(m_player.get(), parent + "/orcarecover/stale.dat"), Pattern(50, 5));
  ExpectPlayerHasTheSave(m_player.get());
}

// A copy that fails part way (here a full NAND) leaves no save and no keep folder, and says
// which step failed and why.
TEST_F(OrcaKeepSave, AFailedCopyLeavesNoHalfSave)
{
  MakeSessionSave();
  MakePlayer(3);  // 3 clusters: no room for rsbe.dat (4).

  const Core::KeepSaveResult result = Core::KeepSessionSave(m_session.get(), m_player.get(), TITLE);
  EXPECT_EQ(result.outcome, Outcome::Failed);
  EXPECT_NE(result.detail.find("copy: write"), std::string::npos) << result.detail;
  EXPECT_NE(result.detail.find("NoFreeSpace"), std::string::npos) << result.detail;
  EXPECT_FALSE(m_player->GetMetadata(0, 0, m_data));
  EXPECT_FALSE(PlayerHasKeepFolder());
}

TEST_F(OrcaKeepSave, GivenSaveNeverBecomesSeatOnesFirstSave)
{
  Core::OrcaSessionSave boot;
  Orca::SetSeedSaveFiles(Orca::SaveFiles{{"banner.bin", m_banner}, {"rsbe.dat", m_save}});
  boot.Seed(m_player.get(), m_session.get(), TITLE);
  ASSERT_EQ(ReadAll(m_session.get(), m_data + "/rsbe.dat"), m_save);

  // Another boot consumes its own seed before this boot's two keep points.
  Core::OrcaSessionSave next;
  HostFileSystem other(m_root + "/other");
  next.Seed(m_player.get(), &other, TITLE);
  for (int i = 0; i < 2; ++i)
  {
    const auto result = boot.Keep(m_session.get(), m_player.get(), TITLE);
    EXPECT_EQ(result.outcome, Outcome::NothingToKeep);
    EXPECT_EQ(result.detail, "foreign seed");
    EXPECT_FALSE(m_player->GetMetadata(0, 0, m_data));
    EXPECT_FALSE(PlayerHasKeepFolder());
  }
}

TEST_F(OrcaKeepSave, GivenSaveNeverChangesSeatOnesOwnSave)
{
  MakeDataDir(m_player.get(), m_data);
  const auto own_banner = Pattern(0x60A0, 7);
  const auto own_data = Pattern(2048, 8);
  WriteAsTitle(m_player.get(), m_data + "/banner.bin", own_banner);
  WriteAsTitle(m_player.get(), m_data + "/rsbe.dat", own_data);
  Core::OrcaSessionSave boot;
  Orca::SetSeedSaveFiles(Orca::SaveFiles{{"banner.bin", m_banner}, {"rsbe.dat", m_save}});
  boot.Seed(m_player.get(), m_session.get(), TITLE);
  ASSERT_EQ(ReadAll(m_session.get(), m_data + "/rsbe.dat"), m_save);
  EXPECT_EQ(boot.Keep(m_session.get(), m_player.get(), TITLE).detail, "foreign seed");
  MakePlayer(0);
  EXPECT_EQ(ReadAll(m_player.get(), m_data + "/banner.bin"), own_banner);
  EXPECT_EQ(ReadAll(m_player.get(), m_data + "/rsbe.dat"), own_data);
  EXPECT_FALSE(PlayerHasKeepFolder());
}

TEST_F(OrcaKeepSave, EvenAnEmptyGivenSeedVetoesALaterGameSave)
{
  Core::OrcaSessionSave boot;
  Orca::SetSeedSaveFiles(Orca::SaveFiles{});
  boot.Seed(m_player.get(), m_session.get(), TITLE);
  WriteAsTitle(m_session.get(), m_data + "/banner.bin", m_banner);
  EXPECT_EQ(boot.Keep(m_session.get(), m_player.get(), TITLE).detail, "foreign seed");
  EXPECT_FALSE(m_player->GetMetadata(0, 0, m_data));
}

TEST_F(OrcaKeepSave, OnlyTheBootsOwnTitleCanKeepItsFirstSave)
{
  Core::OrcaSessionSave boot;
  EXPECT_EQ(boot.Keep(m_session.get(), m_player.get(), TITLE).detail, "unbound title");
  boot.Seed(m_player.get(), m_session.get(), TITLE);
  MakeSessionSave();
  EXPECT_EQ(boot.Keep(m_session.get(), m_player.get(), TITLE + 1).detail, "unbound title");
  EXPECT_EQ(boot.Keep(m_session.get(), m_player.get(), TITLE).outcome, Outcome::Kept);
  ExpectPlayerHasTheSave(m_player.get());
}

// REVIEW-362-2 R8.
TEST_F(OrcaKeepSave, AnEmptySaveFolderBesideAnEarlierRecoveryIsNoObstacle)
{
  MakeSessionSave();
  const auto recovery = m_data.substr(0, m_data.rfind('/')) + "/orcarecover";
  MakeDataDir(m_player.get(), recovery);
  WriteAsTitle(m_player.get(), recovery + "/collect.vff", m_extra);
  MakeDataDir(m_player.get(), m_data);
  const auto result = Core::KeepSessionSave(m_session.get(), m_player.get(), TITLE);
  ASSERT_EQ(result.outcome, Outcome::Kept) << result.detail;
  ExpectPlayerHasTheSave(m_player.get());
  MakePlayer(0);
  EXPECT_EQ(ReadAll(m_player.get(), recovery + "/collect.vff"), m_extra);
}

// REVIEW-362-3 N4.
TEST_F(OrcaKeepSave, AFailedRenameLeavesTheEmptyFolderForTheNextTry)
{
  MakeSessionSave();
  MakeDataDir(m_player.get(), m_data);
  // The last step before the rename. Without its source, that one fails.
  const auto spoil = [&](const std::string& copy) {
    return m_player->Delete(0, 0, copy) == ResultCode::Success;
  };
  const auto failed = Core::KeepSessionSave(m_session.get(), m_player.get(), TITLE, spoil);
  EXPECT_EQ(failed.outcome, Outcome::Failed);
  EXPECT_TRUE(File::IsDirectory(m_root + "/player" + m_data));
  const auto folder = m_player->GetMetadata(0, 0, m_data);
  ASSERT_TRUE(folder);
  EXPECT_FALSE(folder->is_file);
  EXPECT_EQ(folder->uid, TITLE_UID);
  EXPECT_EQ(folder->gid, TITLE_GID);
  EXPECT_EQ(folder->modes, DATA_MODES);
  const auto result = Core::KeepSessionSave(m_session.get(), m_player.get(), TITLE);
  ASSERT_EQ(result.outcome, Outcome::Kept) << result.detail;
  ExpectPlayerHasTheSave(m_player.get());
}

// Only a folder with nothing in it may go. One file or one empty subfolder is enough to stay.
TEST_F(OrcaKeepSave, AFolderWithAnythingInItIsNeverDeleted)
{
  const std::string dir = m_root + "/folder";
  const auto folder = StringToPath(dir);
  ASSERT_TRUE(File::CreateFullPath(dir + "/sub/"));
  EXPECT_FALSE(Orca::RemoveEmptyFolder(folder));
  EXPECT_TRUE(File::IsDirectory(dir + "/sub"));
  ASSERT_TRUE(File::DeleteDirRecursively(dir + "/sub"));
  ASSERT_TRUE(File::WriteStringToFile(dir + "/one", ""));
  EXPECT_FALSE(Orca::RemoveEmptyFolder(folder));
  EXPECT_FALSE(Orca::RemoveEmptyFolder(folder / "one"));  // nor ever a file
  EXPECT_TRUE(File::IsFile(dir + "/one"));
  ASSERT_TRUE(File::Delete(dir + "/one"));
  EXPECT_TRUE(Orca::RemoveEmptyFolder(folder));
  EXPECT_FALSE(File::Exists(dir));
  EXPECT_FALSE(Orca::RemoveEmptyFolder(folder));
}

// The last step of a keep, when something came up at the save's place after the look at it.
TEST_F(OrcaKeepSave, TheMoveIntoPlaceDeletesNothingButAnEmptyFolder)
{
  const std::string from = m_data.substr(0, m_data.rfind('/')) + "/orcakeep";
  const std::string there = m_root + "/player" + m_data;
  MakeDataDir(m_player.get(), from);
  WriteAsTitle(m_player.get(), from + "/rsbe.dat", m_save);
  MakeDataDir(m_player.get(), m_data);

  ASSERT_TRUE(File::WriteStringToFile(there + "/one", "x"));
  EXPECT_EQ(m_player->MoveFolder(0, 0, from, m_data), ResultCode::AlreadyExists);
  EXPECT_TRUE(File::IsFile(there + "/one"));
  ASSERT_TRUE(File::Delete(there + "/one"));
  ASSERT_TRUE(File::CreateFullPath(there + "/sub/"));
  EXPECT_EQ(m_player->MoveFolder(0, 0, from, m_data), ResultCode::AlreadyExists);
  EXPECT_TRUE(File::IsDirectory(there + "/sub"));
  ASSERT_TRUE(File::DeleteDirRecursively(there));
  ASSERT_TRUE(File::WriteStringToFile(there, "x"));
  EXPECT_EQ(m_player->MoveFolder(0, 0, from, m_data), ResultCode::AlreadyExists);
  EXPECT_TRUE(File::IsFile(there));
  EXPECT_EQ(ReadAll(m_player.get(), from + "/rsbe.dat"), m_save);

  ASSERT_TRUE(File::Delete(there));
  ASSERT_TRUE(File::CreateFullPath(there + '/'));
  EXPECT_EQ(m_player->MoveFolder(0, 0, from, m_data), ResultCode::Success);
  EXPECT_EQ(ReadAll(m_player.get(), m_data + "/rsbe.dat"), m_save);
  EXPECT_FALSE(PlayerHasKeepFolder());
}

// Without a usable banner, whatever else is there moves aside whole, or stays when it can't.
TEST_F(OrcaKeepSave, ASaveFolderWithOneFileOrOneEmptySubfolderIsPreserved)
{
  MakeSessionSave();
  const std::string recovery = m_data.substr(0, m_data.rfind('/')) + "/orcarecover";
  const std::string player = m_root + "/player";
  for (const bool file : {true, false})
  {
    for (const bool earlier_recovery : {false, true})
    {
      SCOPED_TRACE(testing::Message() << file << earlier_recovery);
      m_player.reset();
      ASSERT_TRUE(File::DeleteDirRecursively(player));
      MakePlayer(0);
      MakeDataDir(m_player.get(), m_data);
      if (file)
      {
        WriteAsTitle(m_player.get(), m_data + "/one", m_extra);
      }
      else
      {
        ASSERT_EQ(m_player->CreateDirectory(TITLE_UID, TITLE_GID, m_data + "/one", 0, FILE_MODES),
                  ResultCode::Success);
      }
      if (earlier_recovery)
        MakeDataDir(m_player.get(), recovery);
      const auto result = Core::KeepSessionSave(m_session.get(), m_player.get(), TITLE);
      const auto expected = earlier_recovery ? Outcome::Failed : Outcome::Kept;
      EXPECT_EQ(result.outcome, expected) << result.detail;
      const std::string one = (earlier_recovery ? m_data : recovery) + "/one";
      EXPECT_TRUE(File::Exists(player + one));
      if (file)
      {
        EXPECT_EQ(ReadAll(m_player.get(), one), m_extra);
      }
    }
  }
}

TEST_F(OrcaKeepSave, MissingBannerNeverCostsAnEarlierRecoveryOrTheRemainingData)
{
  MakeSessionSave();
  const auto recovery = m_data.substr(0, m_data.rfind('/')) + "/orcarecover";
  MakeDataDir(m_player.get(), recovery);
  WriteAsTitle(m_player.get(), recovery + "/collect.vff", m_extra);
  MakeDataDir(m_player.get(), m_data);
  WriteAsTitle(m_player.get(), m_data + "/collect.vff", m_save);
  const auto result = Core::KeepSessionSave(m_session.get(), m_player.get(), TITLE);
  EXPECT_EQ(result.outcome, Outcome::Failed);
  MakePlayer(0);
  EXPECT_EQ(ReadAll(m_player.get(), recovery + "/collect.vff"), m_extra);
  EXPECT_EQ(ReadAll(m_player.get(), m_data + "/collect.vff"), m_save);
  EXPECT_FALSE(PlayerHasKeepFolder());
}

namespace
{
using Writes = Orca::PPlusWrites;
using Op = Writes::Op;
constexpr auto SAVE = "/title/00010000/52534245/data/collect.vff";
constexpr auto RECORD = "/title/00010000/52534245/data/autosv0.bin";
constexpr auto BANNER = "/title/00010000/52534245/data/banner.bin";
void CompleteWrite(Writes& writes)
{
  writes.Observe("session", SAVE, Op::Write, 1, 100);
  writes.Observe("session", SAVE, Op::Close, 1, 101);
}
}  // namespace

TEST(OrcaKeepProgress, QuietTimeCountsGameTicksAndTheGameMustCloseItsWriter)
{
  Writes writes("session", true);
  writes.Observe("session", SAVE, Op::Write, 1, 100);
  writes.Observe("session", SAVE, Op::Close, 2, 101);
  EXPECT_STREQ(writes.Refusal(300, 60), "game writer still open");
  writes.Observe("session", SAVE, Op::Close, 1, 105);
  EXPECT_STREQ(writes.Refusal(219, 60), "save still settling");
  EXPECT_EQ(writes.Refusal(220, 60), nullptr);
}

TEST(OrcaKeepProgress, DisconnectOrQuitBeforeTheEndOfResultsCannotKeepForcedRules)
{
  Writes writes("session", true);
  CompleteWrite(writes);
  writes.Setup(true);
  writes.Countdown();
  EXPECT_STREQ(writes.Refusal(300, 60), "match settings not restored");
  writes.End();
  EXPECT_STREQ(writes.Refusal(300, 60), "match settings not restored");
  writes.Restored();
  EXPECT_EQ(writes.Refusal(300, 60), nullptr);
}

TEST(OrcaKeepProgress, BothRollbackModesVetoEveryTitleChangeButIgnoreTemporaryFiles)
{
  for (const auto op : {Op::Create, Op::Write, Op::Remove, Op::Rename})
  {
    Writes writes("session", true);
    writes.Setup(true);
    writes.Countdown();
    writes.Observe("session", "/tmp/scratch", op, 1, 2);
    writes.Observe("session", "/title/00010000/52534245/data2/save", op, 1, 2);
    writes.Observe("other", SAVE, op, 1, 2);
    EXPECT_FALSE(writes.Changed());
    writes.Observe("session", SAVE, op, 1, 3);
    writes.Observe("session", SAVE, Op::Close, 1, 3);
    writes.End();
    writes.Restored();
    EXPECT_NE(writes.Refusal(300, 60), nullptr);
    // Written again right after the match, its values can still be in the game's buffer.
    writes.Unlocks(true, 200, 60);
    writes.Observe("session", SAVE, Op::Write, 1, 319);
    writes.Observe("session", SAVE, Op::Close, 1, 319);
    EXPECT_NE(writes.Refusal(600, 60), nullptr);
  }
}

// REVIEW-362 M2: one save at the wrong moment used to cost everything after it.
TEST(OrcaKeepProgress, ALaterCleanSaveOfTheSamePlacesLiftsARefusal)
{
  const auto write = [](Writes& writes, u64 offset, u64 size, u64 tick) {
    writes.Observe("session", SAVE, Op::Write, 1, tick, offset, size);
    writes.Observe("session", SAVE, Op::Close, 1, tick);
  };
  Writes writes("session", true);
  writes.Setup(true);
  writes.Countdown();
  writes.End();
  write(writes, 1000, 500, 100);  // on the results
  writes.Restored();
  writes.Unlocks(true, 200, 60);
  EXPECT_STREQ(writes.Refusal(400, 60), "match settings in use");
  write(writes, 0, 1000, 1000);  // clean, but somewhere else
  EXPECT_STREQ(writes.Refusal(1200, 60), "match settings in use");
  write(writes, 900, 400, 2000);  // the first part of it
  EXPECT_STREQ(writes.Refusal(2200, 60), "match settings in use");
  write(writes, 1300, 200, 3000);  // the rest
  EXPECT_STREQ(writes.Refusal(3119, 60), "save still settling");
  EXPECT_EQ(writes.Refusal(3120, 60), nullptr);

  // The next match can spoil it again.
  writes.Unlocks(false, 4000, 60);
  write(writes, 0, 10, 5000);
  EXPECT_STREQ(writes.Refusal(5200, 60), "forced unlocks in memory");
}

TEST(OrcaKeepProgress, ASaveThatBeganUnsureStaysUnsureToItsEnd)
{
  Writes writes("session", true);
  writes.Unlocks(false, 10, 60);
  writes.Unlocks(true, 100, 60);
  // Begun 100 ticks after the player's values came back, not 120, and it writes on for long.
  for (u64 tick = 200; tick <= 800; tick += 100)
    writes.Observe("session", SAVE, Op::Write, 1, tick, 0, 10);
  writes.Observe("session", SAVE, Op::Close, 1, 800);
  EXPECT_STREQ(writes.Refusal(1000, 60), "forced unlocks in memory");
  writes.Observe("session", SAVE, Op::Write, 1, 1000, 0, 10);
  writes.Observe("session", SAVE, Op::Close, 1, 1000);
  EXPECT_EQ(writes.Refusal(1200, 60), nullptr);
}

TEST(OrcaKeepProgress, WhatNoLaterSaveCanPutRightRefusesTheWholeRun)
{
  const auto clean_after = [](auto&& spoil) {
    Writes writes("session", true);
    spoil(writes);
    writes.Unlocks(true, 1000, 60);
    writes.Observe("session", SAVE, Op::Write, 1, 2000);
    writes.Observe("session", SAVE, Op::Close, 1, 2000);
    return writes.Refusal(3000, 60);
  };
  EXPECT_EQ(clean_after([](Writes&) {}), nullptr);
  // An unsure save the game read back is in its memory now. The bytes before it are not.
  const auto read_at = [](const char* file, u64 offset) {
    return [file, offset](Writes& unsure) {
      unsure.Unlocks(false, 10, 60);
      unsure.Observe("session", file, Op::Write, 1, 20, 100, 50);
      unsure.Observe("session", file, Op::Close, 1, 20);
      unsure.Observe("session", file, Op::Read, 1, 30, offset, 1);
    };
  };
  EXPECT_EQ(clean_after(read_at(SAVE, 99)), nullptr);
  EXPECT_STREQ(clean_after(read_at(RECORD, 149)), "the game read an unsure save back");
  // The album is only ever added to, so all of it is the one from before then. No other file is.
  Writes album("session", true);
  read_at(SAVE, 149)(album);
  album.Unlocks(true, 1000, 60);
  album.Observe("session", RECORD, Op::Write, 1, 2000);
  album.Observe("session", RECORD, Op::Close, 1, 2000);
  album.Observe("session", SAVE, Op::Write, 1, 2001, 0, 1000);
  album.Observe("session", SAVE, Op::Close, 1, 2001);
  EXPECT_NE(album.Refusal(3000, 60), nullptr);
  EXPECT_EQ(album.Blocked(3000, 60), nullptr);
  EXPECT_EQ(album.Unsure(), std::vector<std::string>{"/collect.vff"});
  const auto no_rules = [](Writes& unsure) {
    unsure.Setup(false);
    unsure.Restored();
  };
  EXPECT_STREQ(clean_after(no_rules), "missing original rules");
  const auto state = [](Writes& unsure) { unsure.Refuse("external state load"); };
  EXPECT_STREQ(clean_after(state), "external state load");
}

// The trace of Dec 24: a tag made on a character select is written 1.0 s after the button that
// leaves it, by the main menu. The player's own values are back when the scenes change.
TEST(OrcaKeepProgress, TheMainMenusRecordCountsWhenItOpenedWithThePlayersOwnValues)
{
  struct Case
  {
    const char* file;
    u64 back_at;
    bool forced, all_done, clean;
  };
  for (const Case& test : {Case{RECORD, 970, false, false, true}, Case{RECORD, 1000, false, false, false},
                           Case{SAVE, 970, false, false, false}, Case{RECORD, 970, true, false, false},
                           Case{RECORD, 970, true, true, true}})
  {
    Writes writes("session", true);
    writes.Unlocks(false, 900, 60);
    if (test.back_at < 1000)
      writes.Unlocks(true, test.back_at, 60, false, test.all_done);
    writes.Unlocks(true, 1000, 60, true, test.all_done);
    writes.Unlocks(true, 1001, 60, true, test.all_done);
    writes.Observe("session", test.file, Op::Write, 1, 1010, 0, 50816, test.forced);
    writes.Observe("session", test.file, Op::Close, 1, 1010);
    EXPECT_EQ(writes.Refusal(1200, 60) == nullptr, test.clean) << test.file << ' ' << test.back_at;
    // The pair is one save.
    if (!test.clean && test.file == RECORD)
      EXPECT_EQ(writes.Unsure(), (std::vector<std::string>{"/autosv0.bin", "/autosv1.bin"}));
  }
  std::vector<u8> bytes(1000, 1);
  std::fill_n(bytes.begin() + 333, 127, u8{2});
  EXPECT_FALSE(Orca::HoldsForcedChallenges(bytes.data(), bytes.size()));
  bytes[460] = 2;
  EXPECT_TRUE(Orca::HoldsForcedChallenges(bytes.data(), bytes.size()));
}

// A save whose record the game never read must not be replaced by the game's defaults.
TEST(OrcaKeepProgress, ASaveWithARecordCountsAsLoadedOnlyOnceTheGameReadIt)
{
  Writes writes("session", true);
  writes.HasRecord();
  writes.Observe("session", SAVE, Op::Read, 1, 1, 0, 32);
  writes.Observe("session", "/title/00010000/52534245/data/banner.bin", Op::Read, 1, 2);
  writes.Menu();
  EXPECT_FALSE(writes.Loaded());
  writes.Observe("session", RECORD, Op::Read, 1, 3);
  writes.Menu();
  EXPECT_TRUE(writes.Loaded());

  // Reading back what the game wrote there itself says nothing about the player's save.
  Writes defaults("session", true);
  defaults.HasRecord();
  defaults.Observe("session", RECORD, Op::Write, 1, 1);
  defaults.Observe("session", RECORD, Op::Close, 1, 1);
  defaults.Observe("session", RECORD, Op::Read, 1, 2);
  defaults.Observe("session", SAVE, Op::Read, 1, 2, 0, 32);
  defaults.Observe("session", BANNER, Op::Read, 1, 2);
  defaults.Menu();
  EXPECT_FALSE(defaults.Loaded());
}

// REVIEW-362-2 R7.
TEST(OrcaKeepProgress, AtClosingAFinishedMenuSaveNeedsNoQuietTime)
{
  constexpr auto SECOND = "/title/00010000/52534245/data/autosv1.bin";
  Writes writes("session", true);
  writes.Menu();
  const auto at_closing = [&](u64 now) {
    const char* const why = writes.Blocked(now, 60, false, true);
    return std::string(why ? why : "");
  };
  EXPECT_EQ(at_closing(1000), "no title change");
  writes.Observe("session", RECORD, Op::Write, 1, 1000, 0, 50816);
  EXPECT_EQ(at_closing(1001), "game writer still open");
  writes.Observe("session", RECORD, Op::Close, 1, 1001);
  EXPECT_EQ(at_closing(1002), "save still settling");  // half of the pair
  writes.Observe("session", SECOND, Op::Create, 0, 1003);
  EXPECT_EQ(at_closing(1003), "save still settling");
  writes.Observe("session", SECOND, Op::Write, 1, 1004, 0, 50816);
  writes.Observe("session", SECOND, Op::Close, 1, 1005);
  EXPECT_EQ(at_closing(1006), "");
  EXPECT_STREQ(writes.Blocked(1006, 60), "save still settling");  // the game can go on writing
  writes.Observe("session", RECORD, Op::Write, 1, 1010, 0, 50816);  // the next save begins
  writes.Observe("session", RECORD, Op::Close, 1, 1011);
  EXPECT_EQ(at_closing(1012), "save still settling");
  writes.Observe("session", SECOND, Op::Write, 1, 1013, 0, 50816);
  writes.Observe("session", SECOND, Op::Close, 1, 1014);
  writes.Observe("session", SAVE, Op::Write, 1, 1015, 0, 512);  // the album has no such pair
  writes.Observe("session", SAVE, Op::Close, 1, 1016);
  EXPECT_EQ(at_closing(1017), "save still settling");
}

// REVIEW-362-2 R3: then it didn't accept the player's record, and starts from its defaults.
TEST(OrcaKeepProgress, AGameThatReplacesTheRecordWhileLoadingIsNotKept)
{
  for (const Op op : {Op::Write, Op::Create, Op::Remove})
  {
    const auto run = [op](bool seeded, bool has_record, bool on_menu) {
      Writes writes("session", seeded);
      if (has_record)
        writes.HasRecord();
      for (const char* file : {RECORD, SAVE, BANNER})
        writes.Observe("session", file, Op::Read, 1, 10, 0, 32);
      if (on_menu)
        writes.Menu();
      writes.Observe("session", RECORD, op, 1, 20);
      writes.Observe("session", RECORD, Op::Close, 1, 20);
      CompleteWrite(writes);
      writes.Menu();
      return std::string(writes.Blocked(1000, 60) ? writes.Blocked(1000, 60) : "");
    };
    EXPECT_EQ(run(true, true, false), "the game replaced the tags and settings while loading");
    EXPECT_EQ(run(true, true, true), "");
    EXPECT_EQ(run(true, false, false), "");  // a save from before the game had a record
    EXPECT_EQ(run(false, false, false), "");  // the first save
  }
}

// Every start with a save, also when our unlocks were in memory a moment ago.
TEST(OrcaKeepProgress, TheGameReplacesItsBannerAtEveryStart)
{
  Writes writes("session", true);
  writes.HasRecord();
  writes.Unlocks(false, 5, 60);
  writes.Unlocks(true, 6, 60);
  for (const char* file : {RECORD, SAVE, BANNER})
    writes.Observe("session", file, Op::Read, 1, 10, 0, 32);
  writes.Observe("session", BANNER, Op::Remove, 0, 11);
  writes.Observe("session", BANNER, Op::Create, 0, 12);
  writes.Observe("session", BANNER, Op::Write, 1, 13);
  writes.Observe("session", BANNER, Op::Close, 1, 14);
  writes.Menu();
  EXPECT_TRUE(writes.Loaded());
  EXPECT_EQ(writes.Blocked(200, 60), nullptr);
  writes.Observe("session", SAVE, Op::Remove, 0, 300);
  EXPECT_STREQ(writes.Blocked(600, 60), "game recreated seeded save");
}

TEST(OrcaKeepProgress, ByteRangesMergeAndSplit)
{
  Orca::ByteRanges ranges;
  ranges.Add(10, 20);
  ranges.Add(30, 40);
  EXPECT_FALSE(ranges.Touches(20, 30));
  EXPECT_FALSE(ranges.Touches(0, 10));
  ranges.Add(20, 30);
  EXPECT_TRUE(ranges.Touches(20, 21));
  ranges.Remove(15, 35);
  EXPECT_TRUE(ranges.Touches(14, 15));
  EXPECT_FALSE(ranges.Touches(15, 35));
  EXPECT_TRUE(ranges.Touches(35, 36));
  ranges.Remove(0, 15);
  EXPECT_FALSE(ranges.Empty());
  ranges.Remove(0, Writes::WHOLE_FILE);
  EXPECT_TRUE(ranges.Empty());
}

TEST(OrcaKeepProgress, ResultsWriteAndForcedChallengesRemainDisqualifying)
{
  Writes results("session", true);
  results.Setup(true);
  results.End();
  CompleteWrite(results);
  results.Restored();
  EXPECT_STREQ(results.Refusal(300, 60), "match settings in use");
  EXPECT_TRUE(results.Written());
  Writes challenges("session", true);
  challenges.Unlocks(false, 50, 60);
  CompleteWrite(challenges);
  EXPECT_STREQ(challenges.Refusal(300, 60), "forced unlocks in memory");
  Writes recreated("session", true);
  recreated.Observe("session", SAVE, Op::Create, 0, 3);
  EXPECT_STREQ(recreated.Refusal(300, 60), "game recreated seeded save");
  Writes loaded("session", true);
  loaded.Refuse("external state load");
  CompleteWrite(loaded);
  EXPECT_STREQ(loaded.Refusal(300, 60), "external state load");
}

namespace
{
using Store = Orca::PPlusSave;
using Path = Store::Path;

// The album of a real save by size and header, as read on a test PC on Dec 24.
std::string Album()
{
  std::string bytes(14630912, 'C');
  bytes.replace(0, 12, std::string("VFF \xFE\xFF\x01\x00\x00\xDF\x40\x00", 12));
  return bytes;
}

// The game always writes its banner with the "do not copy" flag. Copying the save into a session
// clears that flag, so the two are never the same.
std::string Banner(bool as_seed = false)
{
  return std::string(as_seed ? "WIBN\0\0\0\0" : "WIBN\0\0\0\1", 8) + std::string(0x7298, 'B');
}

class OrcaProgressDisk : public testing::Test
{
protected:
  void SetUp() override
  {
    root = File::CreateTempDir();
    ASSERT_FALSE(root.empty());
    UICommon::SetUserDirectory(root);
    live = root + "/Wii/title/00010000/52534245/data";
    session = root + "/WiiSession-test/Wii/title/00010000/52534245/data";
    backup = live.substr(0, live.rfind('/')) + "/pplus-prev";
  }
  void TearDown() override
  {
    if (!root.empty())
      File::DeleteDirRecursively(root);
  }
  static void Put(const std::string& dir, const std::string& tag)
  {
    ASSERT_TRUE(File::CreateFullPath(dir + '/'));
    ASSERT_TRUE(File::WriteStringToFile(dir + "/banner.bin", Banner()));
    ASSERT_TRUE(File::WriteStringToFile(dir + "/collect.vff", Album()));
    ASSERT_TRUE(File::WriteStringToFile(dir + "/tag.dat", tag));
  }
  // The same as the session gets it.
  static void PutSeed(const std::string& dir, const std::string& tag)
  {
    Put(dir, tag);
    ASSERT_TRUE(File::WriteStringToFile(dir + "/banner.bin", Banner(true)));
  }
  static std::string Tag(const std::string& dir)
  {
    std::string text;
    EXPECT_TRUE(File::ReadFileToString(dir + "/tag.dat", text));
    return text;
  }
  // As if everything in there had been written an hour ago.
  static void Age(const std::string& dir)
  {
    for (const auto& entry : std::filesystem::recursive_directory_iterator(StringToPath(dir)))
    {
      std::filesystem::last_write_time(entry.path(), std::filesystem::file_time_type::clock::now() -
                                                         std::chrono::hours(1));
    }
  }
  // The tags of the folders beside the live save whose name starts like this.
  std::vector<std::string> Beside(const std::string& prefix) const
  {
    std::vector<std::string> tags;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(StringToPath(live).parent_path(), ec))
    {
      if (entry.is_directory() && PathToString(entry.path().filename()).starts_with(prefix))
        tags.push_back(Tag(PathToString(entry.path())));
    }
    return tags;
  }
  std::string root, live, session, backup;
};
}  // namespace

TEST_F(OrcaProgressDisk, LaterBootMustLoadTheSaveBeforeItCanRotateTheBackup)
{
  Put(live, "one");
  PutSeed(session, "one");
  Store first(live, session);
  ASSERT_EQ(first.CheckSeed(true), nullptr);
  EXPECT_EQ(first.Publish(true, {}), nullptr);
  EXPECT_FALSE(File::Exists(backup));
  Put(session, "two");
  ASSERT_EQ(first.Publish(true, {}), nullptr);
  EXPECT_EQ(Tag(live), "two");
  EXPECT_EQ(Tag(backup), "one");
  PutSeed(session, "two");
  Store second(live, session);
  ASSERT_EQ(second.CheckSeed(true), nullptr);
  Put(session, "new");
  EXPECT_NE(second.Publish(false, {}), nullptr);
  EXPECT_EQ(Tag(backup), "one");
  EXPECT_EQ(Tag(live), "two");
  ASSERT_EQ(second.Publish(true, {}), nullptr);
  EXPECT_EQ(Tag(live), "new");
  EXPECT_EQ(Tag(backup), "two");
}

TEST_F(OrcaProgressDisk, FirstKeepRefreshesTheOriginalAndCannotBeRepeated)
{
  Store first(live, session);
  ASSERT_EQ(first.CheckSeed(false), nullptr);
  Put(session, "one");
  int calls = 0;
  auto keep = [&] {
    ++calls;
    Put(live, "one");
    return true;
  };
  EXPECT_EQ(first.Publish(false, keep), nullptr);
  EXPECT_EQ(first.Publish(false, keep), nullptr);
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(Tag(live), "one");
}

TEST_F(OrcaProgressDisk, FailedOrIncompleteSeedAndTruncatedSessionCannotPublish)
{
  Put(live, "one");
  PutSeed(session, "one");
  Store failed(live, session);
  EXPECT_NE(failed.CheckSeed(false), nullptr);
  EXPECT_NE(failed.Publish(true, {}), nullptr);
  Store good(live, session);
  ASSERT_EQ(good.CheckSeed(true), nullptr);
  ASSERT_TRUE(File::WriteStringToFile(session + "/collect.vff", "partial"));
  Store short_copy(live, session);
  EXPECT_NE(short_copy.CheckSeed(true), nullptr);
  EXPECT_NE(good.Publish(true, {}), nullptr);
  EXPECT_EQ(Tag(live), "one");
  EXPECT_FALSE(File::Exists(backup));
}

TEST_F(OrcaProgressDisk, SecondWindowAndFullDiskLeaveTheFirstPublicationAlone)
{
  Put(live, "one");
  PutSeed(session, "one");
  const auto other = root + "/other";
  PutSeed(other, "one");
  Store first(live, session), second(live, other);
  Store full(live, session, nullptr, [](const Path&, const Path&) { return false; });
  ASSERT_EQ(first.CheckSeed(true), nullptr);
  ASSERT_EQ(second.CheckSeed(true), nullptr);
  ASSERT_EQ(full.CheckSeed(true), nullptr);
  Put(session, "two");
  EXPECT_STREQ(full.Publish(true, {}), "staging write failed");
  EXPECT_EQ(Tag(live), "one");
  ASSERT_EQ(first.Publish(true, {}), nullptr);
  Put(other, "bad");
  EXPECT_STREQ(second.Publish(true, {}), "original changed on disk");
  EXPECT_EQ(Tag(live), "two");
  EXPECT_EQ(Tag(backup), "one");
}

TEST_F(OrcaProgressDisk, FailedExchangeOrReadbackNeverDeletesTheGoodCopy)
{
  Put(live, "one");
  PutSeed(session, "one");
  Store failed(live, session, [](const Path&, const Path&, bool) { return false; });
  Store corrupt(live, session, [](const Path& stage, const Path& target, bool exists) {
    if (!Orca::Netplay::SoloSave::Install(stage, target, exists))
      return false;
    std::string tag;
    const auto file = PathToString(target / "tag.dat");
    if (File::ReadFileToString(file, tag) && tag == "two")
      return File::WriteStringToFile(file, "bad");
    return true;
  });
  ASSERT_EQ(failed.CheckSeed(true), nullptr);
  ASSERT_EQ(corrupt.CheckSeed(true), nullptr);
  Put(session, "two");
  EXPECT_STREQ(failed.Publish(true, {}), "atomic install unavailable");
  EXPECT_EQ(Tag(live), "one");
  EXPECT_STREQ(corrupt.Publish(true, {}), "readback failed, previous save restored");
  EXPECT_EQ(Tag(live), "one");
}

namespace
{
int s_busy_attempts = 0;
bool BusyInstall(const Path& stage, const Path& target, bool exists)
{
  return --s_busy_attempts < 0 && Orca::Netplay::SoloSave::Install(stage, target, exists);
}
}  // namespace

// REVIEW-362 S1: a virus scanner opens the files that were just written.
TEST_F(OrcaProgressDisk, ASaveHeldByAnotherProgramForAMomentIsStillReplaced)
{
  using namespace std::chrono_literals;
  Put(live, "one");
  PutSeed(session, "one");
  Store store(live, session, BusyInstall);
  ASSERT_EQ(store.CheckSeed(true), nullptr);
  Put(session, "two");
  store.SetPatience(100ms);
  s_busy_attempts = 1000;  // for good
  EXPECT_STREQ(store.Publish(true, {}), "atomic install unavailable");
  EXPECT_EQ(s_busy_attempts, 997);
  EXPECT_EQ(Tag(live), "one");
  EXPECT_FALSE(File::Exists(backup));
  s_busy_attempts = 2;
  EXPECT_EQ(store.Publish(true, {}), nullptr);
  EXPECT_EQ(Tag(live), "two");
  EXPECT_EQ(Tag(backup), "one");
}

#ifdef _WIN32
TEST_F(OrcaProgressDisk, ARealOpenFileDelaysTheSwapAndNeverBreaksIt)
{
  using namespace std::chrono_literals;
  Put(live, "one");
  PutSeed(session, "one");
  Store store(live, session);
  ASSERT_EQ(store.CheckSeed(true), nullptr);
  Put(session, "two");
  File::IOFile held(live + "/collect.vff", "rb");
  ASSERT_TRUE(held);
  store.SetPatience(100ms);
  EXPECT_STREQ(store.Publish(true, {}), "atomic install unavailable");
  EXPECT_EQ(Tag(live), "one");
  store.SetPatience(5000ms);
  std::thread release([&] {
    std::this_thread::sleep_for(500ms);
    held.Close();
  });
  EXPECT_EQ(store.Publish(true, {}), nullptr);
  release.join();
  EXPECT_EQ(Tag(live), "two");
  EXPECT_EQ(Tag(backup), "one");
}
#endif

// REVIEW-362 S6: a broken backup must not stop the good save from being replaced by a newer one.
TEST_F(OrcaProgressDisk, ADamagedBackupIsMovedAsideAndSavingGoesOn)
{
  Put(live, "one");
  PutSeed(session, "one");
  Put(backup, "old");
  ASSERT_TRUE(File::WriteStringToFile(backup + "/banner.bin", ""));
  Store store(live, session);
  ASSERT_EQ(store.CheckSeed(true), nullptr);
  Put(session, "two");
  EXPECT_EQ(store.Publish(true, {}), nullptr);
  EXPECT_EQ(Tag(live), "two");
  EXPECT_EQ(Tag(backup), "one");
  EXPECT_EQ(Beside("pplus-damaged-"), std::vector<std::string>{"old"});
}

TEST_F(OrcaProgressDisk, TheCopyFromBeforeTheMatchIsKeptWhenTheSessionIsSpoiled)
{
  const auto folder = root + "/WiiSession-test/Checked";
  Put(live, "one");
  PutSeed(session, "one");
  Store store(live, session);
  ASSERT_EQ(store.CheckSeed(true), nullptr);
  EXPECT_EQ(store.Checkpoint(true, folder), nullptr);
  Put(session, "one");  // the game wrote its banner again
  EXPECT_EQ(store.Checkpoint(true, folder), nullptr);
  EXPECT_FALSE(store.HasCheckpoint());  // nothing new yet
  EXPECT_STREQ(store.Publish(true, {}, true), "no checked copy");
  Put(session, "two");
  EXPECT_STREQ(store.Checkpoint(false, folder), "original not loaded by the game");
  ASSERT_EQ(store.Checkpoint(true, folder), nullptr);
  Put(session, "three");
  ASSERT_EQ(store.Checkpoint(true, folder), nullptr);
  // A copy that can't be made leaves the last good one.
  ASSERT_TRUE(File::WriteStringToFile(session + "/collect.vff", "partial"));
  EXPECT_NE(store.Checkpoint(true, folder), nullptr);
  EXPECT_EQ(Tag(live), "one");
  ASSERT_EQ(store.Publish(true, {}, true), nullptr);
  EXPECT_EQ(Tag(live), "three");
  EXPECT_EQ(Tag(backup), "one");
}

// REVIEW-362-2 R1.
TEST_F(OrcaProgressDisk, ACheckedCopyGoesOnceItIsNoLongerTheNewestState)
{
  const auto folder = root + "/WiiSession-test/Checked";
  Put(live, "one");
  PutSeed(session, "one");
  Store store(live, session);
  ASSERT_EQ(store.CheckSeed(true), nullptr);
  const auto copy_of_two = [&] {
    Put(session, "two");
    ASSERT_EQ(store.Checkpoint(true, folder), nullptr);
    EXPECT_TRUE(store.CheckedWaits());
    EXPECT_TRUE(File::Exists(folder + "/pplus.checked"));
  };
  const auto expect_gone = [&] {
    EXPECT_FALSE(store.HasCheckpoint());
    EXPECT_FALSE(store.CheckedWaits());
    EXPECT_FALSE(File::Exists(folder + "/pplus.checked"));
  };
  copy_of_two();
  Put(session, "one");  // changed back, and the next copy is due
  ASSERT_EQ(store.Checkpoint(true, folder), nullptr);
  expect_gone();
  copy_of_two();
  Put(session, "one");  // changed back, and closed before that
  ASSERT_EQ(store.Publish(true, {}), nullptr);
  expect_gone();
  EXPECT_EQ(Tag(live), "one");
  copy_of_two();
  Put(session, "three");  // changed again, and closed before that
  ASSERT_EQ(store.Publish(true, {}), nullptr);
  expect_gone();
  EXPECT_EQ(Tag(live), "three");
  EXPECT_EQ(Tag(backup), "one");
}

TEST_F(OrcaProgressDisk, ADamagedCheckedCopyIsNeverPublished)
{
  const auto folder = root + "/WiiSession-test/Checked";
  Put(live, "one");
  PutSeed(session, "one");
  Store store(live, session);
  ASSERT_EQ(store.CheckSeed(true), nullptr);
  Put(session, "two");
  ASSERT_EQ(store.Checkpoint(true, folder), nullptr);
  ASSERT_TRUE(File::WriteStringToFile(folder + "/a/tag.dat", "bad"));
  EXPECT_STREQ(store.Publish(true, {}, true), "incomplete session save");
  EXPECT_EQ(Tag(live), "one");
  EXPECT_FALSE(File::Exists(backup));
}

TEST_F(OrcaProgressDisk, TheFirstSessionCanKeepWhatFollowsItsOwnFirstSave)
{
  Store store(live, session);
  ASSERT_EQ(store.CheckSeed(false), nullptr);
  Put(session, "one");
  ASSERT_EQ(store.Publish(false, [&] { Put(live, "one"); return true; }), nullptr);
  Put(session, "two");
  ASSERT_EQ(store.Publish(false, {}), nullptr);
  EXPECT_EQ(Tag(live), "two");
  EXPECT_EQ(Tag(backup), "one");
}

TEST_F(OrcaProgressDisk, OnlyTheThreeNewestRefusedSavesStay)
{
  Put(live, "live");
  const auto parent = live.substr(0, live.rfind('/'));
  for (const char* tag : {"1", "2", "3", "4"})
  {
    Put(session, tag);
    ASSERT_TRUE(Store::KeepAside(session, live));
    EXPECT_FALSE(File::Exists(session));
  }
  EXPECT_EQ(Tag(parent + "/pplus-refused-0"), "4");
  EXPECT_EQ(Tag(parent + "/pplus-refused-1"), "3");
  EXPECT_EQ(Tag(parent + "/pplus-refused-2"), "2");
  EXPECT_FALSE(File::Exists(parent + "/pplus-refused-new"));
  // Nothing to keep: the three stay.
  EXPECT_FALSE(Store::KeepAside(session, live));
  EXPECT_EQ(Tag(parent + "/pplus-refused-0"), "4");
  EXPECT_EQ(Tag(parent + "/pplus-refused-2"), "2");
  EXPECT_EQ(Tag(live), "live");
}

TEST_F(OrcaProgressDisk, MenuLoadThenCleanMatchCanPublishButLaterBadSessionCannot)
{
  Put(live, "one");
  PutSeed(session, "one");
  Store store(live, session);
  ASSERT_EQ(store.CheckSeed(true), nullptr);
  Writes writes("session", true);
  writes.Observe("session", SAVE, Op::Read, 1, 0);
  writes.Menu();
  EXPECT_FALSE(writes.Loaded());
  writes.Observe("session", "/title/00010000/52534245/data/banner.bin", Op::Read, 2, 1);
  writes.Menu();
  writes.Setup(true);
  writes.Countdown();
  writes.End();
  writes.Restored();
  writes.Unlocks(true, 10, 40);  // the next frame, two seconds before the save below
  CompleteWrite(writes);
  Put(session, "two");
  ASSERT_EQ(writes.Refusal(300, 60), nullptr);
  ASSERT_EQ(store.Publish(writes.Loaded(), {}), nullptr);
  EXPECT_EQ(Tag(live), "two");
  PutSeed(session, "two");
  Store next(live, session);
  ASSERT_EQ(next.CheckSeed(true), nullptr);
  ASSERT_TRUE(File::WriteStringToFile(session + "/banner.bin", ""));
  EXPECT_NE(next.Publish(true, {}), nullptr);
  EXPECT_EQ(Tag(live), "two");
  EXPECT_EQ(Tag(backup), "one");
}

TEST(OrcaKeepProgress, OwnUnlocksMustBeBackWellBeforeASaveAndAllThroughIt)
{
  const auto save = [](u64 forced_at, u64 back_at, u64 write_at) {
    Writes writes("session", true);
    writes.Unlocks(false, forced_at, 60);
    writes.Unlocks(true, back_at, 60);
    writes.Observe("session", SAVE, Op::Write, 1, write_at);
    writes.Observe("session", SAVE, Op::Close, 1, write_at);
    return writes.Refusal(write_at + 120, 60);
  };
  // The game can have filled its buffer up to two seconds before it writes.
  EXPECT_STREQ(save(10, 1000, 1119), "forced unlocks in memory");
  EXPECT_EQ(save(10, 1000, 1120), nullptr);

  Writes during("session", true);
  during.Unlocks(false, 10, 60);
  during.Unlocks(true, 1000, 60);
  during.Observe("session", SAVE, Op::Write, 1, 2000);
  during.Unlocks(false, 2010, 60);
  during.Unlocks(true, 2020, 60);
  during.Observe("session", SAVE, Op::Write, 1, 2030);
  during.Observe("session", SAVE, Op::Close, 1, 2031);
  EXPECT_STREQ(during.Refusal(3000, 60), "forced unlocks in memory");

  // One long save, like the first one, stays one save.
  Writes longer("session", false);
  for (u64 tick = 100; tick < 900; tick += 100)
    longer.Observe("session", SAVE, Op::Write, 1, tick);
  longer.Observe("session", SAVE, Op::Close, 1, 900);
  EXPECT_STREQ(longer.Refusal(1100, 60), "first save not finished");  // still on the boot scene
  longer.Menu();
  EXPECT_EQ(longer.Refusal(1100, 60), nullptr);
}

namespace
{
u64 s_test_ticks = 0;
constexpr u64 TEST_FREQUENCY = 60;

// Project+'s own "Create save file?" on its boot scene (FirstSave.h).
class SaveQuestion final : public Orca::UX::GuestMemory
{
public:
  bool Valid(u32 address) const override { return address - TASK < 24; }
  u8 Read8(u32 address) const override { return u8(Read32(address & ~3u) >> (24 - 8 * (address & 3))); }
  u32 Read32(u32 address) const override
  {
    constexpr std::array<u32, 6> WORDS{0x80030068, 0x83E3005C, 0x2C000000,
                                       0x4182001C, 0x7C030378, 0x4AF193ED};
    return WORDS.at((address - TASK) / 4);
  }
  u16 Read16(u32 address) const override { return u16(Read32(address & ~3u) >> (16 - 8 * (address & 2))); }
  void Write8(u32, u8) override { ADD_FAILURE(); }
  void Write16(u32, u16) override { ADD_FAILURE(); }
  void Write32(u32, u32) override { ADD_FAILURE(); }

private:
  static constexpr u32 TASK = 0x811A6430;
};
}  // namespace

// ES makes the empty save folder before the game asks. That must not look like a save being
// written, or the question stays on screen unanswered.
TEST_F(OrcaKeepSave, ANewPlayersQuestionIsAnsweredFromTheRealFolderCreationOn)
{
  Writes writes(m_session->HostRoot(), false);
  Orca::active_writes = &writes;
  Orca::save_clock = [] { return s_test_ticks; };
  const Common::ScopeGuard unbind([] {
    Orca::active_writes = nullptr;
    Orca::save_clock = nullptr;
  });
  s_test_ticks = 10;
  writes.Unlocks(true, s_test_ticks, TEST_FREQUENCY);
  MakeDataDir(m_session.get(), m_data);  // as ES::DIVerify does
  EXPECT_FALSE(writes.Changed());

  const SaveQuestion memory{};
  Omc::FirstSave first;
  int pressed_at = 0;
  for (int frame = 1; frame <= 60 && !pressed_at; ++frame)
  {
    EXPECT_TRUE(first.Frame(memory, "scBoot", writes.Written(), writes.Writing(s_test_ticks)));
    if (first.Input().value_or(false))
      pressed_at = frame;
  }
  EXPECT_EQ(pressed_at, 30);

  // The game's files: created, still empty, then written. Only the last ends the presses.
  ASSERT_EQ(m_session->CreateFile(TITLE_UID, TITLE_GID, m_data + "/collect.vff", 0, FILE_MODES),
            ResultCode::Success);
  EXPECT_TRUE(writes.Changed());
  EXPECT_FALSE(writes.Written());
  WriteAsTitle(m_session.get(), m_data + "/banner.bin", m_banner);
  EXPECT_TRUE(writes.Written());
  EXPECT_TRUE(first.Frame(memory, "scBoot", writes.Written(), writes.Writing(s_test_ticks)));
  EXPECT_FALSE(first.Input());
  // Done, and the game says so itself.
  EXPECT_TRUE(writes.Writing(s_test_ticks + 119));
  EXPECT_FALSE(writes.Writing(s_test_ticks + 120));
  EXPECT_FALSE(first.Frame(memory, "scBoot", true, false));
  EXPECT_FALSE(first.Input());
}

TEST(OrcaKeepProgress, MetadataAloneCannotProveTheGameCompletedASave)
{
  Writes writes("session", false);
  writes.Observe("session", SAVE, Op::Create, 0, 100);
  EXPECT_STREQ(writes.Refusal(300, 60), "no completed game write");
}

// REVIEW-362 M3.
TEST_F(OrcaProgressDisk, ADamagedSaveGoesAsideAndThePreviousOneIsBack)
{
  using Repaired = Store::Repaired;
  Put(live, "one");
  Put(backup, "old");
  EXPECT_EQ(Store::Repair(live), Repaired::Nothing);
  EXPECT_EQ(Tag(live), "one");

  // Banner fine, the collection cut short.
  ASSERT_TRUE(File::WriteStringToFile(live + "/collect.vff", "partial"));
  EXPECT_EQ(Store::Repair(live), Repaired::Previous);
  EXPECT_EQ(Tag(live), "old");
  EXPECT_EQ(Tag(backup), "old");
  EXPECT_EQ(Beside("pplus-damaged-"), std::vector<std::string>{"one"});

  // And the next run saves again.
  PutSeed(session, "old");
  Store store(live, session);
  ASSERT_EQ(store.CheckSeed(true), nullptr);
  Put(session, "two");
  EXPECT_EQ(store.Publish(true, {}), nullptr);
  EXPECT_EQ(Tag(live), "two");
}

TEST_F(OrcaProgressDisk, AnAlbumOfTheRealSizeIsWholeAndAShorterOneIsNot)
{
  Put(live, "one");
  Put(backup, "old");
  EXPECT_EQ(Store::Repair(live), Store::Repaired::Nothing);
  // One sector short. Only the header can tell.
  ASSERT_TRUE(File::WriteStringToFile(live + "/collect.vff", Album().substr(0, 14630912 - 512)));
  EXPECT_EQ(Store::Repair(live), Store::Repaired::Previous);
  EXPECT_EQ(Tag(live), "old");
}

// REVIEW-362-2 R3.
TEST_F(OrcaProgressDisk, BlankTagsAndSettingsAreADamagedSaveAndNeverPublished)
{
  for (const char* name : {"/autosv0.bin", "/autosv1.bin"})
  {
    for (const char fill : {'\0', '\xff'})
    {
      Put(live, "one");
      PutSeed(session, "one");
      Put(backup, "old");
      Store store(live, session);
      ASSERT_EQ(store.CheckSeed(true), nullptr);
      const std::string blank(50816, fill);
      ASSERT_TRUE(File::WriteStringToFile(session + name, blank));
      EXPECT_NE(store.Checkpoint(true, root + "/WiiSession-test/Checked"), nullptr);
      EXPECT_NE(store.Publish(true, {}), nullptr);
      EXPECT_EQ(Tag(live), "one");
      EXPECT_EQ(Tag(backup), "old");
      ASSERT_TRUE(File::WriteStringToFile(live + name, blank));
      EXPECT_EQ(Store::Repair(live), Store::Repaired::Previous);
      EXPECT_EQ(Tag(live), "old");
      EXPECT_FALSE(File::Exists(live + name));
      File::DeleteDirRecursively(session);
    }
  }
}

// REVIEW-362-3 N3.
TEST_F(OrcaProgressDisk, OneBlankTagFileIsMadeAgainFromTheOther)
{
  const std::string tags(50816, 't');
  for (const bool first : {false, true})
  {
    for (const std::string& blank :
         {std::string(50816, '\0'), std::string(50816, '\xff'), std::string{}})
    {
      const auto lost = live + (first ? "/autosv0.bin" : "/autosv1.bin");
      const auto kept = live + (first ? "/autosv1.bin" : "/autosv0.bin");
      const auto contents = [](const std::string& path) {
        std::string bytes;
        EXPECT_TRUE(File::ReadFileToString(path, bytes));
        return bytes;
      };
      Put(live, "one");
      Put(backup, "old");
      ASSERT_TRUE(File::WriteStringToFile(kept, tags));
      ASSERT_TRUE(File::WriteStringToFile(lost, blank));
      // Another copy of the game may be between the two files right now.
      EXPECT_EQ(Store::Repair(live), Store::Repaired::Nothing);
      EXPECT_EQ(contents(lost), blank);
      Age(live);
      EXPECT_EQ(Store::Repair(live), Store::Repaired::Nothing);
      EXPECT_EQ(contents(lost), tags);
      EXPECT_EQ(contents(kept), tags);
      EXPECT_EQ(Tag(live), "one");
      EXPECT_EQ(Tag(backup), "old");
      EXPECT_TRUE(Beside("pplus-damaged-").empty());
      EXPECT_FALSE(File::Exists(live.substr(0, live.rfind('/')) + "/pplus-mend"));
    }
  }
}

TEST_F(OrcaProgressDisk, ADamagedSaveWithoutAGoodPreviousOneMakesANewPlayer)
{
  for (const bool backup_too : {false, true})
  {
    Put(live, "one");
    ASSERT_TRUE(File::WriteStringToFile(live + "/collect.vff", std::string(14 * 1024 * 1024, '\0')));
    if (backup_too)
    {
      Put(backup, "old");
      ASSERT_TRUE(File::WriteStringToFile(backup + "/banner.bin", ""));
    }
    // REVIEW-362-2 R6: another copy of the game may be writing its first save right now.
    EXPECT_EQ(Store::Repair(live), Store::Repaired::Nothing);
    EXPECT_EQ(Tag(live), "one");
    Age(live);
    EXPECT_EQ(Store::Repair(live), Store::Repaired::None);
    EXPECT_FALSE(File::Exists(live));
    EXPECT_EQ(File::Exists(backup), backup_too);
    EXPECT_TRUE(Store(live, session).Empty());
  }
  EXPECT_EQ(Beside("pplus-damaged-"), (std::vector<std::string>{"one", "one"}));
}

// REVIEW-362-2 R11.
TEST_F(OrcaProgressDisk, OfTheDamagedSavesTheFirstAndTheTwoNewestStay)
{
  Put(backup, "old");
  for (const char* tag : {"1", "2", "3", "4", "5"})
  {
    Put(live, tag);
    ASSERT_TRUE(File::WriteStringToFile(live + "/banner.bin", ""));
    ASSERT_EQ(Store::Repair(live), Store::Repaired::Previous);
    std::this_thread::sleep_for(std::chrono::milliseconds(2));  // named by the millisecond
  }
  auto left = Beside("pplus-damaged-");
  std::ranges::sort(left);
  EXPECT_EQ(left, (std::vector<std::string>{"1", "4", "5"}));
}

TEST_F(OrcaProgressDisk, ADamagedSaveThatCannotMoveStaysWhereItIs)
{
  Put(live, "one");
  Put(backup, "old");
  ASSERT_TRUE(File::WriteStringToFile(live + "/banner.bin", ""));
  EXPECT_EQ(Store::Repair(live, [](const Path&, const Path&, bool) { return false; }),
            Store::Repaired::Nothing);
  EXPECT_EQ(Tag(live), "one");
  EXPECT_EQ(Tag(backup), "old");
  EXPECT_TRUE(Beside("pplus-damaged-").empty());
}

// REVIEW-362-3 N2: the power went between the two moves. The installer ends there as well.
TEST_F(OrcaProgressDisk, ARepairThatWasCutOffIsFinishedAtTheNextStart)
{
  static int s_moves = 0;
  for (const bool empty_folder : {false, true})
  {
    Put(live, "one");
    Put(backup, "old");
    ASSERT_TRUE(File::WriteStringToFile(live + "/banner.bin", ""));
    s_moves = 0;
    EXPECT_EQ(Store::Repair(live,
                            [](const Path& stage, const Path& target, bool exists) {
                              return s_moves++ == 0 &&
                                     Orca::Netplay::SoloSave::Install(stage, target, exists);
                            }),
              Store::Repaired::Nothing);
    EXPECT_FALSE(File::Exists(live));
    // As ES makes it for a player without a save.
    if (empty_folder)
      ASSERT_TRUE(File::CreateFullPath(live + '/'));
    EXPECT_EQ(Store::Repair(live), Store::Repaired::Previous);
    EXPECT_EQ(Tag(live), "old");
    EXPECT_EQ(Tag(backup), "old");
  }
  EXPECT_EQ(Beside("pplus-damaged-"), (std::vector<std::string>{"one", "one"}));

  // Nothing waits there: the save was removed on purpose.
  ASSERT_TRUE(File::DeleteDirRecursively(live));
  EXPECT_EQ(Store::Repair(live), Store::Repaired::Nothing);
  EXPECT_FALSE(File::Exists(live));
}

// The same start, but something is in the folder, or a file has its name. All of it stays.
TEST_F(OrcaProgressDisk, FinishingACutOffRepairDeletesNothingThatIsThere)
{
  const auto parent = StringToPath(live).parent_path();
  for (const std::string what : {"/one", "/sub/", ""})
  {
    SCOPED_TRACE(what);
    ASSERT_TRUE(File::DeleteDirRecursively(PathToString(parent)));
    Put(backup, "old");
    Put(PathToString(parent / "pplus-0123abcd"), "old");  // what the repair was about to put there
    if (what.empty())
    {
      ASSERT_TRUE(File::WriteStringToFile(live, "x"));
      EXPECT_EQ(Store::Repair(live), Store::Repaired::Nothing);
      EXPECT_TRUE(File::IsFile(live));
      continue;
    }
    ASSERT_TRUE(File::CreateFullPath(live + what));
    if (what == "/one")
      ASSERT_TRUE(File::WriteStringToFile(live + what, "x"));
    Store::Repair(live);
    // A folder like that is a damaged save: moved aside whole.
    int found = 0;
    for (const auto& entry : std::filesystem::directory_iterator(parent))
      found += std::filesystem::exists(entry.path() / what.substr(1, 3));
    EXPECT_EQ(found, 1);
    EXPECT_EQ(Tag(backup), "old");
  }
}

namespace
{
// A session folder as a crash leaves it: claimed, with a checked copy of `checked` if any, and
// `last` as what the game wrote after that.
class OrcaLeftBehind : public OrcaProgressDisk
{
protected:
  std::string Folder(const std::string& name) const { return root + "/WiiSession-" + name; }
  void Leave(const std::string& name, const std::string& checked, const std::string& last,
             File::IOFile* keep_running = nullptr)
  {
    const auto data = Folder(name) + "/Wii/title/00010000/52534245/data";
    std::string began;
    ASSERT_TRUE(File::ReadFileToString(live + "/tag.dat", began));
    PutSeed(data, began);
    Store store(live, data);
    ASSERT_EQ(store.CheckSeed(true), nullptr);
    File::IOFile lock;
    ASSERT_TRUE(store.Claim(lock, Folder(name)));
    if (!checked.empty())
    {
      Put(data, checked);
      ASSERT_EQ(store.Checkpoint(true, Folder(name) + "/Checked"), nullptr);
      EXPECT_TRUE(store.CheckedWaits());
    }
    if (!last.empty())
      Put(data, last);
    if (keep_running)
      *keep_running = std::move(lock);
  }
};
}  // namespace

// REVIEW-362 M4.
TEST_F(OrcaLeftBehind, TheCheckedCopyOfACrashedRunIsUsedAtTheNextStart)
{
  Put(live, "one");
  Leave("00000001", "two", "");
  EXPECT_FALSE(Store::Recover(root, live));  // nothing lost
  EXPECT_EQ(Tag(live), "two");
  EXPECT_EQ(Tag(backup), "one");
  EXPECT_FALSE(File::Exists(Folder("00000001")));

  // With something the game wrote later, which nobody checked.
  Leave("00000002", "three", "unsure");
  EXPECT_TRUE(Store::Recover(root, live));
  EXPECT_EQ(Tag(live), "three");
  EXPECT_EQ(Tag(live.substr(0, live.rfind('/')) + "/pplus-refused-0"), "unsure");
  EXPECT_FALSE(File::Exists(Folder("00000002")));

  // Nothing written at all.
  Leave("00000003", "", "");
  EXPECT_FALSE(Store::Recover(root, live));
  EXPECT_EQ(Tag(live), "three");
  EXPECT_FALSE(File::Exists(Folder("00000003")));
}

TEST_F(OrcaLeftBehind, ACrashAfterChangingBackLeavesTheLiveSaveAlone)
{
  Put(live, "one");
  Leave("00000001", "two", "one");
  EXPECT_FALSE(Store::Recover(root, live));
  EXPECT_EQ(Tag(live), "one");
  EXPECT_FALSE(File::Exists(backup));
  EXPECT_FALSE(File::Exists(Folder("00000001")));
}

TEST_F(OrcaLeftBehind, ACopyThatIsNotSurelyNewerLeavesTheLiveSaveAlone)
{
  Put(live, "one");
  Leave("00000001", "two", "");
  Put(live, "other");  // saved by another run since
  EXPECT_TRUE(Store::Recover(root, live));
  EXPECT_EQ(Tag(live), "other");
  EXPECT_FALSE(File::Exists(backup));
  EXPECT_EQ(Tag(live.substr(0, live.rfind('/')) + "/pplus-refused-0"), "two");

  // The copy itself was changed or cut short.
  Leave("00000002", "three", "");
  ASSERT_TRUE(File::WriteStringToFile(Folder("00000002") + "/Checked/a/tag.dat", "bad"));
  Store::Recover(root, live);
  EXPECT_EQ(Tag(live), "other");
  EXPECT_FALSE(File::Exists(backup));
}

// REVIEW-362-2 R4.
TEST_F(OrcaLeftBehind, ACopyThatCannotBeReadRightNowWaitsForTheNextStart)
{
  Put(live, "one");
  Leave("00000001", "two", "");
  // Larger than anything Read takes: unreadable on every system, and no sign of damage.
  const auto busy = StringToPath(Folder("00000001") + "/Checked/a/busy");
  ASSERT_TRUE(File::WriteStringToFile(PathToString(busy), "x"));
  std::filesystem::resize_file(busy, 513 * 1024 * 1024);
  EXPECT_FALSE(Store::Recover(root, live));
  EXPECT_EQ(Tag(live), "one");
  EXPECT_TRUE(File::Exists(Folder("00000001")));
  std::filesystem::remove(busy);
  EXPECT_FALSE(Store::Recover(root, live));
  EXPECT_EQ(Tag(live), "two");
  EXPECT_FALSE(File::Exists(Folder("00000001")));
}

TEST_F(OrcaLeftBehind, FoldersInUseOrNotOursAreNeverTouched)
{
  Put(live, "one");
  File::IOFile running;
  Leave("00000001", "two", "", &running);
  Put(Folder("00000002") + "/Wii/title/00010000/52534245/data", "unclaimed");
  EXPECT_FALSE(Store::Recover(root, live));
  EXPECT_EQ(Tag(live), "one");
  EXPECT_EQ(Tag(Folder("00000001") + "/Checked/a"), "two");
  EXPECT_EQ(Tag(Folder("00000002") + "/Wii/title/00010000/52534245/data"), "unclaimed");
  running.Close();
  EXPECT_FALSE(Store::Recover(root, live));
  EXPECT_EQ(Tag(live), "two");
  EXPECT_TRUE(File::Exists(Folder("00000002")));
}

TEST_F(OrcaLeftBehind, WhatAnInterruptedSwapLeftIsClearedOnlyBesideAGoodSave)
{
  const auto parent = live.substr(0, live.rfind('/'));
  Put(live, "two");
  Put(parent + "/pplus-0000abcd", "one");  // the displaced save, before it became the backup
  Put(parent + "/pplus-0000abce", "two");
  ASSERT_TRUE(File::CreateFullPath(parent + "/pplus-0000abcf/"));
  ASSERT_TRUE(File::WriteStringToFile(live + "/banner.bin", ""));
  Store::Sweep(live);
  EXPECT_EQ(Tag(parent + "/pplus-0000abcd"), "one");
  Put(live, "two");
  Store::Sweep(live);
  EXPECT_EQ(Tag(live), "two");
  EXPECT_EQ(Tag(backup), "one");
  for (const char* gone : {"/pplus-0000abcd", "/pplus-0000abce", "/pplus-0000abcf"})
    EXPECT_FALSE(File::Exists(parent + gone)) << gone;
}

namespace
{
// Whole starts of the engine with the real folders, file systems, tracking and cleanup. Only the
// game and the clock are ours.
class OrcaFullRun : public OrcaProgressDisk
{
protected:
  void SetUp() override
  {
    OrcaProgressDisk::SetUp();
    s_test_ticks = 1000;
    Orca::save_clock = [] { return s_test_ticks; };
  }
  void TearDown() override
  {
    if (Core::WiiRootIsInitialized())
      Leave();
    Orca::save_clock = nullptr;
    OrcaProgressDisk::TearDown();
  }

  void Start()
  {
    // Any title with a private folder. The hosted pool's own way in needs a running engine.
    ASSERT_TRUE(Core::InitializeWiiRoot(true, 0x00010004524d4345));
    game = std::make_unique<HostFileSystem>(Common::RootUserPath(Common::FromWhichRoot::Session));
    const auto player = MakeFileSystem(Location::Configured);
    save = std::make_unique<Core::OrcaSessionSave>();
    save->Seed(player.get(), game.get(), TITLE, true);
    ASSERT_TRUE(save->Tracking());
    // ES::DIVerify.
    if (!game->GetMetadata(0, 0, DATA))
    {
      ASSERT_EQ(game->CreateFullPath(0, 0, DATA + '/', 0, ALL_RW), ResultCode::Success);
      ASSERT_EQ(game->SetMetadata(0, DATA, TITLE_UID, TITLE_GID, 0, DATA_MODES),
                ResultCode::Success);
    }
    Frames(300);
  }
  // The boot scene of a player who has a save: read it all, then replace the banner by itself.
  void LoadAndReachTheMenu()
  {
    for (const char* name : {"/banner.bin", "/collect.vff", "/autosv0.bin", "/autosv1.bin"})
    {
      const auto file = game->OpenFile(TITLE_UID, TITLE_GID, DATA + name, Mode::Read);
      ASSERT_TRUE(file);
      std::vector<u8> bytes(0x4000);
      ASSERT_TRUE(file->Read(bytes.data(), bytes.size()));
    }
    const std::string banner = DATA + "/banner.bin";
    ASSERT_EQ(game->Delete(TITLE_UID, TITLE_GID, banner), ResultCode::Success);
    ASSERT_EQ(game->CreateFile(TITLE_UID, TITLE_GID, banner, 0, FILE_MODES), ResultCode::Success);
    {
      const std::string bytes = Banner();
      const auto file = game->OpenFile(TITLE_UID, TITLE_GID, banner, Mode::Write);
      ASSERT_TRUE(file);
      ASSERT_TRUE(file->Write(reinterpret_cast<const u8*>(bytes.data()), bytes.size()));
    }
    s_test_ticks += 200;
    Writes_().Menu();
    ASSERT_TRUE(Writes_().Loaded());
  }
  // As in the offline trace: banner and collection once, then only the record, always as a pair.
  void GameSaves(char value)
  {
    for (const char* name : {"/banner.bin", "/collect.vff"})
    {
      const std::string path = DATA + name;
      if (game->GetMetadata(0, 0, path))
        continue;
      ASSERT_EQ(game->CreateFile(TITLE_UID, TITLE_GID, path, 0, FILE_MODES), ResultCode::Success);
      const bool banner = path.ends_with("banner.bin");
      const std::string bytes = banner ? Banner() : Album();
      const auto file = game->OpenFile(TITLE_UID, TITLE_GID, path, Mode::Write);
      ASSERT_TRUE(file);
      constexpr size_t PART = 1024 * 1024;
      for (size_t at = 0; at < bytes.size(); at += PART)
      {
        const size_t size = std::min(PART, bytes.size() - at);
        ASSERT_TRUE(file->Write(reinterpret_cast<const u8*>(bytes.data()) + at, size));
        ++s_test_ticks;
      }
    }
    SaveRecord(std::vector<u8>(RECORD_SIZE, static_cast<u8>(value)));
  }
  void SaveRecord(const std::vector<u8>& bytes)
  {
    for (const char* name : {"/autosv0.bin", "/autosv1.bin"})
    {
      const std::string path = DATA + name;
      if (!game->GetMetadata(0, 0, path))
        ASSERT_EQ(game->CreateFile(TITLE_UID, TITLE_GID, path, 0, FILE_MODES), ResultCode::Success);
      const auto file = game->OpenFile(TITLE_UID, TITLE_GID, path, Mode::Write);
      ASSERT_TRUE(file);
      ASSERT_TRUE(file->Write(bytes.data(), bytes.size()));
      s_test_ticks += 10;
    }
  }
  // 1.6 s after GAME!, still in the match scene, whoever won. The second one reads its table first.
  void MatchEndWrites()
  {
    std::vector<u8> sector(512);
    for (const u32 offset : {246304u, 32u, 57376u, 119328u, 246816u})
    {
      const auto file = game->OpenFile(TITLE_UID, TITLE_GID, DATA + "/collect.vff", Mode::ReadWrite);
      ASSERT_TRUE(file);
      ASSERT_TRUE(file->Seek(offset, IOS::HLE::FS::SeekMode::Set));
      ASSERT_TRUE(file->Read(sector.data(), sector.size()));
      ASSERT_TRUE(file->Seek(offset, IOS::HLE::FS::SeekMode::Set));
      ASSERT_TRUE(file->Write(std::vector<u8>(512, 'M').data(), 512));
      ++s_test_ticks;
    }
  }
  // From a character select, which has everyone unlocked, to the main menu and its save there.
  void LeaveCharacterSelect(const std::vector<u8>& record)
  {
    for (int i = 0; i < 100; ++i)
      Writes_().Unlocks(false, ++s_test_ticks, TEST_FREQUENCY);
    for (int i = 0; i < 20; ++i)
      Writes_().Unlocks(true, ++s_test_ticks, TEST_FREQUENCY);
    for (int i = 0; i < 10; ++i)
      Writes_().Unlocks(true, ++s_test_ticks, TEST_FREQUENCY, true);
    SaveRecord(record);
  }
  static Writes& Writes_() { return *Orca::active_writes; }
  // Time passes with the player's own values in memory.
  static void Frames(u64 ticks)
  {
    Writes_().Unlocks(true, s_test_ticks, TEST_FREQUENCY);
    s_test_ticks += ticks;
  }
  void OnTheMenu() { save->Checkpoint(game.get(), s_test_ticks, TEST_FREQUENCY); }
  static void Match()
  {
    Writes_().Setup(true);
    Writes_().Countdown();
    s_test_ticks += 1000;
    Writes_().End();
  }
  bool Close()
  {
    const bool kept = save->Publish(game.get(), s_test_ticks, TEST_FREQUENCY, true);
    Leave();
    return kept;
  }
  void Leave()
  {
    Orca::active_writes = nullptr;
    save.reset();
    game.reset();
    Core::ShutdownWiiRoot();
  }
  // The engine is gone from one moment to the next. Its folder stays.
  void EngineDies()
  {
    const auto folder = Common::RootUserPath(Common::FromWhichRoot::Session) + "/..";
    const auto path = StringToPath(folder).lexically_normal();
    const auto real = path.has_filename() ? path : path.parent_path();
    const auto hidden = StringToPath(root + "/hidden");
    Orca::active_writes = nullptr;
    save.reset();
    game.reset();
    std::filesystem::rename(real, hidden);
    Core::ShutdownWiiRoot();
    std::filesystem::rename(hidden, real);
  }
  // What the record holds in this folder: one letter, or 0 without one.
  static char Value(const std::string& dir)
  {
    std::string bytes, second;
    if (!File::ReadFileToString(dir + "/autosv0.bin", bytes) || bytes.empty())
      return 0;
    EXPECT_TRUE(File::ReadFileToString(dir + "/autosv1.bin", second));
    EXPECT_EQ(bytes, second);
    return bytes.find_first_not_of(bytes[0]) == std::string::npos ? bytes[0] : '?';
  }
  int Sessions() const
  {
    int count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(StringToPath(root)))
      count += PathToString(entry.path().filename()).starts_with("WiiSession-");
    return count;
  }
  std::string Beside(const char* name) const { return live.substr(0, live.rfind('/') + 1) + name; }
  void MakePlayerWith(char value)
  {
    Start();
    GameSaves(value);
    Writes_().Menu();
    Frames(300);
    OnTheMenu();
    ASSERT_TRUE(Close());
    ASSERT_EQ(Value(live), value);
  }

  static bool AlbumUntouched(const std::string& dir)
  {
    std::string bytes;
    return File::ReadFileToString(dir + "/collect.vff", bytes) && bytes == Album();
  }

  static constexpr size_t RECORD_SIZE = 50816;
  const std::string DATA = Common::GetTitleDataPath(TITLE);
  std::unique_ptr<HostFileSystem> game;
  std::unique_ptr<Core::OrcaSessionSave> save;
};
}  // namespace

TEST_F(OrcaFullRun, TagsAndSettingsFromBeforeAndAfterAMatchAreThereAtTheNextStart)
{
  // The first start makes the save, and it is on disk right away.
  Start();
  EXPECT_FALSE(Writes_().Seeded());
  GameSaves('a');
  Writes_().Menu();
  Frames(300);
  OnTheMenu();
  EXPECT_EQ(Value(live), 'a');
  EXPECT_TRUE(save->TakeNotice().empty());
  EXPECT_TRUE(Close());

  Start();
  EXPECT_TRUE(Writes_().Seeded());
  LoadAndReachTheMenu();
  GameSaves('b');  // a new tag
  Frames(300);
  OnTheMenu();
  Match();
  Writes_().Restored();
  Frames(300);
  GameSaves('c');  // records and another setting, back on the menu
  Frames(300);
  EXPECT_TRUE(Close());
  EXPECT_EQ(Value(live), 'c');
  EXPECT_EQ(Value(backup), 'a');
  EXPECT_FALSE(File::Exists(Beside("pplus-refused-0")));
  EXPECT_FALSE(File::Exists(Beside("pplus-lost")));
  EXPECT_EQ(Sessions(), 0);
}

// REVIEW-362-3 N1: started, looked around, closed.
TEST_F(OrcaFullRun, ARunWithoutAChangeLosesNothingAndSaysNothing)
{
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
  enum class End { AtOnce, OnTheMenu, InAMatch };
  for (const End end : {End::AtOnce, End::OnTheMenu, End::InAMatch})
  {
    SCOPED_TRACE(static_cast<int>(end));
    Start();
    EXPECT_TRUE(save->TakeNotice().empty());
    LoadAndReachTheMenu();
    if (end != End::AtOnce)
    {
      Frames(300);
      OnTheMenu();
      // Nothing new, so no copy of 15 MB is made either.
      EXPECT_FALSE(File::Exists(Common::RootUserPath(Common::FromWhichRoot::Session) +
                                "/../Checked/pplus.checked"));
    }
    if (end == End::InAMatch)
    {
      Writes_().Setup(true);
      Writes_().Countdown();
      s_test_ticks += 1000;
      MatchEndWrites();
    }
    Close();
    EXPECT_EQ(Value(live), 'a');
    EXPECT_TRUE(AlbumUntouched(live));
    EXPECT_FALSE(File::Exists(Beside("pplus-refused-0")));
    EXPECT_FALSE(File::Exists(Beside("pplus-lost")));
    EXPECT_EQ(Sessions(), 0);
  }
}

// REVIEW-362-2 R1: 4:3, then 16:9 again. The next start must not bring 4:3.
TEST_F(OrcaFullRun, ASettingChangedAndChangedBackStaysThatWay)
{
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
  for (const bool on_the_menu_for_long : {false, true})
  {
    Start();
    LoadAndReachTheMenu();
    GameSaves('b');
    Frames(300);
    OnTheMenu();
    GameSaves('a');
    Frames(300);
    if (on_the_menu_for_long)
      OnTheMenu();
    EXPECT_TRUE(Close());
    EXPECT_EQ(Value(live), 'a');
    EXPECT_EQ(Sessions(), 0);
  }
  Start();
  EXPECT_EQ(Value(live), 'a');
  EXPECT_TRUE(save->TakeNotice().empty());
  EXPECT_FALSE(File::Exists(Beside("pplus-refused-0")));
}

// The order of the trace: menu, a match with its five writes, back, a tag, the menu's save, quit.
TEST_F(OrcaFullRun, ATagMadeAfterAMatchIsKeptThoughTheMatchWroteToTheAlbum)
{
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
  Start();
  LoadAndReachTheMenu();
  for (int match = 0; match < 2; ++match)
  {
    Writes_().Setup(true);
    Writes_().Countdown();
    s_test_ticks += 1000;
    MatchEndWrites();
    Writes_().End();
    s_test_ticks += 500;  // the winner
    Writes_().Restored();
  }
  LeaveCharacterSelect(std::vector<u8>(RECORD_SIZE, 'j'));
  Frames(300);
  OnTheMenu();
  EXPECT_TRUE(Close());
  EXPECT_EQ(Value(live), 'j');
  EXPECT_TRUE(AlbumUntouched(live));
  EXPECT_EQ(Value(backup), 'a');
  EXPECT_FALSE(File::Exists(Beside("pplus-lost")));

  Start();
  EXPECT_TRUE(save->TakeNotice().empty());
  LoadAndReachTheMenu();
}

// The same, closed from the room or by a crash right after the match: the tag from before is there.
TEST_F(OrcaFullRun, ATagMadeBeforeAMatchIsKeptWhenTheRunEndsInTheRoom)
{
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
  Start();
  LoadAndReachTheMenu();
  LeaveCharacterSelect(std::vector<u8>(RECORD_SIZE, 'j'));
  Frames(300);
  OnTheMenu();
  Writes_().Setup(true);
  Writes_().Countdown();
  s_test_ticks += 1000;
  MatchEndWrites();
  EXPECT_FALSE(Close());
  EXPECT_EQ(Value(live), 'j');
  EXPECT_TRUE(AlbumUntouched(live));
  EXPECT_FALSE(File::Exists(Beside("pplus-lost")));  // only the album is behind
}

TEST_F(OrcaFullRun, ARecordWithForcedChallengesInItNeverReplacesThePlayersOwn)
{
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
  Start();
  LoadAndReachTheMenu();
  std::vector<u8> forced(RECORD_SIZE, 'x');
  std::fill_n(forced.begin() + 0x1600, 0x80, u8{2});
  LeaveCharacterSelect(forced);
  Frames(300);
  OnTheMenu();
  Close();
  EXPECT_EQ(Value(live), 'a');
  EXPECT_TRUE(File::Exists(Beside("pplus-lost")));
}

TEST_F(OrcaFullRun, ARefusalLastsOnlyUntilTheNextCleanSave)
{
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
  Start();
  LoadAndReachTheMenu();
  Match();
  GameSaves('x');  // on the results, with the match's rules
  Writes_().Restored();
  Frames(300);
  GameSaves('b');
  Frames(300);
  EXPECT_TRUE(Close());
  EXPECT_EQ(Value(live), 'b');
}

TEST_F(OrcaFullRun, OnlyARealLossIsToldAndOnlyOnce)
{
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
  Start();
  LoadAndReachTheMenu();
  GameSaves('b');
  Frames(300);
  OnTheMenu();
  Match();
  GameSaves('x');
  EXPECT_FALSE(Close());
  EXPECT_EQ(Value(live), 'b');  // the copy from before the match
  EXPECT_EQ(Value(Beside("pplus-refused-0")), 'x');
  EXPECT_EQ(Sessions(), 0);

  Start();
  EXPECT_FALSE(save->TakeNotice().empty());
  EXPECT_TRUE(save->TakeNotice().empty());
  LoadAndReachTheMenu();
  Match();  // refused too, but the game wrote nothing
  EXPECT_FALSE(Close());
  EXPECT_FALSE(File::Exists(Beside("pplus-refused-1")));
  Start();
  EXPECT_TRUE(save->TakeNotice().empty());
}

TEST_F(OrcaFullRun, ANewPlayerWhoLeavesAtOrDuringTheFirstSaveLosesNothing)
{
  Start();
  EXPECT_FALSE(Close());
  Start();
  GameSaves('a');  // whole by its size, but the game is still on the boot scene
  Frames(300);
  EXPECT_FALSE(Close());
  EXPECT_FALSE(File::Exists(live));
  EXPECT_FALSE(File::Exists(Beside("pplus-refused-0")));
  EXPECT_FALSE(File::Exists(Beside("pplus-lost")));
  EXPECT_EQ(Sessions(), 0);
}

TEST_F(OrcaFullRun, ACrashKeepsWhatWasCheckedOnTheMenu)
{
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
  Start();
  LoadAndReachTheMenu();
  GameSaves('b');
  Frames(300);
  OnTheMenu();
  EngineDies();
  EXPECT_EQ(Value(live), 'a');
  EXPECT_EQ(Sessions(), 1);
  Start();
  EXPECT_EQ(Value(live), 'b');
  EXPECT_EQ(Value(backup), 'a');
  EXPECT_EQ(Sessions(), 1);  // this one's own
  EXPECT_TRUE(save->TakeNotice().empty());
  LoadAndReachTheMenu();
}

// REVIEW-362-2 R7: a tag, B, and the window closed as soon as the menu has written it.
TEST_F(OrcaFullRun, ATagIsKeptWhenThePlayerClosesTheGameRightAfterIt)
{
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
  Start();
  LoadAndReachTheMenu();
  LeaveCharacterSelect(std::vector<u8>(RECORD_SIZE, 'j'));
  OnTheMenu();  // too early for a checked copy
  EXPECT_TRUE(Close());
  EXPECT_EQ(Value(live), 'j');
  EXPECT_EQ(Value(backup), 'a');
  EXPECT_FALSE(File::Exists(Beside("pplus-lost")));
  EXPECT_EQ(Sessions(), 0);
}

// REVIEW-362-2 R3: a power cut left the tags blank. The good save before it must not go with them.
TEST_F(OrcaFullRun, BlankTagsBringThePreviousSaveBackInsteadOfTheGamesDefaults)
{
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
  Start();
  LoadAndReachTheMenu();
  GameSaves('b');
  Frames(300);
  EXPECT_TRUE(Close());
  ASSERT_EQ(Value(backup), 'a');
  for (const char* name : {"/autosv0.bin", "/autosv1.bin"})
    ASSERT_TRUE(File::WriteStringToFile(live + name, std::string(RECORD_SIZE, '\0')));
  Start();
  EXPECT_FALSE(save->TakeNotice().empty());
  EXPECT_EQ(Value(live), 'a');
  LoadAndReachTheMenu();
  EXPECT_TRUE(Close());
  EXPECT_EQ(Value(live), 'a');
  EXPECT_EQ(Value(backup), 'a');
}

// REVIEW-362-2 R2: the match wrote to the album, and that is all.
TEST_F(OrcaFullRun, ACrashAfterAMatchIsNoLossAndKeepsWhatWasCheckedBefore)
{
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
  for (const bool with_a_tag : {false, true})
  {
    Start();
    LoadAndReachTheMenu();
    if (with_a_tag)
    {
      GameSaves('b');
      Frames(300);
      OnTheMenu();
    }
    Writes_().Setup(true);
    Writes_().Countdown();
    s_test_ticks += 1000;
    MatchEndWrites();
    EngineDies();
    Start();
    EXPECT_TRUE(save->TakeNotice().empty());
    EXPECT_EQ(Value(live), with_a_tag ? 'b' : 'a');
    EXPECT_TRUE(AlbumUntouched(live));
    EXPECT_FALSE(File::Exists(Beside("pplus-refused-0")));
    EXPECT_EQ(Sessions(), 1);  // this one's own
    LoadAndReachTheMenu();
    EXPECT_TRUE(Close());
  }
}

TEST_F(OrcaFullRun, ACleanSaveThatCannotReachTheDiskAtExitGetsThereAtTheNextStart)
{
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
  Start();
  LoadAndReachTheMenu();
  GameSaves('b');
  Frames(300);
  ASSERT_TRUE(File::Delete(Beside("pplus.lock")));
  ASSERT_TRUE(File::CreateDir(Beside("pplus.lock")));  // no publisher can lock it now
  EXPECT_FALSE(Close());
  EXPECT_EQ(Value(live), 'a');
  EXPECT_EQ(Sessions(), 1);
  EXPECT_FALSE(File::Exists(Beside("pplus-lost")));
  ASSERT_TRUE(File::DeleteDir(Beside("pplus.lock")));
  Start();
  EXPECT_EQ(Value(live), 'b');
  EXPECT_TRUE(save->TakeNotice().empty());
}

TEST_F(OrcaFullRun, ADamagedSaveIsToldAndTheNextGoodRunIsKept)
{
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
  ASSERT_TRUE(File::WriteStringToFile(live + "/collect.vff", "partial"));
  Age(live);
  Start();
  EXPECT_FALSE(Writes_().Seeded());  // a new player again: there was no previous save
  EXPECT_FALSE(Close());             // before the menu, so before the notice
  Start();                           // REVIEW-362-2 R9
  EXPECT_EQ(save->TakeNotice(), "Your save was damaged, so you have a new one.");
  GameSaves('b');
  Writes_().Menu();
  Frames(300);
  OnTheMenu();
  EXPECT_TRUE(Close());
  EXPECT_EQ(Value(live), 'b');
  Start();
  EXPECT_TRUE(Writes_().Seeded());
  EXPECT_TRUE(save->TakeNotice().empty());
}

#if GTEST_HAS_DEATH_TEST && !defined(_WIN32)
TEST_F(OrcaProgressDisk, ExitBeforeInstallKeepsLiveAndBackup)
{
  Put(live, "one");
  Put(backup, "old");
  PutSeed(session, "one");
  Store store(live, session, [](const Path&, const Path&, bool) -> bool { std::_Exit(42); });
  ASSERT_EQ(store.CheckSeed(true), nullptr);
  Put(session, "two");
  EXPECT_EXIT(store.Publish(true, {}), testing::ExitedWithCode(42), "");
  EXPECT_EQ(Tag(live), "one");
  EXPECT_EQ(Tag(backup), "old");
}

TEST_F(OrcaProgressDisk, ExitAfterInstallKeepsDisplacedOriginalUntilVerified)
{
  Put(live, "one");
  Put(backup, "old");
  PutSeed(session, "one");
  Store store(live, session, [](const Path& stage, const Path& target, bool exists) -> bool {
    if (!Orca::Netplay::SoloSave::Install(stage, target, exists))
      std::_Exit(1);
    std::_Exit(42);
  });
  ASSERT_EQ(store.CheckSeed(true), nullptr);
  Put(session, "two");
  EXPECT_EXIT(store.Publish(true, {}), testing::ExitedWithCode(42), "");
  EXPECT_EQ(Tag(live), "two");
  EXPECT_EQ(Tag(backup), "old");
  bool found = false;
  for (const auto& entry : std::filesystem::directory_iterator(StringToPath(live).parent_path()))
  {
    if (entry.is_directory() && entry.path() != StringToPath(backup) &&
        entry.path() != StringToPath(live))
      found |= Tag(PathToString(entry.path())) == "one";
  }
  EXPECT_TRUE(found);
}
#endif
