// Copyright 2016 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"
#include "Common/IOFile.h"
#include "Core/Orca/PPlusSave.h"
#include "DiscIO/RiivolutionPatcher.h"

class BootSessionData;

namespace IOS::HLE::FS
{
class FileSystem;
class HostFileSystem;
struct NandRedirect;
}

namespace Core
{
enum class RestoreReason
{
  EmulationEnd,
  CrashRecovery,
};

class System;

bool WantsTemporaryWiiRoot(System& system);
bool InitializeWiiRoot(bool use_temporary, u64 netplay_title = 0);
// A failed host write on this boot's NAND disqualifies it even after an IOS reload.
void RecordWiiWriteFailure(const std::string& root);
// CPU thread: the same sticky failure that rules out publication on this boot.
bool WiiSessionWriteFailed();
bool TrackWiiSaveWriter(const std::string& root, const std::string& path, bool writing);
void ShutdownWiiRoot();

bool WiiRootIsInitialized();
bool WiiRootIsTemporary();

void BackupWiiSettings();
void RestoreWiiSettings(RestoreReason reason);

// Load exactly the synced titles and remember the host's starting saves until cleanup.
void SeedNetplayWiiSaves(IOS::HLE::FS::FileSystem* source, IOS::HLE::FS::FileSystem* session,
                         const BootSessionData& boot_session_data);

// Owned by the boot, independent of IOS reloads, snapshots and the next queued seed.
struct KeepSaveResult;
class OrcaSessionSave
{
public:
  void Seed(IOS::HLE::FS::FileSystem* player, IOS::HLE::FS::FileSystem* session, u64 title,
            bool track_progress = false);
  bool Tracking() const { return m_storage.has_value(); }
  bool Publish(bool shutdown);
  // Between frames, offline: the last clean save, checked and set aside before a match can spoil
  // the session's. A new player's first save goes straight to their own folder.
  void Checkpoint();
  // The same two without a Core::System (unit tests call them).
  bool Publish(IOS::HLE::FS::HostFileSystem* fs, u64 now, u64 frequency, bool shutdown);
  void Checkpoint(IOS::HLE::FS::HostFileSystem* fs, u64 now, u64 frequency);
  // One line for the player about their save, once. Empty: nothing to say.
  std::string TakeNotice();
  // `flush`: see KeepSessionSave.
  KeepSaveResult Keep(IOS::HLE::FS::FileSystem* session, IOS::HLE::FS::FileSystem* player,
                      u64 title, const std::function<bool(const std::string&)>& flush = {}) const;

private:
  std::optional<u64> m_title;
  bool m_given = false;
  std::optional<Orca::PPlusSave> m_storage;
  std::optional<Orca::PPlusWrites> m_writes;
  const char* Unready(IOS::HLE::FS::HostFileSystem* fs) const;
  const char* PublishClosed(IOS::HLE::FS::HostFileSystem* fs, u64 now, u64 frequency,
                            bool shutdown);
  const char* CheckLive(const char* reason, u64 now, u64 frequency);
  void Finish(const char* refused);
  // The session's own folder, and the player's own save on the host.
  std::string m_folder, m_live;
  std::string m_session_root, m_player_root;
  std::string m_notice;
  std::string m_also;  // the next one, right after it
  bool m_notice_due = false;  // it is the one on disk, which goes once the player has seen it
  File::IOFile m_claim;
  u64 m_checked_changes = 0, m_next_try = 0;
  int m_tries = 0;
  bool m_save_waits = false;   // see PPlusSave::Waits
  bool m_keep_folder = false;  // for the next start, which may have to put the save back
};

// Initialize or clean up the filesystem contents.
void InitializeWiiFileSystemContents(
    std::optional<DiscIO::Riivolution::SavegameRedirect> save_redirect,
    const BootSessionData& boot_session_data, OrcaSessionSave& save);
void CleanUpWiiFileSystemContents(const BootSessionData& boot_session_data);

const std::vector<IOS::HLE::FS::NandRedirect>& GetActiveNandRedirects();

// Orca: copies a save the game created in the session NAND into the player's own NAND, when that
// has no usable one. Call between frames at a safe point (`when` names it in the log). True if
// it copied.
bool KeepFirstSessionSave(const char* when);
// Orca: OrcaSessionSave::Checkpoint of the running boot. Costs nothing when the save is unchanged.
void CheckpointSessionSave();
// Orca: OrcaSessionSave::TakeNotice of the running boot.
std::string TakeSaveNotice();

// Orca: what KeepSessionSave did. `detail` says why there was nothing to keep, or which step
// failed and with what result code and path.
struct KeepSaveResult
{
  enum class Outcome
  {
    Kept,
    NothingToKeep,
    Failed,
  };
  Outcome outcome;
  std::string detail;
};

// Orca: the copy behind KeepFirstSessionSave, with no Core::System (unit tests call it). Copies
// `title_id`'s save from `session` into `player` only when `session` has a usable save and
// `player` has none. The copy goes to a folder beside the save and is renamed into place, so a
// kill mid-copy never leaves a half save in `player`.
// `flush` gets that folder's NAND path before the rename. False stops the keep.
KeepSaveResult KeepSessionSave(IOS::HLE::FS::FileSystem* session,
                               IOS::HLE::FS::FileSystem* player, u64 title_id,
                               const std::function<bool(const std::string&)>& flush = {});

// Orca: a title's save in the configured NAND (the player's own) as Orca::SaveFiles
// (Orca/Profile.h): empty with no save, nullopt if part of it can't be read.
std::optional<std::vector<std::pair<std::string, std::vector<u8>>>>
ReadConfiguredSave(u64 title_id);
}  // namespace Core
