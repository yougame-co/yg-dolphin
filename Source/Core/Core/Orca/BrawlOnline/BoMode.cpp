// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BoAllowlist.h"
#include "Core/Orca/BoProto/Account.h"
#include "Core/Orca/BoProto/SeatGuard.h"
#include "Core/Orca/BrawlOnline/BoMode.h"

#ifdef ORCA_BO_SERVERS_HERS_FULL
#include "Core/Orca/BrawlOnline/HersHooks.h"
#include "Core/Rollback/GameplayOnlineBackend.h"
#endif
#include "Core/Orca/BrawlOnline/OrcaLink.h"
#include "Core/Orca/BrawlOnline/ProtoBackend.h"
#include "Core/Orca/BrawlOnline/ProtoHooks.h"
#include "Core/Orca/BrawlOnline/Refusal.h"
#include "Core/Rollback/Harness.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <io.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#include <fmt/format.h>

#include "BrawlOnline/Config/OnlineSettings.h"
#include "BrawlOnline/Engine.h"
#include "BrawlOnline/Online/GameAlive.h"
#include "BrawlOnline/Online/GameBridge.h"
#include "BrawlOnline/Online/OnlineClient.h"
#include "BrawlOnline/Online/OnlineSession.h"
#include "BrawlOnline/Online/User.h"
#include "BrawlOnline/Rollback/GameplayRollback.h"
#include "BrawlOnline/Rollback/GameplaySession.h"
#include "Common/CommonPaths.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/Hash.h"
#include "Common/Logging/Log.h"
#include "Common/IOFile.h"
#include "Common/NandPaths.h"
#include "Common/PictureGap.h"
#include "Common/Random.h"
#include "Common/ScopeGuard.h"
#include "Common/StringUtil.h"
#include "Common/Swap.h"
#include "Core/Config/GraphicsSettings.h"
#include "Core/Config/MainSettings.h"
#include "Core/Config/SYSCONFSettings.h"
#include "Core/Config/WiimoteSettings.h"
#include "Core/ConfigManager.h"
#include "Core/Core.h"
#include "Core/Debugger/PPCDebugInterface.h"
#include "Core/HW/WiiSaveStructs.h"
#include "Core/HW/Wiimote.h"
#include "Core/Omc/FirstSave.h"
#include "Core/Omc/Hooks.h"
#include "Core/Omc/Match.h"
#include "Core/Orca/Bridge.h"
#include "Core/Orca/CardOverlay.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/Games/Brawl/OnlineMenu.h"
#include "Core/Orca/HiddenStart.h"
#include "Core/Orca/JitWarm.h"
#include "Core/Orca/Mod.h"
#include "Core/Orca/Netplay.h"
#include "Core/Orca/Perf.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Sandbox.h"
#include "Core/Orca/Status.h"
#include "Core/Orca/UX/Overlay.h"
#include "Core/Orca/BrawlOnlineAccount.h"
#include "Core/Orca/UX/BrawlOnlineSignIn.h"
#include "Core/Orca/UX/UX.h"
#include "Core/PowerPC/Gekko.h"
#include "Core/PowerPC/Interpreter/Interpreter.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/LinkSession.h"
#include "Core/Rollback/Rollback.h"
#include "Core/Rollback/ReplayStream.h"
#include "Core/System.h"
#include "VideoCommon/VideoConfig.h"

namespace Orca::BoMode
{
namespace
{
static_assert(FRAME_END == ::BrawlOnline::FRAME_END);
static_assert(FRAME_END_NEXT == ::BrawlOnline::LOOP_END);

// -1: not read yet; 0 off; 1 on.
std::atomic<int> s_enabled{-1};

// The routes' calls, as tests set them (nullptr: the real ones).
std::atomic<FrameEndCall> s_orca_session_call{nullptr};
std::atomic<FrameEndCall> s_bridge_call{nullptr};
std::atomic<ResetCall> s_reset_call{nullptr};
std::atomic<ShutdownCall> s_shutdown_call{nullptr};

// This boot went online (OnHardwareInit).
std::atomic<bool> s_online{false};
// Set before the CPU starts. Do not query the environment on every frame.
bool s_shell = false;
// The host's pause command must not acquire gameplay locks under Core's state lock.
std::atomic<bool> s_blocks_pause{false};
std::atomic<bool> s_in_match{false};
// Armed by an empty save folder, over once the menu is there. Only the CPU thread writes it.
std::atomic<bool> s_first_save{false};
struct SaveMaking
{
  Omc::FirstSave steps;
  std::optional<bool> disk_full;  // looked at once
  std::optional<std::chrono::steady_clock::time_point> since;
  bool confirmed = false;
  u64 bytes = 0;    // in the save folder
  u32 frame = 0, changed = 0;
};
SaveMaking s_making;  // CPU thread
// Set when the opt-in button turned Brawl Online's servers on after this boot's OnHardwareInit
// stayed offline: the CPU thread's next frame end goes online (GoOnline), as a boot would.
std::atomic<bool> s_go_online{false};
std::atomic<bool> s_identity_pending{false};

// The YouGame network as tests force it: -1 the build's; 0 off; 1 on.
std::atomic<int> s_yougame_net{-1};
// The hello as tests set it (nullptr: the bridge's).
std::atomic<HelloCall> s_hello_call{nullptr};

// How long the start waits for the app's answer to hello.
constexpr std::chrono::seconds HELLO_TIMEOUT{10};

// FNV-1a, 64 bits: the same value on every platform and build, unlike std::hash.
u64 Fnv1a64(std::string_view bytes)
{
  u64 hash = 0xcbf29ce484222325ULL;
  for (const char c : bytes)
  {
    hash ^= static_cast<u8>(c);
    hash *= 0x100000001b3ULL;
  }
  return hash;
}

bool IsAsciiSpace(char c)
{
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

std::optional<picojson::object> BridgeHello()
{
  picojson::object request;
  request["type"] = picojson::value("hello");
  return Orca::Bridge::Request(std::move(request), HELLO_TIMEOUT);
}

// The host part of a name or URL, lower case: no scheme, user, port, path or final dot.
std::string HostOf(std::string_view text)
{
  if (const size_t scheme = text.find("://"); scheme != std::string_view::npos)
    text.remove_prefix(scheme + 3);
  text = text.substr(0, text.find_first_of("/?#"));
  if (const size_t at = text.rfind('@'); at != std::string_view::npos)
    text.remove_prefix(at + 1);
  if (text.starts_with('['))
  {
    text = text.substr(1, text.find(']') - 1);
  }
  else if (std::count(text.begin(), text.end(), ':') == 1)
  {
    text = text.substr(0, text.find(':'));
  }
  while (text.ends_with('.'))
    text.remove_suffix(1);
  std::string host(text);
  std::transform(host.begin(), host.end(), host.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return host;
}

// The instruction FRAME_END replaced, then on: Brawl's store, as the core's own Dolphin tree runs
// it, or (not Brawl's loop there: a launcher before its game is in RAM) whatever word is there,
// as the interpreter runs it.
void RunReplaced(const Core::CPUThreadGuard& guard)
{
  auto& system = guard.GetSystem();
  auto& ppc = system.GetPPCState();
  // Read again: the session's route can load a snapshot, memory included.
  const u32 word = PowerPC::MMU::HostRead<u32>(guard, FRAME_END);
  if (word == FRAME_END_WORD)
  {
    PowerPC::MMU::HostWrite<u32>(guard, ppc.gpr[0], ppc.gpr[23] + 0x100);
    ppc.npc = FRAME_END_NEXT;
    return;
  }
  ppc.npc = FRAME_END + 4;
  Interpreter::RunInterpreterOp(system.GetInterpreter(), UGeckoInstruction{word});
}
}  // namespace

bool Enabled()
{
  int enabled = s_enabled.load(std::memory_order_relaxed);
  if (enabled < 0)
  {
    // ORCA_BO_MODE=0 turns BO's own engine off; ORCA_BO_BACKEND=bo turns BO mode on anywhere.
    enabled = EnabledFor(Orca::GetEnv("ORCA_BO_MODE"), OwnEngine()) ||
              Orca::GetEnv("ORCA_BO_BACKEND") == "bo";
    s_enabled.store(enabled, std::memory_order_relaxed);
    if (enabled)
    {
      NOTICE_LOG_FMT(BRAWLBACK, "BO mode: the Brawl Online core runs on Orca ({})",
                     OwnEngine() ? "this engine's own mode" : "ORCA_BO_MODE=1");
    }
  }
  return enabled == 1;
}

bool EnabledFor(std::string_view value, bool own_engine)
{
  return value == "1" || (own_engine && value != "0");
}

bool OwnEngine()
{
#ifdef ORCA_BO_OWN_ENGINE
  return true;
#else
  return false;
#endif
}

namespace
{
namespace fs = std::filesystem;

bool PlainDirectory(const fs::path& path)
{
#ifdef _WIN32
  const auto attributes = GetFileAttributesW(path.c_str());
  return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) &&
         !(attributes & FILE_ATTRIBUTE_REPARSE_POINT);
#else
  std::error_code ec;
  return fs::symlink_status(path, ec).type() == fs::file_type::directory;
#endif
}

// Reject links inside a pre-existing private NAND as well as a redirected root.
bool PreparePrivateDirectory(const std::string& name)
{
  const auto path = StringToPath(name);
  std::error_code ec;
  fs::create_directory(path, ec);
  if (ec || !PlainDirectory(path) || Sandbox::WriteDenied(name))
    return false;
  for (fs::recursive_directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec))
  {
    const auto type = it->symlink_status(ec).type();
    if (ec)
      return false;
    if (type == fs::file_type::directory && PlainDirectory(it->path()))
      continue;
    if (type != fs::file_type::regular || fs::hard_link_count(it->path(), ec) != 1 || ec)
      return false;
  }
  return !ec;
}
}  // namespace

bool OwnListingFolder(const std::string& user)
{
  auto path = StringToPath(user);
  if (!path.has_filename())
    path = path.parent_path();
  if (!path.is_absolute() || path.parent_path().filename() != "user-listings" ||
      PathToString(path.filename()).starts_with('.') ||
      std::any_of(path.begin(), path.end(), [](const fs::path& part) { return part == ".."; }) ||
      !PlainDirectory(path))
    return false;
#ifdef _WIN32
  // The app checks the parent before granting just the listing to its sandbox.
  const auto parent = GetFileAttributesW(path.parent_path().c_str());
  return parent == INVALID_FILE_ATTRIBUTES || !(parent & FILE_ATTRIBUTE_REPARSE_POINT);
#else
  return PlainDirectory(path.parent_path());
#endif
}

bool PreparePrivateWiiRoot()
{
  const std::string user = File::GetUserPath(D_USER_IDX);

  // Set every derived path before RestoreWiiSettings can consume another game's backup.
  const auto nand = user + "BrawlOnlineWii";
  const auto backup = user + "BrawlOnlineBackup";
  File::SetUserPath(D_WIIROOT_IDX, nand);
  File::SetUserPath(D_WIISYSCONF_IDX, nand + "/" WII_SYSCONF_DIR);
  File::SetUserPath(F_WIISYSCONF_IDX, File::GetUserPath(D_WIISYSCONF_IDX) + WII_SYSCONF);
  File::SetUserPath(D_BACKUP_IDX, backup);
  return !user.empty() && File::CreateDirs(user) && PreparePrivateDirectory(nand) &&
         PreparePrivateDirectory(backup);
}

namespace
{
bool Missing(const fs::path& path)
{
  std::error_code ec;
  return fs::symlink_status(path, ec).type() == fs::file_type::not_found &&
         (!ec || ec == std::errc::no_such_file_or_directory);
}

constexpr std::array<const char*, 2> RECORDS{"autosv0.bin", "autosv1.bin"};

u32 Word(std::string_view bytes, size_t offset)
{
  return Common::swap32(reinterpret_cast<const u8*>(bytes.data() + offset));
}

bool ValidRecord(std::string_view bytes)
{
  return bytes.size() == 50816 && Word(bytes, 0) == 0x14 && Word(bytes, 4) == 0xc660 &&
         Word(bytes, bytes.size() - 4) == Common::ComputeCRC32(bytes.substr(0, bytes.size() - 4));
}

// Match exactly the masks in UnlockBrawl and its live-server call below.
bool FullyMarked(std::string_view bytes)
{
  bytes.remove_prefix(8);
  if (Word(bytes, 0) != 0xffffffff || (Word(bytes, 4) & 0x3ff) != 0x3ff ||
      (Word(bytes, 0x264) & 0xfff) != 0xfff)
    return false;
#ifndef ORCA_BO_LIVE
  if ((Word(bytes, 0x18) & 0xfff) != 0xfff)
    return false;
#endif
  for (size_t offset = 0x24c; offset < 0x264; offset += 4)
  {
    if (Word(bytes, offset) != 0xffffffff)
      return false;
  }
  return std::ranges::all_of(bytes.substr(0x1528, 128), [](char c) { return c == 2; });
}

bool PlainFile(const fs::path& path)
{
#ifdef _WIN32
  if (GetFileAttributesW(path.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT)
    return false;
#endif
  std::error_code ec;
  return fs::is_regular_file(fs::symlink_status(path, ec)) && !ec &&
         fs::hard_link_count(path, ec) == 1 && !ec;
}

bool ReadPlainFile(const fs::path& path, std::string* bytes, u64 limit)
{
  if (!PlainFile(path))
    return false;
  File::IOFile input(PathToString(path), "rb");
  const auto size = input.GetSizeOnDisk();
  if (!size || *size > limit)
    return false;
  bytes->resize(static_cast<size_t>(*size));
  return input.ReadBytes(bytes->data(), bytes->size()) && input.GetSizeOnDisk() == size;
}

bool WriteNewFile(const fs::path& path, std::string_view bytes)
{
  File::IOFile copy(PathToString(path), "wbx");
  if (!copy || !copy.WriteString(bytes) || !copy.Flush())
    return false;
#ifdef _WIN32
  return _commit(_fileno(copy.GetHandle())) == 0 && copy.Close();
#else
  return fsync(fileno(copy.GetHandle())) == 0 && copy.Close();
#endif
}

// Never open a path supplied by a manifest. Rebuild the inventory from disk instead.
struct SaveImage
{
  std::array<std::string, 2> records;
  std::map<fs::path, std::string> hashes;  // An empty hash denotes a directory.
  picojson::object files;
  u64 bytes = 0;
  bool complete = false;

  std::string Manifest(const fs::path& source) const
  {
    picojson::object list{{"source", picojson::value(PathToString(source))},
                          {"files", picojson::value(files)}};
    if (!complete)
      list["incomplete"] = picojson::value(true);
    return picojson::value(list).serialize();
  }
};

// Preserve even a single surviving file. Only a complete image can cover later progress.
std::optional<SaveImage> InspectSave(const fs::path& root, bool source, BackupError* error = nullptr)
{
  if (!PlainDirectory(root))
    return std::nullopt;
  SaveImage image;
  bool skipped_extra = false;
  std::string banner;
  std::error_code ec;
  for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
  {
    const auto& path = it->path();
    const auto name = path.lexically_relative(root);
    auto key = PathToString(name);
#if defined(_WIN32) || defined(__APPLE__)
    Common::ToLower(&key);
#endif
    const bool required = key == "banner.bin" || key == RECORDS[0] || key == RECORDS[1];
    if (PlainDirectory(path))
    {
      if (required)
        return std::nullopt;
      image.hashes.emplace(name, "");
      image.files.emplace(PathToString(name), picojson::value());
      continue;
    }
    it.disable_recursion_pending();
    std::string bytes;
    if (!ReadPlainFile(path, &bytes, 512 * 1024 * 1024 - image.bytes))
    {
      if (required || !source)
        return std::nullopt;
      skipped_extra = true;
      fmt::print(stderr, "Orca: skipped extra save file {}.\n", PathToString(name.filename()));
      continue;
    }
    image.bytes += bytes.size();
    const auto hash = Mod::Sha256Hex(bytes);
    image.hashes.emplace(name, hash);
    image.files.emplace(PathToString(name), picojson::value(picojson::object{
        {"size", picojson::value(static_cast<double>(bytes.size()))},
        {"sha256", picojson::value(hash)}}));
    if (key == "banner.bin")
      banner = std::move(bytes);
    for (size_t i = 0; i < RECORDS.size(); ++i)
    {
      if (key == RECORDS[i])
        image.records[i] = std::move(bytes);
    }
  }
  if (ec)
  {
    if (error)
      *error = BackupError::Folder;
    return std::nullopt;
  }
  image.complete = banner.starts_with("WIBN") && banner.size() >= WiiSave::FULL_BNR_MIN &&
                   banner.size() <= WiiSave::FULL_BNR_MAX &&
                   (banner.size() - WiiSave::BNR_SZ) % WiiSave::ICON_SZ == 0 &&
                   std::ranges::all_of(image.records, ValidRecord);
  if (!image.complete && skipped_extra)
    return std::nullopt;
  return image;
}

bool SameSourceCopy(const fs::path& folder, const fs::path& source, const SaveImage& current,
                    std::array<bool, 2>* covered)
{
  std::string manifest;
  auto sidecar = folder;
  sidecar += ".json";
  if (!ReadPlainFile(sidecar, &manifest, 4 * 1024 * 1024))
    return false;
  const auto copy = InspectSave(folder, false);
  if (!copy || !copy->bytes || copy->complete != current.complete ||
      copy->Manifest(source) != manifest)
    return false;
  if (!current.complete)
    return copy->hashes == current.hashes;
  // A fully marked import into this same folder is indistinguishable from continued play.
  for (size_t i = 0; i < RECORDS.size(); ++i)
  {
    if (copy->records[i] == current.records[i] || FullyMarked(current.records[i]))
      (*covered)[i] = true;
  }
  return (*covered)[0] && (*covered)[1];
}
}  // namespace

bool PublishFirstCopy(const fs::path& stage, const fs::path& final)
{
#ifdef _WIN32
  // A scanner can hold a just-written file briefly. Never replace another launch's copy.
  using namespace std::chrono_literals;
  const auto until = std::chrono::steady_clock::now() + 1500ms;
  for (;;)
  {
    if (MoveFileExW(stage.c_str(), final.c_str(), MOVEFILE_WRITE_THROUGH))
      return true;
    const DWORD error = GetLastError();
    if (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION &&
        error != ERROR_LOCK_VIOLATION)
      return false;
    const auto now = std::chrono::steady_clock::now();
    if (now >= until || !Missing(final))
      return false;
    std::this_thread::sleep_until((std::min)(until, now + 50ms));
  }
#elif defined(__APPLE__)
  return renamex_np(stage.c_str(), final.c_str(), RENAME_EXCL) == 0;
#elif defined(__linux__)
  return renameat2(AT_FDCWD, stage.c_str(), AT_FDCWD, final.c_str(), RENAME_NOREPLACE) == 0;
#else
  return false;
#endif
}

bool KeepFirstCopy(BackupError* error, std::optional<u64> budget)
{
  if (error)
    *error = BackupError::Other;
  // TurnOffOrcaSession has already cleared the app's ordinary launcher switches.
  if (!Enabled() || Orca::AgentSeat() || Orca::SessionActive() || Orca::Netplay::Active() ||
      Omc::ReplayAsked() || Rollback::ReplayStream::ProductMode())
    return true;

  std::error_code ec;
  const auto nand = StringToPath(Common::RootUserPath(Common::FromWhichRoot::Configured));
  auto source = fs::absolute(nand, ec);
  if (ec)
    return false;
  const auto nothing = [] {
    fmt::print(stderr, "Orca: no Brawl save data to back up yet.\n");
    return true;
  };
  if (Missing(source))
    return nothing();
  if (!PlainDirectory(source))
    return false;
  for (const auto& part : StringToPath(Common::GetTitleDataPath(SAVE_TITLE)).relative_path())
  {
    source /= part;
    if (Missing(source))
      return nothing();
    if (!PlainDirectory(source))
      return false;
  }
  source.make_preferred();
  const auto image = InspectSave(source, true, error);
  if (!image)
    return false;
  if (!image->bytes)
    return nothing();

  const auto backup = StringToPath(File::GetUserPath(D_USER_IDX)) / "BrawlOnlineBackup";
  const auto enough = [&](u64 needed) {
    const auto space = fs::space(backup.parent_path(), ec);
    if (ec)
      return false;
    const u64 available = budget ? (std::min<u64>)(space.available, *budget) : space.available;
    if (available >= 128 * 1024 * 1024 + needed)
      return true;
    if (error)
      *error = BackupError::NoSpace;
    return false;
  };

  fs::create_directory(backup, ec);
  if (ec || !PlainDirectory(backup))
  {
    if (error && ec == std::errc::no_space_on_device)
      *error = BackupError::NoSpace;
    return false;
  }
  // Serialize the choice of name through publication of the sidecar, even across processes.
  // A crash releases the handle. No running game needs this lock.
#ifdef _WIN32
  HANDLE lock = INVALID_HANDLE_VALUE;
  for (int attempt = 0; attempt < 60; ++attempt)
  {
    lock = CreateFileW((backup / L"first-save.lock").c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                       nullptr, OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (lock != INVALID_HANDLE_VALUE)
      break;
    if (GetLastError() != ERROR_SHARING_VIOLATION)
      return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  if (lock == INVALID_HANDLE_VALUE)
    return false;
  Common::ScopeGuard unlock([&] { CloseHandle(lock); });
#else
  const int lock = open(backup.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
  if (lock < 0)
    return false;
  Common::ScopeGuard unlock([&] { close(lock); });
  for (int attempt = 0; flock(lock, LOCK_EX | LOCK_NB) != 0; ++attempt)
  {
    if (errno != EWOULDBLOCK || attempt >= 60)
      return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
#endif

  const std::string base = image->complete ? "first-save" : "incomplete-save";
  const auto prefix = base + '-';
  std::array<bool, 2> covered{};
  // A missing number does not invalidate later copies. Count entries to bound the
  // search even when a permission error prevents confirming that a name is free.
  size_t entries = 0;
  for (fs::directory_iterator it(backup, ec), end; !ec && it != end; it.increment(ec))
  {
    ++entries;
    const auto name = PathToString(it->path().filename());
    if (name != base &&
        !(name.starts_with(prefix) && name.size() > prefix.size() &&
          name.find_first_not_of("0123456789", prefix.size()) == std::string::npos))
      continue;
    if (SameSourceCopy(it->path(), source, *image, &covered))
      return true;
  }
  if (ec)
    return false;
  fs::path final;
  fs::path sidecar;
  for (size_t number = 1; ; ++number)
  {
    if (number > entries + 1)
      return false;
    final = backup / (number == 1 ? base : fmt::format("{}{}", prefix, number));
    sidecar = final;
    sidecar += ".json";
    if (Missing(final) && Missing(sidecar))
      break;
  }

  const std::string manifest = image->Manifest(source);
  if (manifest.size() > 4 * 1024 * 1024 || !enough(image->bytes + manifest.size()))
    return false;
  const auto stage =
      backup / fmt::format("first-save-{:016x}.tmp", Common::Random::GenerateValue<u64>());
  if (!fs::create_directory(stage, ec))
  {
    if (error && ec == std::errc::no_space_on_device)
      *error = BackupError::NoSpace;
    return false;
  }
  Common::ScopeGuard cleanup([&] { fs::remove_all(stage, ec); });
  const auto write = [&](const fs::path& path, std::string_view bytes) {
    if (WriteNewFile(path, bytes))
      return true;
    if (error && errno == ENOSPC)
      *error = BackupError::NoSpace;
    return false;
  };
  for (const auto& [name, hash] : image->hashes)
  {
    if (hash.empty())
    {
      if (!fs::create_directory(stage / name, ec))
        return false;
      continue;
    }
    std::string bytes, check;
    if (!ReadPlainFile(source / name, &bytes, image->bytes) || Mod::Sha256Hex(bytes) != hash ||
        !write(stage / name, bytes) || !ReadPlainFile(stage / name, &check, bytes.size()) ||
        bytes != check)
      return false;
  }
  // A stopped launch can leave an unlisted directory. Never reuse it or replace it.
  const auto current = InspectSave(source, true, error);
  if (!current || current->hashes != image->hashes || !enough(manifest.size()) ||
      !PublishFirstCopy(stage, final) || !write(sidecar, manifest))
    return false;
  std::string check;
  return ReadPlainFile(sidecar, &check, manifest.size()) && check == manifest && enough(0);
}

void ApplyEngineSettings(const std::string& boot_path)
{
  const std::shared_ptr<Config::Layer> layer = Config::GetLayer(Config::LayerType::CommandLine);
  if (!layer)
    return;
  const auto set = [&layer](const auto& info, const auto& value) {
    if (!layer->Exists(info.GetLocation()))
      layer->Set(info, value);
  };
  set(Config::SYSCONF_WIDESCREEN, true);
  set(Config::MAIN_CPU_THREAD, true);
  set(Config::MAIN_RUSH_FRAME_PRESENTATION, true);
  set(Config::MAIN_TIMING_VARIANCE, 8);
  set(Config::GFX_HACK_IMMEDIATE_XFB, true);
  set(Config::GFX_HACK_COPY_EFB_SCALED, true);
  set(Config::GFX_BACKEND_MULTITHREADING, true);
  // Her client's own default: a draw whose pipeline is still compiling is left out for a moment. An
  // ubershader stand-in is built by the Direct3D driver at its first draw, which froze matches for
  // 0.1-0.4 s. The pipeline list compiled at boot keeps both rare.
  set(Config::GFX_SHADER_COMPILATION_MODE, ShaderCompilationMode::AsynchronousSkipRendering);
  set(Config::GFX_WAIT_FOR_SHADERS_BEFORE_STARTING, true);
  set(Config::GFX_SHADER_COMPILER_THREADS, -1);
  for (int i = 0; i < 5; ++i)  // Four Wii Remotes and the balance board.
    set(Config::GetInfoForWiimoteSource(i), WiimoteSource::None);

  std::string folder;
  // The app passes a native path, and on Windows SplitPath doesn't know its separators.
  SplitPath(WithUnifiedPathSeparators(boot_path), &folder, nullptr, nullptr);
  const std::string sd = folder + "sd.raw";
  const bool there = !boot_path.empty() && File::Exists(sd);
  set(Config::MAIN_WII_SD_CARD, true);
  set(Config::MAIN_ALLOW_SD_WRITES, false);
  set(Config::MAIN_WII_SD_CARD_ENABLE_FOLDER_SYNC, false);
  if (there)
    set(Config::MAIN_WII_SD_CARD_IMAGE_PATH, sd);
  // The logs start later (UICommon::Init); the app keeps stderr.
  fmt::print(stderr, "Orca: BO mode: its engine's settings are on; the loader's SD card is {}\n",
             there ? "beside it" : "MISSING");
}

const Orca::CardOverlay* CardOverlayFor(const std::string& path, File::IOFile& card)
{
  if ((!OwnEngine() && !BoProto::Hooks::Selected()) || !Enabled() || !card.IsOpen())
    return nullptr;
  static Orca::CardOverlay s_overlay;
  static std::string s_checked;
  static bool s_fits = false;
  if (s_checked != path)
  {
    s_checked = path;
    const std::string file = File::GetSysDirectory() + "Orca/BrawlOnline/card-overlay.bin";
    s_fits = s_overlay.Load(file) && s_overlay.Fits(card);
    if (s_fits)
      NOTICE_LOG_FMT(BRAWLBACK, "BO mode: Brawl Online's plugin is on the card ({} sectors)",
                     s_overlay.SectorCount());
    else
      ERROR_LOG_FMT(BRAWLBACK, "BO mode: {}; the card is read as it is",
                    s_overlay.Empty() ? "no card overlay in this build" :
                                        "the card is not Project+ 3.2.1b's");
  }
  return s_fits ? &s_overlay : nullptr;
}

void SetEnabledForTests(std::optional<bool> enabled)
{
  s_enabled.store(enabled ? (*enabled ? 1 : 0) : -1, std::memory_order_relaxed);
}

void TurnOffOrcaSession()
{
  if (!Enabled())
    return;
  std::string cleared;
  for (const char* name : {"ORCA_SESSION", "ORCA_PROFILE", "ORCA_MOD_DIR"})
  {
    if (Orca::GetEnv(name).empty())
      continue;
#ifdef _WIN32
    _putenv_s(name, "");
#else
    unsetenv(name);
#endif
    cleared += cleared.empty() ? name : std::string(", ") + name;
  }
  if (BoProto::Hooks::Selected() && ShellActive())
  {
    // The Bo backend: Orca's session shell (the app's pads, overlay and Game tab, defaults and
    // embedding) stays on and Orca's own rollback plays the match in Brawl Online's protocol.
    // Only the pack's profile patches and Orca's own online room (OMC) are off.
    // The logs start later (UICommon::Init); the app keeps stderr.
    fmt::print(stderr,
               "Orca: BO mode: bo backend with Orca's session shell on; profile patches and "
               "Orca's own online room off{}\n",
               cleared.empty() ? std::string() : " (the app set " + cleared + ")");
    return;
  }
  NOTICE_LOG_FMT(BRAWLBACK, "BO mode: Orca's session, profile and game patches are off{}",
                 cleared.empty() ? std::string() : " (cleared " + cleared + ")");
}

bool ResolvesOrcaBundle()
{
  return !Enabled();
}

void SelectSessionBackend()
{
  if (!Enabled() || UX::BrawlOnlineSignIn::TestPanelEnabled())
    return;
  if (BoProto::Hooks::Selected())
  {
    BoProto::Backend::Register();
    if (const auto error = ::Online::Session::Select("bo"))
    {
      ::Online::Session::SetBackend(nullptr);
      WARN_LOG_FMT(BRAWLBACK, "BO protocol driver unavailable: {}", *error);
    }
    else
      NOTICE_LOG_FMT(BRAWLBACK, "BO mode: selected bo session backend");
    return;
  }
#ifdef ORCA_BO_SERVERS_HERS_FULL
  // hers-full: the core's own gameplay session, the one a stock Brawl Online player's game runs.
  // Never Orca's session: a stock peer can't speak it.
  ::Gprb::RegisterOnlineBackend();
  if (const auto error = ::Online::Session::Select("gameplay"))
    ERROR_LOG_FMT(BRAWLBACK, "BO mode (hers-full): {}", *error);
#else
  RegisterOrcaLink();
  ::Online::Session::SelectConfigured();
#endif
  NOTICE_LOG_FMT(BRAWLBACK, "BO mode: {}", ::Online::Session::HasBackend() ?
                                               "session backend set" :
                                               "no session backend: a match stays kept");
}

namespace
{
// The checks a boot makes before going online, then online (s_online and the bridge's Reset).
// False, staying offline, when a check refuses. An agent seat that would reach Brawl Online's
// servers exits. OnHardwareInit's, and the app account's on the CPU thread (s_go_online).
bool GoOnline();

void EndFirstSave()
{
  s_first_save.store(false, std::memory_order_relaxed);
  s_making.steps.Release();
  HiddenStart::End();
}
}  // namespace

void OnHardwareInit()
{
  s_online.store(false);
  s_go_online.store(false);
  s_blocks_pause.store(false);
  s_in_match.store(false);
  EndFirstSave();
  s_making = {};
  const bool enabled = Enabled();
  s_shell = enabled && ShellActive() && !Orca::SessionActive();
  JitWarm::OnBoBoot(enabled && !Orca::SessionActive());
  if (!enabled)
    return;
  // Which build and seat this is, before anything can connect.
  NOTICE_LOG_FMT(BRAWLBACK, "BO mode: {} build, {}",
                 Orca::BrawlOnline::LIVE ? "live" : "stand-in only (cannot go live)",
                 Orca::AgentSeat() ? "agent or test seat" : "player's seat");
  GoOnline();
}

namespace
{
bool GoOnline()
{
  // The offline form has no accounts or matchmaking behind it, even with local hosts.
  if (UX::BrawlOnlineSignIn::TestPanelEnabled())
    return false;
  if (YouGameServices() && !YouGameHostsAllowed())
  {
    ERROR_LOG_FMT(BRAWLBACK,
                  "BO mode (YouGame network): matchmaking host '{}', IPv6 '{}', accounts '{}' "
                  "refused: this build plays only on YouGame's servers, so all three must be "
                  "empty; staying offline (set [Online] MatchmakingHost= and AccountsUrl=, and "
                  "leave MatchmakingHost6 and UseDevServer unset)",
                  Config::GetMatchmakingHost(), Config::GetMatchmakingHost6(),
                  Config::GetAccountsUrl());
    return false;
  }
  if (AgentSeatWouldReachHers())
  {
    // An agent or test seat never reaches Brawl Online's servers: agents never
    // match with live players. It refuses to start rather than boot offline and look like a pass.
    ERROR_LOG_FMT(BRAWLBACK,
                  "BO mode: REFUSED: an agent or test seat would reach Brawl Online's servers "
                  "(opt-in file {}, matchmaking host '{}', IPv6 '{}', accounts '{}'); point "
                  "[Online] MatchmakingHost and AccountsUrl at a stand-in and remove the opt-in file",
                  File::Exists(HerServersOptInPath()) ? "present" : "absent",
                  Config::GetMatchmakingHost(), Config::GetMatchmakingHost6(),
                  Config::GetAccountsUrl());
    // The log above is a file the app never sends; stderr is what its crash report carries.
    fmt::print(stderr, "Orca: BO mode: REFUSED (exit 3): an agent or test seat would reach "
                       "brawlonline.net; point [Online] MatchmakingHost and AccountsUrl at a "
                       "stand-in, or leave them empty to stay offline\n");
    std::fflush(nullptr);
    std::_Exit(3);
  }
#ifdef ORCA_BO_LIVE
  // LIVE: an agent or test seat reaches only this machine or the local network, by address too,
  // not just never brawlonline.net by name (BoProto/SeatGuard.h). It exits 3, as the refusal above.
  if (Orca::AgentSeat() && !(BoProto::LiveHostAllowed(true, Config::GetMatchmakingHost()) &&
                             BoProto::LiveHostAllowed(true, Config::GetMatchmakingHost6()) &&
                             BoProto::LiveHostAllowed(true, Config::GetAccountsUrl())))
  {
    ERROR_LOG_FMT(BRAWLBACK,
                  "{}: matchmaking host '{}', IPv6 '{}', accounts '{}' are not on this machine or "
                  "the local network: refused",
                  BoProto::AGENT_SEAT_REFUSED, Config::GetMatchmakingHost(),
                  Config::GetMatchmakingHost6(), Config::GetAccountsUrl());
    BoProto::ExitAgentSeatRefused("matchmaking or accounts host not on this machine or the local "
                                  "network; point them at a stand-in, or leave them empty");
  }
#endif
  if (!OnlineHostsAllowed())
  {
    ERROR_LOG_FMT(BRAWLBACK,
                  "BO mode: matchmaking host '{}', IPv6 '{}', accounts '{}': not allowed or not "
                  "set; staying offline (a build without ORCA_BO_LIVE allows only this machine "
                  "or the local network; set [Online] MatchmakingHost and AccountsUrl to a "
                  "stand-in there, or, in a hers build, make the opt-in file {})",
                  Config::GetMatchmakingHost(), Config::GetMatchmakingHost6(),
                  Config::GetAccountsUrl(), HerServersOptInPath());
    return false;
  }
  // Keep the host/agent checks above at boot. Reset starts the account watcher, rooms and
  // address discovery, so defer it just like a late opt-in until the app has answered.
  if (s_identity_pending.load())
    return false;
  s_online.store(true);
  const ResetCall reset = s_reset_call.load();
  (reset ? reset : ::Online::GameBridge::Reset)();
  return true;
}
}  // namespace

bool Online()
{
  return s_online.load();
}

#ifdef ORCA_BO_LIVE
bool IsBrawlOnlineHost(std::string_view host_or_url)
{
  constexpr std::string_view NAME = "brawlonline.net";
  const std::string host = HostOf(host_or_url);
  return host == NAME || (host.size() > NAME.size() && host.ends_with(NAME) &&
                          host[host.size() - NAME.size() - 1] == '.');
}
#endif

// Whether a configured host may be reached at all: in a live build anything but Brawl Online's own
// domain (and the opt-in file for hers); without ORCA_BO_LIVE only this machine or the local network
// (BoAllowlist.h), so a non-live build names no host of hers.
static bool HostAllowed(std::string_view host_or_url)
{
#ifdef ORCA_BO_LIVE
  return !IsBrawlOnlineHost(host_or_url);
#else
  return Orca::BoNet::IsLocalOrLanHost(host_or_url);
#endif
}

static bool StandInOnly()
{
  // Live builds sign in only at Brawl Online's own accounts server (ACCOUNTS_BASE_URL): never.
  if (Orca::BrawlOnline::LIVE)
    return false;
  const std::string mm = Config::GetMatchmakingHost();
  const std::string mm6 = Config::GetMatchmakingHost6();
  const std::string accounts = Config::GetAccountsUrl();
  return !HostOf(mm).empty() && !HostOf(accounts).empty() && HostAllowed(mm) &&
         (HostOf(mm6).empty() || HostAllowed(mm6)) && HostAllowed(accounts);
}

bool AgentSeatWouldReachHers()
{
  if (!Orca::AgentSeat())
    return false;
  const std::string optin = HerServersOptInPath();
  // The opt-in file on an agent seat is allowed only to test the sign-in against a stand-in.
  const auto outside = [](const std::string& host) {
    return !HostOf(host).empty() && !HostAllowed(host);
  };
  return (!optin.empty() && File::Exists(optin) && !StandInOnly()) ||
         outside(Config::GetMatchmakingHost()) || outside(Config::GetMatchmakingHost6()) ||
         outside(Config::GetAccountsUrl());
}

bool OnlineHostsAllowed()
{
  if (YouGameServices())
    return YouGameHostsAllowed();
  if (AgentSeatWouldReachHers())
    return false;
  const std::string mm = Config::GetMatchmakingHost();
  const std::string mm6 = Config::GetMatchmakingHost6();  // empty: IPv6 off
  const std::string accounts = Config::GetAccountsUrl();
  // A live hers build's opt-in reaches her hosts; a build without ORCA_BO_LIVE never leaves this
  // machine or the local network, opt-in or not.
  if (Orca::BrawlOnline::LIVE && HerServersOptIn())
    return !HostOf(mm).empty() && !HostOf(accounts).empty();
  return !HostOf(mm).empty() && HostAllowed(mm) && (HostOf(mm6).empty() || HostAllowed(mm6)) &&
         !HostOf(accounts).empty() && HostAllowed(accounts);
}

std::string HerServersOptInPath()
{
  // The app's sandbox gives this engine a home folder of its own, so it uses the user folder the
  // app started it with (-u).
  if (OwnEngine())
    return File::GetUserPath(D_USER_IDX) + std::string(HER_SERVERS_OPT_IN_FILE);
#ifdef _WIN32
  std::string home = Orca::GetEnv("USERPROFILE");
#else
  std::string home = Orca::GetEnv("HOME");
#endif
  if (home.empty())
    return {};
  if (home.back() != '/' && home.back() != '\\')
    home.push_back('/');
  return home + std::string(HER_SERVERS_OPT_IN_FILE);
}

bool HerServersOptIn()
{
#ifdef ORCA_BO_SERVERS_HERS
  // Never on an agent or test seat, whatever files the machine has, except in a build without
  // ORCA_BO_LIVE whose hosts all point at a stand-in (StandInOnly): that is how agents test the
  // Brawl Online sign-in, against the stand-in's accounts server.
  const std::string path = HerServersOptInPath();
  return MayUseHerServers(HERS_FULL, !path.empty() && File::Exists(path), Orca::AgentSeat(),
                          StandInOnly());
#else
  return false;
#endif
}

void SetResetCallForTests(ResetCall reset)
{
  s_reset_call.store(reset);
}

bool YouGameNet()
{
  const int forced = s_yougame_net.load(std::memory_order_relaxed);
  if (forced >= 0)
    return forced == 1;
#ifdef ORCA_BO_YOUGAME
  return true;
#else
  return false;
#endif
}

void SetYouGameNetForTests(std::optional<bool> on)
{
  s_yougame_net.store(on ? (*on ? 1 : 0) : -1, std::memory_order_relaxed);
}

bool YouGameServices()
{
#ifdef ORCA_BO_SERVERS_HERS
  return false;
#else
  return YouGameNet();
#endif
}

bool YouGameHostsAllowed()
{
  return Config::GetMatchmakingHost().empty() && Config::GetMatchmakingHost6().empty() &&
         Config::GetAccountsUrl().empty();
}

std::string YouGameDisplayName(std::string_view name)
{
  while (!name.empty() && IsAsciiSpace(name.front()))
    name.remove_prefix(1);
  std::string out;
  size_t units = 0;
  size_t i = 0;
  while (i < name.size())
  {
    const u8 lead = static_cast<u8>(name[i]);
    size_t len;
    u32 cp;
    if (lead < 0x80)
    {
      len = 1;
      cp = lead;
    }
    else if ((lead & 0xE0) == 0xC0)
    {
      len = 2;
      cp = lead & 0x1F;
    }
    else if ((lead & 0xF0) == 0xE0)
    {
      len = 3;
      cp = lead & 0x0F;
    }
    else if ((lead & 0xF8) == 0xF0)
    {
      len = 4;
      cp = lead & 0x07;
    }
    else
    {
      // A continuation byte with no lead, or a byte UTF-8 never uses.
      ++i;
      continue;
    }
    if (i + len > name.size())
      break;
    bool valid = true;
    for (size_t k = 1; k < len; ++k)
    {
      const u8 next = static_cast<u8>(name[i + k]);
      if ((next & 0xC0) != 0x80)
      {
        valid = false;
        break;
      }
      cp = (cp << 6) | (next & 0x3F);
    }
    if (!valid)
    {
      ++i;
      continue;
    }
    const std::string_view bytes = name.substr(i, len);
    i += len;
    // Overlong forms, UTF-16 surrogates and values past Unicode's last are not characters.
    constexpr u32 SMALLEST[] = {0, 0, 0x80, 0x800, 0x10000};
    if (cp < SMALLEST[len] || (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF)
      continue;
    // C0 and C1 control characters, and DEL.
    if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0))
      continue;
    const size_t need = cp > 0xFFFF ? 2 : 1;
    if (units + need > YOUGAME_NAME_UNITS)
      break;
    units += need;
    out.append(bytes);
  }
  while (!out.empty() && IsAsciiSpace(out.back()))
    out.pop_back();
  return out.empty() ? std::string("Player") : out;
}

std::string YouGameConnectCode(std::string_view name, std::string_view id)
{
  std::string code;
  for (const char c : name)
  {
    if (code.size() == 4)
      break;
    if (c >= 'a' && c <= 'z')
      code.push_back(static_cast<char>(c - 'a' + 'A'));
    else if (c >= 'A' && c <= 'Z')
      code.push_back(c);
  }
  while (code.size() < 4)
    code.push_back('X');
  const u64 hash = Fnv1a64(id);
  u64 number = hash % 1000;
  if (number == 0)
    number = 1 + (hash / 1000) % 999;
  code.push_back('#');
  code += std::to_string(number);
  return code;
}

std::optional<YouGameUser> YouGameUserFromHello(const picojson::object& result)
{
  // Signed in: the hello names this game's pseudonym of the account. A guest's is null.
  const auto account = result.find("account");
  if (account == result.end() || !account->second.is<std::string>() ||
      account->second.get<std::string>().empty())
  {
    return std::nullopt;
  }
  const auto player = result.find("player");
  if (player == result.end() || !player->second.is<picojson::object>())
    return std::nullopt;
  const picojson::object& p = player->second.get<picojson::object>();
  const auto id_it = p.find("id");
  if (id_it == p.end() || !id_it->second.is<std::string>())
    return std::nullopt;
  const std::string& id = id_it->second.get<std::string>();
  if (id.empty() || id.size() > YOUGAME_ID_MAX ||
      !std::all_of(id.begin(), id.end(), [](char c) { return c > 0x20 && c < 0x7F; }))
  {
    return std::nullopt;
  }
  std::string name;
  if (const auto name_it = p.find("name");
      name_it != p.end() && name_it->second.is<std::string>())
  {
    name = name_it->second.get<std::string>();
  }
  YouGameUser user;
  user.account = account->second.get<std::string>();
  user.uid = "yg:" + id;
  user.display_name = YouGameDisplayName(name);
  user.connect_code = YouGameConnectCode(name, id);
  return user;
}

std::string YouGameUserJson(const YouGameUser& user)
{
  picojson::object o;
  o["uid"] = picojson::value(user.uid);
  o["displayName"] = picojson::value(user.display_name);
  o["connectCode"] = picojson::value(user.connect_code);
  o["playKey"] = picojson::value(std::string());
  o["latestVersion"] = picojson::value(std::string());
  return picojson::value(o).serialize();
}

bool WriteYouGameUser(const std::string& path, const std::optional<YouGameUser>& user)
{
  if (!user)
    return !File::Exists(path) || File::Delete(path, File::IfAbsentBehavior::NoConsoleWarning);
  const size_t slash = path.find_last_of("/\\");
  if (slash != std::string::npos && !File::CreateFullPath(path.substr(0, slash + 1)))
    return false;
  const std::string temp = File::GetTempFilenameForAtomicWrite(path);
  if (!File::WriteStringToFile(temp, YouGameUserJson(*user)))
  {
    File::Delete(temp, File::IfAbsentBehavior::NoConsoleWarning);
    return false;
  }
  if (!File::RenameSync(temp, path))
  {
    File::Delete(temp, File::IfAbsentBehavior::NoConsoleWarning);
    return false;
  }
  return true;
}

namespace
{
// The bridge's hello as the player's identity. False with no bridge (nothing asked); otherwise true,
// with `user` set, or nullopt and `why` saying why not.
bool HelloUser(std::optional<YouGameUser>* user_out, std::string* why_out)
{
  const HelloCall hello = s_hello_call.load();
  if (!hello && !Orca::Bridge::Ready())
    return false;
  const std::optional<picojson::object> reply = hello ? hello() : BridgeHello();
  std::optional<YouGameUser> user;
  std::string why;
  if (!reply)
  {
    why = "the YouGame app did not answer hello";
  }
  else if (const auto ok = reply->find("ok");
           ok == reply->end() || !ok->second.is<bool>() || !ok->second.get<bool>())
  {
    const auto error = reply->find("error");
    why = fmt::format("the YouGame app refused hello ({})",
                      error != reply->end() && error->second.is<std::string>() ?
                          error->second.get<std::string>() :
                          std::string("no reason given"));
  }
  else if (const auto result = reply->find("result");
           result == reply->end() || !result->second.is<picojson::object>())
  {
    why = "the YouGame app's hello had no result";
  }
  else
  {
    user = YouGameUserFromHello(result->second.get<picojson::object>());
    if (!user)
      why = "signed out of YouGame";
  }
  *user_out = std::move(user);
  *why_out = std::move(why);
  return true;
}

// Copies the kept Brawl Online user.json over the core's, atomically. True when it is there.
[[maybe_unused]] bool CopyHerUserJson(const std::string& from, const std::string& to)
{
  const size_t slash = to.find_last_of("/\\");
  if (slash != std::string::npos && !File::CreateFullPath(to.substr(0, slash + 1)))
    return false;
  const std::string temp = File::GetTempFilenameForAtomicWrite(to);
  if (!File::Copy(from, temp, true) || !File::RenameSync(temp, to))
  {
    File::Delete(temp, File::IfAbsentBehavior::NoConsoleWarning);
    return false;
  }
  return true;
}
}  // namespace

#ifdef ORCA_BO_SERVERS_HERS
namespace
{
// Brawl Online's sign-in for the player, once this PC uses her servers: the core's user.json from
// a kept sign-in, else the sign-in screen. `known` is the bridge's hello when it was read already.
void HerServersSignIn(std::optional<YouGameUser> known)
{
  const std::string target = File::GetUserPath(D_ONLINE_IDX) + "user.json";
  // A user.json a yougame build wrote (uid "yg:...", no play key) is not a Brawl Online sign-in.
  if (std::string text; File::ReadFileToString(target, text))
  {
    picojson::value v;
    const bool parsed = picojson::parse(v, text).empty() && v.is<picojson::object>();
    // Only the field names are checked; no value is logged (playKey is a bearer key).
    const auto has = [&](const char* key) {
      return parsed && v.contains(key) && v.get(key).is<std::string>() &&
             !v.get(key).get<std::string>().empty();
    };
    const bool yougame = has("uid") && v.get("uid").get<std::string>().starts_with("yg:");
    if (!yougame && has("uid") && has("playKey") && has("connectCode"))
    {
      NOTICE_LOG_FMT(BRAWLBACK, "BO mode (her servers): user.json present");
      return;
    }
    if (!yougame)
    {
      // A copy the app linked in, or one left from a crash, that lacks a field her core needs:
      // set it aside (never deleted, never read again here) and offer the sign-in screen.
      const bool moved = File::Rename(target, target + ".incomplete");
      NOTICE_LOG_FMT(BRAWLBACK,
                     "BO mode (her servers): user.json incomplete (needs uid, playKey, "
                     "connectCode); {}",
                     moved ? "set aside as user.json.incomplete" : "NOT set aside");
      if (!moved)
        return;
    }
    else
    {
      // Gone before the first boot, so the core's watcher waits for the Brawl Online one.
      File::Delete(target, File::IfAbsentBehavior::NoConsoleWarning);
    }
  }
  std::optional<YouGameUser> user;
  std::string why;
  const bool stand_in = Orca::AgentSeat() && StandInOnly();
  if (stand_in)
  {
    // An agent seat signs in at the stand-in's accounts server, never Brawl Online's.
    const bool set = Orca::BrawlOnline::SetStandInAccountsUrl(Config::GetAccountsUrl());
    NOTICE_LOG_FMT(BRAWLBACK, "BO mode (her servers, agent seat): stand-in accounts server {} {}",
                   Config::GetAccountsUrl(), set ? "set" : "REFUSED");
    if (!set)
      return;
  }
  // ORCA_TEST_BO_HELLO="<player id>|<name>": an agent seat on a stand-in has no YouGame app, so
  // this stands in for the bridge's hello (the player the screen signs in for). Nowhere else.
  if (const std::string hello = Orca::GetEnv("ORCA_TEST_BO_HELLO"); stand_in && !hello.empty())
  {
    const size_t bar = hello.find('|');
    user = YouGameUser{"yg:" + hello.substr(0, bar),
                       bar == std::string::npos ? std::string("Player") : hello.substr(bar + 1), {}};
    NOTICE_LOG_FMT(BRAWLBACK, "BO mode (her servers, agent seat): test hello for {}",
                   user->display_name);
  }
  else if (known)
  {
    user = std::move(known);
  }
  else if (!HelloUser(&user, &why))
  {
    NOTICE_LOG_FMT(BRAWLBACK, "BO mode (her servers): no YouGame bridge; no Brawl Online sign-in");
    return;
  }
  if (!user || user->uid.size() <= 3)
  {
    NOTICE_LOG_FMT(BRAWLBACK, "BO mode (her servers): {}; no Brawl Online sign-in", why);
    return;
  }
  const std::string player_id = user->uid.substr(3);  // "yg:" + the hello's player.id
  const std::string kept = Orca::UX::BrawlOnlineSignIn::Open(
      player_id, user->display_name, [target](const std::string& path) {
        const bool ok = !path.empty() && CopyHerUserJson(path, target);
        NOTICE_LOG_FMT(BRAWLBACK, "BO mode (her servers): signed in to Brawl Online; user.json {}",
                       ok ? "copied in" : "NOT copied");
      });
  if (kept.empty())
  {
    NOTICE_LOG_FMT(BRAWLBACK, "BO mode (her servers): Brawl Online sign-in opened");
    return;
  }
  NOTICE_LOG_FMT(BRAWLBACK, "BO mode (her servers): signed in on this PC before; user.json {}",
                 CopyHerUserJson(kept, target) ? "copied in" : "NOT copied");
}

}  // namespace
#endif

void HerServersIdentity()
{
#ifdef ORCA_BO_SERVERS_HERS
  if (!Enabled() || YouGameServices())
    return;
  if (!HerServersOptIn())
  {
    NOTICE_LOG_FMT(BRAWLBACK, "BO mode (her servers): {}; staying offline",
                   Orca::AgentSeat() ? "an agent or test seat without a stand-in" :
                                       "no opt-in file at " + HerServersOptInPath());
    return;
  }
  HerServersSignIn(std::nullopt);
#endif
}

void StartIdentity(bool commands)
{
  if (commands && Enabled() && ShellActive() && !SessionActive() &&
      !UX::BrawlOnlineSignIn::TestPanelEnabled())
  {
    BoProto::AppAccount().Begin();
    s_identity_pending = true;
    return;
  }
  YouGameIdentity();
}

namespace
{
void AccountResult(bool was_signed_in, std::string_view reply)
{
  // Revoke both an unclaimed object and a login already taken by the core's watcher.
  if (was_signed_in && !BoProto::AppAccount().SignedIn())
  {
    ::Online::Client::GetUser().LogOut();
    ::Online::Client::CancelGameSearch();
  }
  if (!reply.empty())
    Status::Line(reply);
}
}  // namespace

void AccountCaps()
{
  auto& account = BoProto::AppAccount();
  const bool signed_in = account.SignedIn();
  AccountResult(signed_in, account.Agree(Status::Cap("boaccount"), BoProto::Account::Clock::now()));
}

void AccountCommand(std::string& line)
{
  auto& account = BoProto::AppAccount();
  const bool signed_in = account.SignedIn();
  AccountResult(signed_in, account.Command(line, BoProto::Account::Clock::now()));
  DEBUG_LOG_FMT(BRAWLBACK, "Orca: boaccount <redacted>");
}

void PollIdentity()
{
  if (!s_identity_pending.load())
    return;
  auto& account = BoProto::AppAccount();
  if (const auto reply = account.Tick(BoProto::Account::Clock::now()); !reply.empty())
    Status::Line(reply);
  if (account.Waiting())
    return;
  if (!account.InMemory())
  {
    if (account.FellBack())
    {
      NOTICE_LOG_FMT(BRAWLBACK, "BO mode: app account handoff ended without an account; using the "
                                "linked sign-in file");
    }
    YouGameIdentity();
  }
  s_identity_pending = false;
  s_go_online = true;  // CPU thread runs GameBridge::Reset at the next frame boundary.
}

void YouGameIdentity()
{
  if (!Enabled() || UX::BrawlOnlineSignIn::OpenTestPanelIfRequested())
    return;
  if (!YouGameServices())
  {
    HerServersIdentity();
    return;
  }
  const std::string path = File::GetUserPath(D_ONLINE_IDX) + "user.json";
  std::optional<YouGameUser> user;
  std::string why;
  if (!HelloUser(&user, &why))
  {
    NOTICE_LOG_FMT(BRAWLBACK,
                   "BO mode (YouGame network): no YouGame bridge (YOUGAME_STDIO=1 and --embed); "
                   "user.json left as it is");
    return;
  }
  if (!WriteYouGameUser(path, user))
  {
    ERROR_LOG_FMT(BRAWLBACK, "BO mode (YouGame network): couldn't {} {}",
                  user ? "write" : "delete", path);
    return;
  }
  if (user)
  {
    NOTICE_LOG_FMT(BRAWLBACK, "BO mode (YouGame network): signed in as {} ({}); user.json written",
                   user->display_name, user->connect_code);
  }
  else
  {
    NOTICE_LOG_FMT(BRAWLBACK, "BO mode (YouGame network): {}; no user.json (signed out)", why);
  }
}

void SetHelloCallForTests(HelloCall hello)
{
  s_hello_call.store(hello);
}

void Shutdown()
{
  if (!Enabled())
    return;
  BoProto::AppAccount().Drop();
  s_identity_pending = false;
  const ShutdownCall shutdown = s_shutdown_call.load();
  (shutdown ? shutdown : ::Online::Client::Shutdown)();
}

void SetShutdownCallForTests(ShutdownCall shutdown)
{
  s_shutdown_call.store(shutdown);
}

void OnNewField()
{
  if (Enabled())
    ::Online::GameAlive::Beat();
}

bool KnownAccess(u32 pc, u32 address, bool write)
{
  struct Access
  {
    u32 pc;
    u32 address;
    bool write;
    bool operator==(const Access&) const = default;
  };
  static constexpr std::array<Access, 6> KNOWN{{
      {0x801491E8, 0x3498, true},
      {0x80145BB8, 0x0020, false},
      {0x8014BFB8, 0x34A4, false},
      {0x800CF748, 0x3430, true},
      {0x800CD284, 0x33F4, true},
      // Match load: lwz r3, -0x3fec(r13) (the null network object); lbz r3, 0x33f6(r3).
      {0x800CCEBC, 0x33F6, false},
  }};
  return std::ranges::find(KNOWN, Access{pc, address, write}) != KNOWN.end();
}

bool HookFrameEnd()
{
  // Brawl, a launcher (a .dol or .elf gets "ID-<file name>"), or no game yet ("00000000"): the
  // game IDs the core's own Dolphin tree hooks.
  const std::string game_id = SConfig::GetInstance().GetGameID();
  if (!game_id.starts_with("RSB") && !game_id.starts_with("ID-") && game_id != "00000000" &&
      !game_id.empty())
  {
    INFO_LOG_FMT(BRAWLBACK, "BO mode: {} is not Brawl; no FRAME_END hook", game_id);
    return false;
  }
  if (const Orca::Profile* profile = Orca::ActiveProfile();
      profile && profile->frame_hook && *profile->frame_hook != FRAME_END)
  {
    ERROR_LOG_FMT(BRAWLBACK,
                  "BO mode: {}'s frame boundary is at {:08x}, not Brawl's FRAME_END {:08x}; no "
                  "frame boundary hook",
                  profile->game_id, *profile->frame_hook, FRAME_END);
    return false;
  }
  NOTICE_LOG_FMT(BRAWLBACK, "BO mode: frame-end hook at {:08x}", FRAME_END);
  return true;
}

bool OrcaSessionAtFrameEnd()
{
  if (!Orca::SessionActive())
    return false;
  const Orca::Profile* profile = Orca::ActiveProfile();
  return profile && profile->frame_hook == FRAME_END;
}

FrameEndRoute Route(bool orca_session, u32 word_at_frame_end)
{
  if (orca_session)
    return FrameEndRoute::OrcaSession;
  if (word_at_frame_end == FRAME_END_WORD)
    return FrameEndRoute::Bridge;
  return FrameEndRoute::None;
}

bool BlocksPause()
{
  return s_blocks_pause.load(std::memory_order_relaxed);
}

bool InMatch()
{
  return s_in_match.load(std::memory_order_relaxed) || Gprb::HostPadsScheduled() ||
         BoProto::Hooks::InMatchAnyThread();
}

namespace
{
std::string SaveFolder()
{
  return Common::GetTitleDataPath(SAVE_TITLE, Common::FromWhichRoot::Configured);
}

// The emulated directory listing filters host entries and can report an empty folder on I/O
// failure. Require independent confirmation before supplying input or changing any defaults.
bool EmptySaveFolder()
{
  const auto path = StringToPath(SaveFolder());
  std::error_code ec;
  const auto status = std::filesystem::symlink_status(path, ec);
  if (ec)
    return ec == std::errc::no_such_file_or_directory;
  return status.type() == std::filesystem::file_type::not_found ||
         (std::filesystem::is_directory(status) && std::filesystem::is_empty(path, ec) && !ec);
}
}  // namespace

void ArmFirstSave()
{
  if (s_shell && EmptySaveFolder())
  {
    s_first_save.store(true, std::memory_order_relaxed);
    NOTICE_LOG_FMT(ROLLBACK, "BO mode: empty NAND title {:016x}, waiting for scBoot", SAVE_TITLE);
  }
}

std::optional<bool> FirstSaveInput()
{
  return s_making.steps.Input();
}

bool FirstSaveAhead()
{
  return s_first_save.load(std::memory_order_relaxed);
}

namespace
{
// What the game has put into its save folder so far. The folder was empty when this boot began.
u64 SavedBytes()
{
  u64 bytes = 0;
  std::error_code ec;
  for (std::filesystem::directory_iterator it(StringToPath(SaveFolder()), ec), end;
       !ec && it != end; it.increment(ec))
  {
    std::error_code file;
    if (const auto size = it->file_size(file); !file)
      bytes += size;
  }
  return bytes;
}

// The same words as the first group of PPLUS321.patches: the game's own "continue without saving".
void ContinueWithoutSaving(const Core::CPUThreadGuard& guard, const UX::GuestMemory& memory)
{
  constexpr u32 TASK = 0x811A6430;
  constexpr std::array<std::pair<u32, u32>, 6> WORDS{{{0x80030068, 0x88030048},
                                                      {0x83E3005C, 0x54000634},
                                                      {0x2C000000, 0x98030048},
                                                      {0x4182001C, 0x38000037},
                                                      {0x7C030378, 0x90030078},
                                                      {0x4AF193ED, 0x48001204}}};
  for (u32 i = 0; i < WORDS.size(); ++i)
  {
    if (!memory.Valid(TASK + 4 * i) || memory.Read32(TASK + 4 * i) != WORDS[i].first)
      return;
  }
  for (u32 i = 0; i < WORDS.size(); ++i)
    ApplyMemoryPatch<u32>(guard, WORDS[i].second, TASK + 4 * i);
}

// The same words as the items group of PPLUS321.patches, which describes them: a new player's item
// frequency is None. Only until the menu of the boot that makes the save, so long before any online
// match, whose rules set their own. Nobody's own choice is replaced: there is none yet.
void ItemsOffInANewSave(const Core::CPUThreadGuard& guard, const UX::GuestMemory& memory)
{
  constexpr u32 ITEMS = 0x9017BE50;
  constexpr std::array<u32, 4> DEFAULTS{0x02000000, 0, 0xFFE7FFFF, 0xFFFFFFFF};
  for (u32 i = 0; i < DEFAULTS.size(); ++i)
  {
    if (!memory.Valid(ITEMS + 4 * i) || memory.Read32(ITEMS + 4 * i) != DEFAULTS[i])
      return;
  }
  PowerPC::MMU::HostWrite<u32>(guard, 0, ITEMS);
  PowerPC::MMU::HostWrite<u32>(guard, 0x4F524341, ITEMS + 4);  // 'ORCA'
  NOTICE_LOG_FMT(ROLLBACK, "BO mode: items are off in the new save");
}

// P+ makes its own stock save, out of the player's sight (Omc/FirstSave.h).
void FirstSaveFrame(const Core::CPUThreadGuard& guard, const UX::GuestMemory& memory,
                    std::string_view scene)
{
  if (!FirstSaveAhead())
    return;
  SaveMaking& making = s_making;
  // A restore could have landed since WiiRoot checked. Until our first Yes, any entry is
  // someone else's. Once the game starts writing, never apply the defaults again.
  if (!making.confirmed && scene == "scBoot" && !EmptySaveFolder())
  {
    EndFirstSave();
    return;
  }
  if (!making.disk_full)
  {
    std::error_code ec;
    const auto disk = std::filesystem::space(
        StringToPath(Common::RootUserPath(Common::FromWhichRoot::Configured)), ec);
    making.disk_full = !ec && disk.available < Omc::FirstSave::NEEDED;
  }
  if (*making.disk_full)
  {
    if (scene == "scBoot")
      ContinueWithoutSaving(guard, memory);
    if (Omc::FirstSave::ReachedGame(scene) || ++making.frame > Omc::FirstSave::LAST_FRAME_ELSEWHERE)
    {
      UX::ShowNotice(std::string(Omc::FirstSave::DISK_FULL));
      EndFirstSave();
    }
    return;
  }
  if (!making.confirmed && scene == "scBoot")
    ItemsOffInANewSave(guard, memory);
  const auto now = std::chrono::steady_clock::now();
  if (!making.since)
    making.since = now;
  // The game writes 15 MB in one go. Two seconds without a new byte, and it is done.
  if (++making.frame % 10 == 0)
  {
    if (const u64 bytes = SavedBytes(); bytes != making.bytes)
    {
      making.bytes = bytes;
      making.changed = making.frame;
    }
  }
  const bool written = making.bytes != 0;
  if (!making.steps.Frame(memory, scene, written,
                          written && making.frame - making.changed < 120))
  {
    NOTICE_LOG_FMT(ROLLBACK, "BO mode: first start: {} after {} ms, at {}",
                   written ? "save made" : "no save made",
                   std::chrono::duration_cast<std::chrono::milliseconds>(now - *making.since)
                       .count(),
                   scene);
    EndFirstSave();
    return;
  }
  if (making.steps.Input().value_or(false))
    making.confirmed = true;
  // On a very slow machine the player reads what is going on instead of looking at nothing.
  if (now - *making.since < std::chrono::seconds(20))
  {
    HiddenStart::Begin();
  }
  else
  {
    HiddenStart::End();
    UX::SetWaitLine(std::string(Omc::FirstSave::LINE), 500);
  }
}

// Only host state, once per forward frame. BO never enters the Orca rollback dispatcher,
// so this is where queued graphics settings take effect and the boot throttle ends.
void ShellFrame(bool local)
{
  if (!s_shell)
    return;
  s_blocks_pause.store(!local, std::memory_order_relaxed);
  if (!local && FirstSaveAhead())
    EndFirstSave();
  Status::GameStarted();
  const bool visible = UX::HostVisible();
  UX::FrameBoundary(visible, 0, 0);
  Perf::OnBoundary({.first_run = true, .hidden = !visible});
  // Her server's refusals on screen, not only the game's error sound (Refusal.h).
  BrawlOnline::Refusal::Poll();
}

// Share the already gated scene read with the BO menu warm-up.
std::string NoteScene(const Core::CPUThreadGuard& guard)
{
  if (!JitWarm::ScenesReadable())
    return {};
  std::string scene = Orca::UX::Game().SceneName(guard);
  Common::PictureGap::SetScene(scene);
  return scene;
}
}  // namespace

void FrameEnd(const Core::CPUThreadGuard& guard)
{
  const bool proto = BoProto::Hooks::Selected();
  if (FirstSaveAhead() && (InMatch() || OrcaSessionAtFrameEnd()))
    EndFirstSave();
  if (proto && BoProto::Hooks::Running())
  {
    // Orca's own rollback runs the match: the shell's overlay, Game tab and status follow its
    // real frames only, and the host may not pause one machine of a match.
    if (!::Rollback::IsResimulating())
    {
      ShellFrame(false);
      ::Rollback::Harness::OnFrameBoundary(guard);
    }
    RunReplaced(guard);
    return;
  }
  const std::string scene = NoteScene(guard);
#ifdef ORCA_BO_SERVERS_HERS_FULL
  // hers-full: the core's gameplay session takes the frame end first, as in her Dolphin tree.
  if (!proto && Hers::SessionFrameEnd(guard))
  {
    JitWarm::OnBoBoundary(guard, {}, false);  // disarm only
    s_in_match.store(Gprb::Session::InMatchSimulation(), std::memory_order_relaxed);
    // Test seats only: a pad script (YG_INPUT) keeps counting through the match. A resimulated
    // frame is not a new frame, so only the session's real frames tick it.
    if (!Hers::ResimulationPass())
    {
      ShellFrame(false);
      ::Rollback::Harness::OnFrameBoundary(guard);
    }
    return;
  }
#endif
  // The session's frame boundary runs before the store, as the profile's Start hook did: its
  // snapshots resume here, and the store then runs on the state they put back.
  switch (Route(!proto && OrcaSessionAtFrameEnd(), PowerPC::MMU::HostRead<u32>(guard, FRAME_END)))
  {
  case FrameEndRoute::OrcaSession:
  {
    const FrameEndCall call = s_orca_session_call.load();
    (call ? call : ::Rollback::OnFrameBoundary)(guard);
    break;
  }
  case FrameEndRoute::Bridge:
  {
    // The bridge may be online long before a session opens. Only warm in local menus, never
    // during a session (including its character select), playback or a re-run.
    const bool local = proto || (!::Rollback::LinkSession::Active() &&
                                 !Gprb::Session::InMatchSimulation() &&
                                 !Gprb::Session::IsPlayback() && !Gprb::Session::GetLobby().active);
    s_in_match.store(::Rollback::LinkSession::Active() || Gprb::Session::InMatchSimulation(),
                     std::memory_order_relaxed);
    const bool forward = !::Rollback::IsResimulating();
    // The Bo backend's barrier and countdown are already the match: no host pause there.
    if (forward)
      ShellFrame(local && !(proto && BoProto::Hooks::InMatch()));
    JitWarm::OnBoBoundary(guard, scene, local && forward);
    // BO boots without Orca's frame boundary. Complete the local save even before opt-in.
    if (local)
    {
      UX::GuardMemory memory(guard);
      const std::string current = UX::ReadSceneName(memory);
      if (forward)
        FirstSaveFrame(guard, memory, current);
      // Orca checks the match scene at the call site, outside UnlockBrawl.
      if (current != "scMelee")
      {
#ifdef ORCA_BO_LIVE
        // Her servers pair us with stock clients: keep stage flags as a fresh stock save has them.
        Omc::Hooks::UnlockBrawl(memory, false);
#else
        Omc::Hooks::UnlockBrawl(memory);
#endif
      }
    }
    // Offline: the bridge's searches would connect. Unless the opt-in button turned Brawl
    // Online's servers on since the boot: then online from this frame, here on the CPU thread.
    if (!Online() && !(s_go_online.exchange(false) && GoOnline()))
      break;
    const FrameEndCall call = s_bridge_call.load();
    (call ? call : ::Online::GameBridge::OnFrameEnd)(guard);
    break;
  }
  case FrameEndRoute::None:
    break;
  }
#ifdef ORCA_BO_SERVERS_HERS_FULL
  // Test seats only: a pad script (YG_INPUT) counts frames and scenes from here, since no Orca
  // session runs Rollback::OnFrameBoundary in hers-full. Without YG_INPUT it returns at once.
  if (!OrcaSessionAtFrameEnd())
    ::Rollback::Harness::OnFrameBoundary(guard);
#endif
  RunReplaced(guard);
#ifdef ORCA_BO_SERVERS_HERS_FULL
  if (!proto)
    Hers::AfterFrameEnd(guard);
#endif
}

void SetFrameEndCallsForTests(FrameEndCall orca_session, FrameEndCall bridge)
{
  s_orca_session_call.store(orca_session);
  s_bridge_call.store(bridge);
}
}  // namespace Orca::BoMode
