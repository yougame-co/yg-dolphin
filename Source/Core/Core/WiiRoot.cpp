// Copyright 2016 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/WiiRoot.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include <fmt/format.h>

#include "Common/CommonPaths.h"
#include "Common/CommonTypes.h"
#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Common/NandPaths.h"
#include "Common/ScopeGuard.h"
#include "Common/StringUtil.h"
#include "Core/Boot/Boot.h"
#include "Core/CommonTitles.h"
#include "Core/ConfigManager.h"
#include "Core/CoreTiming.h"
#include "Core/HW/SystemTimers.h"
#include "Core/HW/WiiSave.h"
#include "Core/IOS/ES/ES.h"
#include "Core/IOS/FS/FileSystem.h"
#include "Core/IOS/FS/HostBackend/FS.h"
#include "Core/IOS/IOS.h"
#include "Core/IOS/Uids.h"
#include "Core/Movie.h"
#include "Core/NetPlayClient.h"
#include "Core/Omc/FirstSave.h"
#include "Core/Omc/Hooks.h"
#include "Core/Omc/YouGameMatch.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/SoloSave.h"
#include "Core/Rollback/Harness.h"
#include "Core/SysConf.h"
#include "Core/System.h"

void Orca::ObserveSave(const std::string& root, const std::string& path, PPlusWrites::Op op, u32 fd,
                       u64 offset, u64 size, const u8* bytes)
{
  if (auto* writes = ProgressWrites())
  {
    const bool record = op == PPlusWrites::Op::Write && bytes &&
                        path.starts_with(PPlusWrites::DATA) &&
                        path.find(PPlusWrites::RECORD) != std::string::npos;
    const auto unlocks =
        record && offset == 0 ? ReadRecordUnlocks(bytes, size) : std::optional<RecordUnlocks>{};
    writes->Observe(root, path, op, fd,
                    save_clock ? save_clock() :
                                 Core::System::GetInstance().GetCoreTiming().GetTicks(),
                    offset, size, record && HoldsForcedChallenges(bytes, size),
                    unlocks ? &*unlocks : nullptr);
    if (record && root == Common::RootUserPath(Common::FromWhichRoot::Session))
    {
      const char* const unsure = writes->LastUnsure();
      NOTICE_LOG_FMT(ROLLBACK, "Orca: the game wrote {}: {}", path.substr(path.rfind('/') + 1),
                     unsure ? unsure : "the player's own");
    }
  }
}

namespace Core
{
namespace FS = IOS::HLE::FS;

static std::string s_temp_directory;
static std::string s_temp_wii_root;
static std::atomic<bool> s_session_write_failed{false};
static bool s_retain_private_root = false;
// A refused Project+ session's title data, and the player's own beside which it is kept.
static std::string s_refused_data, s_live_save;
// A checked Project+ save that isn't on disk yet stays in its folder for the next start.
static bool s_keep_checked = false;
// Says that folder is in use until it is gone.
static File::IOFile s_claim;
static unsigned int s_open_save_writers = 0;
static std::string s_temp_redirect_root;
static bool s_wii_root_initialized = false;
static std::vector<IOS::HLE::FS::NandRedirect> s_nand_redirects;

// When Temp NAND + Redirects are both active, we need to keep track of where each redirect path
// should be copied back to after a successful session finish.
struct TempRedirectPath
{
  std::string real_path;
  std::string temp_path;
};
static std::vector<TempRedirectPath> s_temp_nand_redirects;

const std::vector<IOS::HLE::FS::NandRedirect>& GetActiveNandRedirects()
{
  return s_nand_redirects;
}

static bool CopyBackupFile(const std::string& path_from, const std::string& path_to)
{
  if (!File::Exists(path_from))
    return false;

  File::CreateFullPath(path_to);

  return File::CopyRegularFile(path_from, path_to);
}

static void DeleteBackupFile(const std::string& file_name)
{
  File::Delete(File::GetUserPath(D_BACKUP_IDX) + file_name);
}

static void BackupFile(const std::string& path_in_nand)
{
  const std::string file_name = PathToFileName(path_in_nand);
  const std::string original_path = File::GetUserPath(D_WIIROOT_IDX) + path_in_nand;
  const std::string backup_path = File::GetUserPath(D_BACKUP_IDX) + file_name;

  CopyBackupFile(original_path, backup_path);
}

static void RestoreFile(const std::string& path_in_nand)
{
  const std::string file_name = PathToFileName(path_in_nand);
  const std::string original_path = File::GetUserPath(D_WIIROOT_IDX) + path_in_nand;
  const std::string backup_path = File::GetUserPath(D_BACKUP_IDX) + file_name;

  if (CopyBackupFile(backup_path, original_path))
    DeleteBackupFile(file_name);
}

static bool CopySave(FS::FileSystem* source, FS::FileSystem* dest, const u64 title_id)
{
  dest->CreateFullPath(IOS::PID_KERNEL, IOS::PID_KERNEL, Common::GetTitleDataPath(title_id) + '/',
                       0, {FS::Mode::ReadWrite, FS::Mode::ReadWrite, FS::Mode::ReadWrite});
  const auto source_save = WiiSave::MakeNandStorage(source, title_id);
  const auto dest_save = WiiSave::MakeNandStorage(dest, title_id);
  return WiiSave::Copy(source_save.get(), dest_save.get()) == WiiSave::CopyResult::Success;
}

// Orca: writes `files` (Orca::SaveFiles) as the title's save in `dest`.
static bool WriteSaveFiles(FS::FileSystem* dest, u64 title_id, const Orca::SaveFiles& files)
{
  const FS::Modes modes{FS::Mode::ReadWrite, FS::Mode::ReadWrite, FS::Mode::ReadWrite};
  const std::string root = Common::GetTitleDataPath(title_id);
  dest->CreateFullPath(IOS::PID_KERNEL, IOS::PID_KERNEL, root + '/', 0, modes);
  for (const auto& [name, data] : files)
  {
    const std::string path = root + '/' + name;
    dest->CreateFullPath(IOS::PID_KERNEL, IOS::PID_KERNEL, path, 0, modes);
    const auto handle = dest->CreateAndOpenFile(IOS::PID_KERNEL, IOS::PID_KERNEL, path, modes);
    if (!handle || (!data.empty() && !handle->Write(data.data(), data.size())))
      return false;
  }
  return true;
}

std::optional<Orca::SaveFiles> ReadConfiguredSave(u64 title_id)
{
  const auto fs = FS::MakeFileSystem(FS::Location::Configured);
  const std::string root = Common::GetTitleDataPath(title_id);
  Orca::SaveFiles files;
  const std::function<bool(const std::string&)> walk = [&](const std::string& folder) {
    const std::string dir = folder.empty() ? root : root + '/' + folder;
    const auto names = fs->ReadDirectory(IOS::PID_KERNEL, IOS::PID_KERNEL, dir);
    // No data folder: no save.
    if (!names)
      return folder.empty();
    std::vector<std::string> sorted = *names;
    std::sort(sorted.begin(), sorted.end());
    for (const std::string& name : sorted)
    {
      const std::string relative = folder.empty() ? name : folder + '/' + name;
      const std::string path = root + '/' + relative;
      const auto metadata = fs->GetMetadata(IOS::PID_KERNEL, IOS::PID_KERNEL, path);
      if (!metadata)
        return false;
      if (!metadata->is_file)
      {
        if (!walk(relative))
          return false;
        continue;
      }
      const auto handle = fs->OpenFile(IOS::PID_KERNEL, IOS::PID_KERNEL, path, FS::Mode::Read);
      if (!handle)
        return false;
      std::vector<u8> data(metadata->size);
      if (!data.empty() && !handle->Read(data.data(), data.size()))
        return false;
      files.emplace_back(relative, std::move(data));
    }
    return true;
  };
  if (!walk(""))
    return std::nullopt;
  return files;
}

static bool CopyNandFile(FS::FileSystem* source_fs, const std::string& source_file,
                         FS::FileSystem* dest_fs, const std::string& dest_file)
{
  auto source_handle =
      source_fs->OpenFile(IOS::PID_KERNEL, IOS::PID_KERNEL, source_file, IOS::HLE::FS::Mode::Read);
  // If the source file doesn't exist, there is nothing more to do.
  // This function must not create an empty file on the destination filesystem.
  if (!source_handle)
    return true;

  dest_fs->CreateFullPath(IOS::PID_KERNEL, IOS::PID_KERNEL, dest_file, 0,
                          {FS::Mode::ReadWrite, FS::Mode::ReadWrite, FS::Mode::ReadWrite});

  auto dest_handle =
      dest_fs->CreateAndOpenFile(IOS::PID_KERNEL, IOS::PID_KERNEL, source_file,
                                 {IOS::HLE::FS::Mode::ReadWrite, IOS::HLE::FS::Mode::ReadWrite,
                                  IOS::HLE::FS::Mode::ReadWrite});
  if (!dest_handle)
    return false;

  std::vector<u8> buffer(source_handle->GetStatus()->size);
  if (!source_handle->Read(buffer.data(), buffer.size()))
    return false;
  if (!dest_handle->Write(buffer.data(), buffer.size()))
    return false;

  return true;
}

// Orca: a save in the player's NAND counts only when its banner is there and not empty. A save
// the game never finished writing, or an old copy cut short, counts as none: it is neither seeded
// nor kept in place of a good one.
static bool UsableSave(FS::FileSystem* fs, u64 title_id)
{
  const auto banner = fs->GetMetadata(IOS::PID_KERNEL, IOS::PID_KERNEL,
                                      Common::GetTitleDataPath(title_id) + "/banner.bin");
  return banner && banner->is_file && banner->size > 0;
}

static std::map<u64, Orca::Netplay::SoloSave> s_solo_saves;

void SeedNetplayWiiSaves(FS::FileSystem* source, FS::FileSystem* session,
                         const BootSessionData& boot_session_data)
{
  const auto* settings = boot_session_data.GetNetplaySettings();
  const auto& titles = boot_session_data.GetWiiSyncTitles();
  const bool track = !s_temp_directory.empty() && settings && settings->is_hosting &&
                     settings->savedata_load && !settings->savedata_write && titles.size() == 1 &&
                     Orca::Netplay::SoloSaveTitle(titles.front()) &&
                     !boot_session_data.GetWiiSyncFS() && Orca::Netplay::SoloHost();
  s_solo_saves.clear();
  for (const u64 title : titles)
  {
    INFO_LOG_FMT(CORE, "Wii Save Init: Copying {0:016x}.", title);
    if (track)
      s_solo_saves.try_emplace(title,
                               Common::GetTitleDataPath(title, Common::FromWhichRoot::Configured));
    const bool copied = CopySave(source, session, title);
    if (track && !s_solo_saves.at(title).CheckWiiSeed(
                     Common::GetTitleDataPath(title, Common::FromWhichRoot::Session), copied))
    {
      WARN_LOG_FMT(CORE, "Solo save: incomplete or unreadable seed for {:016x}, keeping original",
                   title);
      s_solo_saves.erase(title);
      Orca::Netplay::WarnSaveFailed();
    }
  }
}

// Non-owning access for the first-match hook, only between Wii init and cleanup.
static OrcaSessionSave* s_orca_save = nullptr;

// Only a sandboxed run has a user folder of its own. The others share theirs, and there plain Brawl
// and every Brawl mod write this same save. So they keep nothing. Asked once in a boot.
static bool s_own_listing = false;

static bool ProjectPool()
{
  if (!Orca::KEEP_PPLUS_PROGRESS || !s_own_listing)
    return false;
  const auto* profile = Orca::ActiveProfile();
  return profile && profile->game_id == "PPLUS321" && !profile->mod &&
         profile->save_title == 0x0001000052534245ULL && Orca::SessionActive() &&
         Orca::SeedSessionSave() && Omc::YouGame::HostedPool() && Omc::YouGame::ArmedByBuild() &&
         !Orca::AgentSeat() && !Rollback::Harness::Active();
}

static constexpr const char* LOST_LINE = "Some changes from last time weren't saved.";

void OrcaSessionSave::Seed(FS::FileSystem* player, FS::FileSystem* session_fs, u64 title_id,
                           bool track_progress)
{
  // A save handed in for this boot (Orca::SetSeedSaveFiles) replaces the player's own.
  const std::optional<Orca::SaveFiles> given = Orca::TakeSeedSaveFiles();
  m_title = title_id;
  m_given |= given.has_value();
  bool copied = false, now_or_never = false;
  // Only ProjectPool() asks for it, which is always false while KEEP_PPLUS_PROGRESS is.
  if (track_progress && !m_given)
  {
    m_session_root = Common::RootUserPath(Common::FromWhichRoot::Session);
    m_player_root = Common::RootUserPath(Common::FromWhichRoot::Configured);
    m_folder = m_session_root.substr(0, m_session_root.rfind('/'));
    m_live = m_player_root + Common::GetTitleDataPath(title_id);
    using Repaired = Orca::PPlusSave::Repaired;
    using Notice = Orca::PPlusSave::Notice;
    const auto repaired = Orca::PPlusSave::Repair(m_live);
    if (repaired != Repaired::Nothing)
    {
      WARN_LOG_FMT(ROLLBACK, "Orca: the Project+ save was damaged and is set aside, {}",
                   repaired == Repaired::Previous ? "the previous one is back" : "starting over");
      // On disk for Recover, and for the next start, should this one end before the menu.
      Orca::PPlusSave::SetNotice(
          m_live, repaired == Repaired::Previous ? Notice::Previous : Notice::New);
    }
    using Waits = Orca::PPlusSave::Waits;
    Waits waits = Waits::No;
    // On a full disk the notice may not fit. Then the player reads it now or never.
    now_or_never =
        Orca::PPlusSave::Recover(File::GetUserPath(D_USER_IDX), m_live, nullptr, &waits) &&
        !Orca::PPlusSave::SetNotice(m_live, Notice::Lost);
    m_save_waits = waits != Waits::No;
    Orca::PPlusSave::CopyBeforeReset(m_live, m_folder, Omc::FirstSave::NEEDED);
    Orca::PPlusSave::Sweep(m_live);
    const Notice notice = Orca::PPlusSave::DueNotice(m_live);
    std::error_code ec;
    const auto disk = std::filesystem::space(StringToPath(m_live).parent_path(), ec);
    m_notice_due = !m_save_waits && notice != Notice::None;
    if (m_save_waits)
      m_notice = Orca::PPlusSave::WaitsLine(waits, ec ? ~u64{0} : u64{disk.available});
    else if (notice == Notice::Previous)
      m_notice = "Your save was damaged, so the one before it is back.";
    else if (notice == Notice::New)
      m_notice = "Your save was damaged, so you have a new one.";
    else if (notice == Notice::Lost)
      m_notice = LOST_LINE;
    m_storage.emplace(m_live, m_session_root + Common::GetTitleDataPath(title_id));
  }
  if (Orca::SeedSessionSave() && given)
  {
    NOTICE_LOG_FMT(CORE, "Orca: seeding save {:016x} from {} given files", title_id,
                   given->size());
    if (!WriteSaveFiles(session_fs, title_id, *given))
      ERROR_LOG_FMT(CORE, "Orca: couldn't write the given save into the session NAND");
  }
  else if (Orca::SeedSessionSave() && !UsableSave(player, title_id))
  {
    NOTICE_LOG_FMT(ROLLBACK, "Orca: no usable save {:016x} in the player's NAND to seed",
                   title_id);
  }
  else if (Orca::SeedSessionSave())
  {
    NOTICE_LOG_FMT(ROLLBACK, "Orca: copying save {:016x} into the session NAND", title_id);
    copied = CopySave(player, session_fs, title_id);
  }
  if (m_storage)
  {
    m_writes.emplace(m_session_root, !m_storage->Empty());
    if (m_storage->HasRecord())
    {
      std::string record;
      File::ReadFileToString(
          m_session_root + Common::GetTitleDataPath(title_id) + "/autosv0.bin", record);
      m_writes->HasRecord(Orca::ReadRecordUnlocks(reinterpret_cast<const u8*>(record.data()),
                                                  record.size()));
    }
    if (m_save_waits)
    {
      m_writes->RefuseAtStart("the player's own save waits for the next start");
    }
    else
    {
      if (const char* reason = m_storage->CheckSeed(copied))
      {
        m_writes->RefuseAtStart(reason);
        // This run keeps nothing. What else is due can wait for one that does.
        m_notice = Orca::PPlusSave::WaitsLine(Orca::PPlusSave::Waits::Unsure, 0);
        m_notice_due = false;
      }
      if (!m_storage->Claim(m_claim, m_folder))
        WARN_LOG_FMT(ROLLBACK, "Orca: a crash of this run would leave its Project+ save behind");
    }
    Orca::active_writes = &*m_writes;
    Omc::Hooks::SetFirstSavePending(!m_writes->Seeded());
  }
  if (now_or_never)
    (m_notice.empty() ? m_notice : m_also) = LOST_LINE;
}

KeepSaveResult OrcaSessionSave::Keep(FS::FileSystem* session, FS::FileSystem* player, u64 title,
                                     const std::function<bool(const std::string&)>& flush) const
{
  if (m_given || m_title != title)
    return {KeepSaveResult::Outcome::NothingToKeep, m_given ? "foreign seed" : "unbound title"};
  return KeepSessionSave(session, player, title, flush);
}

std::string OrcaSessionSave::TakeNotice()
{
  // While the save waits or can't be used, what is on disk is for the next start.
  if (std::exchange(m_notice_due, false))
  {
    using Notice = Orca::PPlusSave::Notice;
    // One line at a start: what is lost as well comes at the next one.
    if (Orca::PPlusSave::DueNotice(m_live) == Notice::Lost)
      Orca::PPlusSave::SetNotice(m_live, Notice::None);
    else
      Orca::PPlusSave::ResetNotice(m_live, Notice::None);
  }
  return std::exchange(m_notice, std::exchange(m_also, {}));
}

static void InitializeDeterministicWiiSaves(FS::FileSystem* session_fs,
                                            const BootSessionData& boot_session_data,
                                            OrcaSessionSave& save)
{
  auto& movie = Core::System::GetInstance().GetMovie();
  u64 title_id = SConfig::GetInstance().GetTitleID();
  // Orca: a launcher profile boots a loader (title 0) that boots the game; seed the game's save.
  if (const Orca::Profile* profile = Orca::ActiveProfile(); profile && profile->save_title)
    title_id = *profile->save_title;
  const auto configured_fs = FS::MakeFileSystem(FS::Location::Configured);
  if (movie.IsRecordingInput())
  {
    if (NetPlay::IsNetPlayRunning() && !SConfig::GetInstance().bCopyWiiSaveNetplay)
    {
      movie.SetClearSave(true);
    }
    else
    {
      // TODO: Check for the actual save data
      const std::string path = Common::GetTitleDataPath(title_id) + "/banner.bin";
      movie.SetClearSave(!configured_fs->GetMetadata(IOS::PID_KERNEL, IOS::PID_KERNEL, path));
    }
  }

  // Orca: mod sessions start clean. Legacy sessions keep the save prepared in the session's
  // user directory (or, in Orca.app, none). Hash the resulting seed exactly as before.
  if (Orca::SessionActive())
  {
    const bool track = !s_temp_directory.empty() && ProjectPool() && Omc::Hooks::Enabled() &&
                       !movie.IsMovieActive() && !boot_session_data.GetNetplaySettings() &&
                       !boot_session_data.GetSavestatePath() && !boot_session_data.GetWiiSyncFS();
    save.Seed(configured_fs.get(), session_fs, title_id, track);
    s_orca_save = &save;
    Orca::SetSeedSaveHash(Orca::HashSessionSave(title_id));
    NOTICE_LOG_FMT(ROLLBACK, "Orca: session save {:016x} hash {:016x} (0 = no save)", title_id,
                   Orca::GetSeedSaveHash());
    return;
  }

  if ((NetPlay::IsNetPlayRunning() && SConfig::GetInstance().bCopyWiiSaveNetplay) ||
      (movie.IsMovieActive() && !movie.IsStartingFromClearSave()))
  {
    auto* sync_fs = boot_session_data.GetWiiSyncFS();

    auto* source_fs = sync_fs ? sync_fs : configured_fs.get();
    INFO_LOG_FMT(CORE, "Wii Save Init: Copying from {} to session_fs.",
                 sync_fs ? "sync_fs" : "configured_fs");

    // Copy the current user's save to the Blank NAND
    if (movie.IsMovieActive() && !NetPlay::IsNetPlayRunning())
    {
      INFO_LOG_FMT(CORE, "Wii Save Init: Copying {0:016x}.", title_id);
      CopySave(source_fs, session_fs, title_id);
    }
    else
    {
      SeedNetplayWiiSaves(source_fs, session_fs, boot_session_data);
    }

    // Copy Mii data
    if (!CopyNandFile(source_fs, Common::GetMiiDatabasePath(), session_fs,
                      Common::GetMiiDatabasePath()))
    {
      WARN_LOG_FMT(CORE, "Failed to copy Mii database to the NAND");
    }

    const auto& netplay_redirect_folder = boot_session_data.GetWiiSyncRedirectFolder();
    if (!netplay_redirect_folder.empty())
    {
      File::CreateDirs(s_temp_redirect_root);
      File::Copy(netplay_redirect_folder, s_temp_redirect_root);
    }
  }
}

static void MoveToBackupIfExists(const std::string& path)
{
  if (File::Exists(path))
  {
    const std::string backup_path = path.substr(0, path.size() - 1) + ".backup";
    WARN_LOG_FMT(IOS_FS, "Temporary directory at {} exists, moving to backup...", path);

    // If backup exists, delete it as we don't want a mess
    if (File::Exists(backup_path))
    {
      WARN_LOG_FMT(IOS_FS, "Temporary backup directory at {} exists, deleting...", backup_path);
      File::DeleteDirRecursively(backup_path);
    }

    File::MoveWithOverwrite(path, backup_path);
  }
}

// A writable handle is not evidence of a write. Count only handles that
// actually wrote main data, until IOS receives a real close from the game.
bool TrackWiiSaveWriter(const std::string& root, const std::string& path, bool writing)
{
  if (s_solo_saves.empty() || root != Common::RootUserPath(Common::FromWhichRoot::Session))
    return false;
  const auto title = s_solo_saves.begin()->first;
  const auto* name = (title >> 8) == 0x00010004524d43 ? "/rksys.dat" : "/backup.bin";
  if (path != Common::GetTitleDataPath(title) + name)
    return false;
  if (writing)
    ++s_open_save_writers;
  else if (s_open_save_writers)
    --s_open_save_writers;
  return true;
}

void RecordWiiWriteFailure(const std::string& root)
{
  // IOS can replace the entire HostFileSystem during a boot. Keep this on the root,
  // independent of the handle, IOS instance and any loaded save state.
  if (WiiRootIsTemporary() && root == Common::RootUserPath(Common::FromWhichRoot::Session))
  {
    s_session_write_failed = true;
    // A failed first save can put up an error page before the next frame boundary.
    Omc::Hooks::SetFirstSavePending(false);
  }
}

bool WiiSessionWriteFailed()
{
  return s_session_write_failed;
}

bool WantsTemporaryWiiRoot(System& system)
{
  // A profile controls how the game runs. Only movies, netplay and sessions isolate saves.
  return system.GetMovie().IsMovieActive() || NetPlay::IsNetPlayRunning() || Orca::SessionActive();
}

bool InitializeWiiRoot(bool use_temporary, u64 netplay_title)
{
  ASSERT(!s_wii_root_initialized);

  s_retain_private_root = s_keep_checked = false;
  s_own_listing = Orca::KEEP_PPLUS_PROGRESS &&
                  Orca::Netplay::OwnListingFolder(File::GetUserPath(D_USER_IDX));
  if constexpr (Orca::KEEP_PPLUS_PROGRESS)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Orca: Project+ progress in the listing's own folder: {}",
                   s_own_listing ? "yes" : "no");
  }
  if (use_temporary && (Orca::Netplay::SoloSaveTitle(netplay_title) || ProjectPool()))
  {
    // A second engine can start in this same user folder. Never rename, read or
    // clean up another boot's NAND or redirects, even if that boot crashed.
    const auto directory = Orca::Netplay::BeginWiiSession();
    if (!directory)
    {
      ERROR_LOG_FMT(IOS_FS, "Cannot create a private Wii session directory");
      return false;
    }
    s_temp_directory = *directory;
    s_temp_redirect_root = s_temp_directory + "/Redirect/";
    File::SetUserPath(D_SESSION_WIIROOT_IDX, s_temp_directory + "/Wii/");
    INFO_LOG_FMT(IOS_FS, "Using private Wii session directory");
  }
  else if (use_temporary)
  {
    s_temp_wii_root = File::GetUserPath(D_USER_IDX) + "WiiSession" DIR_SEP;
    s_temp_redirect_root = File::GetUserPath(D_USER_IDX) + "RedirectSession" DIR_SEP;
    WARN_LOG_FMT(IOS_FS, "Using temporary directory {} for minimal Wii FS", s_temp_wii_root);
    WARN_LOG_FMT(IOS_FS, "Using temporary directory {} for redirected saves", s_temp_redirect_root);

    // If directory exists, make a backup
    MoveToBackupIfExists(s_temp_wii_root);
    MoveToBackupIfExists(s_temp_redirect_root);

    File::SetUserPath(D_SESSION_WIIROOT_IDX, s_temp_wii_root);
  }
  else
  {
    File::SetUserPath(D_SESSION_WIIROOT_IDX, File::GetUserPath(D_WIIROOT_IDX));
  }

  s_nand_redirects.clear();
  s_session_write_failed = false;
  s_open_save_writers = 0;
  s_wii_root_initialized = true;
  return true;
}

void ShutdownWiiRoot()
{
  Omc::Hooks::SetFirstSavePending(false);
  s_solo_saves.clear();
  if (!s_temp_directory.empty())
  {
    // Only the title's data is worth keeping. When it can't be moved, the whole folder stays.
    const bool aside =
        !s_retain_private_root || Orca::PPlusSave::KeepAside(s_refused_data, s_live_save);
    bool ended = aside && !s_keep_checked;
    if (ended && s_claim.IsOpen())
      ended = Orca::PPlusSave::EndSession(s_temp_directory, s_claim, s_live_save).gone;
    else if (ended)
      Orca::Netplay::EndWiiSession(s_temp_directory);
    if (!ended)
      WARN_LOG_FMT(ROLLBACK, "Orca: a Project+ save stays in {} for the next start", s_temp_directory);
    s_claim.Close();
    s_retain_private_root = s_keep_checked = false;
    s_temp_directory.clear();
    s_temp_redirect_root.clear();
    s_temp_nand_redirects.clear();
  }
  else if (WiiRootIsTemporary())
  {
    File::DeleteDirRecursively(s_temp_wii_root);
    s_temp_wii_root.clear();
    File::DeleteDirRecursively(s_temp_redirect_root);
    s_temp_redirect_root.clear();
    s_temp_nand_redirects.clear();
  }

  s_nand_redirects.clear();
  s_wii_root_initialized = false;
}

bool WiiRootIsInitialized()
{
  return s_wii_root_initialized;
}

bool WiiRootIsTemporary()
{
  return !s_temp_directory.empty() || !s_temp_wii_root.empty();
}

void BackupWiiSettings()
{
  // Back up files which Dolphin can modify at boot, so that we can preserve the original contents.
  // For SYSCONF, the backup is only needed in case Dolphin crashes or otherwise exists unexpectedly
  // during emulation, since the config system will restore the SYSCONF settings at emulation end.
  // For setting.txt, there is no other code that restores the original values for us.

  BackupFile(Common::GetTitleDataPath(Titles::SYSTEM_MENU) + "/" WII_SETTING);
  BackupFile("/shared2/sys/SYSCONF");
}

void RestoreWiiSettings(RestoreReason reason)
{
  RestoreFile(Common::GetTitleDataPath(Titles::SYSTEM_MENU) + "/" WII_SETTING);

  // We must not restore the SYSCONF backup when ending emulation cleanly, since the user may have
  // edited the SYSCONF file in the NAND using the emulated software (e.g. the Wii Menu settings).
  if (reason == RestoreReason::CrashRecovery)
    RestoreFile("/shared2/sys/SYSCONF");
  else
    DeleteBackupFile("SYSCONF");
}

/// Copy a directory from host_source_path (on the host FS) to nand_target_path on the NAND.
///
/// Both paths should not have trailing slashes. To specify the NAND root, use "".
static bool CopySysmenuFilesToFS(FS::FileSystem* fs, const std::string& host_source_path,
                                 const std::string& nand_target_path)
{
  const auto entries = File::ScanDirectoryTree(host_source_path, false);
  for (const File::FSTEntry& entry : entries.children)
  {
    const std::string host_path = host_source_path + '/' + entry.virtualName;
    const std::string nand_path = nand_target_path + '/' + entry.virtualName;
    constexpr FS::Modes public_modes{FS::Mode::ReadWrite, FS::Mode::ReadWrite, FS::Mode::ReadWrite};

    if (entry.isDirectory)
    {
      fs->CreateDirectory(IOS::SYSMENU_UID, IOS::SYSMENU_GID, nand_path, 0, public_modes);
      if (!CopySysmenuFilesToFS(fs, host_path, nand_path))
        return false;
    }
    else
    {
      // Do not overwrite any existing files.
      if (fs->GetMetadata(IOS::SYSMENU_UID, IOS::SYSMENU_UID, nand_path).has_value())
        continue;

      File::IOFile host_file{host_path, "rb"};
      std::vector<u8> file_data(host_file.GetSize());
      if (!host_file.ReadBytes(file_data.data(), file_data.size()))
        return false;

      const auto nand_file =
          fs->CreateAndOpenFile(IOS::SYSMENU_UID, IOS::SYSMENU_GID, nand_path, public_modes);
      if (!nand_file || !nand_file->Write(file_data.data(), file_data.size()))
        return false;
    }
  }
  return true;
}

void InitializeWiiFileSystemContents(
    std::optional<DiscIO::Riivolution::SavegameRedirect> save_redirect,
    const BootSessionData& boot_session_data, OrcaSessionSave& save)
{
  const auto fs = Core::System::GetInstance().GetIOS()->GetFS();

  // Some games (such as Mario Kart Wii) assume that NWC24 files will always be present
  // even upon the first launch as they are normally created by the system menu.
  // Because we do not require the system menu to be run, WiiConnect24 files must be copied
  // to the NAND manually.
  if (!CopySysmenuFilesToFS(fs.get(), File::GetSysDirectory() + WII_USER_DIR, ""))
    WARN_LOG_FMT(CORE, "Failed to copy initial System Menu files to the NAND");

  const bool is_temp_nand = WiiRootIsTemporary();
  if (is_temp_nand)
  {
    // Generate a SYSCONF with default settings for the temporary Wii NAND.
    SysConf sysconf{fs};
    sysconf.Save();

    InitializeDeterministicWiiSaves(fs.get(), boot_session_data, save);
  }

  if (save_redirect)
  {
    const u64 title_id = SConfig::GetInstance().GetTitleID();
    std::string source_path = Common::GetTitleDataPath(title_id);

    if (is_temp_nand)
    {
      // remember the actual path for copying back on shutdown and redirect to a temp folder instead
      s_temp_nand_redirects.emplace_back(
          TempRedirectPath{save_redirect->m_target_path, s_temp_redirect_root});
      save_redirect->m_target_path = s_temp_redirect_root;
    }

    if (!File::IsDirectory(save_redirect->m_target_path))
    {
      File::CreateDirs(save_redirect->m_target_path);
      if (save_redirect->m_clone)
      {
        File::Copy(Common::GetTitleDataPath(title_id, Common::FromWhichRoot::Session),
                   save_redirect->m_target_path);
      }
    }
    s_nand_redirects.emplace_back(IOS::HLE::FS::NandRedirect{
        std::move(source_path), std::move(save_redirect->m_target_path)});
    fs->SetNandRedirects(s_nand_redirects);
  }
}

void CleanUpWiiFileSystemContents(const BootSessionData& boot_session_data)
{
  // The CPU loop has ended. Keep the boot binding until all host files are flushed.
  if (s_orca_save || Orca::SessionActive())
  {
    if (s_orca_save && s_orca_save->Tracking())
      s_orca_save->Publish(true);
    else
      KeepFirstSessionSave("clean shutdown");
    Omc::Hooks::SetFirstSavePending(false);
    Orca::active_writes = nullptr;
    s_orca_save = nullptr;
    return;
  }

  // In TAS mode, copy back always.
  // The full netplay copy (including redirects and Miis) requires explicit write permission.
  const bool wii_root_is_temporary = WiiRootIsTemporary();
  const auto* netplay_settings = boot_session_data.GetNetplaySettings();
  const bool is_netplay_write = netplay_settings && netplay_settings->savedata_write;
  const bool is_netplay_host = netplay_settings && netplay_settings->is_hosting;
  const bool cleanup_required =
      wii_root_is_temporary && (!netplay_settings || (is_netplay_write && is_netplay_host));

  INFO_LOG_FMT(CORE,
               "Wii FS Cleanup: cleanup_required = {} (wii_root_is_temporary = {}, "
               "is netplay = {}, is_netplay_write = {}, is_netplay_host = {})",
               cleanup_required, wii_root_is_temporary, !!netplay_settings, is_netplay_write,
               is_netplay_host);

  if (!cleanup_required)
  {
    // The solo exception is title data only. Leave redirected saves and the shared Mii
    // database alone. A guest may have arrived since boot, even if nobody is here now.
    if (wii_root_is_temporary && is_netplay_host && Orca::Netplay::SoloHost() &&
        !s_solo_saves.empty() && s_temp_nand_redirects.empty())
    {
      auto* ios = Core::System::GetInstance().GetIOS();
      auto* fs = ios ? static_cast<FS::HostFileSystem*>(ios->GetFS().get()) : nullptr;
      // Flush open handles and release Windows sharing locks for the snapshot.
      if (fs)
      {
        if (!fs->FlushHostFiles())
          s_session_write_failed = true;
        fs->CloseHostFiles();
      }
      // The last close can itself be the first indication that the disk filled up.
      if (s_open_save_writers || s_session_write_failed)
      {
        WARN_LOG_FMT(CORE, "Solo save refused: {}",
                     s_open_save_writers ? "main save written without game close" :
                                           "session write or flush failed");
        Orca::Netplay::WarnSaveFailed();
      }
      else
      {
        for (const auto& [title, save] : s_solo_saves)
          save.KeepWii(title, Common::GetTitleDataPath(title, Common::FromWhichRoot::Session));
      }
      if (fs)
        fs->ReopenHostFiles();
    }
    return;
  }

  INFO_LOG_FMT(CORE, "Wii FS Cleanup: Copying from temporary FS to configured_fs.");

  // copy back the temp nand redirected files to where they should normally be redirected to
  for (const auto& redirect : s_temp_nand_redirects)
  {
    File::CreateFullPath(redirect.real_path);
    File::MoveWithOverwrite(redirect.temp_path, redirect.real_path);
  }

  IOS::HLE::EmulationKernel* ios = Core::System::GetInstance().GetIOS();

  // clear the redirects in the session FS, otherwise the back-copy might grab redirected files
  s_nand_redirects.clear();
  ios->GetFS()->SetNandRedirects({});

  const auto configured_fs = FS::MakeFileSystem(FS::Location::Configured);

  // Copy back Mii data
  if (!CopyNandFile(ios->GetFS().get(), Common::GetMiiDatabasePath(), configured_fs.get(),
                    Common::GetMiiDatabasePath()))
  {
    WARN_LOG_FMT(CORE, "Failed to copy Mii database to the NAND");
  }

  // If we started by copying only certain saves, we also only want to copy back those exact saves.
  // This prevents a situation where you change game and create a new save that was not loaded from
  // the real NAND during netplay, and that then overwrites your existing local save during this
  // cleanup process.
  const bool copy_all = !netplay_settings || netplay_settings->savedata_sync_all_wii;
  for (const u64 title_id :
       (copy_all ? ios->GetESCore().GetInstalledTitles() : boot_session_data.GetWiiSyncTitles()))
  {
    INFO_LOG_FMT(CORE, "Wii FS Cleanup: Copying {0:016x}.", title_id);

    const auto session_save = WiiSave::MakeNandStorage(ios->GetFS().get(), title_id);

    // FS won't write the save if the directory doesn't exist
    const std::string title_path = Common::GetTitleDataPath(title_id);
    configured_fs->CreateFullPath(IOS::PID_KERNEL, IOS::PID_KERNEL, title_path + '/', 0,
                                  {FS::Mode::ReadWrite, FS::Mode::ReadWrite, FS::Mode::ReadWrite});

    const auto user_save = WiiSave::MakeNandStorage(configured_fs.get(), title_id);

    const std::string backup_path =
        fmt::format("{}/{:016x}.bin", File::GetUserPath(D_BACKUP_IDX), title_id);
    const auto backup_save = WiiSave::MakeDataBinStorage(&ios->GetIOSC(), backup_path, "w+b");

    // Backup the existing save just in case it's still needed.
    WiiSave::Copy(user_save.get(), backup_save.get());
    WiiSave::Copy(session_save.get(), user_save.get());
  }
}

// Copies a NAND file or folder with its owner and modes. On failure, `why` names the step, its
// result code and the path.
static bool CopyNandTree(FS::FileSystem* source, FS::FileSystem* dest, const std::string& from,
                         const std::string& to, std::string* why)
{
  const auto meta = source->GetMetadata(IOS::PID_KERNEL, IOS::PID_KERNEL, from);
  if (!meta)
  {
    *why = fmt::format("read metadata of {}: {}", from, meta.error());
    return false;
  }
  const FS::ResultCode created =
      meta->is_file ?
          dest->CreateFile(IOS::PID_KERNEL, IOS::PID_KERNEL, to, meta->attribute, meta->modes) :
          dest->CreateDirectory(IOS::PID_KERNEL, IOS::PID_KERNEL, to, meta->attribute,
                                meta->modes);
  if (created != FS::ResultCode::Success)
  {
    *why = fmt::format("create {}: {}", to, created);
    return false;
  }
  // Give it the source's owner while it is still empty: IOS lets a file change owner only then
  // (SetMetadata answers FileNotEmpty once it has data), and the kernel writes it regardless.
  const FS::ResultCode owned =
      dest->SetMetadata(IOS::PID_KERNEL, to, meta->uid, meta->gid, meta->attribute, meta->modes);
  if (owned != FS::ResultCode::Success)
  {
    *why = fmt::format("set owner {:08x}:{:04x} of {}: {}", meta->uid, meta->gid, to, owned);
    return false;
  }
  if (meta->is_file)
  {
    if (meta->size == 0)
      return true;
    const auto in = source->OpenFile(IOS::PID_KERNEL, IOS::PID_KERNEL, from, FS::Mode::Read);
    if (!in)
    {
      *why = fmt::format("open {}: {}", from, in.error());
      return false;
    }
    const auto out = dest->OpenFile(IOS::PID_KERNEL, IOS::PID_KERNEL, to, FS::Mode::Write);
    if (!out)
    {
      *why = fmt::format("open {}: {}", to, out.error());
      return false;
    }
    std::vector<u8> buffer(meta->size);
    const auto read = in->Read(buffer.data(), buffer.size());
    if (!read || *read != buffer.size())
    {
      *why = fmt::format("read {} ({} bytes): {}", from, buffer.size(),
                         read ? FS::ResultCode::ShortRead : read.error());
      return false;
    }
    const auto written = out->Write(buffer.data(), buffer.size());
    if (!written || *written != buffer.size())
    {
      *why = fmt::format("write {} ({} bytes): {}", to, buffer.size(),
                         written ? FS::ResultCode::ShortRead : written.error());
      return false;
    }
    return true;
  }
  const auto names = source->ReadDirectory(IOS::PID_KERNEL, IOS::PID_KERNEL, from);
  if (!names)
  {
    *why = fmt::format("list {}: {}", from, names.error());
    return false;
  }
  for (const std::string& name : *names)
  {
    if (!CopyNandTree(source, dest, from + '/' + name, to + '/' + name, why))
      return false;
  }
  return true;
}

KeepSaveResult KeepSessionSave(FS::FileSystem* session, FS::FileSystem* player, u64 title_id,
                               const std::function<bool(const std::string&)>& flush)
{
  using Outcome = KeepSaveResult::Outcome;
  const bool session_save = UsableSave(session, title_id);
  const bool player_save = UsableSave(player, title_id);
  if (!session_save || player_save)
  {
    return {Outcome::NothingToKeep,
            fmt::format("session {}, player {}", session_save ? "has one" : "has none",
                        player_save ? "has one" : "has none")};
  }
  // Copy into a folder beside the save, then rename it into place: a kill mid-copy leaves only
  // that folder, which the next keep clears, never a half save.
  const std::string data = Common::GetTitleDataPath(title_id);
  const std::string parent = data.substr(0, data.rfind('/'));
  const std::string temp = parent + "/orcakeep";
  const auto failed = [&](std::string why) {
    player->Delete(IOS::PID_KERNEL, IOS::PID_KERNEL, temp);
    return KeepSaveResult{Outcome::Failed, std::move(why)};
  };
  // A brand-new NAND has no folder for the title yet. Make only the parent: the save folder
  // itself comes from the rename.
  const FS::ResultCode made =
      player->CreateFullPath(IOS::PID_KERNEL, IOS::PID_KERNEL, parent + '/', 0,
                             {FS::Mode::ReadWrite, FS::Mode::ReadWrite, FS::Mode::ReadWrite});
  if (made != FS::ResultCode::Success)
    return failed(fmt::format("create {}: {}", parent, made));
  // A folder left by a keep that was cut short.
  player->Delete(IOS::PID_KERNEL, IOS::PID_KERNEL, temp);
  std::string why;
  if (!CopyNandTree(session, player, data, temp, &why))
    return failed("copy: " + why);
  const auto banner = player->GetMetadata(IOS::PID_KERNEL, IOS::PID_KERNEL, temp + "/banner.bin");
  if (!banner || !banner->is_file || banner->size == 0)
    return failed(fmt::format("copy: no usable {}/banner.bin after the copy", temp));
  if (flush && !flush(temp))
    return failed(fmt::format("flush {}", temp));
  // A missing or empty banner does not make the rest of a save disposable. IOS Rename deletes an
  // existing destination first, MoveFolder doesn't. Never overwrite a previous recovery either.
  const auto move = [player](const std::string& from, const std::string& to) {
    return static_cast<FS::HostFileSystem*>(player)->MoveFolder(IOS::PID_KERNEL, IOS::PID_KERNEL,
                                                                from, to);
  };
  const std::string recovery = parent + "/orcarecover";
  const auto existing = player->GetMetadata(IOS::PID_KERNEL, IOS::PID_KERNEL, data);
  if (!existing && existing.error() != FS::ResultCode::NotFound)
    return failed("cannot inspect existing save");
  // An empty folder, as ES makes for a player without a save, holds nothing to recover. Only an
  // earlier recovery would stand in its way, at every start. The move below looks once more.
  bool empty = false;
  if (existing && !existing->is_file)
  {
    const auto inside = player->ReadDirectory(IOS::PID_KERNEL, IOS::PID_KERNEL, data);
    empty = inside && inside->empty();
  }
  std::string aside;
  if (existing && !empty)
  {
    // One place each, or a second damaged save would cost the player every new one from then on.
    // IOS allows twelve letters.
    for (int i = 0; i < 10 && aside.empty(); ++i)
    {
      const std::string place = i ? fmt::format("{}{}", recovery, i) : recovery;
      const auto prior = player->GetMetadata(IOS::PID_KERNEL, IOS::PID_KERNEL, place);
      if (!prior && prior.error() == FS::ResultCode::NotFound)
        aside = place;
    }
    if (aside.empty() || existing->is_file || UsableSave(player, title_id))
      return failed("existing save or recovery must be left intact");
    if (move(data, aside) != FS::ResultCode::Success)
      return failed("cannot preserve previous save");
    WARN_LOG_FMT(ROLLBACK, "Orca: saved previous title data with unusable banner in {}", aside);
  }
  const FS::ResultCode renamed = move(temp, data);
  if (renamed != FS::ResultCode::Success)
  {
    const auto live = player->GetMetadata(IOS::PID_KERNEL, IOS::PID_KERNEL, data);
    // Back to how it was, or the next try finds a changed original and gives up.
    if (existing && !empty && !live && live.error() == FS::ResultCode::NotFound)
      move(aside, data);
    return failed(fmt::format("rename {} to {}: {}", temp, data, renamed));
  }
  if (!UsableSave(player, title_id))
    return failed(fmt::format("no usable save at {} after the rename", data));
  return {Outcome::Kept, data};
}

const char* OrcaSessionSave::Unready(FS::HostFileSystem* fs) const
{
  if (!fs || fs->HostRoot() != m_session_root ||
      Common::RootUserPath(Common::FromWhichRoot::Configured) != m_player_root ||
      Common::RootUserPath(Common::FromWhichRoot::Session) != m_session_root ||
      !s_nand_redirects.empty() || !s_temp_nand_redirects.empty())
    return "changed boot or redirected storage";
  return nullptr;
}

// Null when this boot is no longer the one the save was tracked for.
static FS::HostFileSystem* TrackedFs()
{
  auto* ios = Core::System::GetInstance().GetIOS();
  return ios && ProjectPool() ? static_cast<FS::HostFileSystem*>(ios->GetFS().get()) : nullptr;
}

void OrcaSessionSave::Checkpoint()
{
  auto& system = Core::System::GetInstance();
  Checkpoint(TrackedFs(), system.GetCoreTiming().GetTicks(),
             system.GetSystemTimers().GetTicksPerSecond());
}

void OrcaSessionSave::Checkpoint(FS::HostFileSystem* fs, u64 now, u64 frequency)
{
  if (!m_storage || !m_writes || m_given || m_writes->Changes() == m_checked_changes ||
      now < m_next_try)
    return;
  // Asked every frame until the save has settled, and while a refused one can still become clean.
  // A first save has no earlier version of a file to fall back on.
  if (m_storage->Empty() ? m_writes->Refusal(now, frequency) : m_writes->Blocked(now, frequency))
    return;
  const auto start = std::chrono::steady_clock::now();
  const char* reason = Unready(fs);
  if (m_storage->Empty())
  {
    reason = Publish(fs, now, frequency, false) ? nullptr : "first save not kept";
  }
  else if (!reason)
  {
    if (!fs->FlushHostFiles())
      s_session_write_failed = true;
    fs->CloseHostFiles();
    reason = s_session_write_failed ?
                 "write, flush or close failed" :
                 m_storage->Checkpoint(m_writes->Loaded(), m_folder + "/Checked", m_writes->Unsure());
    fs->ReopenHostFiles();
  }
  const auto elapsed = std::chrono::steady_clock::now() - start;
  if (!reason)
    NOTICE_LOG_FMT(ROLLBACK, "Orca: Project+ save checked and set aside in {} ms",
                   std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
  else
    WARN_LOG_FMT(ROLLBACK, "Orca: Project+ save not set aside: {}", reason);
  // Each try reads the whole save, so not for ever.
  if (!reason || ++m_tries == 3)
  {
    m_checked_changes = m_writes->Changes();
    m_tries = 0;
  }
  else
  {
    m_next_try = now + 5 * frequency;
  }
}

std::string TakeSaveNotice()
{
  return s_orca_save ? s_orca_save->TakeNotice() : std::string{};
}

void CheckpointSessionSave()
{
  if (s_orca_save && Orca::ProgressWrites())
    s_orca_save->Checkpoint();
}

bool OrcaSessionSave::Publish(bool shutdown)
{
  auto& system = Core::System::GetInstance();
  return Publish(TrackedFs(), system.GetCoreTiming().GetTicks(),
                 system.GetSystemTimers().GetTicksPerSecond(), shutdown);
}

bool OrcaSessionSave::Publish(FS::HostFileSystem* fs, u64 now, u64 frequency, bool shutdown)
{
  if (!m_storage || !m_writes || !m_title || m_given || (!shutdown && !m_storage->Empty()))
    return false;
  const auto start = std::chrono::steady_clock::now();
  const char* reason = Unready(fs);
  if (!reason)
  {
    // A forced host close cannot substitute for an IOS close from the game.
    if (!fs->FlushHostFiles())
      s_session_write_failed = true;
    fs->CloseHostFiles();
    reason = PublishClosed(fs, now, frequency, shutdown);
    if (shutdown)
      reason = CheckLive(reason, now, frequency);
    fs->ReopenHostFiles();
  }
  if (reason)
    WARN_LOG_FMT(ROLLBACK, "Orca: Project+ save refused: {}", reason);
  if (shutdown)
    Finish(reason);
  const auto elapsed = std::chrono::steady_clock::now() - start;
  NOTICE_LOG_FMT(ROLLBACK, "Orca: Project+ save checked in {} ms",
                 std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
  return !reason;
}

const char* OrcaSessionSave::PublishClosed(FS::HostFileSystem* fs, u64 now, u64 frequency,
                                           bool shutdown)
{
  const char* const refusal =
      s_session_write_failed ? "write, flush or close failed" :
      m_storage->Empty()     ? m_writes->Refusal(now, frequency, !shutdown) :
                               m_writes->Blocked(now, frequency, !shutdown, shutdown);
  if (refusal)
  {
    // What came after the last checked copy is unsure. The copy itself is not.
    if (shutdown && m_storage->HasCheckpoint())
    {
      if (const char* reason = m_storage->Publish(m_writes->Loaded(), {}, true))
        WARN_LOG_FMT(ROLLBACK, "Orca: the checked Project+ save waits for the next start: {}", reason);
      else
        NOTICE_LOG_FMT(ROLLBACK, "Orca: kept the Project+ save set aside before the refused one");
    }
    return refusal;
  }
  const auto flush = [&](const std::string& path) {
    return Orca::PPlusSave::Flush(m_player_root + path);
  };
  const auto first = [&] {
    const auto player = FS::MakeFileSystem(FS::Location::Configured);
    return player &&
           Keep(fs, player.get(), *m_title, flush).outcome == KeepSaveResult::Outcome::Kept;
  };
  const auto unsure = m_writes->Unsure();
  const char* const reason = m_storage->Publish(m_writes->Loaded(), first, false, unsure);
  if (!reason && !shutdown)
  {
    m_writes->FirstKept();
    // From here on the run began with a save. A crash that damages it finds the same one here.
    if (!m_storage->Claim(m_claim, m_folder))
      WARN_LOG_FMT(ROLLBACK, "Orca: a crash of this run would leave its Project+ save behind");
  }
  // The save is clean and only its way to the disk is blocked. The next start tries once more.
  if (reason && shutdown && !m_storage->Empty())
    m_storage->Checkpoint(m_writes->Loaded(), m_folder + "/Checked", unsure);
  return reason;
}

// Before this run's folder goes: something else may have cost the player the save on disk.
const char* OrcaSessionSave::CheckLive(const char* reason, u64 now, u64 frequency)
{
  using OnDisk = Orca::PPlusSave::OnDisk;
  // This run was refused and has nothing to put back. But a crashed one can, or the previous save,
  // if the next start doesn't take the missing save for one that the player removed.
  if (m_storage->GoneUnsaved())
    Orca::PPlusSave::SetNotice(m_live, Orca::PPlusSave::Notice::New);
  const OnDisk live = m_storage->LiveNow();
  if (live == OnDisk::Good)
    return reason;
  const bool clean = !s_session_write_failed && (m_writes->Loaded() || m_storage->Created()) &&
                     !m_writes->Blocked(now, frequency, false, true);
  // Before anything moves: without it the next start takes a missing save for one the player
  // removed, should this one end in between.
  using Notice = Orca::PPlusSave::Notice;
  const Notice before = Orca::PPlusSave::DueNotice(m_live);
  if (live == OnDisk::Missing)
    Orca::PPlusSave::SetNotice(m_live, Notice::New);
  if (live != OnDisk::Unknown && m_storage->Restore(clean, m_writes->Unsure()))
  {
    if (live == OnDisk::Missing)
      Orca::PPlusSave::ResetNotice(m_live, before);
    WARN_LOG_FMT(ROLLBACK, "Orca: the Project+ save on disk was lost and is back from this run");
    return clean ? nullptr : reason;
  }
  WARN_LOG_FMT(ROLLBACK, "Orca: the Project+ save on disk is lost or can't be read");
  m_keep_folder = true;
  return reason;
}

// Last: what ShutdownWiiRoot leaves for the next start, and what the player is told then.
void OrcaSessionSave::Finish(const char* refused)
{
  s_claim = std::move(m_claim);
  s_live_save = m_live;
  s_keep_checked = m_storage->CheckedWaits() || m_keep_folder;
  if (m_save_waits)
    return;  // only an empty new save, which nobody wants
  // Nothing of the player's is lost when the game wrote nothing, or never got past its first save.
  // Also asked after a success: an unsure file was left out then.
  if (!(m_writes->Written() || s_session_write_failed) || !m_writes->SawMenu() ||
      !m_storage->Unsaved(m_writes->Unsure()))
    return;
  if (!refused)
    WARN_LOG_FMT(ROLLBACK, "Orca: Project+ save kept without its newest, unsure part");
  // First the notice. On a full disk it may not fit, and once the data is aside nobody would know
  // of it. Then the whole folder stays, and the next start puts it aside and says so. Without its
  // claim no start would look into it.
  if (!Orca::PPlusSave::SetNotice(m_live, Orca::PPlusSave::Notice::Lost) && s_claim.IsOpen())
  {
    WARN_LOG_FMT(ROLLBACK, "Orca: no notice of the lost Project+ changes could be written");
    s_keep_checked = true;
    return;
  }
  s_retain_private_root = true;
  s_refused_data = m_session_root + Common::GetTitleDataPath(*m_title);
}

bool KeepFirstSessionSave(const char* when)
{
  if (s_orca_save && s_orca_save->Tracking())
    return s_orca_save->Publish(false);
  // Orca: the first start asks to create a save in the session NAND, which is thrown away. Keep
  // the player's new save in their own NAND, once, so later sessions seed it and never ask again.
  // Called at safe points only (the first match start, a clean shutdown), when the game has long
  // finished writing it.
  if (!s_orca_save || !Orca::SessionActive() || !Orca::SeedSessionSave())
    return false;
  const Orca::Profile* profile = Orca::ActiveProfile();
  const u64 title_id = profile && profile->save_title ? *profile->save_title :
                                                        SConfig::GetInstance().GetTitleID();
  auto& system = Core::System::GetInstance();
  if (!system.GetIOS())
    return false;
  const auto session_fs = system.GetIOS()->GetFS();
  const auto configured_fs = FS::MakeFileSystem(FS::Location::Configured);
  if (!session_fs || !configured_fs)
    return false;
  const KeepSaveResult result = s_orca_save->Keep(session_fs.get(), configured_fs.get(), title_id);
  switch (result.outcome)
  {
  case KeepSaveResult::Outcome::Kept:
    NOTICE_LOG_FMT(ROLLBACK, "Orca: kept the new save {:016x} in the player's NAND ({})", title_id,
                   when);
    return true;
  case KeepSaveResult::Outcome::NothingToKeep:
    NOTICE_LOG_FMT(ROLLBACK, "Orca: no new save {:016x} to keep ({}): {}", title_id, when,
                   result.detail);
    return false;
  case KeepSaveResult::Outcome::Failed:
  default:
    WARN_LOG_FMT(ROLLBACK, "Orca: couldn't keep the new save {:016x} ({}): {}", title_id, when,
                 result.detail);
    return false;
  }
}
}  // namespace Core
