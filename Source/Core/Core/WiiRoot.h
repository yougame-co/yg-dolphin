// Copyright 2016 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"

#include "Common/CommonTypes.h"
#include "DiscIO/RiivolutionPatcher.h"

class BootSessionData;

namespace IOS::HLE::FS
{
class FileSystem;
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
bool TrackWiiSaveWriter(const std::string& root, const std::string& path, bool writing);
void ShutdownWiiRoot();

bool WiiRootIsInitialized();
bool WiiRootIsTemporary();

void BackupWiiSettings();
void RestoreWiiSettings(RestoreReason reason);

// Load exactly the synced titles and remember the host's starting saves until cleanup.
void SeedNetplayWiiSaves(IOS::HLE::FS::FileSystem* source, IOS::HLE::FS::FileSystem* session,
                         const BootSessionData& boot_session_data);

// Initialize or clean up the filesystem contents.
void InitializeWiiFileSystemContents(
    std::optional<DiscIO::Riivolution::SavegameRedirect> save_redirect,
    const BootSessionData& boot_session_data);
void CleanUpWiiFileSystemContents(const BootSessionData& boot_session_data);

const std::vector<IOS::HLE::FS::NandRedirect>& GetActiveNandRedirects();

// Orca: copies a save the game created in the session NAND into the player's own NAND, when that
// has no usable one. Call between frames at a safe point (`when` names it in the log). True if
// it copied.
bool KeepFirstSessionSave(const char* when);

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
KeepSaveResult KeepSessionSave(IOS::HLE::FS::FileSystem* session,
                               IOS::HLE::FS::FileSystem* player, u64 title_id);

// Orca: a title's save in the configured NAND (the player's own) as Orca::SaveFiles
// (Orca/Profile.h): empty with no save, nullopt if part of it can't be read.
std::optional<std::vector<std::pair<std::string, std::vector<u8>>>>
ReadConfiguredSave(u64 title_id);
}  // namespace Core
