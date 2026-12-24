// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <chrono>
#include <cstddef>
#include <span>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <Windows.h>
#else
#include <csignal>
#include <sys/resource.h>
#endif

#include <gtest/gtest.h>

#include "Common/Config/Config.h"
#include "Common/Config/Layer.h"
#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/StringUtil.h"
#include "Core/Config/GraphicsSettings.h"
#include "Core/Config/MainSettings.h"
#include "Core/Config/SessionSettings.h"
#include "Core/HW/EXI/EXI.h"
#include "Core/HW/EXI/EXI_Device.h"
#include "Core/HW/GCMemcard/GCIFile.h"
#include "Core/HW/GCMemcard/GCMemcardDirectory.h"
#include "Core/NetPlayProto.h"
#include "Core/Orca/Netplay.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/SoloSave.h"
#include "Core/SyncIdentifier.h"
#include "DiscIO/Enums.h"

using Orca::Netplay::HoldForRejoin;
using namespace std::string_view_literals;

TEST(OrcaNetplay, HoldConnectEvenWhenReturningToTheSameSeat)
{
  // ENet header in network order: sent-time flag, unassigned peer 0xfff, time, CONNECT.
  constexpr auto connect = "\x8f\xff\x00\x01\x82"sv;
  EXPECT_TRUE(HoldForRejoin(false, connect));
  EXPECT_TRUE(HoldForRejoin(true, connect));
}

TEST(OrcaNetplay, EstablishedPlayersCanStillSendInput)
{
  // Same flags, but a session and an assigned peer ID. Only a brand new seat should wait.
  constexpr auto input = "\xbf\xfe\x00\x01\x86"sv;
  EXPECT_FALSE(HoldForRejoin(true, input));
  EXPECT_TRUE(HoldForRejoin(false, input));
  EXPECT_FALSE(HoldForRejoin(true, "\x00\x00"sv));
  EXPECT_FALSE(HoldForRejoin(true, "\xff"sv));
  EXPECT_FALSE(HoldForRejoin(true, {}));
}

TEST(OrcaNetplay, CrossPlaySettingsPreserveHostFloatChoices)
{
  for (const bool enabled : {false, true})
  {
    Config::Layer layer(Config::LayerType::Netplay);
    layer.Set(Config::MAIN_ACCURATE_NANS, false);
    layer.Set(Config::MAIN_ACCURATE_FMADDS, enabled);
    layer.Set(Config::SESSION_USE_FMA, !enabled);
    layer.Set(Config::GFX_HACK_EFB_ACCESS_ENABLE, true);
    layer.Set(Config::GFX_HACK_SKIP_EFB_COPY_TO_RAM, false);
    layer.Set(Config::GFX_HACK_SKIP_XFB_COPY_TO_RAM, false);
    layer.Set(Config::MAIN_DEBUG_JIT_PAIRED_OFF, true);
    Orca::ApplyCrossPlaySettings(&layer, enabled);

    EXPECT_TRUE(layer.Get(Config::MAIN_ACCURATE_NANS));
    EXPECT_EQ(layer.Get(Config::MAIN_ACCURATE_FMADDS), enabled);
    EXPECT_EQ(layer.Get(Config::SESSION_USE_FMA), !enabled);
    EXPECT_FALSE(layer.Get(Config::MAIN_DEBUG_JIT_PAIRED_OFF));
    EXPECT_FALSE(layer.Get(Config::GFX_HACK_EFB_ACCESS_ENABLE));
    EXPECT_TRUE(layer.Get(Config::GFX_HACK_SKIP_EFB_COPY_TO_RAM));
    EXPECT_TRUE(layer.Get(Config::GFX_HACK_SKIP_XFB_COPY_TO_RAM));
    EXPECT_EQ(layer.Get(Config::MAIN_GPU_DETERMINISM_MODE), enabled ? "fake-completion" : "auto");
  }
}

TEST(OrcaNetplay, MacAndWindowsShareTheSourceAndDiscKey)
{
  // Release 1021 displays "cd9c9508cc macOS" or "cd9c9508cc Windows". Both platforms must
  // produce this exact key for a synthetic SMNE01 revision 2 with an all-zero sync digest.
  constexpr auto source = "7a085aaa19d9b77fb03acb13828bc5c37c9734df"sv;
  NetPlay::SyncIdentifier disc;
  disc.game_id = "SMNE01";
  disc.revision = 2;
  const auto key = Orca::Netplay::CompatibilityKey(source, disc);
  EXPECT_EQ(key, "np2:e51ac3225459fb77");
  EXPECT_NE(key, "np1:9ca9d429495516ba");  // macOS
  EXPECT_NE(key, "np1:de636f62fb727d5f");  // Windows
  EXPECT_NE(key, "np1:e51ac3225459fb77");
  EXPECT_NE(key, Orca::Netplay::CompatibilityKey("7a085aaa19d9b77fb03acb13828bc5c37c9734de", disc));
  EXPECT_TRUE(Orca::Netplay::CompatibilityKey("2609.0 (no further info)", disc).empty());
  EXPECT_TRUE(Orca::Netplay::CompatibilityKey("cd9c9508cc macOS", disc).empty());
  EXPECT_TRUE(Orca::Netplay::CompatibilityKey("cd9c9508cc Windows", disc).empty());

  auto changed = disc;
  changed.revision++;
  EXPECT_NE(key, Orca::Netplay::CompatibilityKey(source, changed));
  changed = disc;
  changed.disc_number++;
  EXPECT_NE(key, Orca::Netplay::CompatibilityKey(source, changed));
  changed = disc;
  changed.sync_hash.back() = 1;
  EXPECT_NE(key, Orca::Netplay::CompatibilityKey(source, changed));
}

class OrcaCardBackup : public testing::Test
{
protected:
  void SetUp() override
  {
    root = File::CreateTempDir();
    ASSERT_FALSE(root.empty());
    File::SetUserPath(D_USER_IDX, root);
    Config::Init();
    settings.exi_device[ExpansionInterface::Slot::A] = ExpansionInterface::EXIDeviceType::MemoryCardFolder;
    folder = Config::GetGCIFolderPath(ExpansionInterface::Slot::A, region);
    ASSERT_TRUE(File::CreateFullPath(folder + "/"));
    live = folder + "/game.gci";
    history = folder + ".orca-history/";
  }

  void TearDown() override
  {
    Config::Shutdown();
    File::DeleteDirRecursively(root);
  }

  void Session(const std::string& data)
  {
    ASSERT_TRUE(File::WriteStringToFile(live, data));
    Orca::Netplay::CardBackup backup;
    backup.BeforeStart(true, gc, region, settings);
  }

  std::string Read(const std::string& path)
  {
    std::string result;
    EXPECT_TRUE(File::ReadFileToString(path, result));
    return result;
  }

  static constexpr auto region = DiscIO::Region::NTSC_U;
  static constexpr auto gc = DiscIO::Platform::GameCubeDisc;
  NetPlay::NetSettings settings{};
  std::string root, folder, live, history;
};

TEST_F(OrcaCardBackup, UnchangedCardAndRestartDoNotRotate)
{
  Session("one");
  Session("one");
  Orca::Netplay::CardBackup same;
  same.BeforeStart(true, gc, region, settings);
  ASSERT_TRUE(File::WriteStringToFile(live, "two"));
  same.BeforeStart(true, gc, region, settings);
  EXPECT_EQ(Read(history + "save-1/game.gci"), "one");
  EXPECT_FALSE(File::Exists(history + "save-2"));
}

TEST_F(OrcaCardBackup, SameLengthChangeAndFourSessionsKeepThree)
{
  Session("one");
  Session("two");
  Session("six");
  Session("ten");
  EXPECT_FALSE(File::Exists(history + "save-1"));
  EXPECT_EQ(Read(history + "save-2/game.gci"), "two");
  EXPECT_EQ(Read(history + "save-3/game.gci"), "six");
  EXPECT_EQ(Read(history + "save-4/game.gci"), "ten");
}

TEST_F(OrcaCardBackup, UnreadableCardAndForeignDirectoriesAreLeftAlone)
{
  Session("one");
  Session("two");
  Session("six");
  ASSERT_TRUE(File::CreateDir(folder + "/bad.gci"));
  Session("ten");
  EXPECT_FALSE(File::Exists(history + "save-4"));
  EXPECT_EQ(Read(history + "save-1/game.gci"), "one");
  ASSERT_TRUE(File::DeleteDir(folder + "/bad.gci"));
  ASSERT_TRUE(File::CreateDir(history + "save-0"));
  ASSERT_TRUE(File::WriteStringToFile(history + "save-0/other.gci", "foreign"));
  Session("ten");
  EXPECT_EQ(Read(history + "save-0/other.gci"), "foreign");
  EXPECT_EQ(Read(history + "save-4/game.gci"), "ten");
  EXPECT_FALSE(File::Exists(history + "save-1"));
  EXPECT_EQ(Read(live), "ten");
}

TEST_F(OrcaCardBackup, GuestAndWiiDoNothing)
{
  ASSERT_TRUE(File::WriteStringToFile(live, "old"));
  Orca::Netplay::CardBackup backup;
  backup.BeforeStart(false, gc, region, settings);
  backup.BeforeStart(true, DiscIO::Platform::WiiDisc, region, settings);
  EXPECT_FALSE(File::Exists(history));
  EXPECT_EQ(Read(live), "old");
}

TEST_F(OrcaCardBackup, RestoreBothGamesAfterTruncateAndRename)
{
  const auto gci = [](u8 id) {
    Memcard::DEntry header;
    header.m_gamecode = {'G', 'C', id, 'E'};
    header.m_makercode = {'0', '1'};
    header.m_filename = {id};
    header.m_block_count = 1;
    return std::string(reinterpret_cast<const char*>(&header), sizeof(header)) +
           std::string(Memcard::BLOCK_SIZE, static_cast<char>(id));
  };
  ASSERT_TRUE(File::WriteStringToFile(folder + "/other.GCI", gci('B')));
  ASSERT_TRUE(File::WriteStringToFile(folder + "/ignore.txt", "ignore"));
  Session(gci('A'));
  ASSERT_TRUE(File::WriteStringToFile(live, ""));
  ASSERT_TRUE(File::Rename(folder + "/other.GCI", folder + "/other.deleted"));
  ASSERT_TRUE(File::Rename(folder, folder + ".damaged"));
  ASSERT_TRUE(File::CreateDir(folder));
  ASSERT_TRUE(File::CopyRegularFile(history + "save-1/game.gci", live));
  ASSERT_TRUE(File::CopyRegularFile(history + "save-1/other.GCI", folder + "/other.GCI"));
  for (const auto& path : {live, folder + "/other.GCI"})
  {
    const u8 id = path == live ? 'A' : 'B';
    Memcard::GCIFile restored;
    restored.m_filename = path;
    ASSERT_TRUE(restored.LoadHeader());
    ASSERT_TRUE(restored.LoadSaveBlocks());
    EXPECT_EQ(restored.m_gci_header.m_gamecode[2], id);
    EXPECT_EQ(Read(path), gci(id));
  }
  EXPECT_FALSE(File::Exists(history + "save-1/ignore.txt"));
  EXPECT_EQ(Read(folder + ".damaged/other.deleted"), gci('B'));
  Orca::Netplay::CardBackup next;
  next.BeforeStart(true, gc, region, settings);
  EXPECT_FALSE(File::Exists(history + "save-2"));
}

TEST_F(OrcaCardBackup, RawCardHasItsOwnHistory)
{
  // The game-specific layer has already been removed. The session's size still wins.
  Config::SetCurrent(Config::MAIN_MEMORY_CARD_SIZE, 2);
  settings.exi_device[ExpansionInterface::Slot::A] = ExpansionInterface::EXIDeviceType::MemoryCard;
  settings.memcard_size_override = 0;
  live = Config::GetMemcardPath(ExpansionInterface::Slot::A, region, 4);
  const std::string data(512 * 1024, 'A');
  Session(data);
  ASSERT_TRUE(File::WriteStringToFile(live, "changed"));
  const auto name = live.substr(live.find_last_of('/') + 1);
  EXPECT_EQ(Read(live + ".orca-history/save-1/" + name), data);
  EXPECT_FALSE(File::Exists(history));
}

#if GTEST_HAS_DEATH_TEST && !defined(_WIN32)
TEST_F(OrcaCardBackup, DiskFullDoesNotRotateOrTruncate)
{
  Session("one");
  Session("two");
  Session("six");
  ASSERT_TRUE(File::WriteStringToFile(live, std::string(8192, 'x')));
  EXPECT_EXIT(
      {
        struct rlimit limit;
        if (getrlimit(RLIMIT_FSIZE, &limit) != 0)
          std::_Exit(1);
        limit.rlim_cur = 100;
        std::signal(SIGXFSZ, SIG_IGN);
        if (setrlimit(RLIMIT_FSIZE, &limit) != 0)
          std::_Exit(2);
        Orca::Netplay::CardBackup backup;
        backup.BeforeStart(true, gc, region, settings);
        std::_Exit(42);
      },
      testing::ExitedWithCode(42), "");
  EXPECT_EQ(Read(live), std::string(8192, 'x'));
  EXPECT_EQ(Read(history + "save-1/game.gci"), "one");
  EXPECT_EQ(Read(history + "save-2/game.gci"), "two");
  EXPECT_EQ(Read(history + "save-3/game.gci"), "six");
  EXPECT_FALSE(File::Exists(history + "save-4"));
  Session(std::string(8192, 'x'));
  EXPECT_EQ(Read(history + "save-4/game.gci"), std::string(8192, 'x'));
  EXPECT_FALSE(File::Exists(history + "save-1"));
}
#endif

TEST_F(OrcaCardBackup, EmptyNewestAndFinderMetadataCannotStopRotation)
{
  Session("one");
  Session("two");
  Session("six");
  ASSERT_TRUE(File::WriteStringToFile(history + "save-3/game.gci", ""));
  ASSERT_TRUE(File::WriteStringToFile(history + "save-1/.DS_Store", "metadata"));
  Session("ten");
  EXPECT_EQ(Read(history + "save-4/game.gci"), "ten");
  EXPECT_FALSE(File::Exists(history + "save-1"));
  ASSERT_TRUE(File::Delete(history + "save-4/game.gci"));
  ASSERT_TRUE(File::CreateDir(history + "save-4/game.gci"));
  Session("new");
  EXPECT_EQ(Read(history + "save-5/game.gci"), "new");
  EXPECT_FALSE(File::Exists(history + "save-2"));
}

TEST_F(OrcaCardBackup, FinderMetadataDoesNotStopPruning)
{
  Session("one");
  ASSERT_TRUE(File::WriteStringToFile(history + "save-1/.DS_Store", "metadata"));
  Session("two");
  Session("six");
  Session("ten");
  EXPECT_FALSE(File::Exists(history + "save-1"));
  EXPECT_EQ(Read(history + "save-4/game.gci"), "ten");
}

TEST_F(OrcaCardBackup, UnmarkedHighestNumberDoesNotBlockCopiesOrPruning)
{
  Session("one");
  ASSERT_TRUE(File::CreateDir(history + "save-2"));
  ASSERT_TRUE(File::WriteStringToFile(history + "save-2/foreign.gci", "foreign"));
  Session("two");
  Session("six");
  Session("ten");
  EXPECT_EQ(Read(history + "save-2/foreign.gci"), "foreign");
  EXPECT_EQ(Read(history + "save-5/game.gci"), "ten");
  EXPECT_FALSE(File::Exists(history + "save-1"));
}

TEST_F(OrcaCardBackup, ShorterCardPreservesGoodCopyUntilRestored)
{
  Session("original");
  Session("cut");
  Session("two");
  Session("six");
  Session("ten");
  EXPECT_EQ(Read(history + "protected/game.gci"), "original");
  EXPECT_FALSE(File::Exists(history + "save-2"));
  EXPECT_EQ(Read(history + "save-5/game.gci"), "ten");
  Session("original");
  EXPECT_FALSE(File::Exists(history + "protected"));
  EXPECT_EQ(Read(history + "save-6/game.gci"), "original");
}

TEST_F(OrcaCardBackup, MissingGameSurvivesThreeFurtherChanges)
{
  ASSERT_TRUE(File::WriteStringToFile(folder + "/lost.GCI", "restore me"));
  Session("one");
  ASSERT_TRUE(File::Rename(folder + "/lost.GCI", folder + "/lost.deleted"));
  Session("one");
  Session("two");
  Session("six");
  Session("ten");
  EXPECT_EQ(Read(history + "protected/lost.GCI"), "restore me");
  EXPECT_EQ(Read(history + "protected/game.gci"), "one");
  EXPECT_FALSE(File::Exists(history + "save-2"));
  EXPECT_EQ(Read(history + "save-5/game.gci"), "ten");
}

TEST_F(OrcaCardBackup, MissingWholeCardProtectsLastGeneration)
{
  Session("one");
  ASSERT_TRUE(File::Rename(folder, folder + ".moved"));
  Orca::Netplay::CardBackup backup;
  backup.BeforeStart(true, gc, region, settings);
  EXPECT_FALSE(File::Exists(folder));
  EXPECT_EQ(Read(history + "protected/game.gci"), "one");
}

TEST_F(OrcaCardBackup, EmptyEntryAndNewFilenameKeepRotating)
{
  Session("good");
  Session("");
  EXPECT_EQ(Read(history + "protected/game.gci"), "good");
  EXPECT_EQ(Read(history + "save-2/game.gci"), "");
  live = folder + "/new-name.gci";
  Session("reset");
  Session("again");
  Session("other");
  Session("start");
  EXPECT_EQ(Read(history + "protected/game.gci"), "good");
  EXPECT_EQ(Read(history + "save-6/new-name.gci"), "start");
  EXPECT_EQ(Read(history + "save-6/game.gci"), "");
  Session("start");
  EXPECT_FALSE(File::Exists(history + "save-7"));
}

TEST_F(OrcaCardBackup, OddOversizedEntryCannotBlockOtherGames)
{
  const std::string odd(16 * 1024 * 1024 + 1, 'x');
  ASSERT_TRUE(File::WriteStringToFile(folder + "/odd.gci", odd));
  Session("new");
  EXPECT_EQ(Read(history + "save-1/game.gci"), "new");
  EXPECT_TRUE(Read(history + "save-1/odd.gci") == odd);
}

TEST_F(OrcaCardBackup, FirstAndLatestDamageSurviveFurtherStarts)
{
  Session("original");
  Session("cut");
  Session("second");
  Session("two");
  Session("third game");
  Session("foo");
  Session("bar");
  Session("baz");
  Session("ten");
  EXPECT_EQ(Read(history + "protected/game.gci"), "original");
  EXPECT_EQ(Read(history + "protected-5/game.gci"), "third game");
  EXPECT_FALSE(File::Exists(history + "protected-3"));
  EXPECT_FALSE(File::Exists(history + "save-6"));
  EXPECT_EQ(Read(history + "save-9/game.gci"), "ten");
}

TEST_F(OrcaCardBackup, PlainHistoryRenameCannotOverwriteAnExistingTarget)
{
  const auto src = StringToPath(folder + "/source");
  const auto dst = StringToPath(folder + "/target");
  ASSERT_TRUE(std::filesystem::create_directory(src));
  ASSERT_TRUE(std::filesystem::create_directory(dst));
  using Orca::Netplay::SoloSave;
  const auto unavailable = [](const auto&, const auto&, bool) { return false; };
  EXPECT_FALSE(SoloSave::InstallHistory(src, dst, unavailable));
  EXPECT_TRUE(std::filesystem::exists(src));
  ASSERT_TRUE(std::filesystem::remove(dst));
  EXPECT_TRUE(SoloSave::InstallHistory(src, dst, unavailable));
  EXPECT_TRUE(std::filesystem::exists(dst));
  EXPECT_FALSE(std::filesystem::exists(src));
}

TEST_F(OrcaCardBackup, UnmarkedOutlierDoesNotExhaustHistory)
{
  Session("one");
  ASSERT_TRUE(File::CreateDir(history + "save-18446744073709551615"));
  Session("two");
  EXPECT_EQ(Read(history + "save-2/game.gci"), "two");
  EXPECT_TRUE(File::Exists(history + "save-18446744073709551615"));
}

namespace
{
class OrcaQuitCard : public OrcaCardBackup
{
protected:
  void SetUp() override
  {
    OrcaCardBackup::SetUp();
    Config::SetCurrent(Config::SESSION_SAVE_DATA_WRITABLE, false);
    Config::SetCurrent(Config::SESSION_GCI_FOLDER_CURRENT_GAME_ONLY, true);
    Memcard::DEntry entry;
    entry.m_gamecode = {'G', 'C', 'M', 'E'};
    entry.m_makercode = {'0', '1'};
    entry.m_filename = {'a'};
    entry.m_block_count = 1;
    original = std::string(reinterpret_cast<const char*>(&entry), sizeof(entry)) +
               std::string(Memcard::BLOCK_SIZE, 'a');
    Session(original);
    events.clear();
    guests.AdmitGuest();
    Orca::Netplay::SetSaveHost(&guests, [](const std::string& text) { events.push_back(text); });
  }

  void TearDown() override
  {
    Orca::Netplay::SetSaveHost(nullptr);
    OrcaCardBackup::TearDown();
  }

  std::unique_ptr<GCMemcardDirectory> Dirty()
  {
    Memcard::HeaderData header{};
    Memcard::InitializeHeaderData(&header, {}, 128, false, 0, 0, 0);
    auto card = std::make_unique<GCMemcardDirectory>(folder + "/", ExpansionInterface::Slot::A,
                                                    header, 0x47434d45);
    const u8 value = 'b';
    EXPECT_EQ(card->Write(5 * Memcard::BLOCK_SIZE, 1, &value), 1);
    return card;
  }

  // Exercise real directory writes. Slot 0 is deleted and a new entry in slot 1
  // uses its block. The new entry doesn't have a host filename yet.
  void ReplaceEntry(GCMemcardDirectory& card, bool remove_new, bool same_name = false)
  {
    constexpr s32 size = Memcard::BLOCK_SIZE;
    Memcard::Directory dir;
    auto* const buffer = reinterpret_cast<u8*>(&dir);
    ASSERT_EQ(card.Read(size, size, buffer), size);
    dir.m_dir_entries[1] = dir.m_dir_entries[0];
    if (!same_name)
      dir.m_dir_entries[1].m_filename = {'b'};
    dir.m_dir_entries[0] = Memcard::DEntry{};
    dir.m_update_counter = 10;
    dir.FixChecksums();
    ASSERT_EQ(card.Write(size, size, buffer), size);
    if (remove_new)
    {
      dir.m_dir_entries[1] = Memcard::DEntry{};
      dir.m_update_counter = 11;
      dir.FixChecksums();
      ASSERT_EQ(card.Write(size, size, buffer), size);
    }
  }

  static void Quit(GCMemcardDirectory& card)
  {
    ASSERT_TRUE(Orca::Netplay::RequestHostQuit());
    card.FlushToFile(Orca::Netplay::HostQuitReporter());
  }

  inline static std::vector<std::string> events;
  Orca::Netplay::GuestHistory guests;
  std::string original;
};

TEST_F(OrcaQuitCard, CheckedBeforeTeardownOnceEvenWithFriends)
{
  auto card = Dirty();
  EXPECT_EQ(Read(live), original);
  Quit(*card);
  EXPECT_EQ(events, (std::vector<std::string>{"saving", "saved"}));
  const auto written = Read(live);
  ASSERT_EQ(written.size(), original.size());
  EXPECT_EQ(written[Memcard::DENTRY_SIZE], 'b');
  EXPECT_EQ(Read(history + "save-1/game.gci"), original);
  card.reset();
  EXPECT_EQ(Read(live), written);
  EXPECT_EQ(events.size(), 2u);
}

TEST_F(OrcaQuitCard, UnavailableDestinationNeverReportsSaved)
{
  auto card = Dirty();
  ASSERT_TRUE(File::Rename(live, live + ".safe"));
  ASSERT_TRUE(File::CreateDir(live));
  Quit(*card);
  card.reset();
  EXPECT_EQ(events, (std::vector<std::string>{"saving", "save_failed"}));
  EXPECT_EQ(Read(live + ".safe"), original);
}

#if GTEST_HAS_DEATH_TEST && !defined(_WIN32)
TEST_F(OrcaQuitCard, DiskFullDuringQuitNeverTruncatesOriginal)
{
  EXPECT_EXIT(
      {
        auto card = Dirty();
        struct rlimit limit;
        if (getrlimit(RLIMIT_FSIZE, &limit) != 0)
          std::_Exit(1);
        auto full = limit;
        full.rlim_cur = 100;
        std::signal(SIGXFSZ, SIG_IGN);
        if (setrlimit(RLIMIT_FSIZE, &full) != 0)
          std::_Exit(2);
        Quit(*card);
        card.reset();
        if (setrlimit(RLIMIT_FSIZE, &limit) != 0)
          std::_Exit(3);
        std::_Exit(events.size() == 2 && events.back() == "save_failed" ? 42 : 4);
      },
      testing::ExitedWithCode(42), "");
  EXPECT_EQ(Read(live), original);
  EXPECT_EQ(Read(history + "save-1/game.gci"), original);
}
#endif

TEST_F(OrcaQuitCard, ReplacementWithMissingBlocksLeavesOriginalLive)
{
  auto card = Dirty();
  ReplaceEntry(*card, false);
  Quit(*card);
  card.reset();
  EXPECT_EQ(events, (std::vector<std::string>{"saving", "save_failed"}));
  EXPECT_EQ(Read(live), original);
  EXPECT_FALSE(File::Exists(live + ".deleted"));
}

TEST_F(OrcaQuitCard, CompletedReplacementRetiresTheOriginal)
{
  auto card = Dirty();
  ReplaceEntry(*card, false);
  const u8 value = 'c';
  ASSERT_EQ(card->Write(5 * Memcard::BLOCK_SIZE, 1, &value), 1);
  Quit(*card);
  card.reset();
  EXPECT_EQ(events, (std::vector<std::string>{"saving", "saved"}));
  EXPECT_EQ(Read(live + ".deleted"), original);
  const auto saves = GCMemcardDirectory::GetFileNamesForGameID(folder, "GCME01");
  ASSERT_EQ(saves.size(), 1u);
  const auto bytes = Read(saves.front());
  ASSERT_EQ(bytes.size(), original.size());
  EXPECT_EQ(bytes[Memcard::DENTRY_SIZE], 'c');
}

TEST_F(OrcaQuitCard, CustomCardOutsideListingStillWritesAndRetires)
{
  // Both paths are in the disposable fixture. Only the nested folder is the listing.
  ASSERT_TRUE(File::CreateDir(root + "/listing"));
  File::SetUserPath(D_USER_IDX, root + "/listing");
  auto card = Dirty();
  Quit(*card);
  card.reset();
  EXPECT_EQ(events, (std::vector<std::string>{"saving", "saved"}));
  const auto changed = Read(live);
  ASSERT_EQ(changed.size(), original.size());
  EXPECT_EQ(changed[Memcard::DENTRY_SIZE], 'b');
  events.clear();
  card = Dirty();
  ReplaceEntry(*card, true);
  Quit(*card);
  card.reset();
  EXPECT_EQ(events, (std::vector<std::string>{"saving", "saved"}));
  EXPECT_FALSE(File::Exists(live));
  EXPECT_EQ(Read(live + ".deleted"), changed);
  File::SetUserPath(D_USER_IDX, root);
}

TEST_F(OrcaQuitCard, InterruptedReplacementThenTwoRestartsLoadNewest)
{
  const auto name = folder + "/01-GCME-a.gci";
  ASSERT_TRUE(File::Rename(live, name));
  // Interrupted old engine: the replacement exists, but it never retired the first file.
  auto stale = original;
  stale[Memcard::DENTRY_SIZE] = 's';
  ASSERT_TRUE(File::WriteStringToFile(folder + "/01-GCME-a0.gci", stale));
  auto card = Dirty();
  ReplaceEntry(*card, false, true);
  const u8 newest = 'n';
  ASSERT_EQ(card->Write(5 * Memcard::BLOCK_SIZE, 1, &newest), 1);
  Quit(*card);
  card.reset();
  EXPECT_EQ(events, (std::vector<std::string>{"saving", "saved"}));
  for (int boot = 0; boot < 2; ++boot)
  {
    Memcard::HeaderData header{};
    Memcard::InitializeHeaderData(&header, {}, 128, false, 0, 0, 0);
    GCMemcardDirectory restarted(folder + "/", ExpansionInterface::Slot::A, header, 0x47434d45);
    u8 loaded = 0;
    ASSERT_EQ(restarted.Read(5 * Memcard::BLOCK_SIZE, 1, &loaded), 1);
    EXPECT_EQ(loaded, newest);
  }
  EXPECT_FALSE(File::Exists(name + ".deleted"));
  EXPECT_FALSE(File::Exists(folder + "/01-GCME-a00.gci"));
}

TEST_F(OrcaQuitCard, BlockedRenameFallsBackToCheckedDirectWrite)
{
  const auto blocked = [](const std::string&, const std::string&) { return false; };
  auto data = original;
  data[Memcard::DENTRY_SIZE] = 'z';
  std::span<const u8> bytes(reinterpret_cast<const u8*>(data.data()), data.size());
  ASSERT_TRUE(Orca::Netplay::SoloSave::WriteCardFile(live, bytes, {}, blocked));
  EXPECT_EQ(Read(live), data);
  EXPECT_EQ(Read(history + "save-1/game.gci"), original);
  for (const auto& item : std::filesystem::directory_iterator(StringToPath(folder)))
    EXPECT_EQ(PathToString(item.path().filename()), "game.gci");
}

TEST_F(OrcaQuitCard, TwoBlockedFilesShareOneQuitDeadline)
{
  auto other = original;
  other[offsetof(Memcard::DEntry, m_filename)] = 'z';
  const auto second = folder + "/other.gci";
  ASSERT_TRUE(File::WriteStringToFile(second, other));
  auto card = Dirty();
  const u8 newest = 'n';
  ASSERT_EQ(card->Write(6 * Memcard::BLOCK_SIZE, 1, &newest), 1);
  for (const auto& path : {live, second})
  {
    ASSERT_TRUE(File::Rename(path, path + ".safe"));
    ASSERT_TRUE(File::CreateDir(path));
  }
  const auto start = std::chrono::steady_clock::now();
  Quit(*card);
  const auto elapsed = std::chrono::steady_clock::now() - start;
  EXPECT_LT(elapsed, std::chrono::milliseconds(900));
  EXPECT_EQ(Read(live + ".safe"), original);
  EXPECT_EQ(Read(second + ".safe"), other);
  EXPECT_EQ(events, (std::vector<std::string>{"saving", "save_failed"}));
}

TEST_F(OrcaQuitCard, TemporaryEntryWithoutAHostFileIsNotAnError)
{
  auto card = Dirty();
  ReplaceEntry(*card, true);
  Quit(*card);
  card.reset();
  EXPECT_EQ(events, (std::vector<std::string>{"saving", "saved"}));
  EXPECT_EQ(Read(live + ".deleted"), original);
}

TEST_F(OrcaQuitCard, RenameRecoveredAfterBriefContention)
{
  auto card = Dirty();
  // A directory occupying the destination makes rename fail even on Unix.
  ASSERT_TRUE(File::Rename(live, live + ".safe"));
  ASSERT_TRUE(File::CreateDir(live));
  std::thread release([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_TRUE(File::DeleteDir(live));
  });
  Quit(*card);
  release.join();
  card.reset();
  EXPECT_EQ(events, (std::vector<std::string>{"saving", "saved"}));
  EXPECT_EQ(Read(live + ".safe"), original);
  const auto bytes = Read(live);
  ASSERT_EQ(bytes.size(), original.size());
  EXPECT_EQ(bytes[Memcard::DENTRY_SIZE], 'b');
}

TEST_F(OrcaQuitCard, PersistentLockKeepsCheckedCopy)
{
  auto card = Dirty();
  ASSERT_TRUE(File::Rename(live, live + ".safe"));
  ASSERT_TRUE(File::CreateDir(live));
  Quit(*card);
  card.reset();
  EXPECT_EQ(events, (std::vector<std::string>{"saving", "save_failed"}));
  EXPECT_EQ(Read(live + ".safe"), original);
  size_t found = 0;
  for (const auto& entry : std::filesystem::directory_iterator(StringToPath(folder)))
  {
    if (!PathToString(entry.path().filename()).starts_with(".orca-gci-"))
      continue;
    const auto bytes = Read(PathToString(entry.path() / "save"));
    ASSERT_EQ(bytes.size(), original.size());
    EXPECT_EQ(bytes[Memcard::DENTRY_SIZE], 'b');
    ++found;
  }
  EXPECT_EQ(found, 1u);
}

#ifdef _WIN32
TEST_F(OrcaQuitCard, WindowsRenameDeniedButDirectWriteAllowed)
{
  auto card = Dirty();
  // No data access and no FILE_SHARE_DELETE. Writes still work, rename cannot.
  HANDLE held = CreateFileW(StringToPath(live).c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  ASSERT_NE(held, INVALID_HANDLE_VALUE);
  Quit(*card);
  CloseHandle(held);
  card.reset();
  EXPECT_EQ(events, (std::vector<std::string>{"saving", "saved"}));
  const auto bytes = Read(live);
  ASSERT_EQ(bytes.size(), original.size());
  EXPECT_EQ(bytes[Memcard::DENTRY_SIZE], 'b');
}

TEST_F(OrcaQuitCard, WindowsSharingViolationRetriesWithoutTruncating)
{
  auto card = Dirty();
  File::IOFile held(live, "rb");
  ASSERT_TRUE(held);
  std::thread release([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_TRUE(held.Close());
  });
  Quit(*card);
  release.join();
  card.reset();
  EXPECT_EQ(events, (std::vector<std::string>{"saving", "saved"}));
  const auto bytes = Read(live);
  ASSERT_EQ(bytes.size(), original.size());
  EXPECT_EQ(bytes[Memcard::DENTRY_SIZE], 'b');
}
#else
TEST_F(OrcaQuitCard, InListingLinkCannotRedirectAWrite)
{
  namespace fs = std::filesystem;
  const auto link = root + "/other";
  fs::create_directory_symlink(StringToPath(folder), StringToPath(link));
  const std::array<u8, 1> bytes{1};
  EXPECT_FALSE(Orca::Netplay::SoloSave::WriteCardFile(link + "/game.gci", bytes));
  EXPECT_EQ(Read(live), original);
  fs::remove(StringToPath(link));
}
#endif

TEST_F(OrcaQuitCard, NoGuestReporterOrStaleQuitAfterNextBoot)
{
  EXPECT_FALSE(Orca::Netplay::HostQuitReporter());
  ASSERT_TRUE(Orca::Netplay::RequestHostQuit());
  ASSERT_TRUE(Orca::Netplay::HostQuitReporter());
  Orca::Netplay::SetSaveHost(nullptr);
  EXPECT_FALSE(Orca::Netplay::RequestHostQuit());
  EXPECT_FALSE(Orca::Netplay::HostQuitReporter());
  Orca::Netplay::SetSaveHost(&guests, [](const std::string& text) { events.push_back(text); });
  EXPECT_FALSE(Orca::Netplay::HostQuitReporter());
  EXPECT_TRUE(events.empty());
}
}  // namespace
