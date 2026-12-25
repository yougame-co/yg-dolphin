// Copyright 2016 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <string>
#include <vector>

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
class System;

enum class RestoreReason
{
  EmulationEnd,
  CrashRecovery,
};

bool InitializeWiiRoot(bool use_temporary, u64 netplay_title = 0);
// A failed host write on this boot's NAND disqualifies it even after an IOS reload.
void RecordWiiWriteFailure(const std::string& root);
bool TrackWiiSaveWriter(const std::string& root, const std::string& path, bool writing);
// A save's file was created, or moved in finished from another folder.
void NoteWiiSavePlaced(const std::string& root, const std::string& path);
// The game has written its main save and not closed it yet.
bool WiiSaveOpen();
// Before a join stops the host's game: put its save back now, while the CPU is
// paused. False means that the game must go on, because its save is only here.
bool KeepWiiSavesForJoin();
// All of it, as the step in the pause: still no save under way, then the Wii save and the cards.
bool KeepSavesForJoin(System& system);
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
}  // namespace Core
