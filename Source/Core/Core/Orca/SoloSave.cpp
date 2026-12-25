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
std::atomic<bool> s_join_stop{false};
std::atomic<std::chrono::steady_clock::time_point> s_last_write{};
constexpr auto QUIET = std::chrono::seconds(3);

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
  s_join_stop = false;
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

bool SaveHost()
{
  return s_host != nullptr;
}

void WarnSaveFailed()
{
  // Send one line per host.
  if (!SaveHost())
    return;
  s_preserve_session = true;
  if (const auto warn = s_warn.exchange(nullptr))
    warn("save_failed");
}

bool SoloHost()
{
  return s_host && !s_host->EverAdmitted();
}

void NoteSaveWrite()
{
  s_last_write = std::chrono::steady_clock::now();
}

bool SavesQuiet()
{
  const auto last = s_last_write.load();
  return last == std::chrono::steady_clock::time_point{} ||
         std::chrono::steady_clock::now() - last >= QUIET;
}

void SetJoinStop(bool stop)
{
  s_join_stop = stop;
}

bool JoinStop()
{
  return s_join_stop && !s_host_quitting;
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

// Another program may hold a file for a moment, such as a virus scanner.
template <typename Attempt>
static bool Retry(SoloSave::CardDeadline until, const Attempt& attempt)
{
  for (;;)
  {
    if (attempt())
      return true;
    const auto now = std::chrono::steady_clock::now();
    if (now >= until)
      return false;
    std::this_thread::sleep_until(std::min(until, now + std::chrono::milliseconds(50)));
  }
}

static bool RenameCard(const std::string& source, const std::string& target,
                       SoloSave::CardDeadline until, SoloSave::CardRename rename)
{
  return Retry(until,
               [&] { return InListing(source) && InListing(target) && rename(source, target); });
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
    std::string old, check;
    if (!File::ReadFileToString(path, old) || !InListing(backup))
      return false;
    File::IOFile copy(backup, "wbx");
    if (!copy || !copy.WriteBytes(old.data(), old.size()) || !SoloSave::SyncAndClose(copy) ||
        !File::ReadFileToString(backup, check) || check != old)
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

u64 SoloSave::CardDigest(std::span<const u8> header, std::span<const u8> blocks)
{
  auto* const state = XXH3_createState();
  if (!state)
    return 0;
  Common::ScopeGuard release([&] { XXH3_freeState(state); });
  XXH3_64bits_reset(state);
  XXH3_64bits_update(state, header.data(), header.size());
  if (!blocks.empty())
    XXH3_64bits_update(state, blocks.data(), blocks.size());
  return XXH3_64bits_digest(state);
}

namespace
{
// One short lock per card folder, only around a check and the write it allows.
// The OS releases it when the process ends, even after a crash.
class CardLock
{
public:
  CardLock(const std::string& card_file, SoloSave::CardDeadline until)
  {
    const auto path =
        PathToString(StringToPath(card_file).parent_path() / ".orca-card-lock");
    if (!InListing(path))
      return;
    for (;;)
    {
      m_file.Open(path, "ab");  // Windows opens for exclusive write.
      if (m_file)
      {
#ifdef _WIN32
        m_held = true;
#else
        m_held = flock(fileno(m_file.GetHandle()), LOCK_EX | LOCK_NB) == 0;
#endif
      }
      if (m_held)
        return;
      m_file.Close();
      const auto now = std::chrono::steady_clock::now();
      if (now >= until)
        return;
      std::this_thread::sleep_until(std::min(until, now + std::chrono::milliseconds(10)));
    }
  }
  bool Held() const { return m_held; }

private:
  File::IOFile m_file;
  bool m_held = false;
};

enum class CardOnDisk
{
  Absent,
  Same,
  Other,
  Unreadable,
};

CardOnDisk InspectCardFile(const std::string& path, std::optional<u64> expected,
                           std::string* bytes = nullptr)
{
  std::error_code ec;
  const auto type = fs::symlink_status(StringToPath(path), ec).type();
  if (type == fs::file_type::not_found)
    return CardOnDisk::Absent;
  std::string data;
  if (ec || type != fs::file_type::regular || !File::ReadFileToString(path, data))
    return CardOnDisk::Unreadable;
  const std::span<const u8> view(reinterpret_cast<const u8*>(data.data()), data.size());
  const bool same = expected && SoloSave::CardDigest(view) == *expected;
  if (bytes)
    *bytes = std::move(data);
  return same ? CardOnDisk::Same : CardOnDisk::Other;
}
}  // namespace

SoloSave::CardSwap SoloSave::SwapCardFile(const std::string& path, std::span<const u8> bytes,
                                          std::optional<u64> expected, const std::string& keep,
                                          CardDeadline until, CardRename rename)
{
  if (bytes.empty() || !InListing(path))
    return CardSwap::Failed;
  if (!rename)
    rename = File::RenameSync;
  const auto work = CreateSaveDirectory(PathToString(StringToPath(path).parent_path() / ".orca-gci"));
  if (!work)
    return CardSwap::Failed;
  Common::ScopeGuard cleanup([&] {
    std::error_code ec;
    fs::remove_all(StringToPath(*work), ec);
  });
  const auto stage = *work + "/save";
  if (!Write(stage, bytes) || !Retry(until, [&] { return MatchesCardFile(stage, bytes); }))
    return CardSwap::Failed;

  const CardLock lock(path, until);
  if (!lock.Held())
    return CardSwap::Failed;
  auto on_disk = CardOnDisk::Unreadable;
  Retry(until, [&] {
    on_disk = InspectCardFile(path, expected);
    return on_disk != CardOnDisk::Unreadable;
  });
  switch (on_disk)
  {
  case CardOnDisk::Absent:
  case CardOnDisk::Same:
    return RenameCard(stage, path, until, rename) ? CardSwap::Done : CardSwap::Failed;
  case CardOnDisk::Unreadable:
    return CardSwap::Failed;
  case CardOnDisk::Other:
    break;
  }
  // Only this copy ever writes `keep`. It holds its newest save until the close.
  if (!RenameCard(stage, keep, until, rename))
    cleanup.Dismiss();
  return CardSwap::Changed;
}

bool SoloSave::ReplaceCardFile(const std::string& path, std::span<const u8> bytes,
                               std::optional<u64> expected)
{
  std::error_code ec;
  const bool exists = fs::exists(StringToPath(path), ec);
  std::string old;
  if (ec || (exists && !File::ReadFileToString(path, old)))
    return false;
  if (!old.empty() &&
      !WriteCardFile(path + ".orca-backup", {reinterpret_cast<const u8*>(old.data()), old.size()}))
    return false;
  return SwapCardFile(path, bytes, expected, path + ".orca-kept") == CardSwap::Done;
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
  if (InListing(m_path) && Recover())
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

bool SoloSave::KeepWii(u64 title, const std::string& session, bool join)
{
  if (!SaveHost() || !SoloSaveTitle(title))
    return true;
  const auto fail = [&] {
    if (!join)
      WarnSaveFailed();
    return false;
  };
  const auto next = Read(session);
  if (!m_original || !next)
  {
    ERROR_LOG_FMT(CORE, "Host save: cannot read title {:016x}", title);
    return fail();
  }
  // A different nonempty file (e.g. a replay) cannot vouch for a lost licence file.
  for (const auto& [name, old] : *m_original)
  {
    if (!old.digest)
      continue;
    const auto found = next->find(name);
    if (found == next->end() || !found->second.digest || found->second.size < old.size)
    {
      WARN_LOG_FMT(CORE, "Host save: missing or truncated file for {:016x}", title);
      return fail();
    }
  }
  if (SameContents(*next, m_seed) || SameContents(*next, *m_original))
    return true;
  // A banner and an unrelated file do not prove the game finished its first save.
  const auto banner = next->find("banner.bin");
  const auto data = next->find(MainSaveFile(title));
  if (banner == next->end() || !banner->second.digest || banner->second.blank ||
      data == next->end() || !data->second.digest || data->second.blank)
  {
    WARN_LOG_FMT(CORE, "Host save refused: missing or blank banner or main save");
    // Before the first save, a game's helper files are nothing a join could lose. With one of
    // these two files the first save has begun, and the restarted game would not find it.
    const bool begun = banner != next->end() || data != next->end();
    return (join && !begun && m_original->size() <= 1) || fail();
  }
  if (const auto send = s_warn.load(); send && !join)
    send("saving");
  return Publish(*next, session, join);
}

void SoloSave::KeepBeside(const std::string& session) const
{
  const auto next = Read(session);
  const auto live = Read(m_path, true);
  if (!InListing(m_path) || (next && (next->size() <= 1 || (live && SameContents(*live, *next)))))
    return;
  std::error_code ec;
  fs::create_directories(StringToPath(m_path).parent_path(), ec);
  const auto directory = next ? CreateSaveDirectory(m_path + ".orca-recovery") : std::nullopt;
  if (!directory)
  {
    WARN_LOG_FMT(CORE, "Host save: could not keep a copy beside the player's save");
    return;
  }
  const auto work = StringToPath(*directory);
  Common::ScopeGuard cleanup([&] { fs::remove_all(work, ec); });
  const auto stage = work / "save";
  const auto beside = StringToPath(m_path + ".orca-unsaved");
  bool ok = Copy(StringToPath(session), stage, *next);
  const auto check = Read(PathToString(stage));
  ok = ok && check && SameContents(*check, *next);
  if (ok && fs::exists(beside, ec))
  {
    fs::rename(beside, work / "older", ec);
    ok = !ec;
  }
  if (ok && InstallHistory(stage, beside))
  {
    NOTICE_LOG_FMT(CORE, "Host save: kept a copy beside the player's save");
    return;
  }
  cleanup.Dismiss();
  WARN_LOG_FMT(CORE, "Host save: could not finish the copy beside the player's save");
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

// Opens for exclusive write on Windows. The OS releases the lock on process exit,
// even after a crash.
static bool LockSave(const std::string& path, File::IOFile& lock)
{
  if (!InListing(path + ".orca-lock") || !lock.Open(path + ".orca-lock", "ab"))
    return false;
#ifdef _WIN32
  return true;
#else
  return flock(fileno(lock.GetHandle()), LOCK_EX | LOCK_NB) == 0;
#endif
}

static bool Exists(const fs::path& path)
{
  std::error_code ec;
  return fs::symlink_status(path, ec).type() != fs::file_type::not_found;
}

bool SoloSave::Publish(const Image& next, const std::string& session, bool join)
{
  if (SameContents(*m_original, next))
    return true;

  const auto fail = [&](const char* reason) {
    if (!join)
      WarnSaveFailed();
    WARN_LOG_FMT(CORE, "Host save: {}. Keeping the previous save", reason);
    return false;
  };
  const fs::path live = StringToPath(m_path);
  std::error_code ec;
  if (!InListing(m_path))
    return fail("save path changed");
  fs::create_directories(live.parent_path(), ec);
  if (ec)
    return fail("cannot create parent");
  // Serialize Orca publishers through backup rotation.
  File::IOFile lock;
  if (!LockSave(m_path, lock))
    return fail("another writer is active or the lock cannot be made");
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
      WARN_LOG_FMT(CORE, "Host save: couldn't clear staging directory");
  });
  const auto stage = work / "save";
  if (!Copy(StringToPath(session), stage, next))
    return fail("staging write failed");
  const auto check = Read(PathToString(stage));
  if (!check || !SameContents(*check, next))
    return fail("staging copy or verification failed");
  if (!unchanged())
    return fail("player save changed or unreadable during copy");

  // Never emulate exchange with two ordinary renames. Other readers (including the next
  // boot's save sync) could see a missing save before any recovery code gets to run.
  const bool replacing = !m_original->empty();
  const bool swapped = m_install(stage, live, replacing);
  bool cleared = true;
  if (!swapped && (!unchanged() || !PublishInPlace(stage, next, &cleared)))
  {
    cleanup.Dismiss();
    return fail("swap failed, kept the checked recovery copy");
  }

  // All rotations use the actual displaced object, including an edit racing
  // the exchange. A failed rotation leaves every unrotated copy in work.
  if (swapped && replacing)
    cleared = KeepReplaced(Displaced(stage), work, true);
  if (!cleared)
  {
    cleanup.Dismiss();
    WARN_LOG_FMT(CORE, "Host save: previous data retained separately");
  }
  // This session can go on and save again.
  m_original = Read(m_path);
  m_seed = next;
  if (const auto send = s_warn.load(); send && !join)
    send("saved");
  NOTICE_LOG_FMT(CORE, "Host save: kept title data{}", join ? " for a join" : "");
  return true;
}

// Pin the first replaced save forever, separately from the last three with different
// progress. False if `old` could not become a backup and has to stay where it is.
bool SoloSave::KeepReplaced(const fs::path& replaced, const fs::path& work, bool swap) const
{
  const auto image = Read(PathToString(replaced));
  if (!image)
    return false;
  // An empty first-boot data directory must not consume the permanent slot.
  // Preserve unexpected displaced contents without consuming it either.
  if (!image->contains("rksys.dat") && !image->contains("backup.bin"))
    return image->size() <= 1;
  std::error_code ec;
  const auto original = StringToPath(m_path + ".orca-original");
  bool ok = fs::is_directory(fs::symlink_status(original, ec));
  if (ec == std::errc::no_such_file_or_directory)
    ec.clear();
  if (!ec && !ok)
  {
    const auto first = work / "original";
    if (Copy(replaced, first, *image))
    {
      const auto check = Read(PathToString(first));
      ok = check && SameContents(*image, *check) && InstallHistory(first, original);
    }
  }
  // A game may change a helper file at every start. Copies of the same progress
  // must not push out the older ones.
  const auto newest = Read(m_path + ".orca-backup");
  const auto same = [&](const char* name) {
    const auto a = image->find(name);
    const auto b = newest->find(name);
    if (a == image->end() || b == newest->end())
      return a == image->end() && b == newest->end();
    return a->second.digest && a->second.digest == b->second.digest &&
           a->second.size == b->second.size;
  };
  if (ok && !ec && newest && same("rksys.dat") && same("backup.bin"))
    return true;
  auto old = replaced;
  for (const char* suffix : {".orca-backup", ".orca-backup-2", ".orca-backup-3"})
  {
    if (!ok || ec)
      return false;
    const auto backup = StringToPath(m_path + suffix);
    const bool exists = fs::exists(backup, ec);
    if (swap || ec)
    {
      ok = !ec && m_install(old, backup, exists);
      if (!exists)
        return ok;
      old = Displaced(old);
      continue;
    }
    // This drive has no exchange. The live save is whole, only backups move.
    const auto next = work / (std::string("older") + suffix);
    if (exists)
      fs::rename(backup, next, ec);
    ok = !ec && InstallHistory(old, backup);
    if (!exists)
      return ok;
    old = next;
  }
  return ok && !ec;
}

// Make the player's directory exactly `image`, whose files are in `from`.
bool SoloSave::WriteOver(const fs::path& from, const Image& image) const
{
  const auto live = StringToPath(m_path);
  std::error_code ec;
  for (const auto& [name, entry] : image)
  {
    const auto dest = name.empty() ? live : live / name;
    if (!entry.digest)
    {
      fs::create_directory(dest, ec);
      if (ec)
        return false;
      continue;
    }
    File::IOFile source(PathToString(name.empty() ? from : from / name), "rb");
    std::vector<u8> bytes(entry.size);
    if (!source || !source.ReadBytes(bytes.data(), bytes.size()) || !InListing(PathToString(dest)) ||
        !m_write(PathToString(dest), bytes))
      return false;
  }
  const auto now = Read(m_path);
  if (!now)
    return false;
  for (auto it = now->rbegin(); it != now->rend(); ++it)
  {
    if (!image.contains(it->first) && (!fs::remove(live / it->first, ec) || ec))
      return false;
  }
  const auto check = Read(m_path);
  return check && SameContents(*check, image);
}

// For a drive that cannot exchange directories. Checked copies of the old and the
// new save lie next to the player's save before its first byte changes. After a
// crash, `.orca-next` tells the next start to finish the write.
bool SoloSave::PublishInPlace(const fs::path& stage, const Image& next, bool* cleared) const
{
  const auto ahead = StringToPath(m_path + ".orca-next");
  const auto before = StringToPath(m_path + ".orca-before");
  const auto work = stage.parent_path();
  if (Exists(ahead) || Exists(before))
    return false;
  if (m_original->empty())
    return InstallHistory(stage, StringToPath(m_path));
  const auto copy = work / "before";
  if (!Copy(StringToPath(m_path), copy, *m_original))
    return false;
  const auto check = Read(PathToString(copy));
  if (!check || !SameContents(*check, *m_original) || !InstallHistory(copy, before))
    return false;
  if (!InstallHistory(stage, ahead))
  {
    InstallHistory(before, copy);
    return false;
  }
  const bool written = WriteOver(ahead, next);
  if (!written && !WriteOver(before, *m_original))
  {
    // Neither version could be written whole. Leave both for the next start.
    ERROR_LOG_FMT(CORE, "Host save: write in place failed, kept both versions");
    return false;
  }
  // One rename decides. A half-deleted `.orca-next` must never be read as a save.
  if (!InstallHistory(ahead, stage))
    return written;
  *cleared = written && KeepReplaced(before, work, false);
  if (Exists(before))
    InstallHistory(before, copy);
  return written;
}

// Finish a write in place which the process did not survive. False while the
// player's save may still be incomplete.
bool SoloSave::Recover() const
{
  const auto ahead = StringToPath(m_path + ".orca-next");
  const auto before = StringToPath(m_path + ".orca-before");
  const bool started = Exists(ahead);
  if (!started && !Exists(before))
    return true;
  File::IOFile lock;
  if (!LockSave(m_path, lock))
    return false;
  const auto directory = CreateSaveDirectory(m_path + ".orca-recovery");
  if (!directory)
    return !started;
  const auto work = StringToPath(*directory);
  std::error_code ec;
  Common::ScopeGuard cleanup([&] { fs::remove_all(work, ec); });
  if (started)
  {
    const auto next = Read(PathToString(ahead));
    const auto old = Read(PathToString(before));
    const auto now = Read(m_path);
    if (!next || !old || !now)
      return false;
    if (!SameContents(*now, *next) && !SameContents(*now, *old))
    {
      // Half written, or changed by another program since. Never drop it.
      if (!Copy(StringToPath(m_path), work / "found", *now))
        return false;
      cleanup.Dismiss();
    }
    const bool written = WriteOver(ahead, *next);
    if (!written && !WriteOver(before, *old))
      return false;
    if (!InstallHistory(ahead, work / "next"))
      return true;
    NOTICE_LOG_FMT(CORE, "Host save: {} after an interrupted write",
                   written ? "finished the new save" : "put the older save back");
    if (!written)
      cleanup.Dismiss();
  }
  if (!KeepReplaced(before, work, false))
  {
    cleanup.Dismiss();
    WARN_LOG_FMT(CORE, "Host save: previous data retained separately");
  }
  if (Exists(before))
    InstallHistory(before, work / "before");
  return true;
}
}  // namespace Orca::Netplay
