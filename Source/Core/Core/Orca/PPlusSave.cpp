// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/PPlusSave.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
#include <optional>
#include <sstream>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#else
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
#include "Common/Swap.h"
#include "Core/HW/WiiSaveStructs.h"
#include "Core/Orca/SoloSave.h"

namespace Orca
{
namespace fs = std::filesystem;
namespace
{
bool CopyFileSynced(const fs::path& from, const fs::path& to)
{
  File::IOFile input(PathToString(from), "rb");
  const auto size = input.GetSizeOnDisk();
  if (!size || *size > 512 * 1024 * 1024)
    return false;
  std::vector<u8> bytes(*size);
  if (!bytes.empty() && !input.ReadBytes(bytes.data(), bytes.size()))
    return false;
  File::IOFile out(PathToString(to), "wb");
  if (!out || (!bytes.empty() && !out.WriteBytes(bytes.data(), bytes.size())) || !out.Flush())
    return false;
#ifdef _WIN32
  return _commit(_fileno(out.GetHandle())) == 0 && out.Close();
#else
  return fsync(fileno(out.GetHandle())) == 0 && out.Close();
#endif
}

bool Blank(const std::vector<u8>& bytes)
{
  return std::ranges::none_of(bytes, [](u8 b) { return b != 0 && b != 0xff; });
}

// The game writes the same bytes to both files. So when a power cut left one of them blank, the
// other one still has all tags and settings. Returns the blank one, then the good one.
std::optional<std::pair<fs::path, fs::path>> HalfBlankRecord(const fs::path& root)
{
  const std::array<fs::path, 2> paths{root / "autosv0.bin", root / "autosv1.bin"};
  std::array<std::vector<u8>, 2> bytes;
  for (size_t i = 0; i < paths.size(); ++i)
  {
    File::IOFile in(PathToString(paths[i]), "rb");
    const auto size = in.GetSizeOnDisk();
    if (!size || *size > 1024 * 1024)
      return std::nullopt;
    bytes[i].resize(*size);
    if (!bytes[i].empty() && !in.ReadBytes(bytes[i].data(), bytes[i].size()))
      return std::nullopt;
  }
  const size_t blank = Blank(bytes[0]) ? 0 : 1, good = 1 - blank;
  if (!Blank(bytes[blank]) || Blank(bytes[good]) || bytes[good].size() < bytes[blank].size())
    return std::nullopt;
  return std::pair{paths[blank], paths[good]};
}

// The album is a VFF volume, whose header says how long the file is. Project+ makes it 14,630,912
// bytes long, and that is what the header of a real one says (0x00DF4000).
bool CutShort(const std::vector<u8>& album)
{
  return album.size() >= 12 && std::memcmp(album.data(), "VFF ", 4) == 0 &&
         Common::swap32(album.data() + 8) > album.size();
}

// An engine that ends in any way lets go of its lock.
bool LockFile(File::IOFile& file, const fs::path& path, const char* mode)
{
  if (!Netplay::InListing(PathToString(path)) || !file.Open(PathToString(path), mode))
    return false;
#ifndef _WIN32
  if (flock(fileno(file.GetHandle()), LOCK_EX | LOCK_NB) != 0)
  {
    file.Close();
    return false;
  }
#endif
  return true;
}

bool WriteSynced(const fs::path& path, const std::string& text)
{
  return Netplay::SoloSave::Write(PathToString(path),
                                  {reinterpret_cast<const u8*>(text.data()), text.size()});
}

constexpr std::string_view VERSION = "pplus1";
constexpr std::string_view CHECKED_RECORD = "pplus.checked";
constexpr std::string_view LOST = "pplus-lost";
constexpr std::string_view DAMAGED = "pplus-damaged-";

// pplus-xxxxxxxx, on Windows also with .old: the only names Publish makes for a moment.
bool Interrupted(std::string_view name)
{
  if (!name.starts_with("pplus-"))
    return false;
  name.remove_prefix(6);
  if (name.ends_with(".old"))
    name.remove_suffix(4);
  return name.size() == 8 && name.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

std::vector<fs::path> InterruptedIn(const fs::path& parent)
{
  std::vector<fs::path> left;
  std::error_code ec;
  for (fs::directory_iterator it(parent, ec), end; !ec && it != end; it.increment(ec))
  {
    std::error_code status_ec;
    if (Interrupted(PathToString(it->path().filename())) &&
        fs::is_directory(it->symlink_status(status_ec)))
      left.push_back(it->path());
  }
  return left;
}

// Within the last minute, by anyone.
bool JustWritten(const fs::path& root)
{
  using namespace std::chrono_literals;
  const auto now = fs::file_time_type::clock::now();
  std::error_code ec;
  for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
  {
    std::error_code time_ec;
    const auto time = it->last_write_time(time_ec);
    if (!time_ec && now - time < 1min && time - now < 1min)
      return true;
  }
  return false;
}

fs::path Previous(fs::path source)
{
#ifdef _WIN32
  source += ".old";
#endif
  return source;
}
}  // namespace

std::optional<PPlusSave::Image> PPlusSave::Read(const Path& root, bool normalize, bool* damaged)
{
  const auto broken = [&]() -> std::optional<Image> {
    if (damaged)
      *damaged = true;
    return std::nullopt;
  };
  std::error_code ec;
  if (!Netplay::InListing(PathToString(root)))
    return std::nullopt;
  const auto type = fs::symlink_status(root, ec);
  if (type.type() == fs::file_type::not_found && (!ec || ec == std::errc::no_such_file_or_directory))
    return Image{};
  if (ec || !fs::is_directory(type))
    return std::nullopt;
  Image image;
  image[Path{}] = {};
  for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
  {
    const auto path = it->path();
    if (!Netplay::InListing(PathToString(path)))
      return std::nullopt;
    const auto status = it->symlink_status(ec);
    if (ec || (!fs::is_regular_file(status) && !fs::is_directory(status)))
      return std::nullopt;
    const auto name = path.lexically_relative(root);
    auto& entry = image[name];
    if (fs::is_directory(status))
      continue;
    File::IOFile in(PathToString(path), "rb");
    const auto size = in.GetSizeOnDisk();
    if (!size || *size > 512 * 1024 * 1024)
      return std::nullopt;
    std::vector<u8> bytes(*size);
    if ((!bytes.empty() && !in.ReadBytes(bytes.data(), bytes.size())) || in.GetSizeOnDisk() != size)
      return std::nullopt;
    if (name == "banner.bin")
    {
      if (bytes.size() < WiiSave::FULL_BNR_MIN || bytes.size() > WiiSave::FULL_BNR_MAX ||
          (bytes.size() - WiiSave::BNR_SZ) % WiiSave::ICON_SZ || bytes[0] != 'W' ||
          bytes[1] != 'I' || bytes[2] != 'B' || bytes[3] != 'N')
        return broken();
      if (normalize)
        bytes[7] &= ~1;  // WiiSave::ReadHeader
    }
    if (name == "collect.vff" && (Blank(bytes) || CutShort(bytes)))
      return broken();
    // The game always writes the two together, with the same bytes. Never blank in a real save, but
    // that is what a power cut can leave.
    if ((name == "autosv0.bin" || name == "autosv1.bin") && Blank(bytes))
      return broken();
    entry.digest = XXH3_64bits(bytes.data(), bytes.size());
    entry.size = *size;
  }
  if (ec)
    return std::nullopt;
  return image;
}

bool PPlusSave::Usable(const Image& image)
{
  const auto banner = image.find("banner.bin"), data = image.find("collect.vff");
  // Never accept a banner by itself. The album's own header says whether it is whole (CutShort).
  // This is only for one without a header, so far below the real size: too high, and every good
  // save counts as damaged.
  constexpr u64 ALBUM_MIN = 1024 * 1024;
  return banner != image.end() && banner->second.digest && data != image.end() &&
         data->second.digest && data->second.size >= ALBUM_MIN;
}

u64 PPlusSave::Digest(const Image& image)
{
  std::string text;
  for (const auto& [name, entry] : image)
  {
    text += fmt::format("{}\n{} {:016x} {}\n", PathToString(name), entry.digest.has_value(),
                        entry.digest.value_or(0), entry.size);
  }
  return XXH3_64bits(text.data(), text.size());
}

PPlusSave::Image PPlusSave::Personal(Image image)
{
  image.erase(Path{"banner.bin"});
  image.erase(Path{"collect.vff"});
  return image;
}

bool HoldsForcedChallenges(const u8* bytes, u64 size)
{
  constexpr std::ptrdiff_t CHALLENGES = 0x80;
  const u8* const end = bytes + size;
  return std::search_n(bytes, end, CHALLENGES, u8{2}) != end;
}

bool PPlusSave::HasRecord() const
{
  return m_original && (m_original->contains("autosv0.bin") || m_original->contains("autosv1.bin"));
}

PPlusSave::Image PPlusSave::Compose(const Image& session, const Names& unsure, Sources* others) const
{
  Image image = session;
  const Image& good = m_checked ? *m_checked : *m_original;
  for (const std::string& name : unsure)
  {
    const auto file = StringToPath(std::string_view(name).substr(1));  // without its '/'
    image.erase(file);
    if (const auto it = good.find(file); it != good.end())
    {
      image[file] = it->second;
      (*others)[file] = m_checked ? m_checked_path : m_live;
    }
  }
  return image;
}

bool PPlusSave::Copy(const Path& from, const Path& to, const Image& image, Writer write,
                     const Sources& others)
{
  // A map by path: every folder comes before what is in it.
  for (const auto& [name, entry] : image)
  {
    std::error_code ec;
    const auto other = others.find(name);
    const Path& source = other == others.end() ? from : other->second;
    if (!name.empty() && !(entry.digest ? write(source / name, to / name) :
                                          fs::create_directory(to / name, ec)))
      return false;
  }
  return true;
}

// By name in the order they were made.
fs::path PPlusSave::DamagedName(const Path& parent)
{
  const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch());
  for (int attempt = 0; attempt < 8; ++attempt)
  {
    const auto path =
        parent / fmt::format("{}{:012x}-{:08x}", DAMAGED, static_cast<u64>(now.count()),
                             Common::Random::GenerateValue<u32>());
    std::error_code ec;
    if (fs::symlink_status(path, ec).type() == fs::file_type::not_found)
      return path;
  }
  return {};
}

void PPlusSave::TrimDamaged(const Path& parent)
{
  std::vector<Path> all;
  std::error_code ec;
  for (fs::directory_iterator it(parent, ec), end; !ec && it != end; it.increment(ec))
  {
    std::error_code status_ec;
    if (PathToString(it->path().filename()).starts_with(DAMAGED) &&
        fs::is_directory(it->symlink_status(status_ec)))
      all.push_back(it->path());
  }
  std::sort(all.begin(), all.end());
  for (size_t i = 1; i + 2 < all.size(); ++i)
    fs::remove_all(all[i], ec);
}

PPlusSave::PPlusSave(std::string live, std::string session, Installer install, Writer write)
    : m_live(StringToPath(live)), m_session(StringToPath(session)),
      m_install(install ? install : Netplay::SoloSave::Install),
      m_write(write ? write : CopyFileSynced), m_original(Read(m_live))
{
}

const char* PPlusSave::CheckSeed(bool copied)
{
  const auto seed = Read(m_session);
  if (!m_original || !seed || Read(m_live) != m_original)
    return "unreadable or changed original";
  if (Empty() ? seed->size() > 1 :
                !copied || !Usable(*m_original) || Read(m_live, true) != seed)
    return "incomplete or unusable seed";
  m_seed = seed;
  return nullptr;
}

bool PPlusSave::DropChecked()
{
  if (!m_checked)
    return true;
  std::error_code ec;
  // Without its record no start finds the copy.
  fs::remove(m_checked_path.parent_path() / CHECKED_RECORD, ec);
  if (ec)
    return false;
  m_checked.reset();
  fs::remove_all(m_checked_path, ec);
  return true;
}

const char* PPlusSave::Checkpoint(bool loaded, const std::string& folder, const Names& unsure)
{
  if (!m_seed || !m_original)
    return "unverified seed";
  auto next = Read(m_session);
  Sources others;
  if (next)
    next = Compose(*next, unsure, &others);
  if (!next || !Usable(*next))
    return "incomplete session save";
  if (next == m_checked)
    return nullptr;
  // Changed and changed back, or never changed: what is on disk is right, and a copy isn't. The
  // seed's banner has its "do not copy" flag cleared, and the game sets that again at every start,
  // so mostly it is the original that is equal.
  if (next == m_seed || next == m_original)
    return DropChecked() ? nullptr : "outdated checkpoint still there";
  if (!loaded && !m_created)
    return "original not loaded by the game";
  const auto root = StringToPath(folder);
  auto copy = root / "a";
  if (m_checked && copy == m_checked_path)
    copy = root / "b";
  if (!Netplay::InListing(PathToString(copy)))
    return "invalid checkpoint path";
  std::error_code ec;
  fs::remove_all(copy, ec);
  if (ec || !fs::create_directories(copy, ec))
    return "cannot create checkpoint";
  if (!Copy(m_session, copy, *next, m_write, others))
    return "checkpoint write failed";
  if (Read(copy) != next)
    return "checkpoint readback failed";
  // For the next start, should this one not end well. The record changes over in one step, and
  // only then does the older copy go.
  const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch());
  const auto fresh = root / "pplus.checked.new";
  if (!WriteSynced(fresh, fmt::format("{} {:x} {:x} {:x} {}\n", VERSION, Digest(*m_original),
                                      Digest(*next), static_cast<u64>(now.count()),
                                      PathToString(copy.filename()))))
    return "checkpoint record failed";
  fs::rename(fresh, root / CHECKED_RECORD, ec);
  if (ec)
    return "checkpoint record failed";
  const auto old = m_checked ? m_checked_path : Path{};
  m_checked = next;
  m_checked_path = copy;
  if (!old.empty())
    fs::remove_all(old, ec);
  return nullptr;
}

bool PPlusSave::KeepAside(const std::string& session, const std::string& live)
{
  const auto parent = StringToPath(live).parent_path();
  const auto fresh = parent / "pplus-refused-new";
  const auto slot = [&](int i) { return parent / fmt::format("pplus-refused-{}", i); };
  if (!Netplay::InListing(PathToString(fresh)))
    return false;
  std::error_code ec;
  fs::create_directories(parent, ec);
  if (ec)
    return false;
  // The oldest goes only once the new one is here. Also finishes a run that was cut short.
  const auto rotate = [&] {
    if (!fs::exists(fresh, ec))
      return !ec;
    fs::remove_all(slot(2), ec);
    for (int i = 1; !ec && i >= 0; --i)
    {
      if (fs::exists(slot(i), ec) && !ec)
        fs::rename(slot(i), slot(i + 1), ec);
    }
    if (!ec)
      fs::rename(fresh, slot(0), ec);
    return !ec;
  };
  return rotate() && Netplay::SoloSave::Install(StringToPath(session), fresh, false) && rotate();
}

bool PPlusSave::Unsaved(const Names& unsure) const
{
  auto now = Read(m_session);
  if (!now)
    return true;
  if (std::ranges::find(unsure, PPlusWrites::ALBUM) != unsure.end())
    now->erase(StringToPath(PPlusWrites::ALBUM.substr(1)));
  const auto within = [&](const std::optional<Image>& good) {
    return good && std::ranges::all_of(*now, [&](const auto& file) {
             const auto it = good->find(file.first);
             return it != good->end() && it->second == file.second;
           });
  };
  return !within(m_seed) && !within(m_original) && !within(m_checked);
}

bool PPlusSave::Claim(File::IOFile& lock, const std::string& folder) const
{
  if (!m_seed || !LockFile(lock, StringToPath(folder) / CLAIM, "wb"))
    return false;
  if (lock.WriteString(fmt::format("{} {:x}\n", VERSION, Digest(Personal(*m_seed)))) &&
      lock.Flush())
    return true;
  lock.Close();
  return false;
}

bool RemoveEmptyFolder(const fs::path& folder)
{
  std::error_code ec;
  if (fs::symlink_status(folder, ec).type() != fs::file_type::directory)
    return false;
#ifdef _WIN32
  return _wrmdir(folder.c_str()) == 0;
#else
  return rmdir(folder.c_str()) == 0;
#endif
}

PPlusSave::Repaired PPlusSave::Repair(const std::string& live, Installer installer)
{
  if (!installer)
    installer = Netplay::SoloSave::Install;
  const auto path = StringToPath(live), parent = path.parent_path();
  const auto backup = parent / "pplus-prev";
  File::IOFile lock;
  std::error_code ec;
  const auto gone = [&] {
    const auto type = fs::symlink_status(path, ec).type();
    return type == fs::file_type::not_found ||
           (type == fs::file_type::directory && fs::is_empty(path, ec) && !ec);
  };
  if (gone())
  {
    // An earlier repair ended between its two moves, as in a power cut. What it was about to put
    // here still waits beside it. Without that the player removed the save, and it stays removed.
    const std::vector<Path> left = InterruptedIn(parent);
    if (left.empty() || !LockFile(lock, parent / "pplus.lock", "ab") || !gone())
      return Repaired::Nothing;
    const auto good = Read(backup);
    if (!good || !Usable(*good))
      return Repaired::Nothing;
    const auto waiting =
        std::ranges::find_if(left, [&](const Path& folder) { return Read(folder) == good; });
    if (waiting == left.end())
      return Repaired::Nothing;
    // If anything came up there since, the installer refuses. It never replaces.
    RemoveEmptyFolder(path);
    return installer(*waiting, path, false) ? Repaired::Previous : Repaired::Nothing;
  }
  const auto damaged = [&] {
    bool broken = false;
    const auto image = Read(path, false, &broken);
    return broken || (image && image->size() > 1 && !Usable(*image));
  };
  if (!damaged() || !LockFile(lock, parent / "pplus.lock", "ab") || !damaged())
    return Repaired::Nothing;

  if (const auto half = HalfBlankRecord(path))
  {
    // Not while another copy of the game may be writing these two right now.
    const auto fresh = parent / "pplus-mend";
    if (JustWritten(path) || !CopyFileSynced(half->second, fresh))
      return Repaired::Nothing;
    fs::rename(fresh, half->first, ec);
    if (ec || !damaged())
      return Repaired::Nothing;
  }

  // The previous save is ready to go in before the damaged one moves.
  bool backup_broken = false;
  const auto previous = Read(backup, false, &backup_broken);
  if (!previous && !backup_broken)
    return Repaired::Nothing;  // it may be fine, so not without it
  const bool good = previous && Usable(*previous);
  // Half a save and none before it: another copy of the game can be making the very first one,
  // which takes 13 seconds. This run keeps nothing then, and the next start looks again.
  if (!good && JustWritten(path))
    return Repaired::Nothing;
  const auto stage = parent / fmt::format("pplus-{:08x}", Common::Random::GenerateValue<u32>());
  Common::ScopeGuard discard([&] { fs::remove_all(stage, ec); });
  if (good && (!fs::create_directory(stage, ec) ||
               !Copy(backup, stage, *previous, CopyFileSynced) || Read(stage) != previous))
    return Repaired::Nothing;
  const auto aside = DamagedName(parent);
  if (aside.empty() || !installer(path, aside, false))
    return Repaired::Nothing;
  if (good && !installer(stage, path, false))
  {
    if (!installer(aside, path, false))
      discard.Dismiss();  // for the next start
    return Repaired::Nothing;
  }
  TrimDamaged(parent);
  return good ? Repaired::Previous : Repaired::None;
}

bool PPlusSave::Recover(const std::string& user, const std::string& live, Installer install)
{
  struct Left
  {
    Path folder;
    File::IOFile lock;
    std::optional<u64> seed;  // of its Personal files
    Path copy;
    u64 from = 0, digest = 0, time = 0;
  };
  std::vector<Left> found;
  std::error_code ec;
  for (fs::directory_iterator it(StringToPath(user), ec), end; !ec && it != end; it.increment(ec))
  {
    std::error_code status_ec;
    Left left;
    left.folder = it->path();
    if (!PathToString(left.folder.filename()).starts_with("WiiSession-") ||
        !fs::is_directory(it->symlink_status(status_ec)) ||
        !fs::is_regular_file(fs::symlink_status(left.folder / CLAIM, status_ec)) ||
        !LockFile(left.lock, left.folder / CLAIM, "r+b"))
      continue;
    std::string text(left.lock.GetSizeOnDisk().value_or(0), '\0'), version, name;
    u64 seed = 0;
    if (text.size() < 64 && left.lock.ReadBytes(text.data(), text.size()))
    {
      std::istringstream in(text);
      if (in >> version >> std::hex >> seed && version == VERSION)
        left.seed = seed;
    }
    const auto checked = left.folder / "Checked";
    if (File::ReadFileToString(PathToString(checked / CHECKED_RECORD), text))
    {
      std::istringstream in(text);
      if (in >> version >> std::hex >> left.from >> left.digest >> left.time >> name &&
          version == VERSION && (name == "a" || name == "b"))
        left.copy = checked / name;
    }
    else if (fs::exists(checked / CHECKED_RECORD, status_ec) || status_ec)
    {
      continue;  // held by another program just now. The next start tries again
    }
    found.push_back(std::move(left));
  }
  std::ranges::sort(found, std::ranges::greater{}, &Left::time);

  bool lost = false;
  for (Left& left : found)
  {
    const auto current = Read(StringToPath(live));
    if (!current)
      continue;  // unreadable just now. The next start tries again
    bool copy_damaged = false;
    const auto copy = left.copy.empty() ? std::nullopt : Read(left.copy, false, &copy_damaged);
    if (!left.copy.empty() && !copy && !copy_damaged)
      continue;  // the same for the copy: it may be the player's only newest state
    const auto data = left.folder / "Wii" / StringToPath(std::string(PPlusWrites::DATA.substr(1)));
    const auto after = Read(data);
    // A match writes to the album in every run. Alone that is neither a change nor a loss.
    const Image was = Personal(*current);
    const auto mine = after ? std::optional(Personal(*after)) : std::nullopt;
    const bool copied = mine && copy && *mine == Personal(*copy);
    const bool back = mine && left.seed && Digest(*mine) == *left.seed;
    // Changed and changed back since that copy, or already on disk: the copy is outdated.
    const bool outdated = mine && !copied && (back || *mine == was);
    if (copy && Usable(*copy) && Digest(*copy) == left.digest && copy != current && !outdated)
    {
      const char* reason = "the save on disk is another one by now";
      if (current->size() > 1 && Digest(*current) == left.from)
      {
        PPlusSave save(live, PathToString(left.copy), install);
        save.m_seed = save.m_original;
        reason = save.Publish(true, {});
      }
      if (reason)
      {
        WARN_LOG_FMT(ROLLBACK, "Orca: a checked Project+ save was left behind and not used: {}",
                     reason);
        if (!KeepAside(PathToString(left.copy), live))
          continue;
        lost = true;
      }
      else
      {
        NOTICE_LOG_FMT(ROLLBACK, "Orca: kept the checked Project+ save of a start that ended early");
      }
    }
    // What the game wrote after that copy, or without one. A new player's unfinished first save is
    // nothing of theirs yet.
    if (left.seed && current->size() > 1 &&
        (!after || (after->size() > 1 && !back && !copied && *mine != was)))
    {
      if (!KeepAside(PathToString(data), live))
        continue;
      lost = true;
    }
    // The claim goes last: until then no other engine takes this folder for one left behind.
    std::vector<Path> rest;
    for (fs::directory_iterator it(left.folder, ec), end; !ec && it != end; it.increment(ec))
    {
      if (it->path().filename() != CLAIM)
        rest.push_back(it->path());
    }
    for (const auto& path : rest)
      fs::remove_all(path, ec);
    left.lock.Close();
    fs::remove_all(left.folder, ec);
  }
  return lost;
}

void PPlusSave::Sweep(const std::string& live)
{
  const auto path = StringToPath(live), parent = path.parent_path(), backup = parent / "pplus-prev";
  const std::vector<Path> left = InterruptedIn(parent);
  std::error_code ec;
  File::IOFile lock;
  if (left.empty() || !LockFile(lock, parent / "pplus.lock", "ab"))
    return;
  const auto current = Read(path);
  // Until the live save is good, one of these can be the only good copy.
  if (!current || !Usable(*current))
    return;
  for (const auto& folder : left)
  {
    bool damaged = false;
    const auto image = Read(folder, false, &damaged);
    const auto previous = Read(backup);
    if ((!image && !damaged) || !previous)
      continue;
    if (!image || !Usable(*image) || image == current || image == previous)
      fs::remove_all(folder, ec);
    else if (previous->empty())
      Netplay::SoloSave::Install(folder, backup, false);
    else
      KeepAside(PathToString(folder), live);
  }
}

void PPlusSave::SetNotice(const std::string& live, Notice notice)
{
  const auto path = StringToPath(live).parent_path() / LOST;
  std::error_code ec;
  if (!Netplay::InListing(PathToString(path)))
    return;
  if (notice == Notice::None)
    fs::remove(path, ec);
  else if (notice != Notice::Lost || DueNotice(live) == Notice::None)
    WriteSynced(path, fmt::format("{}\n", static_cast<int>(notice)));
}

PPlusSave::Notice PPlusSave::DueNotice(const std::string& live)
{
  const auto path = StringToPath(live).parent_path() / LOST;
  std::error_code ec;
  std::string text;
  if (!fs::is_regular_file(fs::symlink_status(path, ec)))
    return Notice::None;
  if (!File::ReadFileToString(PathToString(path), text))
    return Notice::Lost;
  return text == "2\n" ? Notice::Previous : text == "3\n" ? Notice::New : Notice::Lost;
}

bool PPlusSave::Flush(const std::string& folder)
{
  std::error_code ec;
  for (fs::recursive_directory_iterator it(StringToPath(folder), ec), end; !ec && it != end;
       it.increment(ec))
  {
    if (fs::is_directory(it->symlink_status(ec)))
      continue;
    File::IOFile file(PathToString(it->path()), "r+b");
    if (!file || !Netplay::SoloSave::SyncAndClose(file))
      return false;
  }
  return !ec;
}

const char* PPlusSave::Publish(bool loaded, const std::function<bool()>& first_save, bool checked,
                               const Names& unsure)
{
  if (!m_seed || !m_original)
    return "unverified seed";
  if (checked && (!m_checked || Empty()))
    return "no checked copy";
  const Path& source = checked ? m_checked_path : m_session;
  auto next = Read(source);
  Sources others;
  if (next && !checked && !unsure.empty())
  {
    if (Empty())
      return "first save is unsure";
    next = Compose(*next, unsure, &others);
  }
  if (!next || !Usable(*next) || (checked && next != m_checked))
    return "incomplete session save";
  // The save on disk is the newest state, whatever copy was taken on the way there. The session's
  // folder then goes too, so a record that can't be removed right now does no harm.
  const auto newest_on_disk = [&] {
    if (!DropChecked())
      m_checked.reset();
  };
  if (next == m_seed || next == m_original)
  {
    newest_on_disk();
    return nullptr;
  }
  const auto parent = m_live.parent_path();
  const auto lock_path = PathToString(parent / "pplus.lock");
  std::error_code ec;
  if (!Netplay::InListing(lock_path))
    return "invalid lock path";
  fs::create_directories(parent, ec);
  if (ec)
    return "cannot prepare title folder";
  File::IOFile lock;
  if (!LockFile(lock, parent / "pplus.lock", "ab"))
    return "cannot lock title folder";
  if (Read(m_live) != m_original)
    return "original changed on disk";
  if (Empty())
  {
    // Keep the original IOS metadata path for a new player. No replacement on this boot.
    if (!first_save || !first_save() || Read(m_live) != next)
      return "first save failed verification";
    m_seed = m_original = next;
    m_created = true;
    return nullptr;
  }
  if (!loaded && !m_created)
    return "original not loaded by the game";
  // Every file stays, so existing Wii permissions and owners remain applicable. A new one, like the
  // first autosv, is open to all until the game sets them.
  for (const auto& [name, before] : *m_original)
  {
    const auto after = next->find(name);
    if (after == next->end() || after->second.digest.has_value() != before.digest.has_value() ||
        after->second.size < before.size)
      return "missing or truncated title file";
  }

  // Every attempt changes everything or nothing, so trying again is safe.
  auto patience = m_patience;
  const auto install = [&](const Path& from, const Path& to, bool exists) {
    constexpr std::chrono::milliseconds STEP{50};
    while (!m_install(from, to, exists))
    {
      if (patience < STEP)
        return false;
      patience -= STEP;
      std::this_thread::sleep_for(STEP);
    }
    return true;
  };

  const auto stage = parent / fmt::format("pplus-{:08x}", Common::Random::GenerateValue<u32>());
  const auto backup = parent / "pplus-prev";
  bool damaged = false;
  auto prior = Read(backup, false, &damaged);
  if (prior && !prior->empty() && !Usable(*prior))
    damaged = true;
  if (damaged)
  {
    // It protects nobody, and the live save is good. Aside, never deleted.
    const auto aside = DamagedName(parent);
    if (aside.empty() || !install(backup, aside, false))
      return "damaged backup in the way";
    TrimDamaged(parent);
    prior = Image{};
  }
  if (!prior)
    return "unreadable backup";
  if (!fs::create_directory(stage, ec))
    return "cannot create staging directory";
  Common::ScopeGuard discard([&] { fs::remove_all(stage, ec); });
  if (!Copy(source, stage, *next, m_write, others))
    return "staging write failed";
  if (Read(stage) != next)
    return "staging readback failed";
  if (Read(m_live) != m_original)
    return "original changed during staging";
  // After this call the stage can be the ONLY copy of the player's last good save.
  discard.Dismiss();
  if (!install(stage, m_live, true))
    return "atomic install unavailable";
  const auto old = Previous(stage);
  if (Read(m_live) != next || Read(old) != m_original)
  {
    if (!install(old, m_live, true))
      return "readback failed, previous save retained beside data";
    return "readback failed, previous save restored";
  }
  if (Read(backup) != prior || !install(old, backup, !prior->empty()))
    return "previous save retained beside data";
  if (Read(backup) != m_original)
    return "backup readback failed";
  if (!prior->empty())
  {
    const auto retired = Previous(old);
    if (Read(retired) != prior)
      return "unexpected displaced backup retained";
    fs::remove_all(retired, ec);
    if (ec)
      return "previous backup retained";
  }
  m_original = m_seed = next;
  newest_on_disk();
  return nullptr;
}
}  // namespace Orca
