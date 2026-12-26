// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <string>

#include "Common/CommonTypes.h"

namespace File
{
class IOFile;
}

namespace Orca::Netplay
{
// Owned by the server, including across the stop/reboot of a mid-game join.
class GuestHistory
{
public:
  void AdmitGuest() { m_admitted = true; }
  bool EverAdmitted() const { return m_admitted.load(); }

private:
  std::atomic<bool> m_admitted{false};
};

// The app driver binds only its own host, before starting Core, and unbinds after Core shutdown.
// Guests, regular Dolphin and rollback sessions have no binding.
using SaveWarning = void (*)(const std::string&);
void SetSaveHost(const GuestHistory* host, SaveWarning warn = nullptr);
// Only the app's explicit host quit requests an early card flush. A rejoin
// also stops the core, but must follow the existing restart path.
bool RequestHostQuit();
SaveWarning HostQuitReporter();
void WarnSaveFailed();
bool SoloHost();
bool InListing(const std::string& path);
// All bytes of a regular file. nullopt, never an empty text, when its size or its bytes can't be
// read: an empty save file means something else than one that nobody can read just now.
std::optional<std::string> ReadWhole(const std::string& path);
// Whether this user folder is one listing's own: <...>/user-listings/<listing>, as the app makes it
// for a sandboxed run (desktop/src/orca-user.ts). Every other run shares orca/user with all games.
// False when in doubt.
bool OwnListingFolder(const std::string& user);

// Disc title IDs, ignoring the region byte. Mario Kart Wii uses 00010004.
constexpr bool SoloSaveTitle(u64 title)
{
  return (title >> 8) == 0x00010004524d43 || (title >> 8) == 0x0001000053544b;
}

std::optional<std::string> BeginWiiSession();
void EndWiiSession(const std::string& directory);

// One Wii title's data directory. Record what was actually loaded, before
// play starts. Never infer that an unreadable save is missing.
class SoloSave
{
public:
  using Writer = bool (*)(const std::string&, std::span<const u8>);
  static bool Write(const std::string& path, std::span<const u8> bytes);
  static bool SyncAndClose(File::IOFile& file);
  using CardDeadline = std::chrono::steady_clock::time_point;
  using CardRename = bool (*)(const std::string&, const std::string&);
  static CardDeadline CardRetryLimit()
  {
    return std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
  }
  static bool WriteCardFile(const std::string& path, std::span<const u8> bytes,
                            CardDeadline until = CardRetryLimit(), CardRename rename = nullptr);
  static bool RetireCardFile(const std::string& path, CardDeadline until);
  using Installer = bool (*)(const std::filesystem::path&, const std::filesystem::path&, bool);
  static bool Install(const std::filesystem::path& stage, const std::filesystem::path& live,
                      bool exists);
  static bool InstallHistory(const std::filesystem::path& source, const std::filesystem::path& target,
                             Installer install = Install);
  explicit SoloSave(std::string path, Writer write = Write, Installer install = Install);
  bool CheckWiiSeed(const std::string& session, bool copied);
  void KeepWii(u64 title, const std::string& session) const;

private:
  struct Entry
  {
    std::optional<u64> digest;  // No digest for directories.
    u64 size = 0;
    bool blank = false;
    std::filesystem::file_time_type modified{};
    bool operator==(const Entry&) const = default;
  };
  using Image = std::map<std::filesystem::path, Entry>;
  static std::optional<Image> Read(const std::string& path, bool normalize_banner = false);
  bool Copy(const std::filesystem::path& from, const std::filesystem::path& to,
            const Image& image) const;
  static bool SameContents(const Image& a, const Image& b);
  void Publish(const Image& next, const std::string& session) const;

  Writer m_write;
  Installer m_install;
  std::string m_path;
  std::optional<Image> m_original;
  Image m_seed;
};
}  // namespace Orca::Netplay
