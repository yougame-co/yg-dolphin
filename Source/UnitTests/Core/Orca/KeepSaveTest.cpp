// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "Common/CommonTypes.h"
#include "Common/FileUtil.h"
#include "Common/NandPaths.h"
#include "Core/IOS/FS/FileSystem.h"
#include "Core/IOS/FS/HostBackend/FS.h"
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
