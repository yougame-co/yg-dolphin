// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <vector>

#ifndef _WIN32
#include <csignal>
#include <sys/file.h>
#include <sys/resource.h>
#endif

#include <enet/enet.h>
#include <gtest/gtest.h>

#ifdef _WIN32
#include <Windows.h>
#include <ktmw32.h>
#endif

#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/NandPaths.h"
#include "Common/ScopeGuard.h"
#include "Common/StringUtil.h"
#include "Common/Version.h"
#include "Core/Boot/Boot.h"
#include "Core/Config/NetplaySettings.h"
#include "Core/Config/SessionSettings.h"
#include "Core/IOS/FS/FileSystem.h"
#include "Core/IOS/FS/HostBackend/FS.h"
#include "Core/NetPlayServer.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/SoloSave.h"
#include "Core/WiiRoot.h"
#include "UICommon/UICommon.h"

namespace
{
using namespace Orca::Netplay;
namespace FS = IOS::HLE::FS;
namespace fs = std::filesystem;
constexpr u64 TITLE = 0x00010004524d4345;  // Mario Kart Wii
const std::string BANNER(0x72a0, 'A');  // Bit 0 of byte 7 is cleared on load.
void Put(const std::string& path, const std::string& data)
{
  ASSERT_TRUE(File::CreateFullPath(path));
  ASSERT_TRUE(File::WriteStringToFile(path, data));
}

std::string Read(const std::string& path)
{
  std::string result;
  EXPECT_TRUE(File::ReadFileToString(path, result)) << path;
  return result;
}

class OrcaSoloSave : public testing::Test
{
protected:
  void SetUp() override
  {
    root = File::CreateTempDir();
    ASSERT_FALSE(root.empty());
    UICommon::SetUserDirectory(root);
    Config::Init();
    Config::SetCurrent(Config::SESSION_SAVE_DATA_WRITABLE, false);
    Config::SetCurrent(Config::NETPLAY_ENABLE_QOS, false);
    ASSERT_TRUE(Core::InitializeWiiRoot(true, TITLE));
    live = Common::GetTitleDataPath(TITLE, Common::FromWhichRoot::Configured);
    session = Common::GetTitleDataPath(TITLE, Common::FromWhichRoot::Session);
    SetSaveHost(&history);
  }

  void TearDown() override
  {
    SetSaveHost(nullptr);
    Core::ShutdownWiiRoot();
    Config::Shutdown();
    File::DeleteDirRecursively(root);
  }

  void Seed(bool host = true, u64 title = TITLE)
  {
    auto settings = std::make_unique<NetPlay::NetSettings>();
    settings->is_hosting = host;
    settings->savedata_load = true;
    boot.SetNetplaySettings(std::move(settings));
    boot.SetWiiSyncData(nullptr, {title}, {}, {});
    auto source = FS::MakeFileSystem(FS::Location::Configured);
    auto dest = FS::MakeFileSystem(FS::Location::Session);
    Core::SeedNetplayWiiSaves(source.get(), dest.get(), boot);
  }

  void OldSaves()
  {
    Put(live + "/banner.bin", BANNER);
    Put(live + "/rksys.dat", "old");
  }

  void Play()
  {
    Put(session + "/banner.bin", BANNER);
    Put(session + "/rksys.dat", "new");
  }

  void ExpectOld() const
  {
    EXPECT_EQ(Read(live + "/banner.bin"), BANNER);
    EXPECT_EQ(Read(live + "/rksys.dat"), "old");
  }

  GuestHistory history;
  BootSessionData boot;
  std::string root, live, session;
};

TEST_F(OrcaSoloSave, FirstSoloWiiSaveLoadsOnNextBoot)
{
  Seed();
  Put(session + "/banner.bin", BANNER);
  Put(session + "/rksys.dat", "licence");
  Put(session + "/sub/replay", "ghost");
  Put(Common::GetMiiDatabasePath(Common::FromWhichRoot::Session), "shared");
  Put(Common::GetTitleDataPath(TITLE + 1, Common::FromWhichRoot::Session) + "/banner.bin", BANNER);
  Core::CleanUpWiiFileSystemContents(boot);
  EXPECT_EQ(Read(live + "/rksys.dat"), "licence");
  EXPECT_FALSE(File::Exists(Common::GetMiiDatabasePath(Common::FromWhichRoot::Configured)));
  EXPECT_FALSE(File::Exists(Common::GetTitleDataPath(TITLE + 1, Common::FromWhichRoot::Configured)));
  Core::ShutdownWiiRoot();
  ASSERT_TRUE(Core::InitializeWiiRoot(true, TITLE));
  session = Common::GetTitleDataPath(TITLE, Common::FromWhichRoot::Session);
  Seed();
  EXPECT_EQ(Read(session + "/rksys.dat"), "licence");
  EXPECT_EQ(Read(session + "/sub/replay"), "ghost");
}

TEST_F(OrcaSoloSave, TatsunokoKeepsOnlyTheSoloTitleAndRetainsItsBackup)
{
  constexpr u64 title = 0x0001000053544b45;
  const auto data = Common::GetTitleDataPath(title, Common::FromWhichRoot::Configured);
  const auto temp = Common::GetTitleDataPath(title, Common::FromWhichRoot::Session);
  Put(data + "/banner.bin", BANNER);
  Put(data + "/backup.bin", "old");
  Seed(true, title);
  EXPECT_EQ(Read(temp + "/backup.bin"), "old");
  Put(temp + "/backup.bin", "new");
  Core::CleanUpWiiFileSystemContents(boot);
  EXPECT_EQ(Read(data + "/backup.bin"), "new");
  EXPECT_EQ(Read(data + ".orca-backup/backup.bin"), "old");
}

TEST_F(OrcaSoloSave, FirstDisplacedSaveSurvivesRepeatedBadQuitsAndRotation)
{
  OldSaves();
  for (const auto* value : {"bad", "new", "two", "six", "ten"})
  {
    Seed();
    Put(session + "/rksys.dat", value);
    Core::CleanUpWiiFileSystemContents(boot);
    EXPECT_EQ(Read(live + "/rksys.dat"), value);
    EXPECT_EQ(Read(live + ".orca-original/rksys.dat"), "old");
    Core::ShutdownWiiRoot();
    ASSERT_TRUE(Core::InitializeWiiRoot(true, TITLE));
    session = Common::GetTitleDataPath(TITLE, Common::FromWhichRoot::Session);
  }
  EXPECT_EQ(Read(live + ".orca-backup/rksys.dat"), "six");
  EXPECT_EQ(Read(live + ".orca-backup-2/rksys.dat"), "two");
  EXPECT_EQ(Read(live + ".orca-backup-3/rksys.dat"), "new");
  EXPECT_FALSE(File::Exists(live + ".orca-backup-4"));
}

TEST_F(OrcaSoloSave, MainWriterOpenAtStopKeepsRecoverableSession)
{
  OldSaves();
  Seed();
  {
    auto nand = FS::MakeFileSystem(FS::Location::Session);
    auto file = nand->OpenFile(0, 0, Common::GetTitleDataPath(TITLE) + "/rksys.dat", FS::Mode::Write);
    ASSERT_TRUE(file);
    ASSERT_TRUE(file->Write("bad", 3));
    Core::CleanUpWiiFileSystemContents(boot);
  }
  Core::ShutdownWiiRoot();
  ExpectOld();
  bool found = false;
  for (const auto& dir : fs::directory_iterator(StringToPath(root)))
  {
    if (PathToString(dir.path().filename()).starts_with("WiiRecovery-"))
      found |= Read(PathToString(dir.path()) + "/Wii" + Common::GetTitleDataPath(TITLE) +
                    "/rksys.dat") == "bad";
  }
  EXPECT_TRUE(found);
  ASSERT_TRUE(Core::InitializeWiiRoot(true, TITLE));
}

TEST_F(OrcaSoloSave, ForcedHostCloseIsNotAGameClose)
{
  OldSaves();
  Seed();
  {
    FS::HostFileSystem nand(File::GetUserPath(D_SESSION_WIIROOT_IDX));
    auto file = nand.OpenFile(0, 0, Common::GetTitleDataPath(TITLE) + "/rksys.dat", FS::Mode::Write);
    ASSERT_TRUE(file);
    ASSERT_TRUE(file->Write("bad", 3));
    file->Release();  // IOS shutdown without a close from the game.
    nand.CloseHostFiles();
  }
  Core::CleanUpWiiFileSystemContents(boot);
  ExpectOld();
}

TEST_F(OrcaSoloSave, ExplicitCloseAllowsLastFrameWrite)
{
  OldSaves();
  Seed();
  auto nand = FS::MakeFileSystem(FS::Location::Session);
  auto file = nand->OpenFile(0, 0, Common::GetTitleDataPath(TITLE) + "/rksys.dat", FS::Mode::Write);
  ASSERT_TRUE(file);
  ASSERT_TRUE(file->Write("new", 3));
  ASSERT_EQ(nand->Close(file->Release()), FS::ResultCode::Success);
  Core::CleanUpWiiFileSystemContents(boot);
  EXPECT_EQ(Read(live + "/rksys.dat"), "new");
}

TEST_F(OrcaSoloSave, PrivateSessionsNeverSweepLeftoversOrRequireOwnershipLock)
{
  const auto data = "/Wii" + Common::GetTitleDataPath(TITLE) + "/rksys.dat";
  const auto older = root + "/WiiSession-00000001";
  const auto later = root + "/WiiSession-00000002";
  Put(older + data, "only progress");
  Put(older + "/.orca-owner", "1");
  Put(later + "/.orca-owner", "1");
  const auto system = later + "/Wii/title/00000001/00000002/data/play_rec.dat";
  Put(system, "no progress");
  fs::last_write_time(StringToPath(older + data),
                      fs::file_time_type::clock::now() - std::chrono::seconds(30));
  Core::ShutdownWiiRoot();
  ASSERT_TRUE(Core::InitializeWiiRoot(true, TITLE));
  EXPECT_EQ(Read(older + data), "only progress");
  EXPECT_EQ(Read(system), "no progress");
  const auto nand = StringToPath(Common::RootUserPath(Common::FromWhichRoot::Session));
  EXPECT_FALSE(fs::exists(nand.parent_path() / ".orca-owner"));
  EXPECT_FALSE(File::Exists(root + "/.orca-sweep"));
}

TEST_F(OrcaSoloSave, MissingPrivateSessionParentStillAllowsPlay)
{
  Core::ShutdownWiiRoot();
  // A regular file in the way of the directory prevents its creation on all platforms.
  const auto blocked = root + "/blocked";
  Put(blocked, "preserve");
  File::SetUserPath(D_USER_IDX, blocked);
  const bool initialized = Core::InitializeWiiRoot(true, TITLE);
  File::SetUserPath(D_USER_IDX, root);
  EXPECT_TRUE(initialized);
  EXPECT_EQ(Read(blocked), "preserve");
  if (!initialized)
    ASSERT_TRUE(Core::InitializeWiiRoot(true, TITLE));
}

TEST_F(OrcaSoloSave, OnlySupportedNetplayTitlesUsePrivateRoots)
{
  for (const auto title : std::vector<u64>{0, 0x0001000052534245, 0x00010000534d4e45, TITLE,
                                            0x0001000053544b45})
  {
    Core::ShutdownWiiRoot();
    ASSERT_TRUE(Core::InitializeWiiRoot(true, title));
    const auto nand = StringToPath(Common::RootUserPath(Common::FromWhichRoot::Session));
    if (title == TITLE || title == 0x0001000053544b45)
    {
      EXPECT_EQ(nand.filename(), "Wii");
      EXPECT_TRUE(PathToString(nand.parent_path().filename()).starts_with("WiiSession-"));
    }
    else
    {
      EXPECT_EQ(nand.filename(), "WiiSession");
    }
  }
}

TEST_F(OrcaSoloSave, IdleWritableHandleDoesNotBlockCompletedProgress)
{
  OldSaves();
  Seed();
  auto nand = FS::MakeFileSystem(FS::Location::Session);
  const auto path = Common::GetTitleDataPath(TITLE) + "/rksys.dat";
  auto writer = nand->OpenFile(0, 0, path, FS::Mode::Write);
  ASSERT_TRUE(writer);
  ASSERT_TRUE(writer->Write("new", 3));
  ASSERT_EQ(nand->Close(writer->Release()), FS::ResultCode::Success);
  auto idle = nand->OpenFile(0, 0, path, FS::Mode::ReadWrite);
  ASSERT_TRUE(idle);
  // Release the host stream as the real shutdown does, retaining the IOS handle.
  static_cast<FS::HostFileSystem*>(nand.get())->CloseHostFiles();
  Core::CleanUpWiiFileSystemContents(boot);
  EXPECT_EQ(Read(live + "/rksys.dat"), "new");
}

TEST_F(OrcaSoloSave, PublicationLockIsOnlyNeededForChangedProgressAtStop)
{
  OldSaves();
  Core::ShutdownWiiRoot();
  File::IOFile held(live + ".orca-lock", "ab");
  ASSERT_TRUE(held);
#ifndef _WIN32
  ASSERT_EQ(flock(fileno(held.GetHandle()), LOCK_EX | LOCK_NB), 0);
#endif
  static std::vector<std::string> events;
  events.clear();
  SetSaveHost(&history, [](const std::string& text) { events.push_back(text); });
  ASSERT_TRUE(Core::InitializeWiiRoot(true, TITLE));
  session = Common::GetTitleDataPath(TITLE, Common::FromWhichRoot::Session);
  const auto nand = StringToPath(Common::RootUserPath(Common::FromWhichRoot::Session));
  EXPECT_FALSE(fs::exists(nand.parent_path() / ".orca-owner"));
  Seed();
  Core::CleanUpWiiFileSystemContents(boot);
  EXPECT_TRUE(events.empty());
  Put(session + "/rksys.dat", "new");
  Core::CleanUpWiiFileSystemContents(boot);
  EXPECT_EQ(events, (std::vector<std::string>{"saving", "save_failed"}));
  ExpectOld();
}

TEST_F(OrcaSoloSave, ReportsSavingAndSavedAndTimesFullSizeWriteBack)
{
  const std::string payload(2867200, 'a');
  OldSaves();
  Put(live + "/rksys.dat", payload);
  Put(live + "/wc24dl.vff", std::string(90112, 'd'));
  Put(live + "/wc24scr.vff", std::string(10240, 's'));
  static std::vector<std::string> events;
  events.clear();
  SetSaveHost(&history, [](const std::string& text) { events.push_back(text); });
  Seed();
  Put(session + "/rksys.dat", std::string(payload.size(), 'b'));
  const auto start = std::chrono::steady_clock::now();
  Core::CleanUpWiiFileSystemContents(boot);
  const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now() - start).count();
  std::printf("WRITEBACK MKW 2996896 bytes %lld us\n", static_cast<long long>(us));
  EXPECT_EQ(events, (std::vector<std::string>{"saving", "saved"}));
  EXPECT_TRUE(Read(live + ".orca-backup/rksys.dat") == payload);
}

TEST_F(OrcaSoloSave, ConcurrentWriterRetainsProgressWithoutOverwritingLive)
{
  OldSaves();
  Seed();
  Play();
  Put(live + "/rksys.dat", "xyz");
  Core::CleanUpWiiFileSystemContents(boot);
  Core::ShutdownWiiRoot();
  ASSERT_TRUE(Core::InitializeWiiRoot(true, TITLE));
  EXPECT_EQ(Read(live + "/rksys.dat"), "xyz");
  bool found = false;
  for (const auto& dir : fs::directory_iterator(StringToPath(root)))
  {
    if (PathToString(dir.path().filename()).starts_with("WiiRecovery-"))
      found |= Read(PathToString(dir.path()) + "/Wii" + Common::GetTitleDataPath(TITLE) +
                    "/rksys.dat") == "new";
  }
  EXPECT_TRUE(found);
}

TEST_F(OrcaSoloSave, EmptyFirstBootDoesNotConsumeOriginalOrRotateOldBackups)
{
  ASSERT_TRUE(File::CreateFullPath(live + "/"));
  Put(live + ".orca-backup/rksys.dat", "earlier");
  Seed();
  Play();
  Core::CleanUpWiiFileSystemContents(boot);
  EXPECT_EQ(Read(live + "/rksys.dat"), "new");
  EXPECT_EQ(Read(live + ".orca-backup/rksys.dat"), "earlier");
  EXPECT_FALSE(File::Exists(live + ".orca-original"));
}

TEST_F(OrcaSoloSave, TatsunokoUnclosedWriteWarnsAndRetainsOld)
{
  constexpr u64 title = 0x0001000053544b45;
  const auto data = Common::GetTitleDataPath(title, Common::FromWhichRoot::Configured);
  Put(data + "/banner.bin", BANNER);
  Put(data + "/backup.bin", "old");
  Seed(true, title);
  static std::vector<std::string> events;
  events.clear();
  SetSaveHost(&history, [](const std::string& text) { events.push_back(text); });
  {
    auto nand = FS::MakeFileSystem(FS::Location::Session);
    auto file = nand->OpenFile(0, 0, Common::GetTitleDataPath(title) + "/backup.bin", FS::Mode::Write);
    ASSERT_TRUE(file);
    ASSERT_TRUE(file->Write("bad", 3));
    file->Release();
  }
  Core::CleanUpWiiFileSystemContents(boot);
  EXPECT_EQ(events, (std::vector<std::string>{"save_failed"}));
  EXPECT_EQ(Read(data + "/backup.bin"), "old");
}

TEST_F(OrcaSoloSave, OtherTitlesRemainTemporary)
{
  constexpr u64 title = 0x0001000052534245;
  Seed(true, title);
  const auto data = Common::GetTitleDataPath(title, Common::FromWhichRoot::Session);
  Put(data + "/banner.bin", BANNER);
  Put(data + "/progress", "session");
  Core::CleanUpWiiFileSystemContents(boot);
  EXPECT_FALSE(File::Exists(Common::GetTitleDataPath(title, Common::FromWhichRoot::Configured)));
}

TEST_F(OrcaSoloSave, NonemptyTruncationCannotDisplaceAnOldSave)
{
  OldSaves();
  Seed();
  Put(session + "/rksys.dat", "x");
  Put(session + "/replay", "new");
  Core::CleanUpWiiFileSystemContents(boot);
  ExpectOld();
}

TEST_F(OrcaSoloSave, SoloReplacesWholeSaveAndRetainsOriginal)
{
  OldSaves();
  Seed();
  ASSERT_EQ(Read(session + "/rksys.dat"), "old");
  Play();
  ExpectOld();
  Core::CleanUpWiiFileSystemContents(boot);
  EXPECT_EQ(Read(live + "/rksys.dat"), "new");
  EXPECT_EQ(Read(live + ".orca-backup/rksys.dat"), "old");
  EXPECT_EQ(Read(live + ".orca-backup/banner.bin"), BANNER);
}

TEST_F(OrcaSoloSave, ErasedPayloadCannotReplaceTheSameSizeFile)
{
  OldSaves();
  Seed();
  Put(session + "/rksys.dat", std::string(3, '\0'));
  Core::CleanUpWiiFileSystemContents(boot);
  ExpectOld();
}

TEST_F(OrcaSoloSave, BannerAndReplayDoNotCountAsAFirstSave)
{
  Seed();
  Put(session + "/banner.bin", BANNER);
  Put(session + "/replay", "ghost");
  Core::CleanUpWiiFileSystemContents(boot);
  EXPECT_FALSE(File::Exists(live));
}

TEST_F(OrcaSoloSave, NoSaveCreatesNothing)
{
  Seed();
  Put(session + "/unfinished", "incomplete");
  Core::CleanUpWiiFileSystemContents(boot);
  EXPECT_FALSE(File::Exists(live));
}

TEST_F(OrcaSoloSave, UnchangedRetainsEvenTheOriginalNoCopyBit)
{
  OldSaves();
  Seed();
  Core::CleanUpWiiFileSystemContents(boot);
  ExpectOld();
  EXPECT_FALSE(File::Exists(live + ".orca-backup"));
}

TEST_F(OrcaSoloSave, GuestCannotPublish)
{
  OldSaves();
  SetSaveHost(nullptr);
  Seed(false);
  Play();
  Core::CleanUpWiiFileSystemContents(boot);
  ExpectOld();
}

TEST_F(OrcaSoloSave, FailedLateJoinAfterStopAlsoBlocksTheRestart)
{
  OldSaves();
  Seed();
  Play();
  history.AdmitGuest();  // StepRejoin stops the game, but no connection follows.
  Core::CleanUpWiiFileSystemContents(boot);
  ExpectOld();
  Core::ShutdownWiiRoot();
  ASSERT_TRUE(Core::InitializeWiiRoot(true, TITLE));
  session = Common::GetTitleDataPath(TITLE, Common::FromWhichRoot::Session);
  Seed();
  Play();
  Core::CleanUpWiiFileSystemContents(boot);
  ExpectOld();
}

TEST_F(OrcaSoloSave, ConcurrentChangesWinEvenAtSameSize)
{
  OldSaves();
  Seed();
  Play();
  Put(live + "/rksys.dat", "xyz");
  Core::CleanUpWiiFileSystemContents(boot);
  EXPECT_EQ(Read(live + "/rksys.dat"), "xyz");
  EXPECT_FALSE(File::Exists(live + ".orca-backup"));
}

TEST_F(OrcaSoloSave, PlayerCreatesSaveWhileFirstSessionRuns)
{
  Seed();
  Play();
  OldSaves();
  Core::CleanUpWiiFileSystemContents(boot);
  ExpectOld();
}

TEST_F(OrcaSoloSave, IncompleteSeedNeverOverwritesProgress)
{
  Put(live + "/rksys.dat", "preserve");
  static std::vector<std::string> events;
  events.clear();
  SetSaveHost(&history, [](const std::string& text) { events.push_back(text); });
  Seed();
  EXPECT_EQ(events, (std::vector<std::string>{"save_failed"}));
  Put(session + "/banner.bin", BANNER);
  Put(session + "/rksys.dat", "empty game");
  Core::CleanUpWiiFileSystemContents(boot);
  EXPECT_EQ(Read(live + "/rksys.dat"), "preserve");
}

#if GTEST_HAS_DEATH_TEST
static void SetSecondUser(const std::string& value)
{
#ifdef _WIN32
  _putenv_s("ORCA_TEST_SECOND_USER", value.c_str());
#else
  if (value.empty())
    unsetenv("ORCA_TEST_SECOND_USER");
  else
    setenv("ORCA_TEST_SECOND_USER", value.c_str(), 1);
#endif
}

TEST_F(OrcaSoloSave, SecondEngineCanPlayAndCrashWithoutSharingTheFirstNand)
{
  OldSaves();
  Seed();
  Put(session + "/rksys.dat", "solo");

  // Re-exec on every platform so each engine has its own Core globals. The child starts
  // with a fresh fixture, then boots against the parent's user directory.
  const auto parent = Orca::GetEnv("ORCA_TEST_SECOND_USER");
  SetSecondUser(root);
  const auto style = testing::GTEST_FLAG(death_test_style);
  testing::GTEST_FLAG(death_test_style) = "threadsafe";
  Common::ScopeGuard restore([&] {
    testing::GTEST_FLAG(death_test_style) = style;
    SetSecondUser(parent);
  });
  EXPECT_EXIT(
      {
        if (parent.empty() || parent == root)
          std::_Exit(1);
        Core::ShutdownWiiRoot();
        File::DeleteDirRecursively(root);
        UICommon::SetUserDirectory(parent);
        if (!Core::InitializeWiiRoot(true, TITLE))
          std::_Exit(5);
        session = Common::GetTitleDataPath(TITLE, Common::FromWhichRoot::Session);
        history.AdmitGuest();
        Seed();
        if (Read(session + "/rksys.dat") != "old")
          std::_Exit(2);
        Put(session + "/rksys.dat", "friends");
        Core::CleanUpWiiFileSystemContents(boot);
        std::_Exit(Read(session + "/rksys.dat") == "friends" ? 42 : 3);
      },
      testing::ExitedWithCode(42), "");
  EXPECT_EQ(Read(session + "/rksys.dat"), "solo");
  Core::CleanUpWiiFileSystemContents(boot);
  EXPECT_EQ(Read(live + "/rksys.dat"), "solo");
  Core::ShutdownWiiRoot();
  ASSERT_TRUE(Core::InitializeWiiRoot(true, TITLE));
  session = Common::GetTitleDataPath(TITLE, Common::FromWhichRoot::Session);
  Seed();
  EXPECT_EQ(Read(session + "/rksys.dat"), "solo");
}
#endif

TEST_F(OrcaSoloSave, MissingOldFileWithAnotherNonemptyFileBlocksPublish)
{
  OldSaves();
  Put(live + "/sub/ghost", "old ghost");
  Seed();
  ASSERT_TRUE(File::Delete(session + "/sub/ghost"));
  Put(session + "/rksys.dat", "new");
  Core::CleanUpWiiFileSystemContents(boot);
  ExpectOld();
  EXPECT_EQ(Read(live + "/sub/ghost"), "old ghost");
}

TEST_F(OrcaSoloSave, EmptyOldFileWithAnotherNonemptyFileBlocksPublish)
{
  OldSaves();
  Seed();
  Put(session + "/rksys.dat", "");
  Put(session + "/replay", "new");
  Core::CleanUpWiiFileSystemContents(boot);
  ExpectOld();
}

TEST_F(OrcaSoloSave, FailedWriteSurvivesCloseAndIosReloadButNotAnotherBoot)
{
  OldSaves();
  Seed();
  {
    FS::HostFileSystem nand(File::GetUserPath(D_SESSION_WIIROOT_IDX), {}, 1);
    auto file = nand.OpenFile(0, 0, Common::GetTitleDataPath(TITLE) + "/rksys.dat", FS::Mode::Write);
    ASSERT_TRUE(file);
    const auto result = file->Write(BANNER.data(), BANNER.size());
    ASSERT_FALSE(result);
    ASSERT_EQ(result.error(), FS::ResultCode::NoFreeSpace);
  }
  Put(session + "/rksys.dat", "partial");
  Core::CleanUpWiiFileSystemContents(boot);
  ExpectOld();
  Core::ShutdownWiiRoot();
  ASSERT_TRUE(Core::InitializeWiiRoot(true, TITLE));
  session = Common::GetTitleDataPath(TITLE, Common::FromWhichRoot::Session);
  Seed();
  Put(session + "/rksys.dat", "next boot");
  Core::CleanUpWiiFileSystemContents(boot);
  EXPECT_EQ(Read(live + "/rksys.dat"), "next boot");
}

#if GTEST_HAS_DEATH_TEST && !defined(_WIN32)
TEST_F(OrcaSoloSave, BufferedWriteFailsOnlyOnLastClose)
{
  OldSaves();
  Seed();
  Put(session + "/other", "changed");
  // Limit only this child and only during fclose. The buffered write succeeds, the
  // last close cannot flush, and the filesystem is writable again during publication.
  EXPECT_EXIT(
      {
        auto nand = FS::MakeFileSystem(FS::Location::Session);
        const auto path = Common::GetTitleDataPath(TITLE) + "/rksys.dat";
        auto first = nand->OpenFile(0, 0, path, FS::Mode::Write);
        auto last = nand->OpenFile(0, 0, path, FS::Mode::Read);
        if (!first || !last || !first->Write("new", 3))
          std::_Exit(1);
        nand->Close(first->Release());
        struct rlimit limit;
        if (getrlimit(RLIMIT_FSIZE, &limit) != 0)
          std::_Exit(2);
        auto full = limit;
        full.rlim_cur = 0;
        std::signal(SIGXFSZ, SIG_IGN);
        if (setrlimit(RLIMIT_FSIZE, &full) != 0)
          std::_Exit(3);
        nand->Close(last->Release());
        if (setrlimit(RLIMIT_FSIZE, &limit) != 0 || Read(session + "/rksys.dat") != "old")
          std::_Exit(4);
        Core::CleanUpWiiFileSystemContents(boot);
        std::_Exit(42);
      },
      testing::ExitedWithCode(42), "");
  ExpectOld();
  EXPECT_FALSE(File::Exists(live + "/other"));
  EXPECT_FALSE(File::Exists(live + ".orca-backup"));
}
#endif

// Drive the actual server admission/disconnect paths without a game or a room.
class Peer
{
public:
  bool Join(u16 port)
  {
    if (!client)
      return false;
    ENetAddress address{};
    address.port = port;
    enet_address_set_host(&address, "127.0.0.1");
    peer = enet_host_connect(client.get(), &address, NetPlay::CHANNEL_COUNT, 0);
    ENetEvent event{};
    if (!peer || enet_host_service(client.get(), &event, 3000) <= 0 ||
        event.type != ENET_EVENT_TYPE_CONNECT)
      return false;
    sf::Packet hello;
    hello << Common::GetScmRevGitStr() << std::string("test") << std::string("Player");
    enet_peer_send(peer, 0, enet_packet_create(hello.getData(), hello.getDataSize(),
                                              ENET_PACKET_FLAG_RELIABLE));
    return WaitFor(NetPlay::MessageID::ConnectionSuccessful);
  }

  bool WaitFor(NetPlay::MessageID id)
  {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < until)
    {
      ENetEvent event{};
      if (enet_host_service(client.get(), &event, 100) <= 0 || event.type != ENET_EVENT_TYPE_RECEIVE)
        continue;
      const bool match = event.packet->dataLength && event.packet->data[0] == static_cast<u8>(id);
      enet_packet_destroy(event.packet);
      if (match)
        return true;
    }
    return false;
  }

  void Leave() { enet_peer_disconnect_now(peer, 0); }

private:
  std::unique_ptr<ENetHost, decltype(&enet_host_destroy)> client{
      enet_host_create(nullptr, 1, NetPlay::CHANNEL_COUNT, 0, 0), enet_host_destroy};
  ENetPeer* peer = nullptr;
};

TEST_F(OrcaSoloSave, GuestJoinedAndGuestJoinedThenLeftBothPreventSaving)
{
  OldSaves();
  NetPlay::NetPlayServer server(0, false, nullptr, {});
  ASSERT_TRUE(server.is_connected);
  SetSaveHost(&server.Guests());
  Peer host, guest;
  ASSERT_TRUE(host.Join(server.GetPort()));
  ASSERT_TRUE(SoloHost());
  Seed();
  Play();
  ASSERT_TRUE(guest.Join(server.GetPort()));
  EXPECT_FALSE(SoloHost());
  Core::CleanUpWiiFileSystemContents(boot);
  ExpectOld();
  guest.Leave();
  ASSERT_TRUE(host.WaitFor(NetPlay::MessageID::PlayerLeave));
  EXPECT_FALSE(SoloHost());
  Play();
  Core::CleanUpWiiFileSystemContents(boot);
  ExpectOld();
  host.Leave();
  SetSaveHost(nullptr);
}

class OrcaSoloSaveFailure : public OrcaSoloSave
{
protected:
  std::string Path() const { return live; }
  std::string Contents(const std::string& path) const
  {
    return Read(path + "/rksys.dat");
  }
  std::string Updated() const { return "updated"; }
  std::string Original() const { return "old"; }

  std::vector<std::string> Recoveries() const
  {
    std::vector<std::string> copies;
    const auto path = StringToPath(Path());
    const auto prefix = PathToString(path.filename()) + ".orca-recovery-";
    for (const auto& entry : fs::directory_iterator(path.parent_path()))
    {
      if (PathToString(entry.path().filename()).starts_with(prefix))
      {
        for (const auto& file : fs::directory_iterator(entry.path()))
          copies.push_back(PathToString(file.path()));
      }
    }
    return copies;
  }

  void Attempt(SoloSave::Writer write = SoloSave::Write,
               SoloSave::Installer install = SoloSave::Install)
  {
    Put(session + "/rksys.dat", "old");
    SoloSave save(live, write, install);
    ASSERT_TRUE(save.CheckWiiSeed(session, true));
    Put(session + "/rksys.dat", "updated");
    save.KeepWii(TITLE, session);
  }
};

TEST_F(OrcaSoloSaveFailure, ShortWriteLeavesOriginal)
{
  OldSaves();
  Seed();
  Attempt([](const std::string& path, std::span<const u8> data) {
    if (path.ends_with("banner.bin"))
      return SoloSave::Write(path, data);
    // Report success despite a truncated last file. Read-back must catch this too.
    return SoloSave::Write(path, data.first(data.size() / 2));
  });
  ExpectOld();
}

TEST_F(OrcaSoloSaveFailure, WriteFailsPartwayThrough)
{
  OldSaves();
  Seed();
  Attempt([](const std::string& path, std::span<const u8> data) {
    if (path.ends_with("banner.bin"))
      return SoloSave::Write(path, data);
    EXPECT_TRUE(SoloSave::Write(path, data.first(data.size() / 2)));
    return false;
  });
  ExpectOld();
}

TEST_F(OrcaSoloSaveFailure, ConcurrentPublisherCannotTakeLockUntilReleased)
{
  OldSaves();
  Seed();
  {
    File::IOFile lock(Path() + ".orca-lock", "ab");
    ASSERT_TRUE(lock);
#ifndef _WIN32
    ASSERT_EQ(flock(fileno(lock.GetHandle()), LOCK_EX | LOCK_NB), 0);
#endif
    Attempt();
    ExpectOld();
  }
  Attempt();
  EXPECT_EQ(Contents(Path()), Updated());
}

TEST_F(OrcaSoloSaveFailure, LastInstantChangeBecomesTheBackup)
{
  OldSaves();
  Seed();
  const auto backup = Path() + ".orca-backup";
  Put(backup + "/rksys.dat", "prior");
  Attempt(SoloSave::Write, [](const fs::path& stage, const fs::path& target, bool exists) {
    if (target.filename() == "data")
    {
      Put(PathToString(target) + "/rksys.dat", "late");
    }
    return SoloSave::Install(stage, target, exists);
  });
  EXPECT_EQ(Contents(Path()), Updated());
  EXPECT_EQ(Contents(backup), "late");
  EXPECT_TRUE(Recoveries().empty());
}

TEST_F(OrcaSoloSaveFailure, UnsupportedSwapKeepsEachCopyAndWarnsOnce)
{
  OldSaves();
  Seed();
  const auto backup = Path() + ".orca-backup";
  Put(backup + "/rksys.dat", "prior");
  static std::vector<std::string> warnings;
  warnings.clear();
  SetSaveHost(&history, [](const std::string& line) { warnings.push_back(line); });
  const auto unsupported = [](const fs::path&, const fs::path&, bool) { return false; };
  Attempt(SoloSave::Write, unsupported);
  Attempt(SoloSave::Write, unsupported);
  ExpectOld();
  EXPECT_EQ(Contents(backup), "prior");
  const auto copies = Recoveries();
  ASSERT_EQ(copies.size(), 2u);
  EXPECT_EQ(warnings, (std::vector<std::string>{"saving", "save_failed"}));
  Attempt();
  EXPECT_EQ(Contents(Path()), Updated());
  EXPECT_EQ(Contents(backup), Original());
  for (const auto& copy : copies)
    EXPECT_EQ(Contents(copy), Updated());
}

TEST_F(OrcaSoloSaveFailure, BackupFailureRetainsBothDisplacedAndPreviousSave)
{
  OldSaves();
  Seed();
  const auto backup = Path() + ".orca-backup";
  Put(backup + "/rksys.dat", "prior");
  Attempt(SoloSave::Write, [](const fs::path& stage, const fs::path& target, bool exists) {
    return !PathToString(target).ends_with(".orca-backup") &&
           SoloSave::Install(stage, target, exists);
  });
  EXPECT_EQ(Contents(Path()), Updated());
  EXPECT_EQ(Contents(backup), "prior");
  const auto copies = Recoveries();
  ASSERT_EQ(copies.size(), 1u);
  EXPECT_EQ(Contents(copies.front()), Original());
}

#ifdef _WIN32
TEST_F(OrcaSoloSaveFailure, HeldWindowsFileDuringExchangeNeverLosesEitherImage)
{
  OldSaves();
  Seed();
  Attempt(SoloSave::Write, [](const fs::path& stage, const fs::path& target, bool exists) {
    File::IOFile held(PathToString(target / "rksys.dat"), "rb");
    EXPECT_TRUE(held);
    return SoloSave::Install(stage, target, exists);
  });
  if (Contents(Path()) == Updated())
  {
    EXPECT_EQ(Contents(Path() + ".orca-backup"), Original());
  }
  else
  {
    ExpectOld();
    const auto copies = Recoveries();
    ASSERT_EQ(copies.size(), 1u);
    EXPECT_EQ(Contents(copies.front()), Updated());
  }
}

#if GTEST_HAS_DEATH_TEST
TEST_F(OrcaSoloSaveFailure, WindowsExitBetweenTransactedMovesRollsBack)
{
  OldSaves();
  Seed();
  const auto parent = Orca::GetEnv("ORCA_TEST_SECOND_USER");
  SetSecondUser(root);
  Common::ScopeGuard reset([&] { SetSecondUser(parent); });
  EXPECT_EXIT(
      {
        if (parent.empty() || parent == root)
          std::_Exit(1);
        Core::ShutdownWiiRoot();
        File::DeleteDirRecursively(root);
        UICommon::SetUserDirectory(parent);
        if (!Core::InitializeWiiRoot(true, TITLE))
          std::_Exit(2);
        live = Common::GetTitleDataPath(TITLE, Common::FromWhichRoot::Configured);
        session = Common::GetTitleDataPath(TITLE, Common::FromWhichRoot::Session);
        Seed();
        Attempt(SoloSave::Write, [](const fs::path& stage, const fs::path& target, bool) -> bool {
          HANDLE tx = CreateTransaction(nullptr, nullptr, 0, 0, 0, 0, nullptr);
          if (tx == INVALID_HANDLE_VALUE ||
              !MoveFileTransactedW(target.c_str(), (stage.wstring() + L".old").c_str(),
                                   nullptr, nullptr, 0, tx))
            std::_Exit(3);
          // No CommitTransaction, rollback call, or C++ cleanup.
          std::_Exit(42);
        });
        std::_Exit(4);
      },
      testing::ExitedWithCode(42), "");
  ExpectOld();
  const auto copies = Recoveries();
  ASSERT_EQ(copies.size(), 1u);
  EXPECT_EQ(Contents(copies.front()), Updated());
}
#endif
#endif

// Fork shares the fixture paths. Windows re-execs with a different temp root.
#if GTEST_HAS_DEATH_TEST && !defined(_WIN32)
TEST_F(OrcaSoloSaveFailure, CrashAfterStageBeforeSwap)
{
  OldSaves();
  Seed();
  EXPECT_EXIT(Attempt(SoloSave::Write, [](const fs::path&, const fs::path&, bool) -> bool {
                std::_Exit(42);
              }),
              testing::ExitedWithCode(42), "");
  ExpectOld();
  const auto copies = Recoveries();
  ASSERT_EQ(copies.size(), 1u);
  EXPECT_EQ(Contents(copies.front()), Updated());
  Put(session + "/rksys.dat", "old");
  Attempt();
  EXPECT_EQ(Contents(Path()), Updated());
}

TEST_F(OrcaSoloSaveFailure, CrashAfterSwapKeepsDisplacedSaveAndPriorBackup)
{
  OldSaves();
  Seed();
  const auto backup = Path() + ".orca-backup";
  Put(backup + "/rksys.dat", "prior");
  EXPECT_EXIT(Attempt(SoloSave::Write, [](const fs::path& stage, const fs::path& target, bool exists) {
                if (PathToString(target).ends_with(".orca-backup"))
                  std::_Exit(42);
                return SoloSave::Install(stage, target, exists);
              }),
              testing::ExitedWithCode(42), "");
  EXPECT_EQ(Contents(Path()), Updated());
  EXPECT_EQ(Contents(backup), "prior");
  const auto copies = Recoveries();
  ASSERT_EQ(copies.size(), 1u);
  EXPECT_EQ(Contents(copies.front()), Original());
}
#endif

}  // namespace
