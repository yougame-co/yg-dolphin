// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <sys/file.h>
#include <unistd.h>
#endif

#include <gtest/gtest.h>

#include "Common/CommonTypes.h"
#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/NandPaths.h"
#include "Common/ScopeGuard.h"
#include "Common/StringUtil.h"
#include "Core/Core.h"
#include "Core/HW/SI/SI_DeviceGCController.h"
#include "Core/IOS/FS/FileSystem.h"
#include "Core/IOS/FS/HostBackend/FS.h"
#include "Core/Omc/FirstSave.h"
#include "Core/Omc/Hooks.h"
#include "Core/Orca/HiddenStart.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/PPlusSave.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/SoloSave.h"
#include "Core/System.h"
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
      EXPECT_EQ(result.outcome, Outcome::Kept) << result.detail;
      const std::string one = recovery + (earlier_recovery ? "1/one" : "/one");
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
  // OMC-0145 5: the new save is kept all the same.
  const auto result = Core::KeepSessionSave(m_session.get(), m_player.get(), TITLE);
  EXPECT_EQ(result.outcome, Outcome::Kept) << result.detail;
  MakePlayer(0);
  EXPECT_EQ(ReadAll(m_player.get(), recovery + "/collect.vff"), m_extra);
  EXPECT_EQ(ReadAll(m_player.get(), recovery + "1/collect.vff"), m_save);
  ExpectPlayerHasTheSave(m_player.get());
  EXPECT_FALSE(PlayerHasKeepFolder());
}

TEST_F(OrcaKeepSave, WithEveryRecoveryPlaceTakenNothingIsReplaced)
{
  MakeSessionSave();
  const auto recovery = m_data.substr(0, m_data.rfind('/')) + "/orcarecover";
  for (int i = 0; i < 10; ++i)
  {
    const auto place = i ? recovery + std::to_string(i) : recovery;
    MakeDataDir(m_player.get(), place);
    WriteAsTitle(m_player.get(), place + "/collect.vff", Pattern(100, static_cast<u8>(i)));
  }
  MakeDataDir(m_player.get(), m_data);
  WriteAsTitle(m_player.get(), m_data + "/collect.vff", m_save);
  const auto result = Core::KeepSessionSave(m_session.get(), m_player.get(), TITLE);
  EXPECT_EQ(result.outcome, Outcome::Failed);
  for (int i = 0; i < 10; ++i)
  {
    const auto place = i ? recovery + std::to_string(i) : recovery;
    EXPECT_EQ(ReadAll(m_player.get(), place + "/collect.vff"),
              Pattern(100, static_cast<u8>(i)));
  }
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
// An autosv file as Project+ writes it. `unlocks`: in one word of prizes. `tag`: in the tag list.
std::vector<u8> RealRecord(u8 unlocks, char tag)
{
  std::vector<u8> bytes(50816);
  bytes[3] = 0x14;
  bytes[6] = 0xC6;
  bytes[7] = 0x60;
  std::fill_n(bytes.begin() + 8 + 0x24C, 4, unlocks);
  bytes[16416] = static_cast<u8>(tag);
  return bytes;
}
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

// Test B of Dec 24: a new player's first save and a tag from a character select were refused half a
// second after our unlocks had left the game's memory, though none of them was in the bytes.
TEST(OrcaKeepProgress, ARecordIsJudgedByTheUnlocksInItsOwnBytes)
{
  const auto read = [](const std::vector<u8>& bytes) {
    return Orca::ReadRecordUnlocks(bytes.data(), bytes.size());
  };
  const auto own = read(RealRecord(5, 'a'));
  ASSERT_TRUE(own);
  EXPECT_EQ(own, read(RealRecord(5, 'b')));
  EXPECT_NE(own, read(RealRecord(0xff, 'a')));
  EXPECT_EQ(read(RealRecord(0, 'a')), Orca::RecordUnlocks{});
  EXPECT_FALSE(read(std::vector<u8>(50816, 1)));  // no such file
  EXPECT_FALSE(read(std::vector<u8>(50815)));

  enum class Rules { Never, OverBeforeTheMenu, JustOver, Now, Rollback };
  const auto kept = [&](std::optional<Orca::RecordUnlocks> loaded, u8 written, Rules rules) {
    Writes writes("session", true);
    writes.HasRecord(loaded);
    writes.Menu();
    if (rules != Rules::Never)
      writes.Setup(true);
    if (rules == Rules::Rollback)
      writes.Countdown();
    writes.Unlocks(false, 900, 60);
    if (rules == Rules::OverBeforeTheMenu)
      writes.Restored();
    writes.Unlocks(false, 990, 60);
    if (rules == Rules::JustOver)
      writes.Restored();
    writes.Unlocks(true, 1000, 60, true);  // both at the first moment of the menu
    const auto unlocks = read(RealRecord(written, 'b'));
    writes.Observe("session", RECORD, Op::Write, 1, 1005, 0, 50816, false, &*unlocks);
    writes.Observe("session", RECORD, Op::Close, 1, 1005);
    return writes.Unsure().empty() && !writes.LastUnsure();
  };
  EXPECT_TRUE(kept(own, 5, Rules::Never));
  EXPECT_TRUE(kept(own, 5, Rules::OverBeforeTheMenu));
  EXPECT_FALSE(kept(own, 0xff, Rules::Never));  // ours
  EXPECT_FALSE(kept(own, 0, Rules::Never));     // somebody else's
  EXPECT_FALSE(kept(std::nullopt, 5, Rules::Never));
  // No byte tells the match's rules from the player's.
  EXPECT_FALSE(kept(own, 5, Rules::JustOver));
  EXPECT_FALSE(kept(own, 5, Rules::Now));
  EXPECT_FALSE(kept(own, 5, Rules::Rollback));

  // What the player unlocks counts from the first save on that the clock accepts too.
  Writes writes("session", true);
  writes.HasRecord(own);
  writes.Menu();
  const auto more = read(RealRecord(7, 'b'));
  const auto save = [&](u64 tick) {
    writes.Observe("session", RECORD, Op::Write, 1, tick, 0, 50816, false, &*more);
    writes.Observe("session", RECORD, Op::Close, 1, tick);
    return writes.Unsure().empty();
  };
  writes.Unlocks(false, 10, 60);
  writes.Unlocks(true, 100, 60);
  EXPECT_FALSE(save(150));
  EXPECT_TRUE(save(1000));
  writes.Unlocks(false, 2000, 60);
  writes.Unlocks(true, 2100, 60);
  EXPECT_TRUE(save(2150));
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

// Without the sandbox all games share orca/user, and there this save is plain Brawl's as well.
TEST_F(OrcaProgressDisk, OnlyAListingsOwnFolderKeepsProgress)
{
  const auto own = [&](const std::string& name) {
    EXPECT_TRUE(File::CreateFullPath(root + name + '/')) << name;
    return Orca::Netplay::OwnListingFolder(root + name);
  };
  const std::string pack = "/user-listings/pack_" + std::string(64, 'a');
  const std::string branch = "/user-listings/project-plus@1750970f-ae5c-4176-a8de-ef4700076d5d";
  EXPECT_TRUE(own(pack));
  EXPECT_TRUE(own(branch));
  EXPECT_TRUE(own("/user-listings/user"));
  EXPECT_TRUE(Orca::Netplay::OwnListingFolder(root + pack + '/'));  // as File keeps it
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
    EXPECT_FALSE(Orca::Netplay::OwnListingFolder(root + name)) << name;
  EXPECT_FALSE(Orca::Netplay::OwnListingFolder(""));
  EXPECT_FALSE(Orca::Netplay::OwnListingFolder("user-listings/user"));
  ASSERT_TRUE(File::WriteStringToFile(root + "/user-listings/file", "x"));
  EXPECT_FALSE(Orca::Netplay::OwnListingFolder(root + "/user-listings/file"));
  // The app writes it in lower case, on every system.
  EXPECT_FALSE(Orca::Netplay::OwnListingFolder(root + "/User-Listings/user"));

  std::string windows = root + pack;
  std::ranges::replace(windows, '/', '\\');
#ifdef _WIN32
  EXPECT_TRUE(Orca::Netplay::OwnListingFolder(windows));
  EXPECT_TRUE(Orca::Netplay::OwnListingFolder(windows + '\\'));
  EXPECT_FALSE(Orca::Netplay::OwnListingFolder(windows + "\\Wii"));
#else
  EXPECT_FALSE(Orca::Netplay::OwnListingFolder(windows));
  // A link to the shared folder, or to the folder it is in.
  const auto link = [&](const std::string& to, const std::string& name) {
    std::filesystem::create_directory_symlink(StringToPath(root + to), StringToPath(root + name));
  };
  link("/user", "/user-listings/link");
  EXPECT_FALSE(Orca::Netplay::OwnListingFolder(root + "/user-listings/link"));
  EXPECT_FALSE(Orca::Netplay::OwnListingFolder(root + "/user-listings/link/"));
  ASSERT_TRUE(File::CreateFullPath(root + "/other/"));
  link("", "/other/user-listings");
  EXPECT_FALSE(Orca::Netplay::OwnListingFolder(root + "/other/user-listings/user"));
#endif
}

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

// REVIEW-0145-7 M1: half a copy filled the disk, so the notice of the loss didn't fit any more.
TEST_F(OrcaProgressDisk, ACheckedCopyThatDoesNotFitTakesNoSpaceAndLeavesTheGoodOne)
{
  static bool s_full;
  s_full = true;
  const auto folder = root + "/WiiSession-test/Checked";
  Put(live, "one");
  PutSeed(session, "one");
  Store store(live, session, nullptr, [](const Path& from, const Path& to) {
    std::string bytes;
    if (!File::ReadFileToString(PathToString(from), bytes))
      return false;
    const bool fits = !s_full || from.filename() != "collect.vff";
    if (!fits)
      bytes.resize(bytes.size() / 2);
    return File::WriteStringToFile(PathToString(to), bytes) && fits;
  });
  ASSERT_EQ(store.CheckSeed(true), nullptr);
  Put(session, "two");
  EXPECT_STREQ(store.Checkpoint(true, folder), "checkpoint write failed");
  EXPECT_FALSE(File::Exists(folder + "/a"));
  EXPECT_FALSE(store.HasCheckpoint());
  s_full = false;
  ASSERT_EQ(store.Checkpoint(true, folder), nullptr);
  EXPECT_EQ(Tag(folder + "/a"), "two");

  Put(session, "three");
  s_full = true;
  EXPECT_STREQ(store.Checkpoint(true, folder), "checkpoint write failed");
  EXPECT_FALSE(File::Exists(folder + "/b"));
  EXPECT_EQ(Tag(folder + "/a"), "two");
  // The copy fits, and only its record doesn't.
  s_full = false;
  ASSERT_TRUE(File::CreateDir(folder + "/pplus.checked.new"));
  EXPECT_STREQ(store.Checkpoint(true, folder), "checkpoint record failed");
  EXPECT_FALSE(File::Exists(folder + "/b"));
  EXPECT_TRUE(File::Exists(folder + "/pplus.checked"));
  EXPECT_TRUE(store.CheckedWaits());
  ASSERT_EQ(store.Publish(true, {}, true), nullptr);
  EXPECT_EQ(Tag(live), "two");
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

// REVIEW-0145 M1. The power cut itself needs a real PC.
TEST_F(OrcaProgressDisk, NoCheckedCopyOfASessionThatIsNotOnTheDisk)
{
  Put(live, "one");
  PutSeed(session, "one");
  Store store(live, session);
  ASSERT_EQ(store.CheckSeed(true), nullptr);
  Put(session, "two");
  const auto folder = root + "/WiiSession-test/Checked";
  const auto tag = StringToPath(session + "/tag.dat");
  using std::filesystem::perms, std::filesystem::perm_options;
  constexpr perms WRITE = perms::owner_write | perms::group_write | perms::others_write;
  std::filesystem::permissions(tag, WRITE, perm_options::remove);
  EXPECT_NE(store.Checkpoint(true, folder), nullptr);
  EXPECT_FALSE(store.HasCheckpoint());
  EXPECT_FALSE(File::Exists(folder + "/pplus.checked"));
  std::filesystem::permissions(tag, WRITE, perm_options::add);
  EXPECT_EQ(store.Checkpoint(true, folder), nullptr);
  EXPECT_TRUE(store.HasCheckpoint());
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

TEST_F(OrcaProgressDisk, RepeatedStartsCopyEachUsableImageOnlyOnce)
{
  const auto parent = live.substr(0, live.rfind('/'));
  const auto folder = root + "/WiiSession-test";
  Put(backup, "A");
  Put(parent + "/pplus-12345678", "A");
  Put(parent + "/pplus-abcdef01.old", "B");
  Put(parent + "/pplus-12345678.old.old", "other");
  ASSERT_TRUE(File::CreateFullPath(parent + "/pplus-01234567/"));
  ASSERT_TRUE(File::WriteStringToFile(parent + "/pplus-before-reset-0", "occupied"));
  const auto begin = std::chrono::steady_clock::now();
  Store::CopyBeforeReset(live, folder, Omc::FirstSave::NEEDED);
  const auto copied = std::chrono::steady_clock::now();
  Store::CopyBeforeReset(live, folder, Omc::FirstSave::NEEDED);
  const auto again = std::chrono::steady_clock::now();
  std::printf("Two reset images %.1f ms, duplicate start %.1f ms\n",
              std::chrono::duration<double, std::milli>(copied - begin).count(),
              std::chrono::duration<double, std::milli>(again - copied).count());
  EXPECT_EQ(Tag(backup), "A");
  EXPECT_EQ(Tag(parent + "/pplus-abcdef01.old"), "B");
  EXPECT_EQ(Tag(parent + "/pplus-before-reset-1"), "A");
  EXPECT_EQ(Tag(parent + "/pplus-before-reset-2"), "B");
  EXPECT_FALSE(File::Exists(parent + "/pplus-before-reset-3"));
  std::string text;
  ASSERT_TRUE(File::ReadFileToString(parent + "/pplus-before-reset-0", text));
  EXPECT_EQ(text, "occupied");
}

TEST_F(OrcaProgressDisk, NoSpaceOrFailedCopyStillAllowsTheFirstSave)
{
  const auto folder = root + "/WiiSession-test";
  const auto temp = live.substr(0, live.rfind('/')) + "/pplus-before-reset.tmp";
  Put(backup, "A");
  static int attempts;
  attempts = 0;
  const auto fail = [](const Path&, const Path& to) {
    ++attempts;
    EXPECT_TRUE(File::WriteStringToFile(PathToString(to), "partial"));
    return false;
  };
  Store::CopyBeforeReset(live, folder, ~u64{0}, fail);
  EXPECT_EQ(attempts, 0);
  Store::CopyBeforeReset(live, folder, Omc::FirstSave::NEEDED, fail);
  EXPECT_EQ(attempts, 1);
  EXPECT_FALSE(File::Exists(temp));
  EXPECT_TRUE(Beside("pplus-before-reset-").empty());
  Store fresh(live, session);
  ASSERT_EQ(fresh.CheckSeed(false), nullptr);
  Put(session, "D");
  ASSERT_EQ(fresh.Publish(false, [&] { Put(live, "D"); return true; }), nullptr);
  EXPECT_EQ(Tag(live), "D");
  EXPECT_EQ(Tag(backup), "A");
}

TEST_F(OrcaProgressDisk, FirstSaveCanPublishDuringAnotherStartsCopy)
{
  Put(backup, "A");
  Store other(live, session);
  ASSERT_EQ(other.CheckSeed(false), nullptr);
  Put(session, "D");
  static std::function<void()> publish;
  publish = [&] {
    EXPECT_EQ(other.Publish(false, [&] { Put(live, "D"); return true; }), nullptr);
  };
  Store::CopyBeforeReset(live, root + "/WiiSession-second", Omc::FirstSave::NEEDED,
                         [](const Path& from, const Path& to) {
                           if (publish)
                             std::exchange(publish, {})();
                           return std::filesystem::copy_file(from, to);
                         });
  publish = {};
  EXPECT_EQ(Tag(backup), "A");
  EXPECT_EQ(Tag(live), "D");
  EXPECT_TRUE(Beside("pplus-before-reset-").empty());
}

TEST_F(OrcaProgressDisk, ChangedSourceAndFailedReadbackNeverPublishAnArchive)
{
  Put(backup, "A");
  const auto folder = root + "/WiiSession-test";
  Store::CopyBeforeReset(live, folder, 0, [](const Path&, const Path& to) {
    return File::WriteStringToFile(PathToString(to), "partial");
  });
  EXPECT_TRUE(Beside("pplus-before-reset-").empty());
  Store::CopyBeforeReset(live, folder, 0, [](const Path& from, const Path& to) {
    if (!std::filesystem::copy_file(from, to))
      return false;
    return from.filename() != "tag.dat" || File::WriteStringToFile(PathToString(from), "B");
  });
  EXPECT_EQ(Tag(backup), "B");
  EXPECT_TRUE(Beside("pplus-before-reset-").empty());
}

#if GTEST_HAS_DEATH_TEST && !defined(_WIN32)
TEST_F(OrcaProgressDisk, CopySkipsAClaimBetweenOpenAndFlock)
{
  Put(backup, "A");
  const auto folder = root + "/WiiSession-test", second = root + "/WiiSession-second";
  ASSERT_TRUE(File::CreateFullPath(folder + "/"));
  File::IOFile claim(folder + "/pplus.session", "wb");
  ASSERT_TRUE(claim);
  // Process one has done the open in LockFile and is paused just before flock.
  // Process two must leave the empty, as yet unlocked claim alone.
  EXPECT_EXIT({
    Store::CopyBeforeReset(live, second, 0);
    std::_Exit(Beside("pplus-before-reset-").empty() ? 42 : 1);
  }, testing::ExitedWithCode(42), "");
  ASSERT_EQ(flock(fileno(claim.GetHandle()), LOCK_EX | LOCK_NB), 0);
  Store run(live, session);
  ASSERT_EQ(run.CheckSeed(false), nullptr);
  ASSERT_TRUE(run.Claim(claim, folder));
  Store::Recover(root, live);
  EXPECT_TRUE(File::Exists(folder + "/pplus.session"));
  EXPECT_EQ(Tag(backup), "A");
  claim.Close();
  Store::Recover(root, live);
  EXPECT_FALSE(File::Exists(folder + "/pplus.session"));
}
#endif

TEST_F(OrcaProgressDisk, AClaimOpenedDuringCopyStopsInstallation)
{
  const auto folder = root + "/WiiSession-test";
  Put(backup, "A");
  static std::string claim;
  claim = root + "/WiiSession-other/pplus.session";
  ASSERT_TRUE(File::CreateFullPath(claim));
  Store::CopyBeforeReset(live, folder, 0, [](const Path& from, const Path& to) {
    return File::WriteStringToFile(claim, "") && std::filesystem::copy_file(from, to);
  });
  EXPECT_TRUE(File::Exists(claim));
  EXPECT_TRUE(Beside("pplus-before-reset-").empty());
  EXPECT_EQ(Tag(backup), "A");
}

TEST_F(OrcaProgressDisk, APartialSourceNeverReplacesABetterArchive)
{
  const auto parent = live.substr(0, live.rfind('/')), folder = root + "/WiiSession-test";
  Put(backup, "A");
  const auto record = RealRecord(1, 'a');
  const std::string bytes(record.begin(), record.end());
  for (const auto* name : {"/autosv0.bin", "/autosv1.bin"})
    ASSERT_TRUE(File::WriteStringToFile(backup + name, bytes));
  Store::CopyBeforeReset(live, folder, 0);
  ASSERT_TRUE(File::Delete(backup + "/autosv1.bin"));
  Store::CopyBeforeReset(live, folder, 0);
  EXPECT_TRUE(File::Exists(parent + "/pplus-before-reset-1/autosv0.bin"));
  EXPECT_FALSE(File::Exists(parent + "/pplus-before-reset-1/autosv1.bin"));
  ASSERT_TRUE(File::WriteStringToFile(backup + "/banner.bin", ""));
  Store::CopyBeforeReset(live, folder, 0);
  EXPECT_FALSE(File::Exists(parent + "/pplus-before-reset-2"));
  for (const auto* name : {"/autosv0.bin", "/autosv1.bin"})
  {
    std::string saved;
    ASSERT_TRUE(File::ReadFileToString(parent + "/pplus-before-reset-0" + name, saved));
    EXPECT_EQ(saved, bytes);
  }
}

TEST_F(OrcaProgressDisk, AnotherClaimKeepsTheArchiveWriterOut)
{
  Put(backup, "A");
  const auto folder = root + "/WiiSession-test";
  ASSERT_TRUE(File::CreateFullPath(folder + "/"));
  Store run(live, session);
  File::IOFile held;
  ASSERT_TRUE(run.Claim(held, folder));
  Store::CopyBeforeReset(live, root + "/WiiSession-second", 0);
  EXPECT_EQ(Tag(backup), "A");
  EXPECT_TRUE(Beside("pplus-before-reset-").empty());
  held.Close();
  Store::CopyBeforeReset(live, root + "/WiiSession-second", 0);
  EXPECT_TRUE(Beside("pplus-before-reset-").empty());  // unresolved even after unlock
  ASSERT_TRUE(File::Delete(folder + "/pplus.session"));
  Store::CopyBeforeReset(live, root + "/WiiSession-second", 0);
  EXPECT_EQ(Beside("pplus-before-reset-"), (std::vector<std::string>{"A"}));
}

#if GTEST_HAS_DEATH_TEST && !defined(_WIN32)
TEST_F(OrcaProgressDisk, KilledArchiveWriterLeavesOnlyItsTemporaryCopy)
{
  const auto parent = live.substr(0, live.rfind('/'));
  const auto folder = root + "/WiiSession-test";
  Put(backup, "A");
  EXPECT_EXIT(Store::CopyBeforeReset(live, folder, 0, [](const Path& from, const Path& to) -> bool {
                std::_Exit(std::filesystem::copy_file(from, to) ? 42 : 1);
              }), testing::ExitedWithCode(42), "");
  EXPECT_TRUE(File::Exists(parent + "/pplus-before-reset.tmp"));
  EXPECT_TRUE(Beside("pplus-before-reset-").empty());
  EXPECT_EQ(Tag(backup), "A");
  Put(live, "D");
  Store::CopyBeforeReset(live, folder, 0);
  EXPECT_FALSE(File::Exists(parent + "/pplus-before-reset.tmp"));
  EXPECT_EQ(Tag(live), "D");
  EXPECT_EQ(Tag(backup), "A");
  EXPECT_TRUE(Beside("pplus-before-reset-").empty());
}
#endif

TEST_F(OrcaProgressDisk, OrdinaryRotationLeavesOnlyTheBaseFiles)
{
  Put(backup, "A");
  Put(live, "B");
  PutSeed(session, "B");
  Store store(live, session);
  ASSERT_EQ(store.CheckSeed(true), nullptr);
  Put(session, "C");
  ASSERT_EQ(store.Publish(true, {}), nullptr);
  EXPECT_EQ(Tag(live), "C");
  EXPECT_EQ(Tag(backup), "B");
  std::set<std::string> names;
  for (const auto& entry : std::filesystem::directory_iterator(StringToPath(live).parent_path()))
    names.insert(PathToString(entry.path().filename()));
  EXPECT_EQ(names, (std::set<std::string>{"data", "pplus-prev", "pplus.lock"}));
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

// REVIEW-0145 S1. Eight since seed 879 of the random test: with three, one crash and one refused
// save more were enough to push out the best one.
TEST_F(OrcaProgressDisk, OfTheRefusedSavesTheFirstAndTheSevenNewestStay)
{
  Put(live, "live");
  const auto parent = live.substr(0, live.rfind('/'));
  const auto expect_all = [&] {
    for (int slot = 0; slot < 8; ++slot)
    {
      SCOPED_TRACE(slot);
      EXPECT_EQ(Tag(parent + "/pplus-refused-" + std::to_string(slot)),
                std::to_string(slot == 7 ? 1 : 10 - slot));
    }
    EXPECT_FALSE(File::Exists(parent + "/pplus-refused-8"));
    EXPECT_FALSE(File::Exists(parent + "/pplus-refused-new"));
  };
  for (int tag = 1; tag <= 10; ++tag)
  {
    Put(session, std::to_string(tag));
    ASSERT_TRUE(Store::KeepAside(session, live));
    EXPECT_FALSE(File::Exists(session));
  }
  expect_all();
  // Cut off between two moves: nothing more is lost when it goes on.
  std::filesystem::rename(StringToPath(parent + "/pplus-refused-0"),
                          StringToPath(parent + "/pplus-refused-new"));
  EXPECT_FALSE(Store::KeepAside(session, live));
  // Nothing to keep: all of them stay.
  EXPECT_FALSE(Store::KeepAside(session, live));
  expect_all();
  EXPECT_EQ(Tag(live), "live");
}

// OMC-0145 4.
TEST_F(OrcaProgressDisk, NothingIsKeptAsideWhileAnotherCopyHoldsTheFolder)
{
  static std::string s_other, s_live;
  static bool s_kept = false;
  s_other = root + "/other";
  s_live = live;
  s_kept = false;
  Put(live, "one");
  PutSeed(session, "one");
  Put(s_other, "refused");
  Store store(live, session, [](const Path& stage, const Path& target, bool exists) {
    s_kept |= Store::KeepAside(s_other, s_live);
    return Orca::Netplay::SoloSave::Install(stage, target, exists);
  });
  ASSERT_EQ(store.CheckSeed(true), nullptr);
  Put(session, "two");
  EXPECT_EQ(store.Publish(true, {}), nullptr);
  EXPECT_FALSE(s_kept);
  EXPECT_EQ(Tag(s_other), "refused");
  EXPECT_TRUE(Store::KeepAside(s_other, live));
  EXPECT_EQ(Beside("pplus-refused-"), std::vector<std::string>{"refused"});

  // Sweep holds it itself.
  Put(live.substr(0, live.rfind('/')) + "/pplus-0000abcd", "displaced");
  Store::Sweep(live);
  EXPECT_EQ(Tag(live.substr(0, live.rfind('/')) + "/pplus-refused-0"), "displaced");
  EXPECT_EQ(Tag(live.substr(0, live.rfind('/')) + "/pplus-refused-1"), "refused");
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
  EXPECT_FALSE(first.Input().value_or(true));
  // Done, and the game says so itself. That page is answered as well.
  EXPECT_TRUE(writes.Writing(s_test_ticks + 119));
  EXPECT_FALSE(writes.Writing(s_test_ticks + 120));
  pressed_at = 0;
  for (int frame = 1; frame <= 60 && !pressed_at; ++frame)
  {
    EXPECT_TRUE(first.Frame(memory, "scBoot", true, false));
    if (first.Input().value_or(false))
      pressed_at = frame;
  }
  EXPECT_EQ(pressed_at, 30);
  EXPECT_FALSE(first.Frame(memory, "muMenuMain", true, false));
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

  // Nothing waits there, and the notice was told: the save was removed on purpose.
  Store::SetNotice(live, Store::Notice::None);
  ASSERT_TRUE(File::DeleteDirRecursively(live));
  EXPECT_EQ(Store::Repair(live), Store::Repaired::Nothing);
  EXPECT_FALSE(File::Exists(live));
}

// REVIEW-0145-2 M2: nobody may be refused at every start for a save that is no more.
TEST_F(OrcaProgressDisk, WithoutAGoodPreviousSaveACutOffRepairStartsOver)
{
  for (const bool damaged : {false, true})
  {
    SCOPED_TRACE(damaged);
    ASSERT_TRUE(File::CreateFullPath(live));
    if (damaged)
    {
      Put(backup, "old");
      ASSERT_TRUE(File::WriteStringToFile(backup + "/collect.vff", "partial"));
    }
    Store::SetNotice(live, Store::Notice::Previous);
    EXPECT_EQ(Store::Repair(live), Store::Repaired::Nothing);
    EXPECT_EQ(Store::DueNotice(live), Store::Notice::New);
    auto waits = Store::Waits::Unsure;
    EXPECT_FALSE(Store::Recover(root, live, nullptr, &waits));
    EXPECT_EQ(waits, Store::Waits::No);
  }
}

// REVIEW-0145 S2: whatever ends the program between the two moves, the next start knows.
TEST_F(OrcaProgressDisk, TheNoticeIsOnTheDiskBeforeADamagedSaveMoves)
{
  using Notice = Store::Notice;
  static std::string s_live;
  static Notice s_at_first_move;
  static int s_moves;
  static bool s_works;
  s_live = live;
  const auto installer = [](const Path& from, const Path& to, bool exists) {
    if (s_moves++ == 0)
      s_at_first_move = Store::DueNotice(s_live);
    return s_works && Orca::Netplay::SoloSave::Install(from, to, exists);
  };
  const auto damage = [&] {
    Put(live, "one");
    ASSERT_TRUE(File::WriteStringToFile(live + "/collect.vff", "partial"));
    Age(live);
    s_moves = 0;
    s_at_first_move = Notice::None;
  };
  // Nothing moved in the end: nothing to tell.
  s_works = false;
  damage();
  EXPECT_EQ(Store::Repair(live, installer), Store::Repaired::Nothing);
  EXPECT_EQ(s_at_first_move, Notice::New);
  EXPECT_EQ(Store::DueNotice(live), Notice::None);
  s_works = true;
  damage();
  EXPECT_EQ(Store::Repair(live, installer), Store::Repaired::None);
  EXPECT_EQ(s_at_first_move, Notice::New);
  Put(backup, "old");
  damage();
  EXPECT_EQ(Store::Repair(live, installer), Store::Repaired::Previous);
  EXPECT_EQ(s_at_first_move, Notice::Previous);

  // At the close of a run that puts back what it holds.
  Store::SetNotice(live, Notice::None);
  Put(live, "one");
  PutSeed(session, "one");
  Store store(live, session, installer);
  ASSERT_EQ(store.CheckSeed(true), nullptr);
  damage();
  EXPECT_TRUE(store.Restore(true, {}));
  EXPECT_EQ(s_at_first_move, Notice::New);
  EXPECT_EQ(Store::DueNotice(live), Notice::None);
  EXPECT_EQ(Tag(live), "one");
}

// REVIEW-0145-2, small point 1.
TEST_F(OrcaProgressDisk, WithoutItsNoticeADamagedSaveDoesNotMove)
{
  const auto lost = live.substr(0, live.rfind('/')) + "/pplus-lost";
  ASSERT_TRUE(File::CreateFullPath(lost + "/in the way/"));  // nobody can write it now
  Put(live, "one");
  PutSeed(session, "one");
  Store store(live, session);
  ASSERT_EQ(store.CheckSeed(true), nullptr);
  ASSERT_TRUE(File::WriteStringToFile(live + "/collect.vff", "partial"));
  Age(live);
  for (const bool with_previous : {false, true})
  {
    SCOPED_TRACE(with_previous);
    if (with_previous)
      Put(backup, "old");
    EXPECT_EQ(Store::Repair(live), Store::Repaired::Nothing);
    EXPECT_FALSE(store.Restore(true, {}));
    EXPECT_EQ(Tag(live), "one");
    EXPECT_TRUE(Beside("pplus-damaged-").empty());
  }
  ASSERT_TRUE(File::DeleteDirRecursively(lost));
  EXPECT_EQ(Store::Repair(live), Store::Repaired::Previous);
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

// REVIEW-0145-5 M1: a power cut while an ended run's folder went, and its record is unreadable.
TEST_F(OrcaLeftBehind, WhatIsLeftOfAnEndedRunRefusesNoStart)
{
  Put(live, "one");
  Leave("00000001", "two", "");
  ASSERT_TRUE(File::WriteStringToFile(Folder("00000001") + "/" + std::string(Store::CLAIM),
                                      "pplus1 ended" + std::string(28, ' ') + "\n"));
  const std::string record = Folder("00000001") + "/Checked/pplus.checked";
  ASSERT_TRUE(File::Delete(record));
  ASSERT_TRUE(File::CreateDir(record));  // it is there, and nobody can read it
  auto waits = Store::Waits::Safe;
  EXPECT_FALSE(Store::Recover(root, live, nullptr, &waits));
  EXPECT_EQ(waits, Store::Waits::No);
  EXPECT_EQ(Tag(live), "one");
  EXPECT_FALSE(File::Exists(Folder("00000001")));
}

// REVIEW-0145-5: the save on disk is held just when the crashed run's is compared with it.
TEST_F(OrcaLeftBehind, WhileTheLiveSaveCannotBeReadTheNewerOneWaits)
{
  Put(live, "one");
  Leave("00000001", "two", "");
  // Larger than anything Read takes: unreadable, and no sign of damage.
  const auto album = StringToPath(live + "/collect.vff");
  const auto size = std::filesystem::file_size(album);
  std::filesystem::resize_file(album, 513 * 1024 * 1024);
  auto waits = Store::Waits::No;
  EXPECT_FALSE(Store::Recover(root, live, nullptr, &waits));
  EXPECT_EQ(waits, Store::Waits::Unsure);
  EXPECT_TRUE(File::Exists(Folder("00000001")));
  std::filesystem::resize_file(album, size);
  EXPECT_FALSE(Store::Recover(root, live, nullptr, &waits));
  EXPECT_EQ(waits, Store::Waits::No);
  EXPECT_EQ(Tag(live), "two");
}

TEST_F(OrcaLeftBehind, ACrashAfterChangingBackLeavesTheLiveSaveAlone)
{
  Put(live, "one");
  Leave("00000001", "two", "one");
  EXPECT_FALSE(Store::Recover(root, live));
  EXPECT_EQ(Tag(live), "one");
  EXPECT_FALSE(File::Exists(backup));
  EXPECT_FALSE(File::Exists(Folder("00000001")));
  // REVIEW-0145 M1: kept all the same, without a word.
  EXPECT_EQ(Tag(live.substr(0, live.rfind('/')) + "/pplus-refused-0"), "two");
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

// REVIEW-0145-3 M1: what no later start can use must not refuse them all.
TEST_F(OrcaLeftBehind, ACopyThatCanNeverGoInIsKeptAsideAtOnce)
{
  Put(live, "long tags");
  Leave("00000001", "short", "");
  auto waits = Store::Waits::Safe;
  EXPECT_TRUE(Store::Recover(root, live, nullptr, &waits));
  EXPECT_EQ(waits, Store::Waits::No);
  EXPECT_EQ(Tag(live), "long tags");
  EXPECT_EQ(Tag(live.substr(0, live.rfind('/')) + "/pplus-refused-0"), "short");
  EXPECT_FALSE(File::Exists(Folder("00000001")));
}

// While the newest copy waits, an older one of another run doesn't go in before it.
TEST_F(OrcaLeftBehind, NothingOlderOvertakesACopyThatWaits)
{
  static int s_moves;
  Put(live, "one");
  Leave("00000001", "old", "");
  std::this_thread::sleep_for(std::chrono::milliseconds(20));  // the copies carry their time
  Leave("00000002", "new", "");
  s_moves = 0;
  EXPECT_FALSE(Store::Recover(root, live, [](const Path& from, const Path& to, bool exists) {
    return ++s_moves > 100 && Orca::Netplay::SoloSave::Install(from, to, exists);
  }));
  EXPECT_EQ(Tag(live), "one");
  EXPECT_TRUE(File::Exists(Folder("00000001")));
  EXPECT_TRUE(File::Exists(Folder("00000002")));
  EXPECT_TRUE(Store::Recover(root, live));  // the older one is told and kept aside
  EXPECT_EQ(Tag(live), "new");
  EXPECT_EQ(Tag(live.substr(0, live.rfind('/')) + "/pplus-refused-0"), "old");
}

// Seeds 332 and 1166 of the random test: the newer one had to wait, then pplus-prev was damaged.
TEST_F(OrcaLeftBehind, ADamagedPreviousSaveDoesNotStopTheNewerOneOnceItIsBack)
{
  enum class Since
  {
    Nothing,
    Saved,  // with the notice still there, as by another copy of the game
    SavedAndTold,
  };
  for (const auto since : {Since::Nothing, Since::Saved, Since::SavedAndTold})
  {
    SCOPED_TRACE(static_cast<int>(since));
    File::DeleteDirRecursively(root + "/Wii");
    Put(live, "two");
    Put(backup, "one");
    Leave("00000001", "new", "");
    ASSERT_TRUE(File::WriteStringToFile(live + "/collect.vff", "partial"));
    Age(live);
    ASSERT_EQ(Store::Repair(live), Store::Repaired::Previous);
    ASSERT_EQ(Store::DueNotice(live), Store::Notice::Previous);
    ASSERT_EQ(Tag(live), "one");
    ASSERT_TRUE(File::WriteStringToFile(backup + "/collect.vff", "partial"));
    if (since != Since::Nothing)
      Put(live, "own");
    if (since == Since::SavedAndTold)
      ASSERT_TRUE(Store::SetNotice(live, Store::Notice::None));
    EXPECT_EQ(Store::Recover(root, live), since != Since::Nothing);
    EXPECT_FALSE(File::Exists(Folder("00000001")));
    if (since == Since::Nothing)
    {
      EXPECT_EQ(Tag(live), "new");
      EXPECT_EQ(Tag(backup), "one");
      EXPECT_EQ(Store::DueNotice(live), Store::Notice::None);
    }
    else
    {
      EXPECT_EQ(Tag(live), "own");
      EXPECT_EQ(Tag(live.substr(0, live.rfind('/')) + "/pplus-refused-0"), "new");
    }
  }
}

// Seeds 1828 and 1850 of the random test.
TEST_F(OrcaLeftBehind, ALossThatNobodyWasToldOfIsStillToldAfterARepair)
{
  using Notice = Store::Notice;
  for (const bool lost_first : {false, true})
  {
    SCOPED_TRACE(lost_first);
    File::DeleteDirRecursively(root + "/Wii");
    Put(live, "one");
    Leave("00000001", "", "");
    if (lost_first)
      ASSERT_TRUE(Store::SetNotice(live, Notice::Lost));
    ASSERT_TRUE(File::WriteStringToFile(live + "/collect.vff", "partial"));
    Age(live);
    ASSERT_EQ(Store::Repair(live), Store::Repaired::None);
    EXPECT_EQ(Store::DueNotice(live), Notice::New);
    if (!lost_first)
      ASSERT_TRUE(Store::SetNotice(live, Notice::Lost));
    EXPECT_EQ(Store::DueNotice(live), Notice::New);
    EXPECT_FALSE(Store::Recover(root, live));
    EXPECT_EQ(Tag(live), "one");
    EXPECT_EQ(Store::DueNotice(live), Notice::Lost);
    ASSERT_TRUE(Store::SetNotice(live, Notice::None));
    EXPECT_EQ(Store::DueNotice(live), Notice::None);
  }
  // From before there could be two, and what no program wrote: that never stops a start.
  const auto file = live.substr(0, live.rfind('/')) + "/pplus-lost";
  for (const auto& [text, notice] :
       {std::pair{"1\n", Notice::Lost}, std::pair{"2\n", Notice::Previous},
        std::pair{"3\n", Notice::New}, std::pair{"", Notice::Lost}, std::pair{"2", Notice::Lost},
        std::pair{"3 ", Notice::Lost}, std::pair{"x\n", Notice::Lost}})
  {
    SCOPED_TRACE(text);
    ASSERT_TRUE(File::WriteStringToFile(file, text));
    EXPECT_EQ(Store::DueNotice(live), notice);
    auto waits = Store::Waits::Safe;
    EXPECT_FALSE(Store::Recover(root, live, nullptr, &waits));
    EXPECT_EQ(waits, Store::Waits::No);
    EXPECT_EQ(Tag(live), "one");
  }
}

namespace
{
// Two crashed runs, and the player removed the save of the older one before the newer one began.
// Something then damaged the new save.
class OrcaTwoCrashedRuns : public OrcaLeftBehind
{
protected:
  static constexpr const char* FIRST = "00000001";
  static constexpr const char* SECOND = "00000002";

  // `held`: the older one's claim can't be read when the newer one begins.
  void Crashed(const char* older, const char* newer, bool copied, bool held = false)
  {
    File::DeleteDirRecursively(root + "/Wii");
    for (const char* name : {FIRST, SECOND})
      File::DeleteDirRecursively(Folder(name));
    Put(live, "old");
    File::IOFile claim;
    Leave(older, copied ? "bit" : "", "", &claim);
    if (!held)
      claim.Close();
    ASSERT_TRUE(File::DeleteDirRecursively(live));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));  // the claims carry their time
    Put(live, "new");
    Leave(newer, "", "");
  }
  void DamageLive()
  {
    ASSERT_TRUE(File::WriteStringToFile(live + "/collect.vff", "partial"));
    Age(live);
    ASSERT_EQ(Store::Repair(live), Store::Repaired::None);
    ASSERT_TRUE(Store::SetNotice(live, Store::Notice::New));
  }
  std::string Claim(const std::string& name) const
  {
    std::string text;
    EXPECT_TRUE(File::ReadFileToString(Folder(name) + "/pplus.session", text));
    return text;
  }
  void SetClaim(const std::string& name, const std::string& text)
  {
    ASSERT_TRUE(File::WriteStringToFile(Folder(name) + "/pplus.session", text));
  }
  // As if the clock had been set back after this run.
  void FromTheFuture(const std::string& name, bool copied)
  {
    std::string text = Claim(name);
    ASSERT_EQ(text.size(), 63u);
    SetClaim(name, text.replace(50, 12, "ffffffffffff"));
    if (!copied)
      return;
    const std::string record = Folder(name) + "/Checked/pplus.checked";
    ASSERT_TRUE(File::ReadFileToString(record, text));
    std::istringstream in(text);
    std::string version, from, digest, time, copy;
    ASSERT_TRUE(in >> version >> from >> digest >> time >> copy);
    ASSERT_TRUE(File::WriteStringToFile(
        record, version + " " + from + " " + digest + " ffffffffffff " + copy + "\n"));
  }
  std::string Aside() const { return Tag(live.substr(0, live.rfind('/')) + "/pplus-refused-0"); }
};
}  // namespace

// Seed 31 of the random test: the older one's save came back, without a word.
TEST_F(OrcaTwoCrashedRuns, TheLaterOneGivesTheSaveBackWhateverTheClockSays)
{
  for (const bool copied : {false, true})
  {
    for (const bool clock_back : {false, true})
    {
      for (const auto& [older, newer] : {std::pair{FIRST, SECOND}, std::pair{SECOND, FIRST}})
      {
        SCOPED_TRACE(std::string(copied ? "copied " : "") + (clock_back ? "clock back " : "") +
                     older);
        ASSERT_NO_FATAL_FAILURE(Crashed(older, newer, copied));
        if (clock_back)
          ASSERT_NO_FATAL_FAILURE(FromTheFuture(older, copied));
        ASSERT_NO_FATAL_FAILURE(DamageLive());
        // What the older one had changed is told, as always.
        EXPECT_EQ(Store::Recover(root, live), copied);
        EXPECT_EQ(Tag(live), "new");
        EXPECT_EQ(Store::DueNotice(live), Store::Notice::None);
        EXPECT_FALSE(File::Exists(Folder(older)));
        EXPECT_FALSE(File::Exists(Folder(newer)));
      }
    }
  }
}

#ifndef _WIN32
// REVIEW-0145-7, small point 1: it was passed over, so the later run could get the lower number.
TEST_F(OrcaTwoCrashedRuns, BesideAFolderThatCannotBeAskedARunHasNoNumber)
{
  const auto loop = StringToPath(Folder("loop"));
  std::filesystem::create_symlink(loop, loop);  // asking for anything in it fails
  Put(live, "old");
  Leave(FIRST, "", "");
  EXPECT_EQ(Claim(FIRST).substr(41, 8), "00000000");
  std::filesystem::remove(loop);
  File::DeleteDirRecursively(Folder(FIRST));
  Leave(FIRST, "", "");
  EXPECT_EQ(Claim(FIRST).substr(41, 8), "00000001");
}
#endif

TEST_F(OrcaTwoCrashedRuns, WhenNobodyCanSayWhichIsTheLaterOneThePlayerIsTold)
{
  enum class Why
  {
    Held,      // when the newer one began
    OldClaim,  // from before a claim had a number
  };
  for (const auto why : {Why::Held, Why::OldClaim})
  {
    for (const bool copied : {false, true})
    {
      for (const auto& [older, newer] : {std::pair{FIRST, SECOND}, std::pair{SECOND, FIRST}})
      {
        SCOPED_TRACE(std::to_string(static_cast<int>(why)) + (copied ? " copied " : " ") + older);
        ASSERT_NO_FATAL_FAILURE(Crashed(older, newer, copied, why == Why::Held));
        if (why == Why::OldClaim)
          SetClaim(older, Claim(older).substr(0, 40) + "\n");
        ASSERT_NO_FATAL_FAILURE(DamageLive());
        Store::Recover(root, live);
        EXPECT_EQ(Store::DueNotice(live), Store::Notice::Lost);
        EXPECT_EQ(Tag(live), copied ? "bit" : "new");
        EXPECT_EQ(Aside(), copied ? "new" : "old");
      }
    }
  }
}

// OMC-0145, row 1 of the list of other deletions.
TEST_F(OrcaLeftBehind, ACheckedCopyWithoutAFittingRecordIsKeptAside)
{
  const auto refused = live.substr(0, live.rfind('/')) + "/pplus-refused-";
  for (const bool record : {false, true})
  {
    SCOPED_TRACE(record);
    for (const char* slot : {"0", "1", "2"})
      File::DeleteDirRecursively(refused + slot);
    const auto spoil = [&](const std::string& name) {
      const auto checked = Folder(name) + "/Checked";
      ASSERT_TRUE(File::WriteStringToFile(checked + (record ? "/pplus.checked" : "/a/more.dat"), "x"));
    };
    Put(live, "one");
    Leave("00000001", "two", "unsure");
    spoil("00000001");
    EXPECT_TRUE(Store::Recover(root, live));
    EXPECT_EQ(Tag(live), "one");
    EXPECT_EQ(Tag(refused + "0"), "unsure");
    EXPECT_EQ(Tag(refused + "1"), "two");
    EXPECT_FALSE(File::Exists(Folder("00000001")));

    // Changed back later: the copy is outdated, whatever its record says. Kept without a word.
    Leave("00000002", "three", "one");
    spoil("00000002");
    EXPECT_FALSE(Store::Recover(root, live));
    EXPECT_EQ(Tag(refused + "0"), "three");
    EXPECT_FALSE(File::Exists(Folder("00000002")));
  }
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

// REVIEW-0145 M2.
TEST_F(OrcaLeftBehind, AMoveThatFailsForAMomentStillPutsTheSaveBack)
{
  static int s_failures;
  Put(live, "one");
  Leave("00000001", "", "");
  ASSERT_TRUE(File::WriteStringToFile(live + "/collect.vff", "partial"));
  Age(live);
  ASSERT_EQ(Store::Repair(live), Store::Repaired::None);
  s_failures = 3;
  EXPECT_FALSE(Store::Recover(root, live, [](const Path& from, const Path& to, bool exists) {
    return s_failures-- <= 0 && Orca::Netplay::SoloSave::Install(from, to, exists);
  }));
  EXPECT_EQ(Tag(live), "one");
  EXPECT_EQ(Store::DueNotice(live), Store::Notice::None);
  EXPECT_FALSE(File::Exists(Folder("00000001")));
}

// REVIEW-0145 S7.
TEST_F(OrcaLeftBehind, WhileThePreviousSaveCannotBeReadTheNewerOneWaits)
{
  for (const bool with_previous : {false, true})
  {
    SCOPED_TRACE(with_previous);
    File::DeleteDirRecursively(root + "/Wii");
    Put(live, "one");
    Put(backup, "old");  // as long as the other: a shorter file never replaces one
    const std::string album = backup + "/collect.vff";
    if (!with_previous)
      ASSERT_TRUE(File::WriteStringToFile(album, "partial"));
    Leave("00000001", "", "");
    ASSERT_TRUE(File::WriteStringToFile(live + "/collect.vff", "partial"));
    Age(live);
    ASSERT_EQ(Store::Repair(live),
              with_previous ? Store::Repaired::Previous : Store::Repaired::None);
    // Larger than anything Read takes: unreadable, and no sign of damage.
    const auto size = std::filesystem::file_size(StringToPath(album));
    std::filesystem::resize_file(StringToPath(album), 513 * 1024 * 1024);
    auto waits = Store::Waits::Unsure;
    EXPECT_FALSE(Store::Recover(root, live, nullptr, &waits));
    EXPECT_EQ(waits, Store::Waits::Safe);  // also with the older one back: a save would replace it
    EXPECT_TRUE(File::Exists(Folder("00000001")));
    EXPECT_FALSE(File::Exists(live.substr(0, live.rfind('/')) + "/pplus-refused-0"));
    std::filesystem::resize_file(StringToPath(album), size);
    EXPECT_FALSE(Store::Recover(root, live));
    EXPECT_EQ(Tag(live), "one");
    EXPECT_EQ(Store::DueNotice(live), Store::Notice::None);
    EXPECT_FALSE(File::Exists(Folder("00000001")));
  }
}

// REVIEW-0145-2, small point 5: the game starts again while the crashed one is still closing.
TEST_F(OrcaLeftBehind, AClaimHeldForAMomentIsWaitedFor)
{
  Put(live, "one");
  File::IOFile claim;
  Leave("00000001", "two", "", &claim);
  std::thread closing([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    claim.Close();
  });
  EXPECT_FALSE(Store::Recover(root, live));
  closing.join();
  EXPECT_EQ(Tag(live), "two");
  EXPECT_FALSE(File::Exists(Folder("00000001")));
}

namespace
{
// REVIEW-0145-5 M2. A crashed run whose checked copy can't be read, and the file beside the live
// save that counts the starts it refused.
class OrcaRefusedStarts : public OrcaLeftBehind
{
protected:
  void SetUp() override
  {
    OrcaLeftBehind::SetUp();
    parent = live.substr(0, live.rfind('/'));
    counts = parent + "/pplus-waits";
  }
  // A player with the save "one", and a crashed run that has "two".
  void Crashed()
  {
    File::DeleteDirRecursively(root + "/Wii");
    File::DeleteDirRecursively(Folder("00000001"));
    Put(live, "one");
    Leave("00000001", "two", "");
    Hold("00000001");
  }
  // Larger than anything Read takes: unreadable, and no sign of damage.
  void Hold(const std::string& name)
  {
    std::filesystem::resize_file(CopyOf(name), 513 * 1024 * 1024);
  }
  void LetGo(const std::string& name)
  {
    std::filesystem::resize_file(CopyOf(name), Album().size());
  }
  Path CopyOf(const std::string& name) const
  {
    return StringToPath(Folder(name) + "/Checked/a/collect.vff");
  }
  static s64 Now()
  {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
  }
  static std::string Line(const std::string& name, int starts, s64 first, s64 last)
  {
    return std::to_string(starts) + ' ' + std::to_string(first) + ' ' + std::to_string(last) +
           " 0 WiiSession-" + name + '\n';
  }
  void PutCounts(const std::string& text)
  {
    ASSERT_TRUE(File::WriteStringToFile(counts, text));
  }
  // `starts` were refused, the last one just now and the first one `seconds` before that.
  void Refused(int starts, s64 seconds)
  {
    const s64 now = Now();
    PutCounts("pplus1\n" + Line("00000001", starts, now - seconds, now));
  }
  // How many are counted for the first folder in the file.
  int Starts() const
  {
    std::string text;
    if (!File::ReadFileToString(counts, text) || !text.starts_with("pplus1\n"))
      return 0;
    return std::atoi(text.c_str() + 7);
  }
  Store::Waits Again(bool lost = false, Store::Installer install = nullptr)
  {
    auto waits = Store::Waits::No;
    EXPECT_EQ(Store::Recover(root, live, install, &waits), lost);
    return waits;
  }
  std::string parent, counts;
};
}  // namespace

TEST_F(OrcaRefusedStarts, ThreeOverTenMinutesAreEnough)
{
  struct Case
  {
    int starts;
    s64 seconds;
    bool goes_on;
  };
  for (const Case& now : {Case{1, 3600, false}, Case{2, 3600, false}, Case{3, 60, false},
                          Case{3, 599, false}, Case{3, 600, true}, Case{9, 600, true}})
  {
    SCOPED_TRACE(testing::Message() << now.starts << " in " << now.seconds << " s");
    ASSERT_NO_FATAL_FAILURE(Crashed());
    Refused(now.starts, now.seconds);
    EXPECT_EQ(Again(now.goes_on), now.goes_on ? Store::Waits::No : Store::Waits::Unsure);
    EXPECT_EQ(Store::DueNotice(live), now.goes_on ? Store::Notice::Lost : Store::Notice::None);
    if (now.goes_on)
    {
      // Once is enough, for the player and for the wait.
      Store::SetNotice(live, Store::Notice::None);
      EXPECT_EQ(Again(), Store::Waits::No);
      EXPECT_EQ(Store::DueNotice(live), Store::Notice::None);
    }
    else
    {
      EXPECT_EQ(Starts(), now.starts + 1);
    }
    EXPECT_EQ(Tag(live), "one");
    EXPECT_EQ(Tag(Folder("00000001") + "/Checked/a"), "two");
    EXPECT_TRUE(File::Exists(Folder("00000001") + "/Checked/pplus.checked"));
    EXPECT_TRUE(Beside("pplus-refused-").empty());
  }

  // One start after the other, as somebody does who only wants to play.
  ASSERT_NO_FATAL_FAILURE(Crashed());
  for (int i = 1; i <= 5; ++i)
  {
    EXPECT_EQ(Again(), Store::Waits::Unsure);
    EXPECT_EQ(Starts(), i);
  }
}

TEST_F(OrcaRefusedStarts, AClockThatJumps)
{
  // Back: nobody knows how long ago the others were.
  ASSERT_NO_FATAL_FAILURE(Crashed());
  PutCounts("pplus1\n" + Line("00000001", 3, Now() + 86400, Now() + 90000));
  EXPECT_EQ(Again(), Store::Waits::Unsure);
  EXPECT_EQ(Starts(), 1);
  EXPECT_EQ(Again(), Store::Waits::Unsure);
  EXPECT_EQ(Starts(), 2);

  // Far ahead looks like a player who comes back later. It still takes three.
  ASSERT_NO_FATAL_FAILURE(Crashed());
  PutCounts("pplus1\n" + Line("00000001", 1, 0, 0));
  EXPECT_EQ(Again(), Store::Waits::Unsure);
  EXPECT_EQ(Again(), Store::Waits::Unsure);
  EXPECT_EQ(Starts(), 3);
  EXPECT_EQ(Again(true), Store::Waits::No);
  EXPECT_EQ(Tag(live), "one");
  EXPECT_EQ(Tag(Folder("00000001") + "/Checked/a"), "two");
}

TEST_F(OrcaRefusedStarts, ACountThatMakesNoSenseBeginsAgain)
{
  const std::string good = Line("00000001", 3, 0, 900);
  const std::string over = "3 0 900 1 WiiSession-00000001\n";
  for (const std::string& text :
       {std::string(), std::string("x"), std::string("pplus1"), std::string("pplus1\n3 0"),
        std::string("pplus1\n3 0 900 0 \n"), "pplus2\n" + good, good, "pplus1\n" + good + good,
        "pplus1\n" + over + "x\n", "pplus1\n" + Line("00000001", 3, 900, 0),
        "pplus1\n" + Line("00000001", 0, 0, 900), std::string(64, '\0'),
        "pplus1\n" + over + std::string(100000, '\n')})
  {
    SCOPED_TRACE(text.substr(0, 60));
    ASSERT_NO_FATAL_FAILURE(Crashed());
    PutCounts(text);
    EXPECT_EQ(Again(), Store::Waits::Unsure);
    EXPECT_EQ(Starts(), 1);
    EXPECT_EQ(Store::DueNotice(live), Store::Notice::None);
  }

  // Nothing is counted while nobody can read or write the file.
  ASSERT_NO_FATAL_FAILURE(Crashed());
  File::Delete(counts);
  ASSERT_TRUE(File::CreateDir(counts));
  for (int i = 0; i < 4; ++i)
    EXPECT_EQ(Again(), Store::Waits::Unsure);
  EXPECT_TRUE(File::IsDirectory(counts));
  ASSERT_TRUE(File::DeleteDir(counts));

  // Without a folder that waits there is no such file.
  PutCounts("x");
  LetGo("00000001");
  EXPECT_EQ(Again(), Store::Waits::No);
  EXPECT_FALSE(File::Exists(counts));
}

TEST_F(OrcaRefusedStarts, EachCrashedRunIsCountedByItself)
{
  ASSERT_NO_FATAL_FAILURE(Crashed());
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  Leave("00000002", "three", "");  // the newer one, which began with "one" as well
  Hold("00000002");
  const s64 now = Now();
  PutCounts("pplus1\n" + Line("00000002", 3, now - 600, now));
  EXPECT_EQ(Again(true), Store::Waits::Unsure);  // now for the older one
  EXPECT_EQ(Store::DueNotice(live), Store::Notice::Lost);
  Store::SetNotice(live, Store::Notice::None);
  EXPECT_EQ(Again(), Store::Waits::Unsure);
  EXPECT_EQ(Starts(), 2);
  EXPECT_EQ(Tag(live), "one");
  EXPECT_EQ(Tag(Folder("00000001") + "/Checked/a"), "two");
  EXPECT_EQ(Tag(Folder("00000002") + "/Checked/a"), "three");

  LetGo("00000001");
  EXPECT_EQ(Again(), Store::Waits::No);
  EXPECT_EQ(Tag(live), "two");
  EXPECT_FALSE(File::Exists(Folder("00000001")));
  EXPECT_EQ(Tag(Folder("00000002") + "/Checked/a"), "three");

  // The player knows about this one already. It is kept, as any other that no longer fits.
  LetGo("00000002");
  EXPECT_EQ(Again(), Store::Waits::No);
  EXPECT_EQ(Tag(live), "two");
  EXPECT_EQ(Tag(parent + "/pplus-refused-0"), "three");
  EXPECT_FALSE(File::Exists(Folder("00000002")));
  EXPECT_FALSE(File::Exists(counts));
}

TEST_F(OrcaRefusedStarts, AnotherOpenCopyIsNeverCounted)
{
  Put(live, "one");
  File::IOFile claim;
  Leave("00000001", "two", "", &claim);
  Hold("00000001");
  EXPECT_EQ(Again(), Store::Waits::No);
  EXPECT_FALSE(File::Exists(counts));
  claim.Close();
  EXPECT_EQ(Again(), Store::Waits::Unsure);
  EXPECT_EQ(Starts(), 1);
}

TEST_F(OrcaRefusedStarts, AFileThatCanBeReadAgainGivesTheNewerSaveBack)
{
  for (const bool over : {false, true})
  {
    SCOPED_TRACE(over);
    ASSERT_NO_FATAL_FAILURE(Crashed());
    Refused(over ? 3 : 2, 600);
    EXPECT_EQ(Again(over), over ? Store::Waits::No : Store::Waits::Unsure);
    Store::SetNotice(live, Store::Notice::None);
    LetGo("00000001");
    EXPECT_EQ(Again(), Store::Waits::No);
    EXPECT_EQ(Tag(live), "two");
    EXPECT_EQ(Tag(backup), "one");
    EXPECT_FALSE(File::Exists(Folder("00000001")));
    EXPECT_FALSE(File::Exists(counts));
  }
}

// A full disk or a held live save: the newer save is whole and can still go in.
TEST_F(OrcaRefusedStarts, AFailedMoveIsNeverCounted)
{
  ASSERT_NO_FATAL_FAILURE(Crashed());
  LetGo("00000001");
  Refused(3, 600);
  for (int i = 0; i < 4; ++i)
  {
    EXPECT_EQ(Again(false, [](const Path&, const Path&, bool) { return false; }),
              Store::Waits::Safe);
    EXPECT_FALSE(File::Exists(counts));
  }
  EXPECT_EQ(Again(), Store::Waits::No);
  EXPECT_EQ(Tag(live), "two");
}

TEST_F(OrcaRefusedStarts, NoStartGoesOnWhileThePlayerCannotBeTold)
{
  ASSERT_NO_FATAL_FAILURE(Crashed());
  Refused(3, 600);
  ASSERT_TRUE(File::CreateFullPath(parent + "/pplus-lost/in the way/"));  // nobody can write it now
  EXPECT_EQ(Again(), Store::Waits::Unsure);
  EXPECT_EQ(Again(), Store::Waits::Unsure);
  ASSERT_TRUE(File::DeleteDirRecursively(parent + "/pplus-lost"));
  EXPECT_EQ(Again(true), Store::Waits::No);
  EXPECT_EQ(Store::DueNotice(live), Store::Notice::Lost);
}

// Without a live save the previous one had to wait as well.
TEST_F(OrcaRefusedStarts, AfterwardsThePreviousSaveIsBack)
{
  ASSERT_NO_FATAL_FAILURE(Crashed());
  Put(backup, "old");
  ASSERT_TRUE(File::DeleteDirRecursively(live));
  ASSERT_TRUE(Store::SetNotice(live, Store::Notice::New));
  Refused(2, 600);
  EXPECT_EQ(Again(), Store::Waits::Unsure);
  EXPECT_FALSE(File::Exists(live));
  EXPECT_EQ(Again(true), Store::Waits::No);
  EXPECT_EQ(Tag(live), "old");
  EXPECT_EQ(Store::DueNotice(live), Store::Notice::Previous);
  EXPECT_EQ(Tag(Folder("00000001") + "/Checked/a"), "two");
}

TEST(OrcaKeepProgress, AFullDiskIsNamedOnlyWhenTheSaveIsSafe)
{
  using Waits = Store::Waits;
  const auto names_it = [](Waits waits, u64 space) {
    return std::string(Store::WaitsLine(waits, space)).find("disk is full") != std::string::npos;
  };
  EXPECT_TRUE(names_it(Waits::Safe, 0));
  EXPECT_TRUE(names_it(Waits::Safe, Album().size()));
  EXPECT_FALSE(names_it(Waits::Safe, 100 * 1024 * 1024));
  EXPECT_FALSE(names_it(Waits::Unsure, 0));
}

// Safe is a promise to the player: only for a save that was read whole at this very start.
TEST_F(OrcaLeftBehind, OnlyASaveThatWasReadWholeIsCalledSafe)
{
  enum class Blocked
  {
    Move,
    Data,
    Copy,
    Record,
    Claim,
    MoveAndOtherData,
  };
  for (const auto blocked : {Blocked::Move, Blocked::Data, Blocked::Copy, Blocked::Record,
                             Blocked::Claim, Blocked::MoveAndOtherData})
  {
    SCOPED_TRACE(static_cast<int>(blocked));
    File::DeleteDirRecursively(root + "/Wii");
    for (const char* name : {"00000001", "00000002"})
      File::DeleteDirRecursively(Folder(name));
    Put(live, "one");
    File::IOFile claim;
    Leave("00000001", "two", "", &claim);
    // A second copy that began while the first one ran: nobody can say which is the later one.
    if (blocked == Blocked::MoveAndOtherData)
      Leave("00000002", "", "");
    if (blocked != Blocked::Claim)
      claim.Close();
    ASSERT_TRUE(File::WriteStringToFile(live + "/collect.vff", "partial"));
    Age(live);
    ASSERT_EQ(Store::Repair(live), Store::Repaired::None);
    // Larger than anything Read takes: unreadable, and no sign of damage.
    const auto hold = [&](const std::string& dir) {
      std::filesystem::resize_file(StringToPath(dir + "/collect.vff"), 513 * 1024 * 1024);
    };
    const std::string data = "/Wii/title/00010000/52534245/data";
    if (blocked == Blocked::Data)
      hold(Folder("00000001") + data);
    if (blocked == Blocked::MoveAndOtherData)
      hold(Folder("00000002") + data);
    if (blocked == Blocked::Copy)
      hold(Folder("00000001") + "/Checked/a");
    if (blocked == Blocked::Record)
    {
      const auto record = Folder("00000001") + "/Checked/pplus.checked";
      ASSERT_TRUE(File::Delete(record));
      ASSERT_TRUE(File::CreateDir(record));
    }
    const bool move = blocked == Blocked::Move || blocked == Blocked::MoveAndOtherData;
    const auto fail = [](const Path&, const Path&, bool) { return false; };
    auto waits = Store::Waits::No;
    EXPECT_FALSE(
        Store::Recover(root, live, move ? Store::Installer(fail) : nullptr, &waits));
    EXPECT_EQ(waits, move ? Store::Waits::Safe : Store::Waits::Unsure);
    EXPECT_TRUE(File::Exists(Folder("00000001")));
    EXPECT_FALSE(File::Exists(live));
  }
}

// OMC-0145 1.
TEST_F(OrcaLeftBehind, OnlyWhatIsOnDiskAsWellIsDeleted)
{
  const auto refused = live.substr(0, live.rfind('/')) + "/pplus-refused-0";
  // A run that changed nothing, and another one has saved since.
  Put(live, "one");
  Leave("00000001", "", "");
  Put(live, "two");
  Put(backup, "one");
  EXPECT_FALSE(Store::Recover(root, live));
  EXPECT_EQ(Tag(live), "two");
  EXPECT_FALSE(File::Exists(refused));
  EXPECT_FALSE(File::Exists(Folder("00000001")));

  // What it began with is nowhere else any more, as after a change in offline Play. That is no loss
  // to tell (REVIEW-0145 S4).
  Leave("00000002", "", "");
  Put(live, "four");
  Put(backup, "three");
  EXPECT_FALSE(Store::Recover(root, live));
  EXPECT_EQ(Tag(live), "four");
  EXPECT_EQ(Tag(backup), "three");
  EXPECT_EQ(Tag(refused), "two");
  EXPECT_FALSE(File::Exists(Folder("00000002")));
}

// OMC-0145 2: a power cut left the claim empty or without its end.
TEST_F(OrcaLeftBehind, WithoutAReadableClaimEverythingNotOnDiskIsKeptAside)
{
  const auto refused = live.substr(0, live.rfind('/')) + "/pplus-refused-0";
  for (const std::string claim : {"", "pplus1", "pplus1 0123456789abcdef"})
  {
    SCOPED_TRACE(claim);
    const auto spoil = [&](const std::string& name) {
      ASSERT_TRUE(File::WriteStringToFile(Folder(name) + "/pplus.session", claim));
    };
    File::DeleteDirRecursively(refused);
    Put(live, "one");
    Leave("00000001", "", "one");  // no change
    spoil("00000001");
    EXPECT_FALSE(Store::Recover(root, live));
    EXPECT_FALSE(File::Exists(refused));
    EXPECT_FALSE(File::Exists(Folder("00000001")));

    Leave("00000002", "", "two");
    spoil("00000002");
    EXPECT_TRUE(Store::Recover(root, live));
    EXPECT_EQ(Tag(live), "one");
    EXPECT_EQ(Tag(refused), "two");
    EXPECT_FALSE(File::Exists(Folder("00000002")));

    // Maybe only a first save that was never finished.
    File::DeleteDirRecursively(refused);
    Leave("00000003", "", "three");
    spoil("00000003");
    ASSERT_TRUE(File::DeleteDirRecursively(live));
    EXPECT_FALSE(Store::Recover(root, live));
    EXPECT_FALSE(File::Exists(live));
    EXPECT_EQ(Tag(refused), "three");
    EXPECT_FALSE(File::Exists(Folder("00000003")));
  }
}

// OMC-0145 3.
TEST_F(OrcaLeftBehind, ASecondCopyThatStartsWhileASessionEndsSaysNothing)
{
  static std::string s_root, s_live;
  static int s_starts = 0;
  s_root = root;
  s_live = live;
  s_starts = 0;
  Put(live, "one");
  File::IOFile claim;
  Leave("00000001", "", "one", &claim);
  Store::EndSession(Folder("00000001"), claim, live, [](const Path& path) {
    // Half of it is gone. That is no save, and nothing like the one on disk.
    std::filesystem::remove(path / "title/00010000/52534245/data/tag.dat");
    EXPECT_FALSE(Store::Recover(s_root, s_live));
    ++s_starts;
    std::filesystem::remove_all(path);
  });
  EXPECT_EQ(s_starts, 2);  // the data, then the folder with the claim
  EXPECT_FALSE(File::Exists(Folder("00000001")));
  EXPECT_FALSE(File::Exists(live.substr(0, live.rfind('/')) + "/pplus-refused-0"));
  EXPECT_EQ(Tag(live), "one");
}

TEST_F(OrcaLeftBehind, ASessionThatCouldOnlyHalfBeDeletedIsNoLoss)
{
  Put(live, "one");
  File::IOFile claim;
  Leave("00000001", "", "one", &claim);
  Store::EndSession(Folder("00000001"), claim, live, [](const Path& path) {
    std::filesystem::remove(path / "title/00010000/52534245/data/tag.dat");
  });
  EXPECT_TRUE(File::Exists(Folder("00000001") + "/pplus.session"));
  EXPECT_FALSE(Store::Recover(root, live));
  EXPECT_FALSE(File::Exists(Folder("00000001")));
  EXPECT_FALSE(File::Exists(live.substr(0, live.rfind('/')) + "/pplus-refused-0"));
  EXPECT_EQ(Tag(live), "one");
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
  void GameSaves(char value) { GameSaves(std::vector<u8>(RECORD_SIZE, static_cast<u8>(value))); }
  void GameSaves(const std::vector<u8>& record, bool stop_before_last = false)
  {
    for (const char* name : {"/banner.bin", "/collect.vff"})
    {
      const std::string path = DATA + name;
      if (game->GetMetadata(0, 0, path))
        continue;
      ASSERT_EQ(game->CreateFile(TITLE_UID, TITLE_GID, path, 0, FILE_MODES), ResultCode::Success);
      const bool banner = path.ends_with("banner.bin");
      const std::string bytes = banner ? Banner() : album;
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
    SaveRecord(record, stop_before_last);
  }
  void SaveRecord(const std::vector<u8>& bytes, bool stop_before_last = false)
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
      if (stop_before_last)
        break;
    }
  }
  // Use a quota on the private NAND. Even one successful chunk used to hide a later error.
  void FailFirstWrite(const std::string& name, u32 prefix)
  {
    const SaveQuestion memory{};
    Omc::FirstSave first;
    for (int i = 0; i < 30; ++i)
      ASSERT_TRUE(first.Frame(memory, "scBoot", false, false));
    ASSERT_TRUE(first.Input().value_or(false));
    ASSERT_TRUE(Omc::Hooks::FirstSaveAhead());
    Orca::HiddenStart::Begin();
    if (name == "/autosv1.bin")
      ASSERT_NO_FATAL_FAILURE(GameSaves(std::vector<u8>(RECORD_SIZE, 'a'), true));
    const std::string path = DATA + name;
    ASSERT_EQ(game->CreateFile(TITLE_UID, TITLE_GID, path, 0, FILE_MODES), ResultCode::Success);
    const auto bytes = Pattern(2 * CLUSTER_SIZE, 7);
    if (prefix)
    {
      const auto file = game->OpenFile(TITLE_UID, TITLE_GID, path, Mode::Write);
      ASSERT_TRUE(file);
      ASSERT_TRUE(file->Write(bytes.data(), prefix));
    }
    game.reset();
    game = std::make_unique<HostFileSystem>(Common::RootUserPath(Common::FromWhichRoot::Session),
                                            std::vector<IOS::HLE::FS::NandRedirect>{}, 1);
    ASSERT_FALSE(Core::WiiSessionWriteFailed());
    ASSERT_EQ(Writes_().Written(), prefix != 0 || name == "/autosv1.bin");
    {
      const auto file = game->OpenFile(TITLE_UID, TITLE_GID, path, Mode::Write);
      ASSERT_TRUE(file);
      ASSERT_TRUE(file->Seek(prefix, IOS::HLE::FS::SeekMode::Set));
      const auto result = file->Write(bytes.data(), bytes.size());
      ASSERT_FALSE(result);
      ASSERT_EQ(result.error(), ResultCode::NoFreeSpace);
      EXPECT_TRUE(Core::WiiSessionWriteFailed());
      EXPECT_FALSE(Orca::HiddenStart::Active());
      EXPECT_FALSE(Omc::Hooks::FirstSaveAhead());
    }
    Frames(300);  // The error page can have the very same boot routine as the question.
    for (int i = 0; i < 80; ++i)
    {
      EXPECT_FALSE(first.Frame(memory, "scBoot", Writes_().Written(), Writes_().Writing(s_test_ticks),
                               Core::WiiSessionWriteFailed()));
      EXPECT_FALSE(first.Input());
    }
    Writes_().Menu();
    OnTheMenu();
    EXPECT_FALSE(Writes_().FirstSaveVerified());
    EXPECT_EQ(first.MenuNotice(Writes_(), s_test_ticks, false, Core::WiiSessionWriteFailed(), false),
              Omc::FirstSave::NOT_MADE);
    EXPECT_FALSE(first.MenuNotice(Writes_(), s_test_ticks, false, true, true));
    EXPECT_FALSE(Close());
    EXPECT_FALSE(File::Exists(live));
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
  // The same as test B saw it: the player's own values are back at the menu's first moment, and the
  // game writes 50 ms later.
  void LeaveCharacterSelectAtOnce(const std::vector<u8>& record)
  {
    for (int i = 0; i < 100; ++i)
      Writes_().Unlocks(false, ++s_test_ticks, TEST_FREQUENCY);
    for (int i = 0; i < 3; ++i)
      Writes_().Unlocks(true, ++s_test_ticks, TEST_FREQUENCY, true);
    SaveRecord(record);
  }
  static bool HoldsRecord(const std::string& dir, const std::vector<u8>& record)
  {
    const std::string wanted(record.begin(), record.end());
    std::string first, second;
    return File::ReadFileToString(dir + "/autosv0.bin", first) &&
           File::ReadFileToString(dir + "/autosv1.bin", second) && first == wanted &&
           second == wanted;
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
  // What a power cut can do to the save on disk.
  void DamageLive()
  {
    ASSERT_TRUE(File::WriteStringToFile(live + "/collect.vff", "partial"));
    Age(live);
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
  std::string album = Album();  // that the game makes
  std::unique_ptr<HostFileSystem> game;
  std::unique_ptr<Core::OrcaSessionSave> save;
};
}  // namespace

// The base keeps A available even after a reset. B was displaced when the
// engine installed C and stopped before rotating. The player then removed C.
TEST_F(OrcaFullRun, ResetCopiesSurviveBothEarlyDamageAndOrdinaryRotation)
{
  for (const bool damage : {true, false})
  {
    SCOPED_TRACE(damage);
    ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
    Start();
    LoadAndReachTheMenu();
    GameSaves('b');
    Frames(300);
    ASSERT_TRUE(Close());
    ASSERT_EQ(Value(backup), 'a');
    const auto stage = Beside("pplus-0123abcd");
    Put(stage, "C");
    ASSERT_TRUE(Orca::Netplay::SoloSave::Install(StringToPath(stage), StringToPath(live), true));
    ASSERT_EQ(Tag(live), "C");
    ASSERT_TRUE(File::DeleteDirRecursively(live));
    Start();
    EXPECT_EQ(Value(backup), 'a');
    EXPECT_EQ(Value(Beside("pplus-before-reset-0")), 'a');
    EXPECT_EQ(Value(Beside("pplus-before-reset-1")), 'b');
    Leave();  // before making D
    Start();
    EXPECT_FALSE(File::Exists(Beside("pplus-before-reset-2")));
    GameSaves('d');
    Writes_().Menu();
    Frames(300);
    OnTheMenu();
    ASSERT_TRUE(Writes_().FirstSaveVerified());
    ASSERT_TRUE(Close());
    ASSERT_EQ(Value(live), 'd');
    ASSERT_EQ(Value(backup), 'a');
    if (damage)
    {
      DamageLive();
      Start();
      EXPECT_EQ(Value(live), 'a');
      EXPECT_EQ(save->TakeNotice(), "Your save was damaged, so the one before it is back.");
      LoadAndReachTheMenu();
      ASSERT_TRUE(Close());
    }
    else
    {
      Start();
      ASSERT_EQ(Value(live), 'd');
      LoadAndReachTheMenu();
      GameSaves('e');
      Frames(300);
      ASSERT_TRUE(Close());
      EXPECT_EQ(Value(live), 'e');
      EXPECT_EQ(Value(backup), 'd');
    }
    EXPECT_EQ(Value(Beside("pplus-before-reset-0")), 'a');
    EXPECT_EQ(Value(Beside("pplus-before-reset-1")), 'b');
    EXPECT_TRUE(AlbumUntouched(Beside("pplus-before-reset-0")));
    EXPECT_TRUE(AlbumUntouched(Beside("pplus-before-reset-1")));
    ASSERT_TRUE(File::DeleteDirRecursively(root + "/Wii"));
  }
}

// Simulate the shared volume, never fill the host disk. The actual Seed, claim,
// MakeFirstSave space check and first publication all run on the test NAND.
TEST_F(OrcaFullRun, ResetCopyLeavesRoomForClaimAndMakeFirstSave)
{
  constexpr u64 needed = Omc::FirstSave::NEEDED;
  enum class Space { BelowLimit, ExactLimit, CopyWouldFallShort, FallsDuringCopy, Enough };
  static std::function<u64()> available;
  const bool declared = !Core::IsCPUThread();
  if (declared)
    Core::DeclareAsCPUThread();
  Common::ScopeGuard cleanup([&] {
    Orca::save_space_for_tests = nullptr;
    available = {};
    Omc::Hooks::Reset();
    if (declared)
      Core::UndeclareAsCPUThread();
  });
  for (const auto space : {Space::BelowLimit, Space::ExactLimit, Space::CopyWouldFallShort,
                           Space::FallsDuringCopy, Space::Enough})
  {
    SCOPED_TRACE(static_cast<int>(space));
    Omc::Hooks::Reset();
    Put(backup, "A");
    const auto slot = Beside("pplus-before-reset-0");
    const auto temp = Beside("pplus-before-reset.tmp");
    const u64 bytes = Album().size() + Banner().size() + 1;
    bool claimed = false;
    available = [&]() -> u64 {
      const u64 allocated = claimed ? 4096 : 0;
      if (space == Space::BelowLimit || space == Space::ExactLimit)
        return needed + 4096 - allocated - (space == Space::BelowLimit ? 1 : 0);
      const bool copied = File::Exists(temp) || File::Exists(slot);
      constexpr u64 reserve = 128 * 1024 * 1024;
      if (space == Space::CopyWouldFallShort || (space == Space::FallsDuringCopy && copied))
        return reserve - 1 + (copied ? 0 : bytes) - allocated;
      return reserve + (copied ? 0 : bytes) - allocated;
    };
    Orca::save_space_for_tests = [] { return available(); };
    Start();
    const auto session_root = Common::RootUserPath(Common::FromWhichRoot::Session);
    claimed = File::Exists(session_root.substr(0, session_root.rfind('/')) + "/pplus.session");
    ASSERT_TRUE(claimed);
    EXPECT_EQ(File::Exists(slot), space == Space::Enough);
    EXPECT_FALSE(File::Exists(temp));
    {
      const Core::CPUThreadGuard guard(Core::System::GetInstance());
      EXPECT_EQ(Omc::Hooks::MakeFirstSaveForTests(guard), space != Space::BelowLimit);
      EXPECT_EQ(Orca::HiddenStart::Active(), space != Space::BelowLimit);
    }
    if (space == Space::BelowLimit)
    {
      Leave();
    }
    else
    {
      GameSaves('d');
      Writes_().Menu();
      Frames(300);
      OnTheMenu();
      EXPECT_TRUE(Writes_().FirstSaveVerified());
      ASSERT_TRUE(Close());
      EXPECT_EQ(Value(live), 'd');
    }
    Orca::save_space_for_tests = nullptr;
    available = {};
    ASSERT_TRUE(File::DeleteDirRecursively(root + "/Wii"));
  }
}

TEST_F(OrcaFullRun, ResetCopyLeavesRoomToRetryAnInterruptedFirstSave)
{
  Put(backup, "A");
  Put(Beside("pplus-0123abcd"), "B");
  const auto staged = Beside("orcakeep");
  const auto refused = Beside("pplus-refused-0");
  const u64 archive = album.size() + Banner().size() + 1;
  const u64 first = album.size() + Banner().size() + 2 * RECORD_SIZE;
  std::string data;
  static std::function<u64()> available;
  const bool declared = !Core::IsCPUThread();
  if (declared)
    Core::DeclareAsCPUThread();
  Common::ScopeGuard cleanup([&] {
    Orca::save_space_for_tests = nullptr;
    available = {};
    Omc::Hooks::Reset();
    if (declared)
      Core::UndeclareAsCPUThread();
  });
  available = [&]() -> u64 {
    u64 free = 112 * 1024 * 1024;
    for (const char* name :
         {"pplus-before-reset.tmp", "pplus-before-reset-0", "pplus-before-reset-1"})
    {
      if (File::Exists(Beside(name)))
        free -= archive;
    }
    if (File::Exists(staged))
      free -= first;
    if ((!data.empty() && File::Exists(data)) || File::Exists(refused))
      free -= first;  // Recovery moves the unchecked session without freeing its space.
    return free;
  };
  Orca::save_space_for_tests = [] { return available(); };
  Omc::Hooks::Reset();
  Start();
  {
    const Core::CPUThreadGuard guard(Core::System::GetInstance());
    ASSERT_TRUE(Omc::Hooks::MakeFirstSaveForTests(guard));
  }
  GameSaves('d');
  // Stop after the staging copy, just before renaming it into place.
  data = Common::RootUserPath(Common::FromWhichRoot::Session) + DATA;
  std::filesystem::copy(StringToPath(data), StringToPath(staged),
                        std::filesystem::copy_options::recursive);
  EngineDies();
  Omc::Hooks::Reset();
  Start();
  ASSERT_FALSE(File::Exists(live));
  ASSERT_EQ(Value(staged), 'd');
  ASSERT_EQ(Value(refused), 'd');
  EXPECT_EQ(available(), 112 * 1024 * 1024 - 2 * first);
  {
    const Core::CPUThreadGuard guard(Core::System::GetInstance());
    ASSERT_TRUE(Omc::Hooks::MakeFirstSaveForTests(guard));
  }
  GameSaves('e');
  Writes_().Menu();
  Frames(300);
  OnTheMenu();
  EXPECT_TRUE(Writes_().FirstSaveVerified());
  ASSERT_TRUE(Close());
  EXPECT_EQ(Value(live), 'e');
  EXPECT_EQ(Value(refused), 'd');
}

TEST_F(OrcaFullRun, FullArchiveKeepsEverySlotAndDoesNotBlockFirstSave)
{
  Put(backup, "A");
  for (int i = 0; i < 8; ++i)
    Put(Beside("pplus-before-reset-") + std::to_string(i), "earlier");
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('d'));
  Start();
  ASSERT_EQ(Value(live), 'd');
  EXPECT_EQ(Tag(backup), "A");
  EXPECT_TRUE(save->TakeNotice().empty());
  LoadAndReachTheMenu();
  ASSERT_TRUE(Close());
  for (int i = 0; i < 8; ++i)
    EXPECT_EQ(Tag(Beside("pplus-before-reset-") + std::to_string(i)), "earlier");
  EXPECT_FALSE(File::Exists(Beside("pplus-before-reset-8")));
}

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

namespace
{
// The profile installs standard SI devices even without physical controllers.
// Drive the real status, origin and data requests with synthetic hardware.
class FirstSavePad final : public SerialInterface::CSIDevice_GCController
{
public:
  explicit FirstSavePad(int port)
      : CSIDevice_GCController(Core::System::GetInstance(), SerialInterface::SIDEVICE_GC_CONTROLLER,
                               port)
  {
  }
  GCPadStatus hardware{.isConnected = false};
  GCPadStatus GetPadStatus() override { return hardware; }

  void Expect(std::optional<u16> buttons)
  {
    using namespace SerialInterface;
    std::array<u8, 128> buffer{};
    const auto ask = [&](EBufferCommands command) {
      buffer[0] = static_cast<u8>(command);
      return RunBuffer(buffer.data(), 1);
    };
    u32 hi = 0, lo = 0;
    if (!buttons)
    {
      EXPECT_EQ(ask(EBufferCommands::CMD_STATUS), -1);
      EXPECT_EQ(ask(EBufferCommands::CMD_ORIGIN), -1);
      EXPECT_EQ(ask(EBufferCommands::CMD_DIRECT), -1);
      EXPECT_EQ(GetData(hi, lo), DataResponse::ErrorNoResponse);
      return;
    }
    EXPECT_EQ(ask(EBufferCommands::CMD_STATUS), 3);
    EXPECT_EQ(buffer[0], SI_GC_CONTROLLER >> 24);
    EXPECT_EQ(ask(EBufferCommands::CMD_RESET), 3);
    EXPECT_EQ(ask(EBufferCommands::CMD_ORIGIN), 10);
    EXPECT_EQ(ask(EBufferCommands::CMD_DIRECT), 8);
    EXPECT_EQ((u16(buffer[0]) << 8) | buffer[1], *buttons | PAD_USE_ORIGIN);
    EXPECT_EQ(GetData(hi, lo), DataResponse::Success);
    EXPECT_EQ(hi >> 16, *buttons | PAD_USE_ORIGIN);
  }
};

class OrcaFirstSavePad : public OrcaFullRun
{
protected:
  void SetUp() override
  {
    OrcaFullRun::SetUp();
    Omc::Hooks::Reset();
    Start();
    Orca::HiddenStart::Begin();
  }
  void TearDown() override
  {
    Omc::Hooks::Reset();
    OrcaFullRun::TearDown();
  }
  void Frame(u32 count)
  {
    for (u32 i = 0; i < count; ++i)
      ASSERT_TRUE(first.Frame(memory, "scBoot", false, false));
  }
  SaveQuestion memory;
  Omc::FirstSave& first = Omc::Hooks::FirstSaveForTests();
};
}  // namespace

TEST_F(OrcaFirstSavePad, EmptyPortAnswersCreationAndCompletionOnly)
{
  FirstSavePad pad(0);
  pad.Expect(std::nullopt);
  Frame(29);
  pad.Expect(0);
  Frame(1);
  pad.Expect(PAD_BUTTON_A);
  ASSERT_TRUE(first.Frame(memory, "scBoot", true, true));
  pad.Expect(0);
  for (int i = 0; i < 30; ++i)
    ASSERT_TRUE(first.Frame(memory, "scBoot", true, false));
  pad.Expect(PAD_BUTTON_A);
  EXPECT_FALSE(first.Frame(memory, "scSelctCharacter", true, false));
  pad.Expect(std::nullopt);
  EXPECT_FALSE(pad.hardware.isConnected);
}

TEST_F(OrcaFirstSavePad, OnlySecondPortConnected)
{
  FirstSavePad one(0), two(1);
  two.hardware = {.button = PAD_BUTTON_B};
  Frame(30);
  one.Expect(PAD_BUTTON_A);
  two.Expect(0);
  first.Release();  // no longer the player's own boot frame
  one.Expect(std::nullopt);
  two.Expect(PAD_BUTTON_B);
}

TEST_F(OrcaFirstSavePad, HotPlugReturnsCurrentHardwareOnMenu)
{
  FirstSavePad pad(0);
  Frame(29);
  pad.Expect(0);
  pad.hardware = {.button = PAD_BUTTON_X};
  Frame(1);
  pad.Expect(PAD_BUTTON_A);
  EXPECT_FALSE(first.Frame(memory, "muMenuMain", true, false));
  pad.Expect(PAD_BUTTON_X);
  pad.hardware.isConnected = false;
  pad.Expect(std::nullopt);
}

TEST_F(OrcaFirstSavePad, VisibleSlowStartStillAnswersBothQuestions)
{
  using namespace Orca::HiddenStart;
  FirstSavePad pad(0);
  Begin(Clock::now() - std::chrono::seconds(21));
  EXPECT_TRUE(TimedOut());
  EXPECT_FALSE(Active());
  Frame(30);
  pad.Expect(PAD_BUTTON_A);
  ASSERT_TRUE(first.Frame(memory, "scBoot", true, true));
  pad.Expect(0);
  pad.hardware = {.button = PAD_BUTTON_X};
  Begin(Clock::now() - std::chrono::seconds(90));
  for (int i = 0; i < 30; ++i)
    ASSERT_TRUE(first.Frame(memory, "scBoot", true, false));
  pad.Expect(PAD_BUTTON_A);
  End();
  pad.Expect(PAD_BUTTON_X);
}

TEST_F(OrcaFirstSavePad, VisibleStartStillStopsAtThePageLimit)
{
  FirstSavePad pad(0);
  Orca::HiddenStart::Begin(Orca::HiddenStart::Clock::now() - std::chrono::seconds(21));
  Frame(Omc::FirstSave::LAST_PRESS_FRAME);
  EXPECT_FALSE(first.Frame(memory, "scBoot", false, false));
  pad.Expect(std::nullopt);
}

TEST_F(OrcaFirstSavePad, TimeoutFailureOrCloseReleasesEvenBetweenPolls)
{
  FirstSavePad pad(0);
  Frame(30);
  pad.Expect(PAD_BUTTON_A);
  Orca::HiddenStart::Begin(Orca::HiddenStart::Clock::now() - std::chrono::seconds(120));
  pad.Expect(std::nullopt);
  Orca::HiddenStart::Begin();
  pad.Expect(PAD_BUTTON_A);
  Omc::Hooks::SetFirstSavePending(false);
  pad.Expect(std::nullopt);
  Orca::HiddenStart::Begin();
  Core::RecordWiiWriteFailure(Common::RootUserPath(Common::FromWhichRoot::Session));
  ASSERT_TRUE(Core::WiiSessionWriteFailed());
  pad.Expect(std::nullopt);
}

// Test B of Dec 24, both refused saves of a new player as they happened.
TEST_F(OrcaFullRun, AFirstSaveAndATagRightAfterOurUnlocksAreKept)
{
  const auto fresh = RealRecord(0, 'a'), tagged = RealRecord(0, 'b'), later = RealRecord(0, 'c');
  Start();
  Writes_().Unlocks(false, ++s_test_ticks, TEST_FREQUENCY);
  Writes_().Unlocks(true, ++s_test_ticks, TEST_FREQUENCY);
  s_test_ticks += TEST_FREQUENCY / 2;  // the game's question, answered at once
  GameSaves(fresh);
  for (const char* name : {"/autosv0.bin", "/collect.vff"})  // the game reads its new save back
  {
    const auto file = game->OpenFile(TITLE_UID, TITLE_GID, DATA + name, Mode::Read);
    ASSERT_TRUE(file);
    std::vector<u8> bytes(0x4000);
    ASSERT_TRUE(file->Read(bytes.data(), bytes.size()));
  }
  Writes_().Menu();
  Frames(300);
  OnTheMenu();
  EXPECT_TRUE(HoldsRecord(live, fresh));
  LeaveCharacterSelectAtOnce(tagged);  // still in the first run
  Frames(300);
  OnTheMenu();
  EXPECT_TRUE(Close());
  EXPECT_TRUE(HoldsRecord(live, tagged));

  Start();
  EXPECT_TRUE(save->TakeNotice().empty());
  LoadAndReachTheMenu();
  LeaveCharacterSelectAtOnce(later);
  EXPECT_TRUE(Close());  // the window closed right after it
  EXPECT_TRUE(HoldsRecord(live, later));
  EXPECT_FALSE(File::Exists(Beside("pplus-lost")));
  EXPECT_EQ(Sessions(), 0);

  // The other way round: the same moment, but our unlocks are in the bytes.
  Start();
  LoadAndReachTheMenu();
  LeaveCharacterSelectAtOnce(RealRecord(0xff, 'd'));
  Frames(300);
  OnTheMenu();
  Close();
  EXPECT_TRUE(HoldsRecord(live, later));
  EXPECT_TRUE(File::Exists(Beside("pplus-lost")));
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

TEST(OmcFirstSave, OnlyAnInitialRefusalAlreadyHasItsOwnNotice)
{
  for (const bool refused_at_start : {false, true})
  {
    Writes writes("session", false);
    if (refused_at_start)
      writes.RefuseAtStart("save is waiting");
    else
      writes.Refuse("failed during play");
    Omc::FirstSave first;
    const auto notice = first.MenuNotice(writes, 300, false, true, true);
    if (refused_at_start)
      EXPECT_FALSE(notice);
    else
      EXPECT_EQ(notice, Omc::FirstSave::NOT_MADE);
    EXPECT_FALSE(first.MenuNotice(writes, 301, false, true, true));
  }
}

TEST(OmcFirstSave, OnlyInitialRefusalsCanBeShownWithoutACheckpoint)
{
  Writes writes("session", false);
  using First = Omc::FirstSave;
  EXPECT_FALSE(First::CanShowRefusal(writes, "scSelctCharacter", 1, false, false));
  writes.RefuseAtStart("save is waiting");
  EXPECT_FALSE(First::CanShowRefusal(writes, "scBoot", 1, false, false));
  EXPECT_FALSE(First::CanShowRefusal(writes, "scSelctCharacter", 1, true, false));
  EXPECT_FALSE(First::CanShowRefusal(writes, "scSelctCharacter", 1, false, true));
  EXPECT_FALSE(First::CanShowRefusal(writes, "scSelctCharacter", 2, false, false));
  EXPECT_TRUE(First::CanShowRefusal(writes, "scSelctCharacter", 0, false, false));
  EXPECT_TRUE(First::CanShowRefusal(writes, "muMenuMain", 1, false, false));
}

TEST_F(OrcaFullRun, FirstSaveFailsBeforeTheFirstByte)
{
  Start();
  FailFirstWrite("/banner.bin", 0);
}

TEST_F(OrcaFullRun, FirstSaveFailsInTheMiddleOfAFile)
{
  Start();
  FailFirstWrite("/collect.vff", 512);
}

TEST_F(OrcaFullRun, FirstSaveFailsOnTheLastFile)
{
  Start();
  // The first record alone can be usable. Losing its twin still disqualifies this write.
  FailFirstWrite("/autosv1.bin", 0);
}

TEST_F(OrcaFullRun, FirstSaveWaitsForVerificationWithoutWarning)
{
  Start();
  Omc::FirstSave first;
  GameSaves('a');
  Writes_().Menu();
  OnTheMenu();
  EXPECT_FALSE(Writes_().FirstSaveVerified());
  EXPECT_FALSE(first.MenuNotice(Writes_(), s_test_ticks, false, false, true));
  Frames(300);
  // A room can defer the checkpoint even after the files have settled.
  EXPECT_FALSE(first.MenuNotice(Writes_(), s_test_ticks, false, false, false));
  OnTheMenu();
  ASSERT_TRUE(Writes_().FirstSaveVerified());
  const auto result = first.MenuNotice(Writes_(), s_test_ticks, false, false, true);
  ASSERT_TRUE(result);
  EXPECT_TRUE(result->empty());
  EXPECT_FALSE(first.MenuNotice(Writes_(), s_test_ticks, false, false, true));
  EXPECT_EQ(Value(live), 'a');
}

TEST_F(OrcaFullRun, IncompleteFirstSaveWarnsEvenWithoutAWriteError)
{
  Start();
  Omc::FirstSave first;
  SaveRecord(std::vector<u8>(RECORD_SIZE, 'a'));
  Writes_().Menu();
  Frames(300);
  OnTheMenu();
  ASSERT_TRUE(Writes_().Written());
  ASSERT_FALSE(Core::WiiSessionWriteFailed());
  EXPECT_EQ(first.MenuNotice(Writes_(), s_test_ticks, false, false, true), Omc::FirstSave::NOT_MADE);
}

TEST_F(OrcaFullRun, ClosingDuringHiddenCreationReleasesTheVideoAndSound)
{
  Start();
  EXPECT_TRUE(Omc::Hooks::FirstSaveAhead());
  Orca::HiddenStart::Begin();
  EXPECT_FALSE(Close());
  EXPECT_FALSE(Omc::Hooks::FirstSaveAhead());
  EXPECT_FALSE(Orca::HiddenStart::Active());
  Orca::HiddenStart::End();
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
  EXPECT_EQ(Value(Beside("pplus-refused-0")), 'a');  // it can be complete: REVIEW-0145 S8
  EXPECT_FALSE(File::Exists(Beside("pplus-lost")));
  EXPECT_EQ(Sessions(), 0);
}

// Whether the first save is created hangs on Seeded alone (Omc/Hooks.cpp, MakeFirstSave).
TEST_F(OrcaFullRun, OnlyAnEmptyFolderMakesANewPlayer)
{
  Start();
  EXPECT_FALSE(Writes_().Seeded());
  EXPECT_FALSE(Close());

  // Everything but the banner: the player's save, which no start may delete or write over.
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
  for (const char* only : {"/collect.vff", "/autosv0.bin", "/autosv1.bin"})
  {
    SCOPED_TRACE(only);
    const auto folder = StringToPath(live);
    std::string bytes;
    ASSERT_TRUE(File::ReadFileToString(live + only, bytes));
    const auto keep = StringToPath(root + "/keep");
    std::filesystem::rename(folder, keep);
    std::filesystem::create_directory(folder);
    ASSERT_TRUE(File::WriteStringToFile(live + only, bytes));
    Start();
    // Where it was, or moved aside whole as a damaged save. Not a copy from another folder.
    bool there = false;
    for (const auto& entry : std::filesystem::directory_iterator(folder.parent_path()))
    {
      const std::string path = PathToString(entry.path());
      const std::string name = PathToString(entry.path().filename());
      std::string now;
      there |= (entry.path() == folder || name.starts_with("pplus-damaged-")) &&
               !File::Exists(path + "/banner.bin") && File::ReadFileToString(path + only, now) &&
               now == bytes;
    }
    EXPECT_TRUE(there);
    EXPECT_FALSE(Close());
    std::filesystem::remove_all(folder);
    std::filesystem::rename(keep, folder);
  }
}

#ifndef _WIN32
TEST_F(OrcaFullRun, AFolderThatCannotBeReadIsNoNewPlayer)
{
  if (geteuid() == 0)
    GTEST_SKIP() << "nothing is unreadable for root";
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
  const auto folder = StringToPath(live);
  std::filesystem::permissions(folder, std::filesystem::perms::none);
  Start();
  EXPECT_TRUE(Writes_().Seeded());
  EXPECT_FALSE(Close());
  std::filesystem::permissions(folder, std::filesystem::perms::owner_all);
  EXPECT_EQ(Value(live), 'a');
}
#endif

// Test B of Dec 24: it was put aside, and nobody said so, because the folder for the notice only
// comes with the first save.
TEST_F(OrcaFullRun, ANewPlayerIsToldWhenTheFirstSaveIsRefused)
{
  Start();
  Writes_().Unlocks(false, ++s_test_ticks, TEST_FREQUENCY);
  GameSaves(RealRecord(0xff, 'a'));  // with our unlocks
  Writes_().Menu();
  Frames(300);
  OnTheMenu();
  EXPECT_FALSE(Close());
  EXPECT_FALSE(File::Exists(live));
  EXPECT_TRUE(File::Exists(Beside("pplus-refused-0")));
  Start();
  EXPECT_EQ(save->TakeNotice(), "Some changes from last time weren't saved.");
  EXPECT_FALSE(File::Exists(Beside("pplus-lost")));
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

// OMC-0145 1: the same crash damaged the save on disk. The run's own folder has it whole.
TEST_F(OrcaFullRun, ASaveThatACrashDamagedComesBackFromTheRunThatHeldIt)
{
  for (const bool with_previous : {false, true})
  {
    for (const bool in_a_match : {false, true})
    {
      SCOPED_TRACE(testing::Message() << with_previous << in_a_match);
      File::DeleteDirRecursively(root + "/Wii");
      ASSERT_NO_FATAL_FAILURE(MakePlayerWith(with_previous ? 'a' : 'b'));
      if (with_previous)
      {
        Start();
        LoadAndReachTheMenu();
        GameSaves('b');
        Frames(300);
        ASSERT_TRUE(Close());
        ASSERT_EQ(Value(backup), 'a');
      }
      Start();
      LoadAndReachTheMenu();
      if (in_a_match)
      {
        Writes_().Setup(true);
        Writes_().Countdown();
        s_test_ticks += 1000;
        MatchEndWrites();
      }
      EngineDies();
      DamageLive();
      Start();
      EXPECT_EQ(Value(live), 'b');
      EXPECT_TRUE(Writes_().Seeded());
      EXPECT_TRUE(save->TakeNotice().empty());
      EXPECT_FALSE(File::Exists(Beside("pplus-lost")));
      EXPECT_FALSE(File::Exists(Beside("pplus-refused-0")));
      EXPECT_EQ(Sessions(), 1);  // this one's own
      if (with_previous)
      {
        EXPECT_EQ(Value(backup), 'a');
        EXPECT_TRUE(AlbumUntouched(live));
      }
      LoadAndReachTheMenu();
      EXPECT_TRUE(Close());
      EXPECT_EQ(Value(live), 'b');
    }
  }
}

TEST_F(OrcaFullRun, TheCheckedCopyIsUsedWhenTheCrashDamagedTheSaveAsWell)
{
  for (const bool with_previous : {false, true})
  {
    SCOPED_TRACE(with_previous);
    File::DeleteDirRecursively(root + "/Wii");
    ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
    if (with_previous)
    {
      Start();
      LoadAndReachTheMenu();
      GameSaves('b');
      Frames(300);
      ASSERT_TRUE(Close());
    }
    Start();
    LoadAndReachTheMenu();
    GameSaves('c');
    Frames(300);
    OnTheMenu();
    EngineDies();
    DamageLive();
    Start();
    EXPECT_EQ(Value(live), 'c');
    EXPECT_TRUE(save->TakeNotice().empty());
    EXPECT_FALSE(File::Exists(Beside("pplus-refused-0")));
    LoadAndReachTheMenu();
    EXPECT_TRUE(Close());
  }
}

// OMC-0145, row 2 of the list of other deletions: the save on disk went while the game ran.
TEST_F(OrcaFullRun, ASaveLostWhileTheGameRanIsBackWhenItCloses)
{
  for (const bool removed : {false, true})
  {
    for (const bool changed : {false, true})
    {
      SCOPED_TRACE(testing::Message() << removed << changed);
      File::DeleteDirRecursively(root + "/Wii");
      ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
      Start();
      LoadAndReachTheMenu();
      if (changed)
      {
        GameSaves('b');
        Frames(300);
      }
      if (removed)
        ASSERT_TRUE(File::DeleteDirRecursively(live));
      else
        DamageLive();
      EXPECT_TRUE(Close());
      EXPECT_EQ(Value(live), changed ? 'b' : 'a');
      EXPECT_TRUE(AlbumUntouched(live));
      EXPECT_FALSE(File::Exists(Beside("pplus-refused-0")));
      EXPECT_FALSE(File::Exists(Beside("pplus-lost")));
      EXPECT_EQ(Sessions(), 0);
      Start();
      EXPECT_TRUE(Writes_().Seeded());
      EXPECT_TRUE(save->TakeNotice().empty());
      Leave();
    }
  }
}

// REVIEW-0145 M3, chain A: another copy of the game started, found the save damaged and put the
// previous one there.
TEST_F(OrcaFullRun, ARunKeepsItsSaveWhenAnotherCopyPutAnOlderOneInItsPlace)
{
  for (const bool told : {false, true})
  {
    SCOPED_TRACE(told);
    File::DeleteDirRecursively(root + "/Wii");
    ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
    Start();
    LoadAndReachTheMenu();
    GameSaves('b');
    Frames(300);
    ASSERT_TRUE(Close());
    Start();
    LoadAndReachTheMenu();
    DamageLive();
    ASSERT_EQ(Store::Repair(live), Store::Repaired::Previous);
    ASSERT_EQ(Value(live), 'a');
    if (told)  // the other copy has reached its menu
      Store::SetNotice(live, Store::Notice::None);
    Close();
    EXPECT_EQ(Sessions(), told ? 0 : 1);
    Start();
    EXPECT_TRUE(save->TakeNotice().empty());
    EXPECT_EQ(Value(live), told ? 'a' : 'b');
    EXPECT_EQ(Value(backup), 'a');
    EXPECT_EQ(File::Exists(Beside("pplus-refused-0")), told);
    if (told)
      EXPECT_EQ(Value(Beside("pplus-refused-0")), 'b');
    Leave();
  }
}

// Chain B: banner and album are there, so it still looks like a save.
TEST_F(OrcaFullRun, ASaveThatLostOnlyItsTagFilesWhileTheGameRanIsBackWhenItCloses)
{
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
  Start();
  LoadAndReachTheMenu();
  ASSERT_TRUE(File::Delete(live + "/autosv0.bin"));
  ASSERT_TRUE(File::Delete(live + "/autosv1.bin"));
  Age(live);
  EXPECT_TRUE(Close());
  EXPECT_EQ(Value(live), 'a');
  EXPECT_TRUE(AlbumUntouched(live));
  EXPECT_FALSE(File::Exists(Beside("pplus-lost")));
  EXPECT_EQ(Sessions(), 0);
}

TEST_F(OrcaFullRun, ASaveLostDuringASpoiledRunIsBackFromTheCheckedCopy)
{
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
  Start();
  LoadAndReachTheMenu();
  GameSaves('b');
  Frames(300);
  OnTheMenu();
  Writes_().Setup(true);
  Writes_().Countdown();
  s_test_ticks += 1000;
  MatchEndWrites();
  ASSERT_TRUE(File::DeleteDirRecursively(live));
  EXPECT_FALSE(Close());
  EXPECT_EQ(Value(live), 'b');
  EXPECT_TRUE(AlbumUntouched(live));
  EXPECT_FALSE(File::Exists(Beside("pplus-lost")));
  EXPECT_EQ(Sessions(), 0);
}

// REVIEW-0145-2 M3: only the checked copy is left in the folder then.
TEST_F(OrcaFullRun, TheCheckedCopyOfASpoiledRunGoesInAtTheNextStart)
{
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
  Start();
  LoadAndReachTheMenu();
  GameSaves('b');
  Frames(300);
  OnTheMenu();
  Writes_().Setup(true);
  Writes_().Countdown();
  s_test_ticks += 1000;
  MatchEndWrites();
  SaveRecord(std::vector<u8>(RECORD_SIZE, 'x'));
  // Another copy of the game could be writing it, so it stays at the close.
  ASSERT_TRUE(File::WriteStringToFile(live + "/collect.vff", "partial"));
  EXPECT_FALSE(Close());
  EXPECT_EQ(Sessions(), 1);
  EXPECT_EQ(Value(Beside("pplus-refused-0")), 'x');
  Age(live);
  Start();
  EXPECT_EQ(Value(live), 'b');
  EXPECT_TRUE(AlbumUntouched(live));
  EXPECT_TRUE(Writes_().Seeded());
  EXPECT_FALSE(File::Exists(Beside("pplus-refused-1")));
  EXPECT_EQ(Sessions(), 1);  // this one's own
  LoadAndReachTheMenu();
}

// It can't go in right now, so the next start does it.
TEST_F(OrcaFullRun, ALostSaveThatCannotGoBackAtTheCloseIsBackAtTheNextStart)
{
  for (const bool removed : {false, true})
  {
    SCOPED_TRACE(removed);
    File::DeleteDirRecursively(root + "/Wii");
    ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
    Start();
    LoadAndReachTheMenu();
    const auto lock = Beside("pplus.lock");
    if (removed)
    {
      ASSERT_TRUE(File::DeleteDirRecursively(live));
      ASSERT_TRUE(File::Delete(lock));
      ASSERT_TRUE(File::CreateDir(lock));  // nobody can lock it now
    }
    else
    {
      // Another copy of the game could be writing it.
      ASSERT_TRUE(File::WriteStringToFile(live + "/collect.vff", "partial"));
    }
    Close();
    EXPECT_EQ(Sessions(), 1);
    if (removed)
      ASSERT_TRUE(File::DeleteDir(lock));
    else
      Age(live);
    Start();
    EXPECT_EQ(Value(live), 'a');
    EXPECT_TRUE(AlbumUntouched(live));
    EXPECT_TRUE(save->TakeNotice().empty());
    EXPECT_FALSE(File::Exists(Beside("pplus-refused-0")));
    EXPECT_EQ(Sessions(), 1);  // this one's own
    Leave();
  }
}

// REVIEW-0145 M2.
TEST_F(OrcaFullRun, WhileThePlayersSaveCannotGoBackNoNewOneTakesItsPlace)
{
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
  Start();
  LoadAndReachTheMenu();
  EngineDies();
  DamageLive();
  ASSERT_EQ(Store::Repair(live), Store::Repaired::None);
  const auto lock = Beside("pplus.lock");
  ASSERT_TRUE(File::Delete(lock));
  ASSERT_TRUE(File::CreateDir(lock));  // nobody can lock it now
  Start();
  ASSERT_TRUE(File::DeleteDir(lock));
  EXPECT_FALSE(Writes_().Seeded());
  // The player plays on as a new one, up to the menu and beyond.
  GameSaves('n');
  Writes_().Menu();
  Frames(300);
  OnTheMenu();
  EXPECT_EQ(save->TakeNotice(),
            "Your save is safe but can't be opened right now. Restart the game, or this session "
            "won't be saved.");
  EXPECT_FALSE(File::Exists(live));
  EXPECT_FALSE(Close());
  EXPECT_FALSE(File::Exists(live));
  Start();
  EXPECT_EQ(Value(live), 'a');
  EXPECT_TRUE(Writes_().Seeded());
  EXPECT_TRUE(save->TakeNotice().empty());
  EXPECT_FALSE(File::Exists(Beside("pplus-refused-0")));
  EXPECT_EQ(Sessions(), 1);  // this one's own
  LoadAndReachTheMenu();
}

// REVIEW-0145-2 M1.
TEST_F(OrcaFullRun, WhileTheRunThatHoldsTheSaveIsInUseNoNewOneTakesItsPlace)
{
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
  Start();
  const std::string held_root = Common::RootUserPath(Common::FromWhichRoot::Session);
  EngineDies();
  File::IOFile held;
  {
    Store store(live, held_root + DATA);
    ASSERT_EQ(store.CheckSeed(true), nullptr);
    ASSERT_TRUE(store.Claim(held, held_root.substr(0, held_root.rfind('/'))));
  }
  DamageLive();
  Start();
  GameSaves('n');
  Writes_().Menu();
  Frames(300);
  OnTheMenu();
  EXPECT_EQ(save->TakeNotice(), "Your save can't be opened right now. Restart the game, or this "
                                "session won't be saved.");
  EXPECT_FALSE(Close());
  EXPECT_FALSE(File::Exists(live));
  held.Close();
  Start();
  EXPECT_EQ(Value(live), 'a');
  EXPECT_TRUE(save->TakeNotice().empty());
  EXPECT_FALSE(File::Exists(Beside("pplus-refused-0")));
  EXPECT_EQ(Sessions(), 1);  // this one's own
  LoadAndReachTheMenu();
}

// REVIEW-0145-2 M2.
TEST_F(OrcaFullRun, WhileThePreviousSaveCannotGoBackNoNewOneTakesItsPlace)
{
  static int s_moves;
  for (const bool copy_left : {false, true})
  {
    for (const bool crashed : {false, true})
    {
      SCOPED_TRACE(testing::Message() << copy_left << crashed);
      File::DeleteDirRecursively(root + "/Wii");
      ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
      Start();
      LoadAndReachTheMenu();
      GameSaves('b');
      Frames(300);
      ASSERT_TRUE(Close());
      ASSERT_EQ(Value(backup), 'a');
      if (crashed)
      {
        Start();
        EngineDies();
      }
      DamageLive();
      s_moves = 0;
      ASSERT_EQ(Store::Repair(live,
                              [](const Path& from, const Path& to, bool exists) {
                                return s_moves++ == 0 &&
                                       Orca::Netplay::SoloSave::Install(from, to, exists);
                              }),
                Store::Repaired::Nothing);
      ASSERT_FALSE(File::Exists(live));
      if (!copy_left)
      {
        std::vector<Path> copies;
        for (const auto& entry :
             std::filesystem::directory_iterator(StringToPath(live).parent_path()))
        {
          const auto name = PathToString(entry.path().filename());
          if (name.starts_with("pplus-") && name.size() == 14)
            copies.push_back(entry.path());
        }
        ASSERT_EQ(copies.size(), 1u);
        std::filesystem::remove_all(copies[0]);
      }
      const auto lock = Beside("pplus.lock");
      ASSERT_TRUE(File::Delete(lock));
      ASSERT_TRUE(File::CreateDir(lock));  // nobody can lock it now
      Start();
      ASSERT_TRUE(File::DeleteDir(lock));
      GameSaves('n');
      Writes_().Menu();
      Frames(300);
      // Half the runs close from character select, without a main menu
      // checkpoint. The same warning is available in a connected room.
      if (copy_left)
        OnTheMenu();
      else
        ASSERT_TRUE(Omc::FirstSave::CanShowRefusal(Writes_(), "scSelctCharacter", 1, false, false));
      EXPECT_EQ(save->TakeNotice(),
                "Your save is safe but can't be opened right now. Restart the game, or this "
                "session won't be saved.");
      EXPECT_TRUE(save->TakeNotice().empty());
      EXPECT_FALSE(Writes_().Seeded());
      Omc::FirstSave first;
      EXPECT_FALSE(first.MenuNotice(Writes_(), s_test_ticks, false, false, true));
      EXPECT_FALSE(first.MenuNotice(Writes_(), s_test_ticks, true, true, true));
      EXPECT_FALSE(Close());
      EXPECT_FALSE(File::Exists(live));
      Start();
      // The crashed run still held the newer one.
      EXPECT_EQ(Value(live), crashed ? 'b' : 'a');
      EXPECT_EQ(save->TakeNotice(),
                crashed ? "" : "Your save was damaged, so the one before it is back.");
      EXPECT_EQ(Value(backup), 'a');
      EXPECT_FALSE(File::Exists(Beside("pplus-refused-0")));
      EXPECT_EQ(Sessions(), 1);  // this one's own
      LoadAndReachTheMenu();
      EXPECT_TRUE(Close());
    }
  }
}

// REVIEW-0145-3 M1: a crashed run has the newer save, and at the next start it can't go in.
TEST_F(OrcaFullRun, ANewerSaveOfACrashedRunWaitsUntilItCanGoIn)
{
  for (const bool repaired : {false, true})
  {
    SCOPED_TRACE(repaired);
    File::DeleteDirRecursively(root + "/Wii");
    ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
    if (repaired)
    {
      Start();
      LoadAndReachTheMenu();
      GameSaves('b');
      Frames(300);
      ASSERT_TRUE(Close());
    }
    Start();
    LoadAndReachTheMenu();
    GameSaves('c');
    Frames(300);
    OnTheMenu();
    EngineDies();
    if (repaired)
    {
      DamageLive();
      ASSERT_EQ(Store::Repair(live), Store::Repaired::Previous);
    }
    ASSERT_EQ(Value(live), 'a');

    // Every move fails, as with a program that holds the save for longer.
    auto waits = Store::Waits::No;
    EXPECT_FALSE(Store::Recover(
        root, live, [](const Path&, const Path&, bool) { return false; }, &waits));
    EXPECT_EQ(waits, Store::Waits::Safe);
    EXPECT_EQ(Sessions(), 1);
    EXPECT_EQ(Value(live), 'a');
    EXPECT_FALSE(File::Exists(Beside("pplus-refused-0")));
    for (const auto& entry : std::filesystem::directory_iterator(StringToPath(live).parent_path()))
    {
      const auto name = PathToString(entry.path().filename());
      EXPECT_FALSE(name.starts_with("pplus-") && name.size() == 14) << name;  // no spare copies
    }

    // A whole run meanwhile, up to the menu and beyond. It is told, and it keeps nothing.
    const auto lock = Beside("pplus.lock");
    ASSERT_TRUE(File::Delete(lock));
    ASSERT_TRUE(File::CreateDir(lock));  // nobody can lock it now
    Start();
    ASSERT_TRUE(File::DeleteDir(lock));
    LoadAndReachTheMenu();
    GameSaves('x');
    Frames(300);
    OnTheMenu();
    EXPECT_EQ(save->TakeNotice(),
              "Your save is safe but can't be opened right now. Restart the game, or this session "
              "won't be saved.");
    EXPECT_FALSE(Close());
    EXPECT_EQ(Value(live), 'a');

    Start();
    EXPECT_EQ(Value(live), 'c');
    EXPECT_EQ(Value(backup), 'a');
    EXPECT_TRUE(save->TakeNotice().empty());
    EXPECT_FALSE(File::Exists(Beside("pplus-refused-0")));
    EXPECT_EQ(Sessions(), 1);  // this one's own
    LoadAndReachTheMenu();
    EXPECT_TRUE(Close());
  }
}

// A folder stands for a file whose size can't be read.
TEST_F(OrcaFullRun, AFileThatCannotBeReadIsNoEmptyFile)
{
  const std::string file = root + "/whole";
  EXPECT_FALSE(Orca::Netplay::ReadWhole(file).has_value());
  ASSERT_TRUE(File::WriteStringToFile(file, ""));
  EXPECT_EQ(Orca::Netplay::ReadWhole(file), "");
  ASSERT_TRUE(File::WriteStringToFile(file, std::string("a\0\nb", 4)));
  EXPECT_EQ(Orca::Netplay::ReadWhole(file), std::string("a\0\nb", 4));
  ASSERT_TRUE(File::Delete(file));
  ASSERT_TRUE(File::CreateDir(file));
  EXPECT_FALSE(Orca::Netplay::ReadWhole(file).has_value());
}

#ifndef _WIN32
// The record of the crashed run is a file as always, and this start may not read it.
TEST_F(OrcaFullRun, ARecordThatMayNotBeReadWaits)
{
  using std::filesystem::perms;
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
  Start();
  LoadAndReachTheMenu();
  GameSaves('c');
  Frames(300);
  OnTheMenu();
  const std::string session_root = Common::RootUserPath(Common::FromWhichRoot::Session);
  const std::string record =
      session_root.substr(0, session_root.rfind('/')) + "/Checked/pplus.checked";
  EngineDies();
  ASSERT_TRUE(Orca::Netplay::ReadWhole(record).has_value());
  std::filesystem::permissions(StringToPath(record), perms::none);
  ASSERT_FALSE(Orca::Netplay::ReadWhole(record).has_value());
  Start();
  EXPECT_EQ(Value(live), 'a');
  LoadAndReachTheMenu();
  GameSaves('x');
  Frames(300);
  OnTheMenu();
  EXPECT_EQ(save->TakeNotice(), "Your save can't be opened right now. Restart the game, or this "
                                "session won't be saved.");
  EXPECT_FALSE(Close());
  EXPECT_EQ(Value(live), 'a');
  EXPECT_FALSE(File::Exists(Beside("pplus-refused-0")));
  std::filesystem::permissions(StringToPath(record), perms::owner_read | perms::owner_write);

  Start();
  EXPECT_EQ(Value(live), 'c');
  EXPECT_TRUE(save->TakeNotice().empty());
  LoadAndReachTheMenu();
  EXPECT_TRUE(Close());
}
#endif

// The same when another program holds a file of the crashed run at the next start.
TEST_F(OrcaFullRun, ANewerSaveOfACrashedRunThatCannotBeReadWaits)
{
  for (const char* what : {"/Checked/a", "/Checked/pplus.checked", "/Wii"})
  {
    SCOPED_TRACE(what);
    File::DeleteDirRecursively(root + "/Wii");
    ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
    Start();
    LoadAndReachTheMenu();
    GameSaves('c');
    Frames(300);
    OnTheMenu();
    const std::string session_root = Common::RootUserPath(Common::FromWhichRoot::Session);
    const std::string place = session_root.substr(0, session_root.rfind('/')) + what;
    EngineDies();
    const bool record = place.ends_with(".checked");
    const auto file = StringToPath(
        record ? place : (place.ends_with("/a") ? place : place + DATA) + "/collect.vff");
    ASSERT_TRUE(std::filesystem::exists(file));
    const auto size = std::filesystem::file_size(file);
    const auto hidden = StringToPath(root + "/hidden");
    if (record)
    {
      std::filesystem::rename(file, hidden);
      std::filesystem::create_directory(file);  // it is there, and nobody can read it
    }
    else
    {
      // Larger than anything Read takes: unreadable, and no sign of damage.
      std::filesystem::resize_file(file, 513 * 1024 * 1024);
    }
    Start();
    EXPECT_EQ(Value(live), 'a');
    LoadAndReachTheMenu();
    GameSaves('x');
    Frames(300);
    OnTheMenu();
    EXPECT_EQ(save->TakeNotice(), "Your save can't be opened right now. Restart the game, or this "
                                  "session won't be saved.");
    EXPECT_FALSE(Close());
    EXPECT_EQ(Value(live), 'a');
    EXPECT_FALSE(File::Exists(Beside("pplus-refused-0")));
    if (record)
    {
      std::filesystem::remove(file);
      std::filesystem::rename(hidden, file);
    }
    else
    {
      std::filesystem::resize_file(file, size);
    }

    Start();
    EXPECT_EQ(Value(live), 'c');
    EXPECT_TRUE(save->TakeNotice().empty());
    EXPECT_EQ(Sessions(), 1);  // this one's own
    LoadAndReachTheMenu();
    EXPECT_TRUE(Close());
  }
}

// Seed 13 of the random test.
TEST_F(OrcaFullRun, ASaveRemovedDuringARefusedRunIsNotTakenForOneThePlayerRemoved)
{
  for (const bool removed : {false, true})
  {
    SCOPED_TRACE(removed);
    File::DeleteDirRecursively(root + "/Wii");
    ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
    Start();
    LoadAndReachTheMenu();
    GameSaves('c');
    Frames(300);
    OnTheMenu();
    const std::string session_root = Common::RootUserPath(Common::FromWhichRoot::Session);
    const auto file = StringToPath(session_root.substr(0, session_root.rfind('/')) +
                                   "/Checked/a/collect.vff");
    EngineDies();
    ASSERT_TRUE(std::filesystem::exists(file));
    const auto size = std::filesystem::file_size(file);
    // Larger than anything Read takes: unreadable, and no sign of damage.
    std::filesystem::resize_file(file, 513 * 1024 * 1024);

    Start();
    LoadAndReachTheMenu();
    if (removed)
    {
      ASSERT_TRUE(File::DeleteDirRecursively(live));
    }
    else
    {
      // In the game itself. As in any run, that never reaches the save on disk.
      for (const char* name : {"/banner.bin", "/collect.vff", "/autosv0.bin", "/autosv1.bin"})
        ASSERT_EQ(game->Delete(TITLE_UID, TITLE_GID, DATA + name), ResultCode::Success);
    }
    EXPECT_FALSE(Close());
    EXPECT_EQ(File::Exists(live), !removed);
    EXPECT_EQ(Store::DueNotice(live), removed ? Store::Notice::New : Store::Notice::None);
    EXPECT_FALSE(File::Exists(Beside("pplus-refused-0")));
    std::filesystem::resize_file(file, size);

    Start();
    EXPECT_EQ(Value(live), 'c');
    EXPECT_TRUE(save->TakeNotice().empty());
    EXPECT_EQ(Sessions(), 1);  // this one's own
    LoadAndReachTheMenu();
    EXPECT_TRUE(Close());
  }
}

// REVIEW-0145-5 M2: the same, but the file can't be read for good.
TEST_F(OrcaFullRun, ACrashedRunThatStaysUnreadableDoesNotStopThePlayerForGood)
{
  for (const char* what : {"/Checked/a", "/Checked/pplus.checked", "/Wii"})
  {
    SCOPED_TRACE(what);
    File::DeleteDirRecursively(root + "/Wii");
    ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
    Start();
    LoadAndReachTheMenu();
    GameSaves('c');
    Frames(300);
    OnTheMenu();
    const std::string session_root = Common::RootUserPath(Common::FromWhichRoot::Session);
    const std::string folder = session_root.substr(0, session_root.rfind('/'));
    const std::string place = folder + what;
    EngineDies();
    const bool record = place.ends_with(".checked");
    const auto file = StringToPath(
        record ? place : (place.ends_with("/a") ? place : place + DATA) + "/collect.vff");
    ASSERT_TRUE(std::filesystem::exists(file));
    const auto size = std::filesystem::file_size(file);
    const auto hidden = StringToPath(root + "/hidden");
    if (record)
    {
      std::filesystem::rename(file, hidden);
      std::filesystem::create_directory(file);  // it is there, and nobody can read it
    }
    else
    {
      // Larger than anything Read takes: unreadable, and no sign of damage.
      std::filesystem::resize_file(file, 513 * 1024 * 1024);
    }
    for (int i = 0; i < 3; ++i)
    {
      Start();
      LoadAndReachTheMenu();
      GameSaves('x');
      Frames(300);
      EXPECT_EQ(save->TakeNotice(), "Your save can't be opened right now. Restart the game, or "
                                    "this session won't be saved.");
      EXPECT_FALSE(Close());
      EXPECT_EQ(Value(live), 'a');
    }
    // As if the first of them had been ten minutes earlier.
    std::string text, version, name;
    ASSERT_TRUE(File::ReadFileToString(Beside("pplus-waits"), text));
    std::istringstream in(text);
    int starts = 0, over = 1;
    s64 first = 0, last = 0;
    in >> version >> starts >> first >> last >> over >> name;
    ASSERT_FALSE(in.fail()) << text;
    EXPECT_EQ(starts, 3);
    EXPECT_EQ(over, 0);
    ASSERT_TRUE(File::WriteStringToFile(
        Beside("pplus-waits"), version + "\n3 " + std::to_string(first - 600) + ' ' +
                                   std::to_string(last) + " 0 " + name + '\n'));

    Start();
    LoadAndReachTheMenu();
    EXPECT_EQ(save->TakeNotice(), "Some changes from last time weren't saved.");
    GameSaves('b');
    Frames(300);
    EXPECT_TRUE(Close());
    EXPECT_EQ(Value(live), 'b');
    EXPECT_EQ(Value(backup), 'a');
    EXPECT_TRUE(File::Exists(folder));

    Start();
    EXPECT_EQ(Value(live), 'b');
    LoadAndReachTheMenu();
    EXPECT_TRUE(save->TakeNotice().empty());
    EXPECT_TRUE(Close());
    EXPECT_TRUE(File::Exists(folder));
    EXPECT_FALSE(File::Exists(Beside("pplus-refused-0")));
    if (record)
    {
      std::filesystem::remove(file);
      std::filesystem::rename(hidden, file);
    }
    else
    {
      std::filesystem::resize_file(file, size);
    }

    // The player's save is another one by now, so what the crashed run had is kept aside.
    Start();
    LoadAndReachTheMenu();
    EXPECT_TRUE(save->TakeNotice().empty());
    EXPECT_TRUE(Close());
    EXPECT_EQ(Value(live), 'b');
    EXPECT_EQ(Value(Beside("pplus-refused-0")), 'c');
    EXPECT_FALSE(File::Exists(folder));
    EXPECT_FALSE(File::Exists(Beside("pplus-waits")));
  }
}

// Nothing of a run that never saved could go in, so nobody has to wait for it.
TEST_F(OrcaFullRun, ACrashedRunWithoutAChangeThatCannotBeReadStopsNobody)
{
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
  Start();
  LoadAndReachTheMenu();
  const auto held =
      StringToPath(Common::RootUserPath(Common::FromWhichRoot::Session) + DATA + "/collect.vff");
  EngineDies();
  std::filesystem::resize_file(held, 513 * 1024 * 1024);
  Start();
  LoadAndReachTheMenu();
  EXPECT_TRUE(save->TakeNotice().empty());
  GameSaves('b');
  Frames(300);
  EXPECT_TRUE(Close());
  EXPECT_EQ(Value(live), 'b');
}

// REVIEW-0145-3 D: something removed the save while the game ran, and the run has only data with a
// match's rules in it.
TEST_F(OrcaFullRun, ASaveRemovedDuringASpoiledRunComesBackFromThePreviousOne)
{
  for (const bool blocked : {false, true})
  {
    SCOPED_TRACE(blocked);
    File::DeleteDirRecursively(root + "/Wii");
    ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
    Start();
    LoadAndReachTheMenu();
    GameSaves('b');
    Frames(300);
    ASSERT_TRUE(Close());
    ASSERT_EQ(Value(backup), 'a');
    Start();
    LoadAndReachTheMenu();
    Writes_().Setup(true);
    SaveRecord(std::vector<u8>(RECORD_SIZE, 'x'));
    ASSERT_TRUE(File::DeleteDirRecursively(live));
    EXPECT_FALSE(Close());
    EXPECT_FALSE(File::Exists(live));
    EXPECT_EQ(Value(Beside("pplus-refused-0")), 'x');
    if (blocked)
    {
      const auto lock = Beside("pplus.lock");
      ASSERT_TRUE(File::Delete(lock));
      ASSERT_TRUE(File::CreateDir(lock));  // nobody can lock it now
      Start();
      ASSERT_TRUE(File::DeleteDir(lock));
      GameSaves('n');
      Writes_().Menu();
      Frames(300);
      OnTheMenu();
      EXPECT_EQ(save->TakeNotice(),
                "Your save is safe but can't be opened right now. Restart the game, or this "
                "session won't be saved.");
      EXPECT_FALSE(Close());
      EXPECT_FALSE(File::Exists(live));
    }
    Start();
    EXPECT_EQ(Value(live), 'a');
    EXPECT_TRUE(Writes_().Seeded());
    EXPECT_EQ(save->TakeNotice(), "Your save was damaged, so the one before it is back.");
    EXPECT_EQ(Value(backup), 'a');
    EXPECT_EQ(Sessions(), 1);  // this one's own
    LoadAndReachTheMenu();
    EXPECT_TRUE(Close());
    // The refused changes of the spoiled run come after that.
    Start();
    EXPECT_EQ(save->TakeNotice(), "Some changes from last time weren't saved.");
    LoadAndReachTheMenu();
    EXPECT_TRUE(Close());

    // Deleted with the game closed: the player wants to start over.
    ASSERT_TRUE(File::DeleteDirRecursively(live));
    Start();
    EXPECT_FALSE(File::Exists(live));
    EXPECT_FALSE(Writes_().Seeded());
    EXPECT_TRUE(save->TakeNotice().empty());
    Leave();
  }
}

// REVIEW-0145-3, small point 1.
TEST_F(OrcaFullRun, WithBothSavesDamagedTheCrashedRunStillGivesItsOwnBack)
{
  for (const bool changed : {false, true})
  {
    for (const bool removed : {false, true})
    {
      SCOPED_TRACE(testing::Message() << changed << removed);
      File::DeleteDirRecursively(root + "/Wii");
      ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
      Start();
      LoadAndReachTheMenu();
      GameSaves('b');
      Frames(300);
      ASSERT_TRUE(Close());
      Start();
      LoadAndReachTheMenu();
      if (changed)
      {
        GameSaves('c');
        Frames(300);
        OnTheMenu();
      }
      EngineDies();
      DamageLive();
      if (removed)
        ASSERT_TRUE(File::DeleteDirRecursively(backup));
      else
        ASSERT_TRUE(File::WriteStringToFile(backup + "/collect.vff", "partial"));
      Start();
      EXPECT_EQ(Value(live), changed ? 'c' : 'b');
      EXPECT_TRUE(Writes_().Seeded());
      EXPECT_EQ(save->TakeNotice(), "Your save was damaged, so the one before it is back.");
      EXPECT_EQ(Sessions(), 1);  // this one's own
      LoadAndReachTheMenu();
      EXPECT_TRUE(Close());
    }
  }
}

// REVIEW-0145-2 I 4: the program ends between the two moves, at the close of a run.
TEST_F(OrcaFullRun, APutBackThatWasCutOffIsFinishedAtTheNextStart)
{
  static Path s_parent, s_cut;
  static int s_moves;
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
  Start();
  const std::string data = Common::RootUserPath(Common::FromWhichRoot::Session) + DATA;
  EngineDies();
  s_parent = StringToPath(live).parent_path();
  s_cut = StringToPath(root + "/cut");
  s_moves = 0;
  Store store(live, data, [](const Path& from, const Path& to, bool exists) {
    if (s_moves++ == 0)
      return Orca::Netplay::SoloSave::Install(from, to, exists);
    if (s_moves > 2)
      return false;
    // What is on the disk at this moment, but for the file that is held.
    std::filesystem::create_directory(s_cut);
    for (const auto& entry : std::filesystem::directory_iterator(s_parent))
    {
      if (entry.path().filename() != "pplus.lock")
      {
        std::filesystem::copy(entry.path(), s_cut / entry.path().filename(),
                              std::filesystem::copy_options::recursive);
      }
    }
    return false;
  });
  ASSERT_EQ(store.CheckSeed(true), nullptr);
  DamageLive();
  EXPECT_FALSE(store.Restore(true, {}));
  std::filesystem::remove_all(s_parent);
  std::filesystem::rename(s_cut, s_parent);
  ASSERT_FALSE(File::Exists(live));
  ASSERT_EQ(Store::DueNotice(live), Store::Notice::New);
  Start();
  EXPECT_EQ(Value(live), 'a');
  EXPECT_TRUE(Writes_().Seeded());
  EXPECT_TRUE(save->TakeNotice().empty());
  EXPECT_FALSE(File::Exists(Beside("pplus-refused-0")));
  EXPECT_EQ(Sessions(), 1);  // this one's own
  LoadAndReachTheMenu();
  EXPECT_TRUE(Close());
}

// Nobody has seen it whole, so nobody says that it is.
TEST_F(OrcaFullRun, ASaveThatCannotBeReadIsNotCalledSafe)
{
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
  Start();
  LoadAndReachTheMenu();
  const auto album =
      StringToPath(Common::RootUserPath(Common::FromWhichRoot::Session) + DATA + "/collect.vff");
  EngineDies();
  DamageLive();
  // Larger than anything Read takes: unreadable, and no sign of damage.
  const auto size = std::filesystem::file_size(album);
  std::filesystem::resize_file(album, 513 * 1024 * 1024);
  Start();
  EXPECT_FALSE(Writes_().Seeded());
  EXPECT_EQ(save->TakeNotice(), "Your save can't be opened right now. Restart the game, or this "
                                "session won't be saved.");
  EXPECT_FALSE(Close());
  EXPECT_FALSE(File::Exists(live));
  std::filesystem::resize_file(album, size);
  Start();
  EXPECT_EQ(Value(live), 'a');
  EXPECT_TRUE(save->TakeNotice().empty());
  EXPECT_EQ(Sessions(), 1);  // this one's own
  LoadAndReachTheMenu();
}

// Another copy of the game could be writing it, so Repair leaves the save alone for a minute.
TEST_F(OrcaFullRun, ACrashedRunWaitsUntilTheDamagedSaveCanBeRepaired)
{
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
  Start();
  LoadAndReachTheMenu();
  EngineDies();
  ASSERT_TRUE(File::Delete(live + "/banner.bin"));  // the tags are still the same in both
  Start();
  EXPECT_EQ(Sessions(), 2);
  EXPECT_FALSE(File::Exists(Beside("pplus-refused-0")));
  EXPECT_FALSE(Close());
  Age(live);
  Start();
  EXPECT_EQ(Value(live), 'a');
  EXPECT_TRUE(File::Exists(live + "/banner.bin"));
  EXPECT_TRUE(save->TakeNotice().empty());
  EXPECT_EQ(Sessions(), 1);
  LoadAndReachTheMenu();
}

// REVIEW-0145 S3.
TEST_F(OrcaFullRun, ACrashOfARunThatCouldNotUseTheSaveIsToldAndKeptAside)
{
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
  // Another copy of the game is writing the save just now, so this run can't begin with it.
  std::string banner;
  ASSERT_TRUE(File::ReadFileToString(live + "/banner.bin", banner));
  ASSERT_TRUE(File::Delete(live + "/banner.bin"));
  Start();
  GameSaves('n');
  Writes_().Menu();
  Frames(300);
  OnTheMenu();
  EXPECT_EQ(save->TakeNotice(), "Your save can't be opened right now. Restart the game, or this "
                                "session won't be saved.");
  EngineDies();
  ASSERT_TRUE(File::WriteStringToFile(live + "/banner.bin", banner));
  Start();
  EXPECT_EQ(Value(live), 'a');
  EXPECT_EQ(Value(Beside("pplus-refused-0")), 'n');
  EXPECT_EQ(save->TakeNotice(), "Some changes from last time weren't saved.");
  EXPECT_EQ(Sessions(), 1);  // this one's own
  LoadAndReachTheMenu();
}

// The first save of all is on disk while its run goes on.
TEST_F(OrcaFullRun, ANewPlayersFirstSaveComesBackFromItsOwnRun)
{
  Start();
  GameSaves('a');
  Writes_().Menu();
  Frames(300);
  OnTheMenu();
  ASSERT_EQ(Value(live), 'a');
  EngineDies();
  DamageLive();
  Start();
  EXPECT_EQ(Value(live), 'a');
  EXPECT_TRUE(save->TakeNotice().empty());
  LoadAndReachTheMenu();
}

// Nobody checked what it wrote last, so that is kept but not used.
TEST_F(OrcaFullRun, UncheckedDataOfACrashThatDamagedTheSaveIsKeptAside)
{
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
  Start();
  LoadAndReachTheMenu();
  GameSaves('b');
  EngineDies();
  DamageLive();
  Start();
  EXPECT_FALSE(File::Exists(live));
  EXPECT_EQ(Value(Beside("pplus-refused-0")), 'b');
  EXPECT_EQ(save->TakeNotice(), "Your save was damaged, so you have a new one.");
  EXPECT_EQ(Sessions(), 1);
}

TEST_F(OrcaFullRun, ACrashBeforeTheFirstSaveIsFinishedSaysNothing)
{
  Start();
  GameSaves('a');  // whole by its size, but the game is still on the boot scene
  EngineDies();
  Start();
  EXPECT_FALSE(File::Exists(live));
  EXPECT_TRUE(save->TakeNotice().empty());
  EXPECT_EQ(Value(Beside("pplus-refused-0")), 'a');  // it can be complete: REVIEW-0145 S8
  EXPECT_EQ(Sessions(), 1);
}

TEST_F(OrcaFullRun, ASaveThePlayerRemovedStaysRemovedAndIsKeptAside)
{
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
  Start();
  LoadAndReachTheMenu();
  EngineDies();
  ASSERT_TRUE(File::DeleteDirRecursively(live));
  Start();
  EXPECT_FALSE(File::Exists(live));
  // Nobody can say that it was the player, so it is told.
  EXPECT_EQ(save->TakeNotice(), "Some changes from last time weren't saved.");
  EXPECT_EQ(Value(Beside("pplus-refused-0")), 'a');
  Leave();
  Start();
  EXPECT_FALSE(File::Exists(live));
  EXPECT_TRUE(save->TakeNotice().empty());
}

// REVIEW-0145-7, section 7: on a full disk the notice doesn't fit.
TEST_F(OrcaFullRun, WithoutItsNoticeNothingIsPutAsideAndThePlayerIsToldAtTheNextStart)
{
  const std::string lost = "Some changes from last time weren't saved.";
  for (const bool still_full : {false, true})
  {
    SCOPED_TRACE(still_full);
    File::DeleteDirRecursively(root + "/Wii");
    ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
    Start();
    LoadAndReachTheMenu();
    Writes_().Setup(true);
    SaveRecord(std::vector<u8>(RECORD_SIZE, 'x'));
    const auto in_the_way = Beside("pplus-lost.fresh");  // nobody can write the notice now
    ASSERT_TRUE(File::CreateDir(in_the_way));
    EXPECT_FALSE(Close());
    EXPECT_EQ(Store::DueNotice(live), Store::Notice::None);
    EXPECT_FALSE(File::Exists(Beside("pplus-refused-0")));
    EXPECT_EQ(Sessions(), 1);
    if (!still_full)
      ASSERT_TRUE(File::DeleteDir(in_the_way));

    Start();
    EXPECT_EQ(Value(live), 'a');
    EXPECT_EQ(Value(Beside("pplus-refused-0")), 'x');
    EXPECT_EQ(Sessions(), 1);  // this one's own
    EXPECT_EQ(Store::DueNotice(live), still_full ? Store::Notice::None : Store::Notice::Lost);
    if (still_full)
      ASSERT_TRUE(File::DeleteDir(in_the_way));
    LoadAndReachTheMenu();
    EXPECT_EQ(save->TakeNotice(), lost);
    EXPECT_TRUE(save->TakeNotice().empty());
    EXPECT_TRUE(Close());
    Start();
    EXPECT_TRUE(save->TakeNotice().empty());
    Leave();
  }
}

// The same while an older notice is there and this start can't open the save either.
TEST_F(OrcaFullRun, ALossThatCannotBeWrittenDownIsToldBesideTheOtherLine)
{
  ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
  Start();
  LoadAndReachTheMenu();
  GameSaves('b');
  Frames(300);
  ASSERT_TRUE(Close());
  Start();
  LoadAndReachTheMenu();
  GameSaves('x');  // nobody checked it
  EngineDies();
  ASSERT_TRUE(File::DeleteDirRecursively(live));
  ASSERT_TRUE(Store::SetNotice(live, Store::Notice::New));
  ASSERT_TRUE(File::CreateDir(Beside("pplus-lost.fresh")));
  EXPECT_FALSE(Store::SetNotice(live, Store::Notice::Lost));  // only the older one is there
  EXPECT_EQ(Store::DueNotice(live), Store::Notice::New);
  // Larger than anything Read takes: unreadable, and no sign of damage.
  std::filesystem::resize_file(StringToPath(backup + "/collect.vff"), 513 * 1024 * 1024);
  Start();
  EXPECT_FALSE(Writes_().Seeded());
  EXPECT_EQ(Value(Beside("pplus-refused-0")), 'x');
  EXPECT_EQ(save->TakeNotice(), "Your save can't be opened right now. Restart the game, or this "
                                "session won't be saved.");
  EXPECT_EQ(save->TakeNotice(), "Some changes from last time weren't saved.");
  EXPECT_TRUE(save->TakeNotice().empty());
}

// REVIEW-0145-7 M2: the same, with something in the way of putting the run's data aside.
TEST_F(OrcaFullRun, ASaveGoneAfterACrashIsToldWhateverElseIsInTheWay)
{
  enum class Why
  {
    SameAsPrevious,  // as after every repair, until the first changed save
    Locked,          // the title folder, at the next start
    Unreadable,      // the run's data, at the next start
    Unseeded,        // the run couldn't begin with the save, which was there
  };
  for (const auto why : {Why::SameAsPrevious, Why::Locked, Why::Unreadable, Why::Unseeded})
  {
    SCOPED_TRACE(static_cast<int>(why));
    File::DeleteDirRecursively(root + "/Wii");
    ASSERT_NO_FATAL_FAILURE(MakePlayerWith('a'));
    if (why == Why::SameAsPrevious)
    {
      Start();
      LoadAndReachTheMenu();
      GameSaves('b');
      Frames(300);
      ASSERT_TRUE(Close());
      DamageLive();
    }
    else if (why == Why::Unseeded)
    {
      // Another copy of the game could be writing it just now.
      ASSERT_TRUE(File::Delete(live + "/banner.bin"));
    }
    Start();
    if (why == Why::SameAsPrevious)
    {
      ASSERT_EQ(Value(live), 'a');
      ASSERT_EQ(Value(backup), 'a');
      EXPECT_FALSE(save->TakeNotice().empty());
    }
    if (why != Why::Unseeded)
      LoadAndReachTheMenu();
    const auto data =
        StringToPath(Common::RootUserPath(Common::FromWhichRoot::Session) + DATA + "/collect.vff");
    EngineDies();
    ASSERT_TRUE(File::DeleteDirRecursively(live));
    const auto lock = Beside("pplus.lock");
    if (why == Why::Locked)
    {
      ASSERT_TRUE(File::Delete(lock));
      ASSERT_TRUE(File::CreateDir(lock));  // nobody can lock it now
    }
    const auto size = why == Why::Unreadable ? std::filesystem::file_size(data) : 0;
    if (why == Why::Unreadable)
      std::filesystem::resize_file(data, 513 * 1024 * 1024);

    Start();
    if (why == Why::Locked)
      ASSERT_TRUE(File::DeleteDir(lock));
    if (why == Why::Unreadable)
      std::filesystem::resize_file(data, size);
    EXPECT_FALSE(File::Exists(live));  // it stays removed
    GameSaves('n');
    Writes_().Menu();
    Frames(300);
    EXPECT_EQ(save->TakeNotice(), "Some changes from last time weren't saved.");
    OnTheMenu();
    EXPECT_TRUE(Close());
    EXPECT_EQ(Value(live), 'n');

    // Only once, and the second save of the new player takes away nothing.
    Start();
    EXPECT_TRUE(save->TakeNotice().empty());
    LoadAndReachTheMenu();
    GameSaves('m');
    Frames(300);
    EXPECT_TRUE(Close());
    EXPECT_EQ(Value(live), 'm');
    EXPECT_EQ(Value(backup), 'n');
    EXPECT_EQ(Sessions(), 0);
    if (why != Why::Unseeded)  // that one had nothing of it
      EXPECT_EQ(Value(Beside("pplus-refused-0")), 'a');
  }
}

namespace
{
// Many short lives of one player. Every record the game saves has its own number, always a higher
// one, so the disk itself says which state is where. Each program step is followed by the rules:
//   1. The newest state the player still counts on is whole in some folder.
//   2. Once nothing fails, two starts later it is in the game, or the player was told.
//   3. What was saved with a match's rules or our unlocks is never in the player's save.
//   4. Once nothing fails, no run is refused.
//   5. A save the player deletes with the game closed stays deleted.
//   6. Every start that isn't refused has the newest state that is owed (m_owed). To be told is not
//      enough: less than that is right only in a case of Accept's, and the test prints how often
//      each of them came up.
// "Told" moves the player's expectation of rules 1 and 2 to what is in the game now.
//
// Accepted, and left out here by name:
//   - A first save counts once the menu has kept it. Before that a crash says nothing.
//   - A start that ends after it put a state aside and before it wrote the notice (EndedUntold).
//   - The save is removed while the game is open, and the game then crashes (RemovedAndCrashed): it
//     looks like a save the player deleted, so it doesn't come back. But it is told.
//   - The album isn't looked at: nothing of the player's is in it.
//   - What Accept names, below. PREVIOUS_HELD takes three things: pplus-prev can't be read when a
//     run begins, that run crashes or can't save at its close because the title folder is locked,
//     and the save on disk is damaged before the next start. Then nobody can say any more that the
//     run's save is the newest. NO_ALBUM takes four, all in one run: a match, which leaves the
//     album unsure, the save on disk is removed or damaged, the title folder is locked at the
//     close, and there is no checked copy from before. The only good album is gone, so the close
//     can't make one either, and the next start puts what the run saved aside.
//     UNCLAIMED takes four in one run, in this order: its start was refused because a newer save
//     waited, so it has no claim, a second copy put that one in and saved, the save on disk is
//     removed, and the run crashes. No folder says any more that there was a save, so nobody is
//     told.
// Not covered, for want of a hook in the present code: a full disk (only Publish takes a writer), a
// claim that another program holds, the program ending inside a close, and whether a file is on the
// disk or only with the system. Single tests above have the first three.
class OrcaRandomLives : public OrcaFullRun
{
protected:
  static constexpr size_t SMALL = 1024 * 1024;
  static constexpr u64 HELD = 513 * 1024 * 1024;  // larger than anything Read takes

  void SetUp() override
  {
    OrcaFullRun::SetUp();
    album.assign(SMALL, 'C');
    album.replace(0, 12, std::string("VFF \xFE\xFF\x01\x00\x00\x10\x00\x00", 12));
    s_root = root;
    s_parent = live.substr(0, live.rfind('/'));
  }

  u32 Pick(u32 count) { return static_cast<u32>(m_random() % count); }
  bool OneIn(u32 count) { return Pick(count) == 0; }
  void Step(const std::string& what) { m_steps += what + "; "; }
  void Broken(const std::string& rule)
  {
    m_broken = true;
    ADD_FAILURE() << "seed " << m_seed << ", rule " << rule << "\nsteps: " << m_steps;
  }

  std::vector<u8> Numbered(u32 number, u8 unlocks = 0) const
  {
    auto bytes = RealRecord(unlocks, 't');
    for (int i = 0; i < 4; ++i)
      bytes[16420 + i] = static_cast<u8>(number >> (24 - 8 * i));
    return bytes;
  }
  // The number of a whole save in this folder, or 0.
  static u32 NumberIn(const std::string& dir)
  {
    std::string first, second;
    if (!File::ReadFileToString(dir + "/autosv0.bin", first) ||
        !File::ReadFileToString(dir + "/autosv1.bin", second) || first != second ||
        first.size() != RECORD_SIZE || File::GetSize(dir + "/collect.vff") != SMALL ||
        File::GetSize(dir + "/banner.bin") == 0)
      return 0;
    u32 number = 0;
    for (int i = 0; i < 4; ++i)
      number = number << 8 | static_cast<u8>(first[16420 + i]);
    return number;
  }
  // `except`: a folder that doesn't count.
  u32 NewestWhole(const std::string& except = {}) const
  {
    u32 newest = 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(StringToPath(root)))
    {
      if (entry.path().filename() != "autosv0.bin")
        continue;
      const auto dir = entry.path().parent_path();
      std::error_code ec;
      if (!except.empty() && std::filesystem::equivalent(dir, StringToPath(except), ec))
        continue;
      const u32 number = NumberIn(PathToString(dir));
      if (m_clean.contains(number))
        newest = std::max(newest, number);
    }
    return newest;
  }
  // After anything the program did.
  void Check(const char* when)
  {
    if (m_broken)
      return;
    const u32 now = NumberIn(live);
    if (now && !m_clean.contains(now))
      Broken("3, " + std::to_string(now) + " is in the player's save after " + when);
    else if (NewestWhole() < m_counts_on)
      Broken("1, " + std::to_string(m_counts_on) + " is nowhere after " + when);
  }
  // After anything the test or the game did to the files itself.
  void Harmed() { m_counts_on = std::min(m_counts_on, NewestWhole()); }

  static constexpr const char* DAMAGED = "the test damaged or removed the only good one";
  static constexpr const char* OVERWRITTEN = "an unclean save went over one that wasn't checked";
  static constexpr const char* UNCHECKED = "a crash before the newest one was checked";
  static constexpr const char* REMOVED = "removed while the game was open, and then a crash";
  static constexpr const char* SECOND = "a second copy of the game saved in between";
  static constexpr const char* PREVIOUS_HELD =
      "a run began with the previous save unreadable, couldn't end well, and the live one was "
      "damaged";
  static constexpr const char* UNCLAIMED =
      "a refused run without a claim, a second copy saved, then the save was removed, and a crash";
  static constexpr const char* NO_ALBUM =
      "a match, the live save harmed, and the title folder locked at that run's close";
  // From now on only `number` is owed. Counted if that is less than before.
  void Accept(const char* name, u32 number)
  {
    if (number >= m_owed)
      return;
    ++m_accepted[name];
    Step(std::string("accepted: ") + name);
    m_owed = number;
  }
  static Path OpenFolder()
  {
    return StringToPath(Common::RootUserPath(Common::FromWhichRoot::Session)).parent_path();
  }
  // The newest state that a close or a start can still give back: on disk, in a checked copy, or in
  // the data of a run that is open or never changed what it began with. Not what was put aside.
  u32 Reachable() const
  {
    std::vector<std::string> places{live, backup};
    const Path open = game ? OpenFolder().filename() : Path{};
    for (const auto& folder : LeftFolders())
    {
      const auto path = PathToString(folder), data = path + "/Wii" + DATA;
      if (!m_passed.contains(PathToString(folder.filename())))
      {
        places.push_back(path + "/Checked/a");
        places.push_back(path + "/Checked/b");
      }
      const auto began = m_began.find(PathToString(folder.filename()));
      if ((folder.filename() == open && !m_refused) ||
          (began != m_began.end() && began->second == NumberIn(data)))
        places.push_back(data);
    }
    u32 newest = 0;
    for (const auto& place : places)
    {
      if (const u32 number = NumberIn(place); m_clean.contains(number))
        newest = std::max(newest, number);
    }
    return newest;
  }
  void Told(const std::string& line)
  {
    if (line.empty() || line.ends_with("this session won't be saved."))
      return;
    Step("told");
    m_counts_on = NumberIn(live);
  }

  void Damage(const std::string& dir)
  {
    if (!File::Exists(dir))
      return;
    ASSERT_TRUE(File::WriteStringToFile(dir + "/collect.vff", "partial"));
    Age(dir);
    m_live_harmed |= dir == live;
    m_harmed_open |= dir == live && game;
    Harmed();
    Accept(DAMAGED, Reachable());
  }
  // Nobody can lock the title folder then.
  void Block(bool on)
  {
    const auto lock = Beside("pplus.lock");
    if (on && File::Exists(s_parent) && !File::IsDirectory(lock))
    {
      if (File::Exists(lock))
        ASSERT_TRUE(File::Delete(lock));
      ASSERT_TRUE(File::CreateDir(lock));
    }
    else if (!on && File::IsDirectory(lock))
    {
      ASSERT_TRUE(File::DeleteDir(lock));
    }
  }
  std::vector<Path> LeftFolders() const
  {
    std::vector<Path> folders;
    for (const auto& entry : std::filesystem::directory_iterator(StringToPath(root)))
    {
      if (PathToString(entry.path().filename()).starts_with("WiiSession-"))
        folders.push_back(entry.path());
    }
    std::ranges::sort(folders);
    return folders;
  }
  // One of the saves that a start looks at can't be read.
  void Hold()
  {
    std::vector<std::string> albums{backup};
    for (const auto& folder : LeftFolders())
    {
      for (const auto& at : {std::string("/Wii") + DATA, std::string("/Checked/a"),
                             std::string("/Checked/b")})
        albums.push_back(PathToString(folder) + at);
    }
    std::erase_if(albums, [](const std::string& dir) {
      return !File::Exists(dir + "/collect.vff") || File::GetSize(dir + "/collect.vff") != SMALL;
    });
    if (!albums.empty())
    {
      Step("one file held");
      m_held = true;
      const auto& dir = albums[Pick(static_cast<u32>(albums.size()))];
      m_previous_held = dir == backup;
      std::filesystem::resize_file(StringToPath(dir + "/collect.vff"), HELD);
    }
  }
  void LetGo()
  {
    std::vector<Path> held;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(StringToPath(root)))
    {
      if (entry.path().filename() == "collect.vff" && entry.file_size() == HELD)
        held.push_back(entry.path());
    }
    for (const auto& path : held)
      std::filesystem::resize_file(path, SMALL);
  }

  // What is on the disk at one moment, but for the files that are locked.
  static void CopyTree(const Path& from, const Path& to)
  {
    std::filesystem::create_directories(to);
    for (const auto& entry : std::filesystem::recursive_directory_iterator(from))
    {
      const auto name = PathToString(entry.path().filename());
      const auto target = to / entry.path().lexically_relative(from);
      if (entry.is_directory())
        std::filesystem::create_directories(target);
      else if (name != "pplus.lock" && name != Store::CLAIM)
        std::filesystem::copy_file(entry.path(), target);
    }
  }
  enum class Failing { Always, Once, Ends };
  static bool Move(const Path& from, const Path& to, bool exists)
  {
    if (s_good_moves > 0)
    {
      --s_good_moves;
      return Orca::Netplay::SoloSave::Install(from, to, exists);
    }
    if (s_failing == Failing::Once)
    {
      s_good_moves = 1000;
      return false;
    }
    if (s_failing == Failing::Ends && !s_ended)
    {
      s_ended = true;
      const auto cut = StringToPath(s_root + "/cut");
      CopyTree(StringToPath(s_parent), cut / "title");
      for (const auto& entry : std::filesystem::directory_iterator(StringToPath(s_root)))
      {
        if (PathToString(entry.path().filename()).starts_with("WiiSession-"))
          CopyTree(entry.path(), cut / entry.path().filename());
      }
    }
    return false;
  }
  // As OrcaSessionSave::Seed does it, in a start that never reaches the game.
  void StartThatFails()
  {
    s_good_moves = static_cast<int>(Pick(4));
    s_failing = static_cast<Failing>(Pick(3));
    s_ended = false;
    Step("start with moves failing (" + std::to_string(static_cast<int>(s_failing)) + " after " +
         std::to_string(s_good_moves) + ")");
    std::map<Path, std::string> claims;
    for (const auto& folder : LeftFolders())
    {
      std::string text;
      if (File::ReadFileToString(PathToString(folder / Store::CLAIM), text))
        claims[folder.filename()] = text;
    }
    const auto repaired = Store::Repair(live, Move);
    if (repaired != Store::Repaired::Nothing && !s_ended)
    {
      Store::SetNotice(live, repaired == Store::Repaired::Previous ? Store::Notice::Previous :
                                                                     Store::Notice::New);
    }
    if (!s_ended && Store::Recover(root, live, Move) && !s_ended)
      Store::SetNotice(live, Store::Notice::Lost);
    if (!s_ended)
      Store::Sweep(live);
    else
      EndAtThatMove(claims);
    Check("a start with failing moves");
  }
  void EndAtThatMove(const std::map<Path, std::string>& claims)
  {
    Step("which ended there");
    const auto cut = StringToPath(root + "/cut");
    for (const auto& folder : LeftFolders())
      std::filesystem::remove_all(folder);
    std::filesystem::remove_all(StringToPath(s_parent));
    std::filesystem::rename(cut / "title", StringToPath(s_parent));
    std::vector<Path> folders;
    for (const auto& entry : std::filesystem::directory_iterator(cut))
      folders.push_back(entry.path());
    for (const auto& folder : folders)
    {
      const auto name = folder.filename();
      std::filesystem::rename(folder, StringToPath(root) / name);
      if (const auto it = claims.find(name); it != claims.end())
      {
        const auto claim = PathToString(StringToPath(root) / name / Store::CLAIM);
        ASSERT_TRUE(File::WriteStringToFile(claim, it->second));
      }
    }
    std::filesystem::remove_all(cut);
    if (File::Exists(live))
      Age(live);  // copied just now, which looks like another copy of the game writing it
    EndedUntold();
  }
  void EndedUntold()
  {
    if (Store::DueNotice(live) != Store::Notice::None)
      return;
    u32 found = std::max(NumberIn(live), NumberIn(backup));
    for (const auto& folder : LeftFolders())
    {
      for (const auto& at : {std::string("/Wii") + DATA, std::string("/Checked/a"),
                             std::string("/Checked/b")})
        found = std::max(found, NumberIn(PathToString(folder) + at));
    }
    m_counts_on = std::min(m_counts_on, found);
  }

  // Another copy of the game, from its start to its close, with one new state.
  void SecondCopy()
  {
    Step("a second copy");
    m_disturbed = m_second = true;
    const auto repaired = Store::Repair(live);
    if (repaired != Store::Repaired::Nothing)
    {
      Store::SetNotice(live, repaired == Store::Repaired::Previous ? Store::Notice::Previous :
                                                                     Store::Notice::New);
    }
    if (Store::Recover(root, live))
      Store::SetNotice(live, Store::Notice::Lost);
    Store::Sweep(live);
    Check("the start of a second copy");
    const std::string folder = root + "/WiiSession-second", data = folder + "/Wii" + DATA;
    if (!NumberIn(live) || File::Exists(folder))
      return;
    CopyTree(StringToPath(live), StringToPath(data));
    ASSERT_TRUE(File::WriteStringToFile(data + "/banner.bin", Banner(true)));
    Store store(live, data);
    ASSERT_EQ(store.CheckSeed(true), nullptr);
    File::IOFile claim;
    ASSERT_TRUE(store.Claim(claim, folder));
    if (Store::DueNotice(live) != Store::Notice::None)
    {
      Told("on its menu");
      Store::SetNotice(live, Store::Notice::None);
    }
    const u32 number = ++m_last;
    m_clean.insert(number);
    const auto bytes = Numbered(number);
    const std::string text(bytes.begin(), bytes.end());
    ASSERT_TRUE(File::WriteStringToFile(data + "/banner.bin", Banner()));
    ASSERT_TRUE(File::WriteStringToFile(data + "/autosv0.bin", text));
    ASSERT_TRUE(File::WriteStringToFile(data + "/autosv1.bin", text));
    m_counts_on = number;
    Accept(SECOND, NumberIn(live));  // what only the first copy has can't go in after this
    m_owed = number;
    if (const char* reason = store.Publish(true, {}))
      Broken("4, a second copy can't save " + std::to_string(number) + ": " + reason);
    Store::EndSession(folder, claim, live);
    m_second_saved = true;
    Check("the close of a second copy");
  }

  bool HasSave() const { return game->GetMetadata(0, 0, DATA + "/autosv0.bin").has_value(); }
  // On the menu, long enough for a checked copy.
  void WaitOnTheMenu()
  {
    Frames(300);
    OnTheMenu();
    Check("a while on the menu");
    const auto data = Common::RootUserPath(Common::FromWhichRoot::Session) + DATA;
    if (!m_refused && !m_disturbed && !m_broken && NewestWhole(data) < m_counts_on)
      Broken("1, " + std::to_string(m_counts_on) + " is only in the open run");
  }
  void SaveClean()
  {
    const u32 number = ++m_last;
    Step("save " + std::to_string(number));
    if (!m_refused)
      m_clean.insert(number);
    LeaveCharacterSelectAtOnce(Numbered(number));
    if (m_refused)
      Harmed();
    else
      m_counts_on = m_owed = number;
  }
  void SaveInAMatch()
  {
    WaitOnTheMenu();
    const u32 number = ++m_last;
    Step("unclean " + std::to_string(number) + " with a match's rules");
    m_match = true;
    Writes_().Setup(true);
    Writes_().Countdown();
    s_test_ticks += 1000;
    MatchEndWrites();
    Writes_().End();
    SaveRecord(Numbered(number));
    if (OneIn(2))
      Writes_().Restored();
    Harmed();
    Accept(OVERWRITTEN, Reachable());
  }
  void SaveWithOurUnlocks()
  {
    WaitOnTheMenu();
    const u32 number = ++m_last;
    Step("unclean " + std::to_string(number) + " with our unlocks");
    LeaveCharacterSelectAtOnce(Numbered(number, 0xff));
    Harmed();
    Accept(OVERWRITTEN, Reachable());
  }
  // What was in the way of this start is gone right after it. `unhindered`: nothing was.
  void Begin(bool unhindered)
  {
    m_second_saved = false;
    Start();
    Block(false);
    LetGo();
    m_disturbed = m_held = false;
    const bool previous_held = std::exchange(m_previous_held, false);
    m_refused = std::string(Writes_().Blocked(s_test_ticks, TEST_FREQUENCY)) != "no title change";
    if (m_refused)
      Step("refused");
    Check("a start");
    if (m_refused)
    {
      if (unhindered && !m_broken)
        Broken("4, a start is refused with nothing in its way");
      return;
    }
    const u32 has = NumberIn(live);
    if (has < m_owed && !m_broken)
    {
      if (m_second)
        Accept(SECOND, has);
      else if (m_previous_held_before && m_left_behind && m_live_harmed)
        Accept(PREVIOUS_HELD, has);
      else
        Broken("6, the game has " + std::to_string(has) + " and not " + std::to_string(m_owed));
    }
    m_owed = has;
    // What this start had to give was asked just now. A copy that is still beside it didn't fit,
    // and no later start owes it any more. It still has to be on the disk, and be told.
    for (const auto& folder : LeftFolders())
    {
      const auto checked = PathToString(folder) + "/Checked/";
      const u32 number = std::max(NumberIn(checked + "a"), NumberIn(checked + "b"));
      if (number && number != has)
        m_passed.insert(PathToString(folder.filename()));
    }
    m_began[PathToString(OpenFolder().filename())] = has;
    m_second = false;
    m_previous_held_before = previous_held;
    m_left_behind = m_live_harmed = m_harmed_open = m_match = false;
  }
  // A refused start can still copy a damaged save. The game can't load that one.
  bool Playable() const
  {
    return !m_refused || !HasSave() ||
           NumberIn(Common::RootUserPath(Common::FromWhichRoot::Session) + DATA) != 0;
  }
  // `quiet`: a new player doesn't answer the game's question.
  void ReachTheMenu(bool quiet)
  {
    u32 first = 0;
    if (!Playable())
    {
      Step("a damaged save that the game can't load");
      Writes_().Menu();
    }
    else if (HasSave())
    {
      LoadAndReachTheMenu();
    }
    else
    {
      if (!quiet)
      {
        first = ++m_last;
        Step("first save " + std::to_string(first));
        if (!m_refused)
          m_clean.insert(first);
        GameSaves(Numbered(first));
      }
      Writes_().Menu();
    }
    Frames(300);
    Told(save->TakeNotice());
    if (first && !m_refused && m_counts_on)
      Broken("2, a new player instead of " + std::to_string(m_counts_on) + ", without a word");
    OnTheMenu();
    if (first && !m_refused && !m_broken)
    {
      if (NumberIn(live) != first)
        Broken("2, the first save " + std::to_string(first) + " isn't kept");
      m_counts_on = m_owed = first;
      m_began[PathToString(OpenFolder().filename())] = first;
    }
    Check("the menu");
  }
  void RunCrashes()
  {
    m_left_behind |= !m_refused;
    EngineDies();
  }
  void Life()
  {
    bool deleted = false;
    switch (Pick(9))
    {
    case 0:
      Step("live save damaged");
      Damage(live);
      break;
    case 1:
      Step("deleted by the player");
      if (!File::Exists(live))
        break;  // nothing there to delete
      deleted = Store::DueNotice(live) == Store::Notice::None;
      File::DeleteDirRecursively(live);
      m_counts_on = m_owed = 0;
      break;
    case 2:
      Step("previous save damaged");
      Damage(backup);
      break;
    case 3:
      StartThatFails();
      break;
    default:
      break;
    }
    if (m_broken || HasFatalFailure())
      return;
    // What an interrupted move left says that the save is not gone for good.
    for (const auto& name : Names())
      deleted &= !(name.starts_with("pplus-") && name.size() == 14);
    const bool blocked = OneIn(6);
    if (OneIn(6))
      Hold();
    if (blocked)
    {
      Step("title folder locked");
      Block(true);
    }
    Step("start");
    Begin(!blocked && !m_held);
    if (deleted && Writes_().Seeded())
      Broken("5, a save the player deleted is back");
    if (m_broken || HasFatalFailure())
      return;
    if (OneIn(10))
    {
      Step("crash at once");
      RunCrashes();
      Accept(UNCHECKED, Reachable());
      Check("a crash");
      return;
    }
    if (!HasSave() && OneIn(5))
    {
      Step("crash in the first save");
      GameSaves(Numbered(++m_last));
      RunCrashes();
      Accept(UNCHECKED, Reachable());
      Check("a crash");
      return;
    }
    ReachTheMenu(false);
    for (u32 left = Playable() ? Pick(5) : 0; left && !m_broken && !HasFatalFailure(); --left)
    {
      switch (Pick(9))
      {
      case 0:
        SaveInAMatch();
        break;
      case 1:
        SaveWithOurUnlocks();
        break;
      case 2:
        Step("live save damaged");
        m_disturbed = true;
        Damage(live);
        break;
      case 3:
        Step("live save removed by something");
        m_disturbed = true;
        File::DeleteDirRecursively(live);
        m_live_harmed = m_harmed_open = true;
        Harmed();
        Accept(DAMAGED, Reachable());
        break;
      case 4:
        if (OneIn(3))
          SecondCopy();
        break;
      default:
        // Only a menu writes a clean one, after the player's rules are back.
        Writes_().Restored();
        Frames(300);
        SaveClean();
        if (!OneIn(4))
          WaitOnTheMenu();
        break;
      }
    }
    if (m_broken || HasFatalFailure())
      return;
    switch (Pick(6))
    {
    case 0:
    case 1:
      Step("crash");
      RunCrashes();
      if (m_refused && m_second_saved && !File::Exists(live) &&
          Store::DueNotice(live) == Store::Notice::None &&
          std::ranges::none_of(LeftFolders(), [](const Path& folder) {
            return File::Exists(PathToString(folder / Store::CLAIM));
          }))
      {
        Accept(UNCLAIMED, 0);
        m_counts_on = 0;
      }
      // RemovedAndCrashed. Also while an older notice of lost changes waits: that one says nothing
      // about this save.
      if (const auto due = Store::DueNotice(live);
          !File::Exists(live) && (due == Store::Notice::None || due == Store::Notice::Lost))
        Accept(REMOVED, 0);
      Accept(UNCHECKED, Reachable());
      break;
    case 2:
    {
      Step("close with the title folder locked");
      Block(true);
      const Path folder = OpenFolder();
      Close();
      Block(false);
      // With a newer save, or one that couldn't be put back, for the next start.
      m_left_behind |= !m_refused && std::filesystem::exists(folder);
      if (!m_refused && m_match && m_harmed_open && std::filesystem::exists(folder) &&
          !std::filesystem::exists(folder / "Checked" / "pplus.checked"))
        Accept(NO_ALBUM, Reachable());
      break;
    }
    default:
      Step("close");
      Close();
      break;
    }
    Check("the end of the run");
  }
  std::vector<std::string> Names() const
  {
    std::vector<std::string> names;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(StringToPath(s_parent), ec), end; !ec && it != end;
         it.increment(ec))
      names.push_back(PathToString(it->path().filename()));
    return names;
  }
  // Nothing fails any more.
  void Calm()
  {
    for (int i = 0; i < 2 && !m_broken && !HasFatalFailure(); ++i)
    {
      Step("calm start");
      Begin(true);
      if (m_broken || HasFatalFailure())
        return;
      ReachTheMenu(true);
      Close();
      Check("a calm run");
    }
    if (m_broken || HasFatalFailure())
      return;
    if (NumberIn(live) != m_counts_on)
    {
      Broken("2, the game has " + std::to_string(NumberIn(live)) + " and not " +
             std::to_string(m_counts_on) + ", and nobody said so");
      return;
    }
    Step("last run");
    Begin(true);
    if (HasSave())
    {
      ReachTheMenu(true);
      SaveClean();
    }
    else
    {
      ReachTheMenu(false);
    }
    const bool kept = Close();
    Check("the last run");
    if (!m_broken && (!kept || NumberIn(live) != m_last))
      Broken("4, a calm run isn't kept");
  }
  // True: every rule held.
  bool Play(u32 seed)
  {
    if (Core::WiiRootIsInitialized())
      Leave();
    File::DeleteDirRecursively(root + "/Wii");
    for (const auto& folder : LeftFolders())
      std::filesystem::remove_all(folder);
    m_random.seed(seed);
    m_seed = seed;
    m_steps.clear();
    m_clean.clear();
    m_began.clear();
    m_last = m_counts_on = m_owed = 0;
    m_broken = m_second = m_held = m_previous_held = m_previous_held_before = false;
    m_left_behind = m_live_harmed = m_harmed_open = m_match = false;
    m_passed.clear();
    for (int life = 0; life < 5 && !m_broken && !HasFatalFailure(); ++life)
      Life();
    if (!m_broken && !HasFatalFailure())
      Calm();
    if (HasFatalFailure() && !m_broken)
      Broken("none: the test itself failed");
    return !m_broken;
  }
  void PrintAccepted() const
  {
    for (const char* name : {DAMAGED, OVERWRITTEN, UNCHECKED, REMOVED, SECOND, PREVIOUS_HELD,
                             NO_ALBUM, UNCLAIMED})
    {
      const auto it = m_accepted.find(name);
      std::printf("accepted %d times: %s\n", it == m_accepted.end() ? 0 : it->second, name);
    }
  }

private:
  std::mt19937 m_random;
  u32 m_seed = 0, m_last = 0, m_counts_on = 0;
  u32 m_owed = 0;                         // what the next start must have
  std::map<std::string, u32> m_began;     // by the name of a run's folder: what it began with
  std::map<std::string, int> m_accepted;  // over all seeds
  std::string m_steps;
  std::set<u32> m_clean;  // the numbers that may be in the player's save
  bool m_broken = false, m_refused = false, m_disturbed = false;
  bool m_second = false;  // since the last start that wasn't refused
  bool m_second_saved = false;  // since the last start, refused or not
  bool m_held = false, m_previous_held = false;  // at the start that comes next
  bool m_previous_held_before = false;           // at the last start that wasn't refused
  bool m_left_behind = false;                    // that very run's folder, by a crash or its close
  bool m_live_harmed = false;                    // since that start, by the test
  bool m_harmed_open = false, m_match = false;   // in that very run
  std::set<std::string> m_passed;  // the folders whose checked copy no start owes any more
  static inline std::string s_root, s_parent;
  static inline Failing s_failing = Failing::Always;
  static inline int s_good_moves = 0;
  static inline bool s_ended = false;
};
}  // namespace

// ORCA_SAVE_SEEDS=5000 plays that many, for as long as it takes. ORCA_SAVE_SEED=17 plays only one.
TEST_F(OrcaRandomLives, TheNewestCleanSaveIsNeverLostWithoutAWord)
{
  const auto number = [](const char* name) {
    const char* const text = std::getenv(name);
    return text ? static_cast<u32>(std::strtoul(text, nullptr, 10)) : 0u;
  };
  const u32 only = number("ORCA_SAVE_SEED"), many = number("ORCA_SAVE_SEEDS");
  if (only)
  {
    EXPECT_TRUE(Play(only));
    PrintAccepted();
    return;
  }
  const auto start = std::chrono::steady_clock::now();
  u32 played = 0;
  int broken = 0;
  for (u32 seed = 1; seed <= (many ? many : 30) && broken < 3; ++seed)
  {
    // A slow disk plays fewer of the same ones.
    if (!many && std::chrono::steady_clock::now() - start > std::chrono::seconds(45))
      break;
    broken += !Play(seed);
    ++played;
    if (HasFatalFailure())
      break;
  }
  RecordProperty("seeds", static_cast<int>(played));
  std::printf("%u seeds played\n", played);
  PrintAccepted();
  EXPECT_GE(played, 5u);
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
