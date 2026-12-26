// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/PPlusSave.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <functional>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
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
// On the disk, not only with the system. The file stays open.
bool Sync(File::IOFile& file)
{
  if (!file.Flush())
    return false;
#ifdef _WIN32
  return _commit(_fileno(file.GetHandle())) == 0;
#else
  return fsync(fileno(file.GetHandle())) == 0;
#endif
}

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
  return out && (bytes.empty() || out.WriteBytes(bytes.data(), bytes.size())) && Sync(out) &&
         out.Close();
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

// Another program can hold a file for a moment, as a virus scanner does on Windows with files that
// were just written. Every attempt changes everything or nothing, so trying again is safe.
template <typename Attempt>
bool Patiently(std::chrono::milliseconds& patience, const Attempt& attempt)
{
  constexpr std::chrono::milliseconds STEP{50};
  while (!attempt())
  {
    if (patience < STEP)
      return false;
    patience -= STEP;
    std::this_thread::sleep_for(STEP);
  }
  return true;
}

bool WriteSynced(const fs::path& path, const std::string& text)
{
  return Netplay::SoloSave::Write(PathToString(path),
                                  {reinterpret_cast<const u8*>(text.data()), text.size()});
}

constexpr std::string_view VERSION = "pplus1";
constexpr std::string_view CHECKED_RECORD = "pplus.checked";
constexpr std::string_view ENDED = "ended";
constexpr std::string_view UNSEEDED = "unseeded";
constexpr std::string_view LOST = "pplus-lost";
// The one reason of Publish that no later try with the same whole save can change.
constexpr const char* TRUNCATED = "missing or truncated title file";
constexpr std::string_view DAMAGED = "pplus-damaged-";
constexpr std::string_view REFUSED_STARTS = "pplus-waits";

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

// The starts that had to be refused because a file of a crashed run couldn't be read, for each of
// those runs' folders, in a small file beside the live save. Mostly another program holds such a
// file for a moment. But one that can never be read again must not keep the player from saving for
// good, so after a few starts, over some time, that folder has to do without.
// Whenever this file or the clock makes no sense, the counting begins again: refusing once more
// costs a start, and going on can leave a newer save behind.
class RefusedStarts
{
public:
  RefusedStarts(const std::string& user, const std::string& live)
      : m_user(StringToPath(user)), m_live(live),
        m_path(StringToPath(live).parent_path() / REFUSED_STARTS)
  {
    if (!Netplay::InListing(PathToString(m_path)))
      return;
    std::error_code ec;
    const auto type = fs::symlink_status(m_path, ec).type();
    m_usable = type == fs::file_type::not_found;
    if (type != fs::file_type::regular)
      return;
    File::IOFile in(PathToString(m_path), "rb");
    const auto size = in.GetSizeOnDisk();
    if (!size)
      return;
    std::string text(*size <= 64 * 1024 ? *size : 0, '\0');
    if (!text.empty() && !in.ReadBytes(text.data(), text.size()))
      return;  // in use just now: it isn't replaced, and every folder in it still refuses
    m_usable = true;
    m_changed = !Parse(text);
    if (m_changed)
      m_folders.clear();
  }

  // Whether a file in `folder` that can't be read refuses this start as well, which then counts.
  // If not, the player will be told once that something is missing.
  bool Refuse(const fs::path& folder)
  {
    if (!m_usable)
      return true;
    Count& count = m_folders[PathToString(folder.filename())];
    if (count.over)
      return false;
    const s64 now = std::chrono::duration_cast<std::chrono::seconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count();
    if (now < count.last)
      count = {};
    if (count.starts >= STARTS && count.last - count.first >= SECONDS &&
        PPlusSave::SetNotice(m_live, PPlusSave::Notice::Lost))
    {
      count.over = true;
      if (Write())
      {
        m_over_now = true;
        return false;
      }
      count.over = false;
    }
    if (count.starts == 0)
      count.first = now;
    ++count.starts;
    count.last = now;
    if (!Write())
      WARN_LOG_FMT(ROLLBACK, "Orca: cannot count the starts that a crashed run refused");
    return true;
  }
  // Everything in it could be read. Only that the player was told stays, until the folder goes.
  void Readable(const fs::path& folder)
  {
    const auto it = m_folders.find(PathToString(folder.filename()));
    if (it == m_folders.end() || it->second.over)
      return;
    m_folders.erase(it);
    m_changed = true;
  }
  // The player knows already that this folder's save isn't in the game.
  bool Told(const fs::path& folder) const
  {
    const auto it = m_folders.find(PathToString(folder.filename()));
    return it != m_folders.end() && it->second.over;
  }
  // Forgets the folders that are gone. True when this start was the first to go on without one.
  bool Finish()
  {
    m_changed |= std::erase_if(m_folders, [this](const auto& entry) {
                   std::error_code ec;
                   return fs::symlink_status(m_user / StringToPath(entry.first), ec).type() ==
                          fs::file_type::not_found;
                 }) > 0;
    std::error_code ec;
    if (m_usable && m_changed && m_folders.empty())
      fs::remove(m_path, ec);
    else if (m_usable && m_changed)
      Write();
    return m_over_now;
  }

private:
  static constexpr u32 STARTS = 3;
  static constexpr s64 SECONDS = 10 * 60;  // at least, from the first of them to the last
  struct Count
  {
    u32 starts = 0;
    s64 first = 0, last = 0;  // by the system's clock
    bool over = false;        // the player was told, and no start waits for this folder any more
  };

  bool Parse(const std::string& text)
  {
    std::istringstream in(text);
    std::string line;
    if (!text.ends_with('\n') || !std::getline(in, line) || line != VERSION)
      return false;
    while (std::getline(in, line))
    {
      std::istringstream words(line);
      Count count;
      std::string name;
      if (!(words >> count.starts >> count.first >> count.last >> count.over) ||
          words.get() != ' ' || !std::getline(words, name) || count.starts == 0 ||
          count.first < 0 || count.last < count.first || !m_folders.emplace(name, count).second)
        return false;
    }
    return true;
  }
  bool Write()
  {
    std::string text = fmt::format("{}\n", VERSION);
    for (const auto& [name, count] : m_folders)
    {
      text += fmt::format("{} {} {} {:d} {}\n", count.starts, count.first, count.last, count.over,
                          name);
    }
    std::error_code ec;
    fs::create_directories(m_path.parent_path(), ec);
    const bool written = WriteSynced(m_path, text);
    m_changed = !written;
    return written;
  }

  fs::path m_user;
  std::string m_live;
  fs::path m_path;
  std::map<std::string, Count> m_folders;  // by name
  bool m_usable = false, m_changed = false, m_over_now = false;
};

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
  image.erase(Path{});  // the folder itself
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

std::optional<RecordUnlocks> ReadRecordUnlocks(const u8* bytes, u64 size)
{
  // Seen in every one of them: eight bytes, the second word this length, then GameGlobal::record.
  constexpr u64 WHOLE = 50816, HEADER = 8;
  constexpr u32 LENGTH = 0xC660;
  if (size != WHOLE || Common::swap32(bytes + 4) != LENGTH)
    return std::nullopt;
  // As in Hooks::UnlockBrawl. A test takes every word it changes and looks for it here.
  constexpr std::array<std::pair<u32, u32>, 10> WORDS{{{0, 0xFFFFFFFF},
                                                       {4, 0x3FF},
                                                       {0x18, 0xFFF},
                                                       {0x24C, 0xFFFFFFFF},
                                                       {0x250, 0xFFFFFFFF},
                                                       {0x254, 0xFFFFFFFF},
                                                       {0x258, 0xFFFFFFFF},
                                                       {0x25C, 0xFFFFFFFF},
                                                       {0x260, 0xFFFFFFFF},
                                                       {0x264, 0xFFF}}};
  constexpr u32 CHALLENGES = 0x1528;
  RecordUnlocks unlocks{};
  for (size_t i = 0; i < unlocks.size(); ++i)
  {
    const auto [offset, mask] =
        i < WORDS.size() ? WORDS[i] :
                           std::pair{static_cast<u32>(CHALLENGES + 4 * (i - WORDS.size())), ~0u};
    unlocks[i] = Common::swap32(bytes + HEADER + offset) & mask;
  }
  return unlocks;
}

bool PPlusSave::HasRecord(const Image& image)
{
  return image.contains("autosv0.bin") || image.contains("autosv1.bin");
}

bool PPlusSave::HasRecord() const
{
  return m_original && HasRecord(*m_original);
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
  // Never the copy before what it was made from: after a power cut the session would look as if the
  // player had changed everything back.
  if (!Flush(PathToString(m_session)))
    return "session not on the disk";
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
  // On a full disk what was written of it would take the last space, and then not even the notice
  // for the next start fits. Never the last good copy: that one is in the other folder.
  Common::ScopeGuard unfinished([&] {
    std::error_code left;
    fs::remove_all(copy, left);
  });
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
  unfinished.Dismiss();
  const auto old = m_checked ? m_checked_path : Path{};
  m_checked = next;
  m_checked_path = copy;
  if (!old.empty())
    fs::remove_all(old, ec);
  return nullptr;
}

bool PPlusSave::KeepAside(const std::string& session, const std::string& live, bool locked)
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
  // Two at once would push out one more of the kept saves than they bring.
  File::IOFile lock;
  if (!locked && !LockFile(lock, parent / "pplus.lock", "ab"))
    return false;
  // As with the damaged ones, the first of all stays, in the last slot. One goes only once the new
  // one is here. Also finishes a run that was cut short.
  constexpr int LAST = KEPT_ASIDE - 1;
  const auto rotate = [&] {
    if (!fs::exists(fresh, ec))
      return !ec;
    int space = 0;
    while (space <= LAST && fs::exists(slot(space), ec))
      ++space;
    if (!ec && space > LAST)
    {
      space = LAST - 1;
      fs::remove_all(slot(space), ec);
    }
    for (; space > 0 && !ec; --space)
      fs::rename(slot(space - 1), slot(space), ec);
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

PPlusSave::Ended PPlusSave::EndSession(const std::string& folder, File::IOFile& claim,
                                       const std::string& live, Remover clear)
{
  Ended ended;
  const auto root = StringToPath(folder), checked = root / "Checked", path = StringToPath(live);
  const auto data = root / "Wii" / StringToPath(std::string(PPlusWrites::DATA.substr(1)));
  std::vector<Image> safe;
  const auto current = Read(path);
  // With the save gone and no notice nothing brings pplus-prev back, and the second save from now
  // on replaces it. Then it keeps nothing safe.
  const Notice due = DueNotice(live);
  const bool gone = current && current->size() <= 1;
  const bool replaced = gone && due != Notice::New && due != Notice::Previous;
  const auto previous = replaced ? std::nullopt : Read(path.parent_path() / "pplus-prev");
  for (const auto& image : {current, previous})
  {
    if (image && Usable(*image))
      safe.push_back(Personal(*image));
  }
  std::vector<Path> all;
  std::error_code ec;
  // Without its record a copy is outdated, or was never finished.
  if (fs::exists(checked / CHECKED_RECORD, ec))
    all = {checked / "a", checked / "b"};
  all.push_back(data);
  for (const Path& from : all)
  {
    bool damaged = false;
    const auto image = Read(from, false, &damaged);
    if (!image && !damaged)
      return ended;  // held by another program just now
    if (image)
    {
      const Image mine = Personal(*image);
      if (mine.empty() || std::ranges::find(safe, mine) != safe.end())
        continue;
      if (Usable(*image))
        safe.push_back(mine);
    }
    if (!KeepAside(PathToString(from), live))
      return ended;
    (from == data ? ended.data : ended.copy) = true;
  }
  Clear(root, claim, clear);
  ended.gone = true;
  return ended;
}

void PPlusSave::Clear(const Path& folder, File::IOFile& claim, Remover clear)
{
  if (!clear)
    clear = [](const Path& path) {
      std::error_code ec;
      fs::remove_all(path, ec);
    };
  // From here on it holds nothing of the player's, however much of it a power cut or a file in use
  // leaves here. As long as any other claim.
  claim.ClearError();
  if (!claim.Seek(0, File::SeekOrigin::Begin) ||
      !claim.WriteString(fmt::format("{} {:<55}\n", VERSION, ENDED)) || !Sync(claim))
    WARN_LOG_FMT(ROLLBACK, "Orca: cannot mark a Project+ session as ended");
  std::vector<Path> rest;
  std::error_code ec;
  for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
  {
    if (it->path().filename() != CLAIM)
      rest.push_back(it->path());
  }
  for (const auto& path : rest)
    clear(path);
  // Until here no other engine takes this folder for one left behind.
  claim.Close();
  // What is in use right now goes at the next start, which needs the claim for it.
  if (std::ranges::none_of(rest, [&](const Path& path) { return fs::exists(path, ec); }))
    clear(folder);
}

// Every publish but the very first one changes this.
u64 PPlusSave::PreviousState(const Path& live)
{
  bool damaged = false;
  const auto image = Read(live.parent_path() / "pplus-prev", false, &damaged);
  return image ? Digest(*image) : damaged ? 1 : 0;
}

// What Claim writes.
struct ClaimText
{
  std::optional<u64> seed;  // of its Personal files. None: it can't be read
  u64 previous = 0;         // PreviousState when it began
  u32 number = 0;           // see NextRun. Also 0 in a claim from before there was one
  u64 begun = 0;            // by the clock, in milliseconds
  bool ended = false;
  bool unseeded = false;  // there was a save, but the run couldn't begin with it
};

static ClaimText ReadClaim(File::IOFile& lock)
{
  ClaimText claim;
  std::string text(lock.GetSizeOnDisk().value_or(0), '\0'), version;
  u64 seed = 0, previous = 0, number = 0, begun = 0;
  if (text.size() >= 64 || !lock.ReadBytes(text.data(), text.size()))
    return claim;
  std::istringstream in(text);
  claim.ended = text.starts_with(fmt::format("{} {} ", VERSION, ENDED));
  claim.unseeded = text.starts_with(fmt::format("{} {} ", VERSION, UNSEEDED));
  if (!(in >> version >> std::hex >> seed >> previous) || version != VERSION)
    return claim;
  claim.seed = seed;
  claim.previous = previous;
  if (in >> number >> begun && number < 0xffffffff)
  {
    claim.number = static_cast<u32>(number);
    claim.begun = begun;
  }
  return claim;
}

// One more than any run has that is still there, whatever the clock says. 0: one of them can't be
// asked, as another copy of the game that runs right now, so nobody can say which began later.
static u32 NextRun(const fs::path& folder)
{
  u32 highest = 0;
  std::error_code ec;
  for (fs::directory_iterator it(folder.parent_path(), ec), end; !ec && it != end; it.increment(ec))
  {
    std::error_code type_ec;
    const auto claim = it->path() / PPlusSave::CLAIM;
    const auto type = fs::symlink_status(claim, type_ec).type();
    if (it->path().filename() == folder.filename() ||
        !PathToString(it->path().filename()).starts_with("WiiSession-") ||
        type == fs::file_type::not_found)
      continue;
    File::IOFile lock;
    if (type != fs::file_type::regular || !LockFile(lock, claim, "r+b"))
      return 0;
    highest = std::max(highest, ReadClaim(lock).number);
  }
  return ec ? 0 : highest + 1;
}

bool PPlusSave::Claim(File::IOFile& lock, const std::string& folder)
{
  if (!lock.IsOpen() && !LockFile(lock, StringToPath(folder) / CLAIM, "wb"))
    return false;
  // Once in a run, and with its own claim locked: of two that begin together one sees the other.
  if (!m_begun)
  {
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch());
    m_begun = static_cast<u64>(now.count());
    m_number = NextRun(StringToPath(folder));
  }
  // Without a checked seed nobody can say what the run changed. It reads as a claim that can't be
  // read, so all that is not on disk is kept aside.
  const std::string began =
      m_seed ? fmt::format("{:016x} {:016x} {:08x} {:012x}", Digest(Personal(*m_seed)),
                           PreviousState(m_live), m_number, m_begun & 0xffffffffffff) :
               fmt::format("{:<55}", UNSEEDED);
  // Always as long as before, so a second one replaces the first. The lock stays in any case: the
  // engine runs, and nobody may take its folder for one left behind.
  return lock.Seek(0, File::SeekOrigin::Begin) &&
         lock.WriteString(fmt::format("{} {}\n", VERSION, began)) && Sync(lock);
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
  // As in PutBack: the player's whole save can depend on it.
  std::chrono::milliseconds patience{1000};
  const auto install = [&](const Path& from, const Path& to) {
    return Patiently(patience, [&] { return installer(from, to, false); });
  };
  const auto path = StringToPath(live), parent = path.parent_path();
  const auto backup = parent / "pplus-prev";
  const auto stage = parent / fmt::format("pplus-{:08x}", Common::Random::GenerateValue<u32>());
  File::IOFile lock;
  std::error_code ec;
  const auto locked = [&] {
    return Patiently(patience, [&] { return LockFile(lock, parent / "pplus.lock", "ab"); });
  };
  Common::ScopeGuard discard([&] { fs::remove_all(stage, ec); });
  const auto prepare = [&](const Image& previous) {
    return fs::create_directory(stage, ec) && Copy(backup, stage, previous, CopyFileSynced) &&
           Read(stage) == previous;
  };
  const auto gone = [&] {
    const auto type = fs::symlink_status(path, ec).type();
    return type == fs::file_type::not_found ||
           (type == fs::file_type::directory && fs::is_empty(path, ec) && !ec);
  };
  if (gone())
  {
    // An earlier repair ended between its two moves, as in a power cut. Its notice says so, or what
    // it was about to put here still waits beside it. Without both the player removed the save, and
    // it stays removed.
    const bool due = DueNotice(live) == Notice::Previous;
    const std::vector<Path> left = InterruptedIn(parent);
    if ((!due && left.empty()) || !locked() || !gone())
      return Repaired::Nothing;
    bool broken = false;
    const auto good = Read(backup, false, &broken);
    if (!good && !broken)
      return Repaired::Nothing;
    if (!good || !Usable(*good))
    {
      // There is none to wait for any more, so the player may start over.
      if (due)
        SetNotice(live, Notice::New);
      return Repaired::Nothing;
    }
    const auto waiting =
        std::ranges::find_if(left, [&](const Path& folder) { return Read(folder) == good; });
    if (waiting == left.end() && (!due || !prepare(*good)))
      return Repaired::Nothing;
    // If anything came up there since, the installer refuses. It never replaces.
    RemoveEmptyFolder(path);
    return install(waiting == left.end() ? stage : *waiting, path) ? Repaired::Previous :
                                                                     Repaired::Nothing;
  }
  const auto damaged = [&] {
    bool broken = false;
    const auto image = Read(path, false, &broken);
    return broken || (image && image->size() > 1 && !Usable(*image));
  };
  if (!damaged() || !locked() || !damaged())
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
  if (good && !prepare(*previous))
    return Repaired::Nothing;
  const auto aside = DamagedName(parent);
  if (aside.empty())
    return Repaired::Nothing;
  // Before the first move. Should all end between the two, a missing save without this would look
  // like one the player removed. So without it nothing moves.
  const Notice before = DueNotice(live);
  if (!SetNotice(live, good ? Notice::Previous : Notice::New))
    return Repaired::Nothing;
  if (!install(path, aside))
  {
    ResetNotice(live, before);
    return Repaired::Nothing;
  }
  if (good && !install(stage, path))
  {
    if (install(aside, path))
      ResetNotice(live, before);
    else
      discard.Dismiss();  // for the next start
    return Repaired::Nothing;
  }
  TrimDamaged(parent);
  return good ? Repaired::Previous : Repaired::None;
}

bool PPlusSave::PutBack(const Path& from, const Image& image, const Path& live, Installer installer,
                        const Sources& others, bool replace_damaged)
{
  // The player's whole save can depend on it, so on every system.
  std::chrono::milliseconds patience{1000};
  const auto install = [&](const Path& stage, const Path& to, bool exists) {
    return Patiently(patience, [&] { return installer(stage, to, exists); });
  };
  const auto parent = live.parent_path();
  const auto stage = parent / fmt::format("pplus-{:08x}", Common::Random::GenerateValue<u32>());
  File::IOFile lock;
  std::error_code ec;
  if (!Netplay::InListing(PathToString(stage)) ||
      !Patiently(patience, [&] { return LockFile(lock, parent / "pplus.lock", "ab"); }))
    return false;
  bool damaged = false;
  const auto current = Read(live, false, &damaged);
  damaged |= current && current->size() > 1 &&
             (!Usable(*current) || (HasRecord(image) && !HasRecord(*current)));
  // As in Repair: another copy of the game could be writing it right now.
  if (damaged ? !replace_damaged || JustWritten(live) : !current || current->size() > 1)
    return false;
  if (!fs::create_directory(stage, ec))
    return false;
  Common::ScopeGuard discard([&] { fs::remove_all(stage, ec); });
  if (!Copy(from, stage, image, CopyFileSynced, others) || Read(stage) != image)
    return false;
  if (damaged)
  {
    const auto aside = DamagedName(parent);
    if (aside.empty())
      return false;
    // As in Repair: before the first move, for the next start, should all end between the two.
    const auto path = PathToString(live);
    const Notice before = DueNotice(path);
    if (!SetNotice(path, Notice::New))
      return false;
    if (!install(live, aside, false))
    {
      ResetNotice(path, before);
      return false;
    }
    if (!install(stage, live, false))
    {
      if (install(aside, live, false))
        ResetNotice(path, before);
      return false;
    }
    ResetNotice(path, before);
    TrimDamaged(parent);
  }
  else
  {
    RemoveEmptyFolder(live);
    if (!install(stage, live, false))
      return false;
  }
  return Read(live) == image;
}

PPlusSave::OnDisk PPlusSave::LiveNow() const
{
  if (!m_seed || !m_original || Empty())
    return OnDisk::Good;  // this run began without a save
  bool damaged = false;
  const auto now = Read(m_live, false, &damaged);
  if (!now)
    return damaged ? OnDisk::Damaged : OnDisk::Unknown;
  if (now->size() <= 1)
    return OnDisk::Missing;
  if (!Usable(*now) || (HasRecord(*m_original) && !HasRecord(*now)))
    return OnDisk::Damaged;
  // Another copy of the game found it damaged and put the previous one there. Recover knows what to
  // do with this run's folder.
  if (now != m_original && DueNotice(PathToString(m_live)) == Notice::Previous)
    return OnDisk::Unknown;
  return OnDisk::Good;
}

bool PPlusSave::GoneUnsaved() const
{
  if (m_seed || !m_original || Empty())
    return false;
  // Not in the moment in which another copy of the game exchanges it.
  std::chrono::milliseconds patience{1000};
  return !Patiently(patience, [&] {
    const auto now = Read(m_live);
    return !now || now->size() > 1;
  });
}

bool PPlusSave::Restore(bool clean, const Names& unsure)
{
  if (!m_seed)
    return false;
  auto next = Read(m_session);
  Path source = m_session;
  Sources others;
  const bool whole = next && Usable(*next);
  // An unsure album has nothing of the player's, and the one on disk is gone.
  const bool own = std::ranges::all_of(
      unsure, [](const std::string& name) { return name == PPlusWrites::ALBUM; });
  if (whole && clean && m_checked && !unsure.empty())
  {
    next = Compose(*next, unsure, &others);
  }
  else if (!whole || !((clean && own) || Personal(*next) == Personal(*m_seed)))
  {
    next = m_checked;
    source = m_checked_path;
  }
  if (!next || !Usable(*next) || !PutBack(source, *next, m_live, m_install, others, true))
    return false;
  m_original = m_seed = next;
  if (!DropChecked())
    m_checked.reset();
  return true;
}

bool PPlusSave::Recover(const std::string& user, const std::string& live, Installer install,
                        Waits* waits)
{
  Waits waiting = Waits::No;
  const auto unsure = [&] { waiting = std::max(waiting, Waits::Unsure); };
  // The newest one that could go in didn't, or can't be read just now. It gets another try at the
  // next start, and until then nothing older may take its place and nothing new may be saved.
  bool again = false;
  // For all claims together: another copy of the game can be running for good.
  std::chrono::milliseconds patience{1000};
  struct Left
  {
    Path folder;
    File::IOFile lock;
    ClaimText claim;
    Path copy;
    u64 from = 0, digest = 0, time = 0;
  };
  if (!install)
    install = Netplay::SoloSave::Install;
  std::vector<Left> found;
  bool unasked = false;  // a run that another program holds: it can be the latest
  RefusedStarts refused(user, live);
  std::error_code ec;
  for (fs::directory_iterator it(StringToPath(user), ec), end; !ec && it != end; it.increment(ec))
  {
    std::error_code status_ec;
    Left left;
    left.folder = it->path();
    if (!PathToString(left.folder.filename()).starts_with("WiiSession-") ||
        !fs::is_directory(it->symlink_status(status_ec)))
      continue;
    const auto claimed = [&] {
      std::error_code claim_ec;
      return fs::is_regular_file(fs::symlink_status(left.folder / CLAIM, claim_ec));
    };
    // A run that just ended or crashed can hold it for a moment longer.
    Patiently(patience, [&] {
      return !claimed() || LockFile(left.lock, left.folder / CLAIM, "r+b");
    });
    if (!left.lock.IsOpen())
    {
      if (claimed())
      {
        unsure();  // it may hold the player's save
        unasked = true;
      }
      continue;
    }
    left.claim = ReadClaim(left.lock);
    std::string version, name;
    const auto checked = left.folder / "Checked";
    if (const auto text = Netplay::ReadWhole(PathToString(checked / CHECKED_RECORD)))
    {
      std::istringstream in(*text);
      if (in >> version >> std::hex >> left.from >> left.digest >> left.time >> name &&
          version == VERSION && (name == "a" || name == "b"))
        left.copy = checked / name;
    }
    // An ended one holds nothing of the player's. What is left of it may never be readable again.
    else if (!left.claim.ended && (fs::exists(checked / CHECKED_RECORD, status_ec) || status_ec))
    {
      if (refused.Refuse(left.folder))
      {
        unsure();
        again = true;
      }
      continue;  // held by another program just now. The next start tries again
    }
    found.push_back(std::move(left));
  }
  // The later run first, with or without a checked copy: an older one can hold a save that the
  // player removed since. Where not every run has a number, the newest copy goes first, and then
  // the clock decides. Whoever gets a save that way is told.
  const bool numbered = std::ranges::all_of(
      found, [](const Left& left) { return left.claim.ended || left.claim.number; });
  std::ranges::sort(found, std::ranges::greater{}, [&](const Left& left) {
    return std::tuple(numbered ? left.claim.number : 0u, left.time, left.claim.begun);
  });

  const auto next_start = [&] {
    waiting = Waits::Safe;
    again = true;
  };
  // Every other reason can pass: a full disk, a file in use, another copy of the game.
  const auto for_good = [](std::string_view reason) {
    return reason == TRUNCATED;
  };
  bool lost = false;
  for (Left& left : found)
  {
    if (left.claim.ended)
    {
      Clear(left.folder, left.lock);
      continue;
    }
    if (again)
      continue;
    const auto current = Read(StringToPath(live));
    // Unreadable just now. It can be readable again a moment later, and then a save of this run
    // would make what this folder holds unusable.
    if (!current)
    {
      unsure();
      again = true;
      continue;
    }
    // Damaged, and Repair still waits. Then this folder may hold the only good save, and the next
    // start looks again.
    if (current->size() > 1 && !Usable(*current))
      continue;
    bool backup_damaged = false;
    const auto backup =
        Read(StringToPath(live).parent_path() / "pplus-prev", false, &backup_damaged);
    // Repair moved the damaged save away, and what is here now is older or nothing at all. If that,
    // or pplus-prev, is still what pplus-prev was when this run began, then no online run saved
    // since, and this one began with the save that was damaged later. Offline Play may have changed
    // it in between.
    const Notice repaired = DueNotice(live);
    const bool gone = current->size() <= 1;
    // Repair could not finish. Only once the previous save is back can it be compared.
    if (gone && repaired == Notice::Previous)
      continue;
    // The run began with a save. It is gone, and without a notice nothing puts it back. Asked
    // before anything of the run is read or moved: at the next start a new save can be there. If
    // the player removed it, one line too many.
    const bool had_one =
        left.claim.unseeded || (left.claim.seed && *left.claim.seed != Digest(Image{}));
    lost |= gone && repaired != Notice::New && had_one && !refused.Told(left.folder);
    const bool moved = left.claim.seed && left.claim.previous &&
                       repaired == (gone ? Notice::New : Notice::Previous);
    const bool unknown = !backup && !backup_damaged;  // held by another program just now
    // Repair put a copy of pplus-prev here, and no refused start changes it. So this one is asked:
    // pplus-prev itself can have been damaged since.
    const bool exact = moved && !unknown &&
                       left.claim.previous == (!gone  ? Digest(*current) :
                                               backup ? Digest(*backup) :
                                                        1);  // as PreviousState
    // With both saves damaged nobody can say so, but anything whole is newer than nothing.
    const bool newest = exact || (moved && !unknown && gone && !(backup && Usable(*backup)));
    // Whether there is one that comes after this one here and didn't surely begin before it.
    const bool doubtful = unasked || std::ranges::any_of(found, [&](const Left& other) {
      return &other > &left && !other.claim.ended &&
             (!other.claim.number || left.claim.number <= other.claim.number);
    });
    // Nothing is missing any more, so there is nothing to tell. Unless it may be an older one.
    const auto back_again = [&] {
      if (exact && doubtful)
        ResetNotice(live, Notice::Lost);
      else if (exact)
        ResetNotice(live, Notice::None);
      else
        SetNotice(live, Notice::Previous);
    };
    // Whether anything of this run could go in at all.
    const bool fits = moved || (!gone && Digest(*current) == left.from);
    // A file of it can't be read. If one of its saves could go in, or the player's is gone, this
    // start is refused, but not for ever.
    const auto wait_for_it = [&] {
      const bool matters = fits || (gone && repaired == Notice::New);
      if (matters && !refused.Refuse(left.folder))
        return;
      unsure();
      again |= fits;
    };
    bool copy_damaged = false;
    const auto copy = left.copy.empty() ? std::nullopt : Read(left.copy, false, &copy_damaged);
    if (!left.copy.empty() && !copy && !copy_damaged)
    {
      wait_for_it();
      continue;  // the same for the copy: it may be the player's only newest state
    }
    const auto data = left.folder / "Wii" / StringToPath(std::string(PPlusWrites::DATA.substr(1)));
    bool data_damaged = false;
    const auto after = Read(data, false, &data_damaged);
    if (!after && !data_damaged)
    {
      wait_for_it();
      continue;  // and for the data
    }
    refused.Readable(left.folder);
    // A match writes to the album in every run. Alone that is neither a change nor a loss.
    const Image was = Personal(*current);
    // Without data there, as when it went aside at the close, nobody can say that the run went back
    // on its copy.
    const auto mine = after && after->size() > 1 ? std::optional(Personal(*after)) : std::nullopt;
    const bool copied = mine && copy && *mine == Personal(*copy);
    const bool back = mine && left.claim.seed && Digest(*mine) == *left.claim.seed;
    // Changed and changed back since that copy, or already on disk: the copy is outdated. One whose
    // record can't be read or doesn't fit is never used either.
    const bool settled = mine && (back || *mine == was);
    const bool outdated = settled && !copied;
    const bool good_copy = copy && Usable(*copy) && Digest(*copy) == left.digest &&
                           copy != current && !outdated;
    // The run changed nothing, so it still holds the save that was damaged.
    const bool good_data = back && *mine != was && Usable(*after);
    if (moved && unknown && (good_copy || good_data))
    {
      next_start();
      continue;  // only pplus-prev can say whether this is the newest
    }
    if (good_copy)
    {
      const char* reason = "the save on disk is another one by now";
      if (newest && gone)
      {
        if (!PutBack(left.copy, *copy, StringToPath(live), install))
        {
          next_start();
          continue;
        }
        reason = nullptr;
      }
      else if (!gone && (newest || Digest(*current) == left.from))
      {
        PPlusSave save(live, PathToString(left.copy), install);
        save.m_seed = save.m_original;
        reason = save.Publish(true, {});
        if (reason && Read(StringToPath(live)) == copy)
          reason = nullptr;  // it is in, and only cleaning up failed
        if (reason && !for_good(reason))
        {
          WARN_LOG_FMT(ROLLBACK, "Orca: a checked Project+ save waits for the next start: {}",
                       reason);
          next_start();
          continue;
        }
      }
      if (reason)
      {
        WARN_LOG_FMT(ROLLBACK, "Orca: a checked Project+ save was left behind and not used: {}",
                     reason);
      }
      else
      {
        NOTICE_LOG_FMT(ROLLBACK, "Orca: kept the checked Project+ save of a start that ended early");
        if (newest)
          back_again();
      }
    }
    // A match may have been writing to its album, which has nothing of the player's: the older
    // save's own is the safe one.
    else if (newest && good_data)
    {
      if (gone)
      {
        if (!PutBack(data, *after, StringToPath(live), install))
        {
          next_start();
          continue;
        }
        back_again();
      }
      else
      {
        PPlusSave save(live, PathToString(data), install);
        save.m_seed = save.m_original;
        const Names album{std::string(PPlusWrites::ALBUM)};
        const char* reason = save.Publish(true, {}, false, album);
        if (reason)
        {
          const auto now = Read(StringToPath(live));
          if (now && Personal(*now) == *mine)
            reason = nullptr;  // it is in, and only cleaning up failed
        }
        if (reason)
          WARN_LOG_FMT(ROLLBACK, "Orca: an intact Project+ save was not put back: {}", reason);
        else
          back_again();
        if (reason && !for_good(reason))
        {
          next_start();
          continue;
        }
      }
    }
    // Whatever is not on disk now is kept aside. Told only if the player misses something: not a
    // copy the run had gone back on, not a run without a change, and not a first save that was
    // never finished, which without a claim it can be as well.
    const auto ended = EndSession(PathToString(left.folder), left.lock, live);
    const bool unfinished = gone && (!left.claim.seed || *left.claim.seed == Digest(Image{}));
    lost |= !refused.Told(left.folder) &&
            ((ended.copy && !settled) || (ended.data && !back && !unfinished));
  }
  lost |= refused.Finish();
  // The save went while a run was open, and nothing that run left could go back. The previous one
  // is better than none. Repair says New only when there is no good one, and a player who deletes
  // the save with the game closed leaves no notice.
  if (waiting == Waits::No && DueNotice(live) == Notice::New)
  {
    const auto path = StringToPath(live), previous = path.parent_path() / "pplus-prev";
    const auto now = Read(path);
    bool damaged = false;
    const auto image = Read(previous, false, &damaged);
    if (now && now->size() <= 1)
    {
      if (!image && !damaged)
        unsure();
      else if (image && Usable(*image) && !PutBack(previous, *image, path, install))
        waiting = Waits::Safe;
      else if (image && Usable(*image))
        SetNotice(live, Notice::Previous);
    }
  }
  if (waits)
  {
    const auto now = Read(StringToPath(live));
    const Notice due = DueNotice(live);
    *waits = Waits::No;
    if (now && now->size() <= 1 && due == Notice::New)
    {
      *waits = waiting;
    }
    else if (now && now->size() <= 1 && due == Notice::Previous)
    {
      const auto previous = Read(StringToPath(live).parent_path() / "pplus-prev");
      *waits = previous && Usable(*previous) ? Waits::Safe : Waits::Unsure;
    }
    // Also with a save in place: what this start changed there would make the newer one unusable.
    if (again)
      *waits = waiting;
  }
  return lost;
}

const char* PPlusSave::WaitsLine(Waits waits, u64 space)
{
  // Putting a save back first writes all of it once more, which is mostly the album.
  constexpr u64 NEEDED = 16 * 1024 * 1024;
  if (waits == Waits::No)
    return "";
  if (waits == Waits::Unsure)
    return "Your save can't be opened right now. Restart the game, or this session won't be saved.";
  if (space < NEEDED)
    return "Your save is safe, but your disk is full. Free some space and restart the game, or "
           "this session won't be saved.";
  return "Your save is safe but can't be opened right now. Restart the game, or this session won't "
         "be saved.";
}

// A copy is never a recovery source. Serialize only archive writers: holding
// pplus.lock here could refuse a simultaneous first save in another engine.
void PPlusSave::CopyBeforeReset(const std::string& live, const std::string& folder, u64 reserve,
                                Writer write)
{
  const Path path = StringToPath(live), parent = path.parent_path(), session = StringToPath(folder);
  const Path temp = parent / "pplus-before-reset.tmp", backup = parent / "pplus-prev";
  std::error_code ec;
  const auto empty = [&] {
    const auto type = fs::symlink_status(path, ec).type();
    return (type == fs::file_type::not_found && (!ec || ec == std::errc::no_such_file_or_directory)) ||
           (type == fs::file_type::directory && fs::is_empty(path, ec) && !ec);
  };
  if (!Netplay::InListing(live) || !Netplay::InListing(folder) ||
      !Netplay::InListing(PathToString(temp)))
    return;
  const bool leftover = fs::is_directory(fs::symlink_status(temp, ec));
  if (!leftover && !empty())
    return;
  auto sources = InterruptedIn(parent);
  if (fs::is_directory(fs::symlink_status(backup, ec)))
    sources.insert(sources.begin(), backup);
  // A stopped first publication can leave both orcakeep and the session on disk.
  // Keep another 64 MiB above the first-save threshold for them and startup files.
  constexpr u64 HEADROOM = 64 * 1024 * 1024;
  if (reserve > ~u64{0} - HEADROOM)
    return;
  reserve += HEADROOM;
  if (!leftover && (sources.empty() || SaveAvailable(parent, ec) < reserve || ec))
    return;

  File::IOFile lock;
  if (!LockFile(lock, parent / "pplus-before-reset.lock", "ab"))
    return;
  // A process exit can leave only this one private working directory.
  if (fs::is_directory(fs::symlink_status(temp, ec)))
  {
    fs::remove_all(temp, ec);
    if (ec)
      return;
  }
  if (sources.empty() || !empty())
    return;

  std::vector<Path> slots, occupied;
  for (int i = 0; i < 8; ++i)
  {
    const auto slot = parent / fmt::format("pplus-before-reset-{}", i);
    if (fs::symlink_status(slot, ec).type() == fs::file_type::not_found &&
        (!ec || ec == std::errc::no_such_file_or_directory))
      slots.push_back(slot);
    else
      occupied.push_back(slot);
  }
  // Never open a claim here. Another process may have just created it
  // and still be about to take its nonblocking lock.
  const auto alone = [&] {
    std::error_code scan;
    for (fs::directory_iterator it(session.parent_path(), scan), end; !scan && it != end;
         it.increment(scan))
    {
      if (it->path() == session || !PathToString(it->path().filename()).starts_with("WiiSession-"))
        continue;
      std::error_code status;
      if (!Netplay::InListing(PathToString(it->path())) ||
          fs::symlink_status(it->path() / CLAIM, status).type() != fs::file_type::not_found ||
          (status && status != std::errc::no_such_file_or_directory))
        return false;
    }
    return !scan;
  };
  if (slots.empty() || !alone())
    return;
  std::vector<Image> kept;
  for (const auto& slot : occupied)
  {
    if (auto image = Read(slot))
      kept.push_back(std::move(*image));  // unreadable slots stay occupied
  }

  size_t used = 0;
  for (const auto& source : sources)
  {
    if (used == slots.size() || !empty())
      return;
    auto image = Read(source);
    if (!image || !Usable(*image) || std::ranges::find(kept, *image) != kept.end())
      continue;
    auto available = SaveAvailable(parent, ec);
    if (ec || available < reserve)
      return;
    available -= reserve;
    for (const auto& [name, entry] : *image)
    {
      if (entry.size > available)
        return;
      available -= entry.size;
    }
    if (!fs::create_directory(temp, ec))
      return;
    Common::ScopeGuard discard([&] { fs::remove_all(temp, ec); });
    if (!Copy(source, temp, *image, write ? write : CopyFileSynced) || Read(temp) != image ||
        Read(source) != image || !empty() || !alone() ||
        SaveAvailable(parent, ec) < reserve || ec ||
        !Netplay::SoloSave::Install(temp, slots[used], false))
      return;
    discard.Dismiss();
    ++used;
    kept.push_back(std::move(*image));
  }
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
      KeepAside(PathToString(folder), live, true);
  }
}

// What the notice file says. `lost`: changes of an earlier run are lost as well. The other two say
// more, but they can be over before anyone was told, and that one can't.
struct NoticeText
{
  PPlusSave::Notice notice = PPlusSave::Notice::None;
  bool lost = false;
};

static NoticeText ReadNotice(const fs::path& path)
{
  using Notice = PPlusSave::Notice;
  std::error_code ec;
  std::string text;
  if (!fs::is_regular_file(fs::symlink_status(path, ec)))
    return {};
  if (File::ReadFileToString(PathToString(path), text))
  {
    for (const Notice notice : {Notice::Previous, Notice::New})
    {
      const std::string number = fmt::format("{}", static_cast<int>(notice));
      if (text == number + "\n" || text == number + " 1\n")
        return {notice, text != number + "\n"};
    }
  }
  return {Notice::Lost, true};
}

// In one step: a power cut must not take away what is there.
static bool WriteNotice(const fs::path& path, const NoticeText& text)
{
  std::error_code ec;
  // Before a new player's first save there is no such folder yet.
  fs::create_directories(path.parent_path(), ec);
  auto fresh = path;
  fresh += ".fresh";
  const bool both = text.lost && text.notice != PPlusSave::Notice::Lost;
  if (!WriteSynced(fresh, fmt::format("{}{}\n", static_cast<int>(text.notice), both ? " 1" : "")))
    return false;
  fs::rename(fresh, path, ec);
  return !ec;
}

bool PPlusSave::SetNotice(const std::string& live, Notice notice)
{
  const auto path = StringToPath(live).parent_path() / LOST;
  std::error_code ec;
  if (!Netplay::InListing(PathToString(path)))
    return false;
  if (notice == Notice::None)
  {
    fs::remove(path, ec);
    return !ec;
  }
  const NoticeText due = ReadNotice(path);
  const bool lost = due.lost || notice == Notice::Lost;
  if (notice == Notice::Lost && due.notice != Notice::None)
    notice = due.notice;
  if (due.notice == notice && due.lost == lost)
    return true;
  WriteNotice(path, {notice, lost});
  const NoticeText now = ReadNotice(path);
  return now.notice == notice && now.lost == lost;
}

void PPlusSave::ResetNotice(const std::string& live, Notice before)
{
  const auto path = StringToPath(live).parent_path() / LOST;
  if (!Netplay::InListing(PathToString(path)))
    return;
  const bool lost = ReadNotice(path).lost || before == Notice::Lost;
  if (before == Notice::None && !lost)
    SetNotice(live, Notice::None);
  else
    WriteNotice(path, {before == Notice::None ? Notice::Lost : before, lost});
}

PPlusSave::Notice PPlusSave::DueNotice(const std::string& live)
{
  return ReadNotice(StringToPath(live).parent_path() / LOST).notice;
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
      return TRUNCATED;
  }

  auto patience = m_patience;
  const auto install = [&](const Path& from, const Path& to, bool exists) {
    return Patiently(patience, [&] { return m_install(from, to, exists); });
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
  {
    // Nothing moved, and this is one more copy of what the session still has.
    if (Read(m_live) == m_original)
      fs::remove_all(stage, ec);
    return "atomic install unavailable";
  }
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
