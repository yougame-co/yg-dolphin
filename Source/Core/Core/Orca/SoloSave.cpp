// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/SoloSave.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <Windows.h>
#include <io.h>
#include <ktmw32.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#include <fmt/format.h>
#include <xxh3.h>

#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Common/Random.h"
#include "Common/ScopeGuard.h"
#include "Common/StringUtil.h"

namespace Orca::Netplay
{
namespace fs = std::filesystem;
namespace
{
const GuestHistory* s_host = nullptr;
std::atomic<SaveWarning> s_warn{nullptr};
std::atomic<bool> s_host_quitting{false};

// After a successful replacement, where did the OS put the previous live save?
fs::path Displaced(const fs::path& stage)
{
#ifdef _WIN32
  auto old = stage;
  old += L".old";
  return old;
#else
  return stage;
#endif
}
}  // namespace

static std::optional<std::string> CreateSaveDirectory(const std::string& prefix)
{
  // The filesystem arbitrates collisions, including with other processes and crash remnants.
  for (int attempt = 0; attempt < 8; ++attempt)
  {
    const auto path = fmt::format("{}-{:08x}", prefix, Common::Random::GenerateValue<u32>());
    std::error_code ec;
    if (fs::create_directory(StringToPath(path), ec))
      return path;
    if (ec && ec != std::errc::file_exists)
      break;
  }
  return std::nullopt;
}

// A session owns only the directory it created. Killed engines' directories
// are deliberately left alone until a separate recovery policy can validate them.
static bool s_preserve_session = false;

std::optional<std::string> BeginWiiSession()
{
  s_preserve_session = false;
  if (auto directory = CreateSaveDirectory(File::GetUserPath(D_USER_IDX) + "WiiSession"))
    return directory;
  // The listing may be read-only. Still give this boot a private temporary
  // NAND. Never displace another process's shared WiiSession as a fallback.
  const auto temp = File::CreateTempDir();
  if (temp.empty())
    return std::nullopt;
  WARN_LOG_FMT(CORE, "Listing storage unavailable. Using temporary Wii session");
  return temp;
}

void EndWiiSession(const std::string& directory)
{
  const auto root = StringToPath(directory);
  if (!s_preserve_session)
  {
    std::error_code ec;
    fs::remove_all(root, ec);
    return;
  }
  if (!PathToString(root.filename()).starts_with("WiiSession-"))
    return;  // Retain a failed fallback session where it was created.
  const auto recovery = root.parent_path() /
                        ("WiiRecovery-" + PathToString(root.filename()).substr(11));
  SoloSave::Install(root, recovery, false);
}

// Never use IOS Rename here: it deletes a nonempty destination before moving the source.
// The old directory stays reachable until the single commit, even on process termination.
bool SoloSave::Install(const fs::path& stage, const fs::path& live, bool exists)
{
#ifdef _WIN32
  if (!exists)
    return MoveFileExW(stage.c_str(), live.c_str(), MOVEFILE_WRITE_THROUGH);
  // Keep the displaced title directory in the same transaction as the install.
  HANDLE tx = CreateTransaction(nullptr, nullptr, 0, 0, 0, 0, nullptr);
  if (tx == INVALID_HANDLE_VALUE)
    return false;
  Common::ScopeGuard close([&] { CloseHandle(tx); });
  const auto retired = Displaced(stage);
  return MoveFileTransactedW(live.c_str(), retired.c_str(), nullptr, nullptr, 0, tx) &&
         MoveFileTransactedW(stage.c_str(), live.c_str(), nullptr, nullptr, 0, tx) &&
         CommitTransaction(tx);
#elif defined(__APPLE__)
  return renamex_np(stage.c_str(), live.c_str(), exists ? RENAME_SWAP : RENAME_EXCL) == 0;
#elif defined(__linux__)
  return renameat2(AT_FDCWD, stage.c_str(), AT_FDCWD, live.c_str(),
                   exists ? RENAME_EXCHANGE : RENAME_NOREPLACE) == 0;
#else
  return false;
#endif
}

// Card history has an exclusive listing lock and a fresh destination name.
// Never use this fallback to publish a Wii title over a live directory.
bool SoloSave::InstallHistory(const fs::path& source, const fs::path& target, Installer install)
{
  if (install(source, target, false))
    return true;
  std::error_code ec;
  if (fs::symlink_status(target, ec).type() != fs::file_type::not_found ||
      (ec && ec != std::errc::no_such_file_or_directory))
    return false;
  fs::rename(source, target, ec);
  return !ec;
}

void SetSaveHost(const GuestHistory* host, SaveWarning warn)
{
  s_host_quitting = false;
  s_host = host;
  s_warn = warn;
}

bool RequestHostQuit()
{
  if (!s_host)
    return false;
  s_host_quitting = true;
  return true;
}

SaveWarning HostQuitReporter()
{
  return s_host_quitting ? s_warn.load() : nullptr;
}

void WarnSaveFailed()
{
  // Send one line per host.
  if (!SoloHost())
    return;
  s_preserve_session = true;
  if (const auto warn = s_warn.exchange(nullptr))
    warn("save_failed");
}

bool SoloHost()
{
  return s_host && !s_host->EverAdmitted();
}

bool SoloSave::Write(const std::string& path, std::span<const u8> bytes)
{
  File::IOFile file(path, "wb");
  return file && (bytes.empty() || file.WriteBytes(bytes.data(), bytes.size())) && SyncAndClose(file);
}

bool SoloSave::SyncAndClose(File::IOFile& file)
{
  if (!file.Flush())
    return false;
#ifdef _WIN32
  return _commit(_fileno(file.GetHandle())) == 0 && file.Close();
#else
  return fsync(fileno(file.GetHandle())) == 0 && file.Close();
#endif
}

// Normalized DOS names from GetFinalPathNameByHandleW are unavailable inside
// the Windows AppContainer (see BootAudit). Check containment lexically and
// inspect each existing component without following links, starting at the
// listing itself. Its parent need not be accessible to this process.
bool InListing(const std::string& path)
{
  const auto& user = File::GetUserPath(D_USER_IDX);
  if (user.empty() || path.empty())
    return false;
  std::error_code ec;
  auto root = fs::absolute(StringToPath(user), ec).lexically_normal();
  if (ec || root.empty())
    return false;
  if (!root.has_filename())
    root = root.parent_path();
  const auto target = fs::absolute(StringToPath(path), ec);
  if (ec)
    return false;
  for (const auto& part : target)
  {
    if (part == "..")
      return false;
  }
  const auto relative = target.lexically_normal().lexically_relative(root);
  if (relative.empty() || relative == "." || *relative.begin() == "..")
    return false;
  auto it = relative.begin();
  for (;;)
  {
#ifdef _WIN32
    // symlink_status alone may report a junction as a plain directory.
    const auto attributes = GetFileAttributesW(root.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES)
    {
      const auto error = GetLastError();
      return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
    }
    if (attributes & FILE_ATTRIBUTE_REPARSE_POINT)
      return false;
#else
    const auto status = fs::symlink_status(root, ec);
    if (ec == std::errc::no_such_file_or_directory)
      return true;
    if (ec || fs::is_symlink(status))
      return false;
#endif
    if (it == relative.end())
      return true;
    root /= *it++;
  }
}

std::optional<std::string> ReadWhole(const std::string& path)
{
  File::IOFile file(path, "rb");
  const auto size = file.GetSizeOnDisk();
  if (!size)
    return std::nullopt;
  std::string text(*size, '\0');
  if (!file.ReadBytes(text.data(), text.size()))
    return std::nullopt;
  return text;
}

bool OwnListingFolder(const std::string& user)
{
  auto path = StringToPath(user);
  if (!path.has_filename())
    path = path.parent_path();  // it ended with a separator
  // As the app writes it, also on Windows. Anything it wouldn't write is in doubt.
  if (!path.is_absolute() || path.parent_path().filename() != "user-listings" ||
      PathToString(path.filename()).starts_with('.') ||
      std::any_of(path.begin(), path.end(), [](const fs::path& part) { return part == ".."; }))
    return false;
#ifdef _WIN32
  // As in InListing. Inside the sandbox nobody may ask about the parent. The app has done that.
  const auto attributes = GetFileAttributesW(path.c_str());
  const auto parent = GetFileAttributesW(path.parent_path().c_str());
  return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) &&
         !(attributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
         (parent == INVALID_FILE_ATTRIBUTES || !(parent & FILE_ATTRIBUTE_REPARSE_POINT));
#else
  std::error_code ec;
  return fs::symlink_status(path, ec).type() == fs::file_type::directory &&
         !fs::is_symlink(fs::symlink_status(path.parent_path(), ec));
#endif
}

static bool RenameCard(const std::string& source, const std::string& target,
                       SoloSave::CardDeadline until, SoloSave::CardRename rename)
{
  for (;;)
  {
    if (InListing(source) && InListing(target) && rename(source, target))
      return true;
    const auto now = std::chrono::steady_clock::now();
    if (now >= until)
      return false;
    std::this_thread::sleep_until(std::min(until, now + std::chrono::milliseconds(50)));
  }
}

static bool MatchesCardFile(const std::string& path, std::span<const u8> bytes)
{
  File::IOFile file(path, "rb");
  std::vector<u8> check(bytes.size());
  return file && file.GetSizeOnDisk() == bytes.size() &&
         file.ReadBytes(check.data(), check.size()) && file.Close() &&
         std::ranges::equal(bytes, check);
}

// Storage may allow a direct write but not a new directory or a rename.
// Protect the previous bytes across truncation, disk-full and failed readback.
static bool WriteCardInPlace(const std::string& path, std::span<const u8> bytes)
{
  if (!InListing(path))
    return false;
  std::error_code ec;
  std::string backup;
  if (fs::exists(StringToPath(path), ec))
  {
    if (!fs::is_regular_file(fs::symlink_status(StringToPath(path), ec)) || ec)
      return false;
    backup = path + fmt::format(".orca-before-{:08x}", Common::Random::GenerateValue<u32>());
    const auto old = ReadWhole(path);
    if (!old || !InListing(backup))
      return false;
    File::IOFile copy(backup, "wbx");
    if (!copy || !copy.WriteBytes(old->data(), old->size()) || !SoloSave::SyncAndClose(copy) ||
        ReadWhole(backup) != old)
      return false;
  }
  if (ec || !InListing(path) || !SoloSave::Write(path, bytes) || !MatchesCardFile(path, bytes))
    return false;
  if (!backup.empty())
    File::Delete(backup);
  return true;
}

bool SoloSave::WriteCardFile(const std::string& path, std::span<const u8> bytes,
                             CardDeadline until, CardRename rename)
{
  if (bytes.empty() || !InListing(path))
    return false;
  const auto work = CreateSaveDirectory(PathToString(StringToPath(path).parent_path() / ".orca-gci"));
  if (!work)
    return WriteCardInPlace(path, bytes);
  Common::ScopeGuard cleanup([&] {
    std::error_code ec;
    fs::remove_all(StringToPath(*work), ec);
  });
  const auto stage = *work + "/save";
  if (!Write(stage, bytes) || !MatchesCardFile(stage, bytes))
    return false;
  if (RenameCard(stage, path, until, rename ? rename : File::RenameSync) ||
      WriteCardInPlace(path, bytes))
    return true;
  cleanup.Dismiss();
  WARN_LOG_FMT(CORE, "Cannot replace card file. Kept checked recovery copy");
  return false;
}

bool SoloSave::RetireCardFile(const std::string& path, CardDeadline until)
{
  auto retired = path + ".deleted";
  if (File::Exists(retired))
    retired += fmt::format("-{:08x}", Common::Random::GenerateValue<u32>());
  if (File::Exists(retired))
    return false;
  // An explicitly configured custom card retains Dolphin's rename behavior.
  if (!InListing(path))
    return File::Rename(path, retired);
  return RenameCard(path, retired, until, File::RenameSync);
}

SoloSave::SoloSave(std::string path, Writer write, Installer install)
    : m_write(write), m_install(install), m_path(std::move(path))
{
  if (InListing(m_path))
    m_original = Read(m_path);
}

std::optional<SoloSave::Image> SoloSave::Read(const std::string& path, bool normalize_banner)
{
  const fs::path root = StringToPath(path);
  std::error_code ec;
  const auto type = fs::symlink_status(root, ec);
  if (type.type() == fs::file_type::not_found)
    return Image{};
  if (ec)
    return std::nullopt;

  Image image;
  const auto add = [&](const fs::path& name, fs::file_status status) {
    if (ec || (!fs::is_regular_file(status) && !fs::is_directory(status)))
      return false;
    const auto relative = name == root ? fs::path{} : name.lexically_relative(root);
    auto& entry = image[relative];
    entry.modified = fs::last_write_time(name, ec);
    if (ec || fs::is_directory(status))
      return !ec;

    File::IOFile file(PathToString(name), "rb");
    const auto size = file.GetSizeOnDisk();
    if (!size || *size > 512 * 1024 * 1024)  // A Wii NAND is 512 MiB.
      return false;
    std::vector<u8> bytes(*size);
    if (!file.ReadBytes(bytes.data(), bytes.size()) || file.GetSizeOnDisk() != size)
      return false;
    // WiiSave::ReadHeader clears the no-copy flag when seeding. This alone isn't progress.
    if (normalize_banner && relative == "banner.bin" && bytes.size() >= 8)
      bytes[7] &= ~1;
    entry.size = *size;
    entry.blank = std::ranges::none_of(bytes, [](u8 b) { return b != 0 && b != 0xff; });
    entry.digest = XXH3_64bits(bytes.data(), bytes.size());
    return true;
  };
  if (!add(root, type))
    return std::nullopt;
  if (fs::is_directory(type))
  {
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
    {
      if (!add(it->path(), it->symlink_status(ec)))
        return std::nullopt;
    }
    if (ec)
      return std::nullopt;
  }
  return image;
}

bool SoloSave::SameContents(const Image& a, const Image& b)
{
  return std::ranges::equal(a, b, [](const auto& x, const auto& y) {
    return x.first == y.first && x.second.size == y.second.size && x.second.digest == y.second.digest;
  });
}

bool SoloSave::CheckWiiSeed(const std::string& session, bool copied)
{
  auto seed = Read(session);
  if (!m_original || !seed)
    return false;
  // Missing or empty data directories are normal at first boot. An incomplete seed must
  // never allow a new game to overwrite an existing save, even if WiiSave skipped a file.
  if (!m_original->empty() && m_original->begin()->second.digest)
    return false;
  if (m_original->size() > 1)
  {
    const auto expected = Read(m_path, true);
    if (!copied || !expected || !SameContents(*expected, *seed))
      return false;
  }
  else if (seed->size() > 1)
  {
    return false;
  }
  m_seed = std::move(*seed);
  return true;
}

void SoloSave::KeepWii(u64 title, const std::string& session) const
{
  if (!m_original || !SoloHost() || !SoloSaveTitle(title))
    return;
  const auto next = Read(session);
  if (!next)
  {
    ERROR_LOG_FMT(CORE, "Solo save: cannot read title {:016x}", title);
    return WarnSaveFailed();
  }
  // A different nonempty file (e.g. a replay) cannot vouch for a lost licence file.
  for (const auto& [name, old] : *m_original)
  {
    if (!old.digest)
      continue;
    const auto found = next->find(name);
    if (found == next->end() || !found->second.digest || found->second.size < old.size)
    {
      WARN_LOG_FMT(CORE, "Solo save: missing or truncated file for {:016x}", title);
      return WarnSaveFailed();
    }
  }
  if (SameContents(*next, m_seed) || SameContents(*next, *m_original))
    return;
  // A banner and an unrelated file do not prove the game finished its first save.
  const auto banner = next->find("banner.bin");
  const auto data = next->find((title >> 8) == 0x00010004524d43 ? "rksys.dat" : "backup.bin");
  if (banner == next->end() || !banner->second.digest || banner->second.blank ||
      data == next->end() || !data->second.digest || data->second.blank)
  {
    WARN_LOG_FMT(CORE, "Solo save refused: missing or blank banner or main save");
    return WarnSaveFailed();
  }
  if (const auto send = s_warn.load())
    send("saving");
  Publish(*next, session);
}

// Copy only paths in the checked image, parents first. Check short reads, writes and flushes
// as well as re-reading the finished tree before the commit.
bool SoloSave::Copy(const fs::path& from, const fs::path& to, const Image& image) const
{
  for (const auto& [name, entry] : image)
  {
    const auto dest = name.empty() ? to : to / name;
    if (!entry.digest)
    {
      std::error_code ec;
      if (!fs::create_directory(dest, ec))
        return false;
      continue;
    }
    File::IOFile source(PathToString(name.empty() ? from : from / name), "rb");
    std::vector<u8> bytes(entry.size);
    if (!source || !source.ReadBytes(bytes.data(), bytes.size()) ||
        !m_write(PathToString(dest), bytes))
      return false;
  }
  return true;
}

void SoloSave::Publish(const Image& next, const std::string& session) const
{
  if (!SoloHost() || !m_original || SameContents(*m_original, next))
    return;

  const auto fail = [&](const char* reason) {
    WarnSaveFailed();
    WARN_LOG_FMT(CORE, "Solo save: {}. Keeping the previous save", reason);
  };
  const fs::path live = StringToPath(m_path);
  std::error_code ec;
  if (!InListing(m_path))
    return fail("save path changed");
  fs::create_directories(live.parent_path(), ec);
  if (ec)
    return fail("cannot create parent");
  // Serialize Orca publishers through backup rotation. Windows opens for exclusive write.
  // The OS releases the lock on process exit, even after a crash.
  if (!InListing(m_path + ".orca-lock"))
    return fail("invalid lock path");
  File::IOFile lock(m_path + ".orca-lock", "ab");
  if (!lock)
    return fail("cannot lock");
#ifndef _WIN32
  if (flock(fileno(lock.GetHandle()), LOCK_EX | LOCK_NB) != 0)
    return fail("another writer is active");
#endif
  const auto unchanged = [&] { return InListing(m_path) && Read(m_path) == m_original; };
  if (!unchanged())
    return fail("player save changed or unreadable since boot");

  const auto directory = CreateSaveDirectory(m_path + ".orca-recovery");
  if (!directory)
    return fail("cannot prepare staging directory");
  const auto work = StringToPath(*directory);
  Common::ScopeGuard cleanup([&] {
    fs::remove_all(work, ec);
    if (ec)
      WARN_LOG_FMT(CORE, "Solo save: couldn't clear staging directory");
  });
  const auto stage = work / "save";
  if (!Copy(StringToPath(session), stage, next))
    return fail("staging write failed");
  const auto check = Read(PathToString(stage));
  if (!check || !SameContents(*check, next))
    return fail("staging copy or verification failed");

  if (!unchanged())
    return fail("player save changed or unreadable during copy");
  if (!SoloHost())
    return;

  // Never emulate exchange with two ordinary renames. Other readers (including the next
  // boot's save sync) could see a missing save before any recovery code gets to run.
  const bool replacing = !m_original->empty();
  if (!m_install(stage, live, replacing))
  {
    cleanup.Dismiss();
    WARN_LOG_FMT(CORE, "Solo save: swap failed, kept the checked recovery copy");
    return WarnSaveFailed();
  }

  // All rotations use the actual displaced object, including an edit racing
  // the exchange. A failed rotation leaves every unrotated copy in work.
  if (replacing)
  {
    auto old = Displaced(stage);
    const auto original = StringToPath(m_path + ".orca-original");
    const auto image = Read(PathToString(old));
    if (!image)
    {
      cleanup.Dismiss();
      WARN_LOG_FMT(CORE, "Solo save: previous data retained separately");
    }
    else if (image->contains("rksys.dat") || image->contains("backup.bin"))
    {
      // Pin the first displaced save forever, separately from the last three.
      // An empty first-boot data directory must not consume the permanent slot.
      bool ok = fs::is_directory(fs::symlink_status(original, ec));
      if (ec == std::errc::no_such_file_or_directory)
        ec.clear();
      if (!ec && !ok)
      {
        const auto first = work / "original";
        if (Copy(old, first, *image))
        {
          const auto check_first = Read(PathToString(first));
          ok = check_first && SameContents(*image, *check_first) &&
               Install(first, original, false);
        }
      }
      for (const char* suffix : {".orca-backup", ".orca-backup-2", ".orca-backup-3"})
      {
        if (!ok || ec)
          break;
        const auto backup = StringToPath(m_path + suffix);
        const bool exists = fs::exists(backup, ec);
        ok = !ec && m_install(old, backup, exists);
        if (!exists)
          break;
        old = Displaced(old);
      }
      if (!ok || ec)
      {
        cleanup.Dismiss();
        WARN_LOG_FMT(CORE, "Solo save: previous data retained separately");
      }
    }
    else if (image->size() > 1)
    {
      // Preserve unexpected displaced contents without consuming the first-save slot.
      cleanup.Dismiss();
    }
  }
  if (const auto send = s_warn.load())
    send("saved");
  NOTICE_LOG_FMT(CORE, "Solo save: kept title data");
}
}  // namespace Orca::Netplay
