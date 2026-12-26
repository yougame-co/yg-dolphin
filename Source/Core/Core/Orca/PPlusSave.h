// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"

namespace File
{
class IOFile;
}

namespace Orca
{
// No card until the supported filesystems and the two-seat walk have passed review.
inline constexpr bool KEEP_PPLUS_PROGRESS = true;

// Removes a folder only if nothing is in it. The system looks and removes in one step, so what
// another program puts there at that moment stays. Never a file or a link. False: nothing removed.
bool RemoveEmptyFolder(const std::filesystem::path& folder);

// Byte ranges of one file, in order, none touching the next.
class ByteRanges
{
public:
  void Add(u64 begin, u64 end)
  {
    auto it = m_ranges.upper_bound(begin);
    if (it != m_ranges.begin() && std::prev(it)->second >= begin)
      --it;
    while (it != m_ranges.end() && it->first <= end)
    {
      begin = std::min(begin, it->first);
      end = std::max(end, it->second);
      it = m_ranges.erase(it);
    }
    if (begin < end)
      m_ranges[begin] = end;
  }
  void Remove(u64 begin, u64 end)
  {
    auto it = m_ranges.upper_bound(begin);
    if (it != m_ranges.begin() && std::prev(it)->second > begin)
      --it;
    while (it != m_ranges.end() && it->first < end)
    {
      const u64 first = it->first, last = it->second;
      it = m_ranges.erase(it);
      if (first < begin)
        m_ranges[first] = begin;
      if (last > end)
      {
        m_ranges[end] = last;
        break;
      }
    }
  }
  bool Touches(u64 begin, u64 end) const
  {
    const auto it = m_ranges.upper_bound(begin);
    return (it != m_ranges.begin() && std::prev(it)->second > begin) ||
           (it != m_ranges.end() && it->first < end);
  }
  bool Empty() const { return m_ranges.empty(); }

private:
  std::map<u64, u64> m_ranges;  // begin, end
};

// The words of a record that Hooks::UnlockBrawl changes, only the bits it changes. In every whole
// autosv file they are what the game had in memory when it saved: the player's own, or ours.
using RecordUnlocks = std::array<u32, 42>;
// Null unless `bytes` are such a file from its first byte to its last.
std::optional<RecordUnlocks> ReadRecordUnlocks(const u8* bytes, u64 size);

// CPU-thread observations belong to the boot and are never rolled back with guest memory.
//
// A write is unsure when the game's memory held values that aren't the player's (match rules, our
// unlocks) or a rollback can take it back. Its bytes stay unsure until the game writes the same
// place again with only the player's own values in memory. While any are left, that file is kept
// from its last good version instead. What no later write can put right refuses the whole run:
// Refuse().
//
// Seen in the offline trace: tags, settings and controls are in autosv0.bin and autosv1.bin, each
// written whole, one after the other, always on the main menu. At the end of a match the game
// writes a few sectors of collect.vff, its album, and never writes those again on the menu.
// At every start with a save it reads all files on the boot scene, then deletes banner.bin and
// writes the same bytes again.
class PPlusWrites
{
public:
  static constexpr u64 WHOLE_FILE = ~u64{0};
  static constexpr std::string_view DATA = "/title/00010000/52534245/data";
  static constexpr std::string_view ALBUM = "/collect.vff";
  static constexpr std::string_view BANNER = "/banner.bin";
  static constexpr std::string_view RECORD = "/autosv";  // 0.bin and 1.bin
  enum class Op { Read, Write, Close, Create, Remove, Rename };

  explicit PPlusWrites(std::string root, bool seeded) : m_root(std::move(root)), m_seeded(seeded) {}
  void Refuse(const char* why)
  {
    if (!m_reason)
      m_reason = why;
  }
  // The boot already has its own notice about the save that could not be opened.
  void RefuseAtStart(const char* why)
  {
    m_refused_at_start = true;
    Refuse(why);
  }
  bool RefusedAtStart() const { return m_refused_at_start; }
  void Setup(bool captured)
  {
    if (!captured)
      Refuse("missing original rules");
    m_rules = true;
    m_own_since.reset();
    m_rules_over.reset();
  }
  void Countdown()
  {
    m_pacing = true;
    m_own_since.reset();
    m_rules_over.reset();
  }
  void End() { m_pacing = false; }
  void Restored() { m_rules = false; }
  // The first scene after the boot scene: the game is done loading, or making, its save.
  void Menu()
  {
    m_menu = true;
    m_loaded |= m_seeded && m_read && m_banner_read && (!m_has_record || m_record_read);
  }
  // The loaded save has autosv files. A game that never read one must not replace them.
  // `unlocks`: what they hold. Without them only the time counts for what the game writes there.
  void HasRecord(std::optional<RecordUnlocks> unlocks = std::nullopt)
  {
    m_has_record = true;
    m_own_unlocks = unlocks;
  }
  bool SawMenu() const { return m_menu; }
  // At the end of each frame boundary: whether the game now holds the player's own unlocks.
  // `menu`: on the main menu. `all_done`: the player has done every challenge themselves.
  void Unlocks(bool own, u64 tick, u64 frequency, bool menu = false, bool all_done = false)
  {
    m_frequency = frequency;
    if (own)
      m_all_done = all_done;
    if (!own || m_rules || m_pacing)
      m_own_since.reset();
    else if (!m_own_since)
      m_own_since = tick;
    if (!m_rules && !m_pacing && !m_rules_over)
      m_rules_over = tick;
    if (!menu || !m_own_since)
      m_menu_own = false;
    else if (!m_on_menu)
      m_menu_own = *m_own_since < tick;
    if (!menu || !m_rules_over)
      m_menu_rules = false;
    else if (!m_on_menu)
      m_menu_rules = *m_rules_over < tick;
    m_on_menu = menu;
  }
  bool Seeded() const { return m_seeded; }
  // This boot's first save is on disk now: from here on it's guarded like a loaded one.
  void FirstKept() { m_first_kept = true; }
  bool FirstSaveVerified() const { return m_first_kept; }
  // Counts title changes, so a caller can tell a new save from one it already copied.
  u64 Changes() const { return m_changes; }
  bool Changed() const { return m_changed; }
  // The game has put bytes into one of its save's files. An empty folder or file is no save yet.
  bool Written() const { return m_written; }
  // A save is being written, or was until two seconds ago.
  bool Writing(u64 now) const
  {
    return m_written && (!m_writers.empty() || now < m_last || now - m_last < 2 * m_frequency);
  }
  bool Loaded() const { return m_loaded; }
  void Observe(std::string_view root, std::string_view path, Op op, u32 handle, u64 tick,
               u64 offset = 0, u64 size = WHOLE_FILE, bool forced = false,
               const RecordUnlocks* unlocks = nullptr)
  {
    if (root != m_root || !path.starts_with(DATA) ||
        (path.size() > DATA.size() && path[DATA.size()] != '/'))
      return;
    const auto name = path.substr(DATA.size());
    // ES makes the empty folder at every start of a player without a save (DIVerify).
    if (op == Op::Create && name.empty() && !m_seeded && !m_changed)
      return;
    const u64 end = size > WHOLE_FILE - offset ? WHOLE_FILE : offset + size;
    if (op != Op::Read && op != Op::Close)
    {
      m_record_last = op == Op::Write && name.starts_with(RECORD);
      if (m_record_last)
        ++m_record_writes[name == "/autosv0.bin" ? 0 : 1];
    }
    if (op == Op::Read)
    {
      // Now it can be anywhere in the game's memory, and in what it writes next.
      if (const auto it = m_unsure.find(name); it != m_unsure.end() && it->second.Touches(offset, end))
      {
        // The album goes only back into the album, which then stays unsure to the end of the run.
        // The game reads its tables again before each write.
        if (name == ALBUM)
          it->second.Add(0, WHOLE_FILE);
        else
          Refuse("the game read an unsure save back");
      }
      // Only what the game reads before it writes there itself is the player's save.
      if (!m_rewritten.contains(name))
      {
        m_record_read |= name.starts_with(RECORD);
        m_read |= name == ALBUM;
        m_banner_read |= name == BANNER;
      }
      return;
    }
    if (op == Op::Close)
    {
      const auto it = m_writers.find(handle);
      if (it != m_writers.end() && it->second == path)
        m_writers.erase(it);
      return;
    }
    // The game fills its save buffer before the first write, and one save writes for seconds.
    // So the player's own values must have been in place before the save began, and all through.
    // A save that began unsure stays so to its end.
    // A tag made on a character select is written about a second after leaving it, too soon for
    // two seconds. The main menu writes the record itself, so there it's enough that the menu
    // already opened with the player's own values. `forced`, from the bytes, is the check on that.
    const bool record = name.starts_with(RECORD);
    // While loading it only reads the record. Replacing it there means it didn't accept the
    // player's, and what it saves from now on are its own defaults.
    if (record && m_seeded && m_has_record && !m_menu)
      Refuse("the game replaced the tags and settings while loading");
    const bool menu_save = m_menu_own && record && offset == 0;
    const bool forced_record = forced && record && !m_all_done;
    const u64 settle = 2 * m_frequency;
    const bool same_save = m_changed && tick >= m_last && tick - m_last < settle;
    // A new player's first save, on the boot scene: no match was ever set up. Of what we change,
    // only the record goes into a file, and that one is judged by itself.
    const bool making = !m_seeded && !m_menu && m_rules_over == u64{0} && !record;
    const auto settled_since = [&](u64 since, bool opened_menu) {
      return tick >= since && (opened_menu || tick - since >= settle);
    };
    const bool by_time =
        making || (m_own_since && !m_rules && !m_pacing && !forced_record &&
                   !(same_save && m_unsure_burst) &&
                   (*m_own_since == 0 || (same_save ? *m_own_since <= m_last :
                                                      settled_since(*m_own_since, menu_save))));
    // The bytes know better than the clock. With the player's own unlocks in them none of ours can
    // be, however short ago they were in memory: seen with a tag made on a character select, and
    // with a new player's first save. Match rules are ordinary settings, which no byte tells from
    // the player's own. So for them the clock still counts.
    const bool own_unlocks = record && unlocks && m_own_unlocks == *unlocks;
    const bool rules_over =
        m_rules_over && (*m_rules_over == 0 || settled_since(*m_rules_over, m_menu_rules));
    const bool own = by_time || (own_unlocks && rules_over);
    m_unsure_burst = !by_time;
    // The player can unlock something themselves.
    if (own && record && unlocks)
      m_own_unlocks = *unlocks;
    m_changed = true;
    m_rewritten.emplace(name);
    m_last = tick;
    ++m_changes;
    const char* const why = m_pacing      ? "rollback window write" :
                            m_rules       ? "match settings in use" :
                            own_unlocks   ? "match settings in use a moment ago" :
                            forced_record ? "forced unlocks in the save itself" :
                                            "forced unlocks in memory";
    m_last_unsure = own ? nullptr : why;
    if (op != Op::Write)
    {
      if ((m_seeded || m_first_kept) && (name.empty() || name == ALBUM))
        Refuse("game recreated seeded save");
      // A new file is empty: nothing in it can be unsure before the first write.
      if (op == Op::Create)
      {
        if (const auto at = m_unsure.find(name); at != m_unsure.end())
          m_unsure.erase(at);
      }
      // The banner holds nothing of the player's. Without one the save isn't kept.
      else if (!own && name != BANNER)
      {
        Refuse(why);
      }
    }
    else
    {
      m_written = true;
      if (!own)
      {
        m_unsure[std::string(name)].Add(offset, end);
        m_unsure_why = why;
      }
      else if (const auto at = m_unsure.find(name); at != m_unsure.end())
      {
        at->second.Remove(offset, end);
        if (at->second.Empty())
          m_unsure.erase(at);
      }
      const auto it = m_writers.find(handle);
      if (it != m_writers.end() && it->second != path)
        Refuse("writer changed without close");
      m_writers[handle] = path;
    }
  }
  // The files, below DATA, whose last good version has to do instead.
  std::vector<std::string> Unsure() const
  {
    std::vector<std::string> names;
    bool record = false;
    for (const auto& [name, ranges] : m_unsure)
    {
      if (name.starts_with(RECORD))
        record = true;
      else
        names.push_back(name);
    }
    // The game always writes these two together, so never one of them from another day.
    if (record)
    {
      names.push_back("/autosv0.bin");
      names.push_back("/autosv1.bin");
    }
    return names;
  }
  // Of the last write, for the log. Null: it was clean.
  const char* LastUnsure() const { return m_last_unsure; }
  // Null: every file is the player's own and complete.
  const char* Refusal(u64 now, u64 frequency, bool first_match = false) const
  {
    const char* const blocked = Blocked(now, frequency, first_match);
    return blocked || m_unsure.empty() ? blocked : m_unsure_why;
  }
  // Null: every file but the Unsure() ones is.
  // `closing`: the game is over and writes nothing any more. Then a menu save, both record files
  // written as often and closed, needs no two seconds of quiet to count as finished. Players make a
  // tag and close the window at once.
  const char* Blocked(u64 now, u64 frequency, bool first_match = false, bool closing = false) const
  {
    if (m_reason)
      return m_reason;
    if (!first_match && (m_rules || m_pacing))
      return "match settings not restored";
    if (!m_writers.empty())
      return "game writer still open";
    if (!m_changed)
      return "no title change";
    if (!m_written)
      return "no completed game write";
    // The first save can pause halfway on the boot scene, with every file already at full size.
    if (!m_seeded && !m_menu)
      return "first save not finished";
    if (closing && m_menu && m_record_last && m_record_writes[0] == m_record_writes[1])
      return nullptr;
    if (!frequency || now < m_last || now - m_last < 2 * frequency)
      return "save still settling";
    return nullptr;
  }

private:
  std::string m_root;
  bool m_seeded;
  bool m_refused_at_start = false;
  bool m_first_kept = false;
  bool m_changed = false, m_written = false;
  bool m_menu = false, m_read = false, m_banner_read = false, m_loaded = false;
  bool m_has_record = false, m_record_read = false;
  bool m_record_last = false;  // the last change was a write to one of the record's two files
  std::array<u64, 2> m_record_writes{};
  bool m_on_menu = false, m_menu_own = false, m_menu_rules = false, m_all_done = false;
  bool m_rules = false, m_pacing = false;
  // 0: nothing was ever unlocked for this boot.
  std::optional<u64> m_own_since{u64{0}};
  // Since when no match's rules are in memory. 0: no match was set up in this boot.
  std::optional<u64> m_rules_over{u64{0}};
  // Of the player's record. A new one has nothing unlocked, seen in Project+'s first save.
  std::optional<RecordUnlocks> m_own_unlocks{RecordUnlocks{}};
  u64 m_last = 0, m_changes = 0, m_frequency = 0;
  std::map<u32, std::string> m_writers;
  std::map<std::string, ByteRanges, std::less<>> m_unsure;  // by file, below DATA
  std::set<std::string, std::less<>> m_rewritten;
  bool m_unsure_burst = false;
  const char* m_unsure_why = nullptr;
  const char* m_last_unsure = nullptr;
  const char* m_reason = nullptr;
};

// Bound only between this boot's seed and cleanup. IOS reloads never reset the observations.
inline PPlusWrites* active_writes = nullptr;
// With the switch off, Core::OrcaSessionSave::Seed is never asked to track, so this stays null.
inline PPlusWrites* ProgressWrites()
{
  return active_writes;
}
// Unit tests run no emulated time. Null: the game's own ticks.
inline u64 (*save_clock)() = nullptr;
// The same volume for both roots in tests of the first-save space boundary.
inline u64 (*save_space_for_tests)() = nullptr;
inline u64 SaveAvailable(const std::filesystem::path& path, std::error_code& ec)
{
  if (!save_space_for_tests)
    return std::filesystem::space(path, ec).available;
  ec.clear();
  return save_space_for_tests();
}
void ObserveSave(const std::string& root, const std::string& path, PPlusWrites::Op op, u32 fd = 0,
                 u64 offset = 0, u64 size = PPlusWrites::WHOLE_FILE, const u8* bytes = nullptr);
// Whether these bytes hold the 128 challenges as Hooks::UnlockBrawl forces them, all in state 2.
// The game writes them as they are in its memory: seen in autosv0.bin and autosv1.bin, at 0x1530.
bool HoldsForcedChallenges(const u8* bytes, u64 size);

// A null reason means the operation finished successfully, including unchanged content.
class PPlusSave
{
public:
  using Path = std::filesystem::path;
  using Installer = bool (*)(const Path&, const Path&, bool);
  using Writer = bool (*)(const Path&, const Path&);
  PPlusSave(std::string live, std::string session, Installer install = nullptr, Writer write = nullptr);
  bool Empty() const { return m_original && m_original->size() <= 1; }
  const char* CheckSeed(bool copied);
  // Copies the session's save aside in `folder`, which nothing else uses, and reads it back. The
  // last good copy stays until the new one is checked. Null also when there is nothing new.
  // `unsure`: files below the save folder that are taken from the last good copy instead, or left
  // out when it has none.
  using Names = std::vector<std::string>;
  const char* Checkpoint(bool loaded, const std::string& folder, const Names& unsure = {});
  bool HasCheckpoint() const { return m_checked.has_value(); }
  bool Created() const { return m_created; }
  // `checked`: the last Checkpoint instead of the session's save.
  const char* Publish(bool loaded, const std::function<bool()>& first_save, bool checked = false,
                      const Names& unsure = {});
  // At the end of a run: whether the save it began with, or published, is still there.
  enum class OnDisk
  {
    Good,     // any usable save, or this run began without one
    Unknown,  // it can't be read right now, or another copy has just put the previous one there
    Missing,
    Damaged,
  };
  OnDisk LiveNow() const;
  // For a run without a checked seed, which saves nothing: a save was there when it began, and now
  // there is none.
  bool GoneUnsaved() const;
  // For Missing and Damaged: puts back the newest state of the player's own that this run holds.
  // `clean`: all but the `unsure` files of the session are. False when there is none, or when it
  // can't go in now.
  bool Restore(bool clean, const Names& unsure);
  bool HasRecord() const;
  // Moves a refused session's title data beside the live save. Of those the first (in the last
  // slot) and the newest stay, KEPT_ASIDE in all: one crash can need two places. False, and the
  // data stays where it is, also while another engine holds the title folder's lock.
  // `locked`: the caller holds it.
  static constexpr int KEPT_ASIDE = 8;
  static bool KeepAside(const std::string& session, const std::string& live, bool locked = false);
  // Whether the session's save holds anything that is neither on disk nor in the checked copy. An
  // unsure album doesn't count: every match leaves one, and nothing of the player's is in it.
  bool Unsaved(const Names& unsure = {}) const;
  // The last checked copy is not the save on disk: the next start should find it.
  bool CheckedWaits() const { return m_checked && m_checked != m_original; }

  // The file in a session's own folder that says it is one of ours, and by its lock that an engine
  // still runs in it. It holds what the session began with, and is written once more after a new
  // player's first save. Kept open until the folder goes. Also without a checked seed: such a run
  // saves nothing, but a crash must not hide what the player changed in it.
  static constexpr std::string_view CLAIM = "pplus.session";
  // It also numbers the runs, so that of two left behind the later one is known.
  bool Claim(File::IOFile& lock, const std::string& folder);
  // The one way a session's folder goes. Its data and its checked copies are deleted only when the
  // very same personal files are in the live save or in pplus-prev at this moment, or when there
  // are none. Everything else is kept aside. The open claim goes last, and says before anything is
  // deleted that the rest is worth nothing any more.
  using Remover = void (*)(const Path&);
  struct Ended
  {
    bool gone = false;  // false: not everything could be read or kept aside, so the folder stays
    bool data = false, copy = false;  // which of them were kept aside
  };
  static Ended EndSession(const std::string& folder, File::IOFile& claim, const std::string& live,
                          Remover clear = nullptr);

  // At a start, before the live save is read, in this order. All leave alone what can't be read
  // right now, and folders another engine runs in.
  enum class Repaired
  {
    Nothing,
    Previous,  // the save was damaged and the previous one is back
    None,      // the save was damaged and there is no good previous one: a new player again
  };
  // One blank tag file is made again from the other, without a word.
  // Moves a damaged live save to pplus-damaged-*. Of those the first and the two newest stay:
  // should good saves ever be taken for damaged ones, the first is the one the player wants back.
  static Repaired Repair(const std::string& live, Installer install = nullptr);
  // Ends the sessions in `user` that a crash or a forced close left behind, the later one first. A
  // checked copy becomes the live save, but only if that is still the very save its session began
  // with, or if Repair has just set that one aside. Then a run without a change gives the save back
  // as well, and Repair's notice goes, unless another run may be the later one: then it says Lost.
  // What isn't on disk otherwise is kept aside. When the save went while
  // a run was open and none of all that can go in, the previous save does. False when nothing of
  // the player's was lost.
  // `waits`: other than No when the player's damaged save is set aside, nothing is in its place,
  // and what may hold it, or the previous save, can't be used just now. Also when a crashed run has
  // or may have a newer save than the one on disk, and it can't go in or be read just now. Nothing
  // may be saved then, or the next start can't put it back.
  // A file of a crashed run that stays unreadable refuses three starts, or more until ten minutes
  // lie between the first and the last. Then its folder stays as it is, Notice::Lost is set, and
  // no start waits for it any more. Should it be readable again later, it is judged as any other.
  enum class Waits
  {
    No,
    Unsure,  // it can't be read, so nobody knows
    Safe,    // read and whole, only not in its place
  };
  static bool Recover(const std::string& user, const std::string& live, Installer install = nullptr,
                      Waits* waits = nullptr);
  // The line for the player then. `space`: what is left on the disk of the live save.
  static const char* WaitsLine(Waits waits, u64 space);
  // After recovery and before Sweep. Best effort, with room left for the first save.
  static void CopyBeforeReset(const std::string& live, const std::string& folder, u64 reserve,
                              Writer write = nullptr);
  // Clears what an interrupted Publish left beside a good live save.
  static void Sweep(const std::string& live);

  // What to tell the player on the main menu, on disk until they have reached it.
  enum class Notice
  {
    None,
    Lost,      // changes of an earlier run
    Previous,  // Repaired::Previous
    New,       // Repaired::None
  };
  // Lost never replaces another one, which says more. It is written beside it, and is told once
  // the other one was, or is over before that. False when not all of it is on the disk.
  static bool SetNotice(const std::string& live, Notice notice);
  static Notice DueNotice(const std::string& live);
  // Back to what it said before, or to Lost if that is still to be told.
  static void ResetNotice(const std::string& live, Notice before);
  // Every file below `folder` is on the disk, not only with the system.
  static bool Flush(const std::string& folder);

  // How long one Publish waits in all when another program holds the save, as a virus scanner does
  // on Windows with files that were just written.
  void SetPatience(std::chrono::milliseconds patience) { m_patience = patience; }

private:
  struct Entry
  {
    std::optional<u64> digest;
    u64 size = 0;
    bool operator==(const Entry&) const = default;
  };
  using Image = std::map<Path, Entry>;
  // `damaged`: every byte could be read, and they are no save. Never set for a mere read error.
  static std::optional<Image> Read(const Path& root, bool normalize = false,
                                   bool* damaged = nullptr);
  // A free name beside the live save. Empty when there is none.
  static Path DamagedName(const Path& parent);
  static void TrimDamaged(const Path& parent);
  static bool Usable(const Image& image);
  static bool HasRecord(const Image& image);
  // For EndSession, once it has checked.
  static void Clear(const Path& folder, File::IOFile& claim, Remover clear = nullptr);
  static u64 Digest(const Image& image);
  // Without the files that hold nothing of the player's: every start replaces the banner, and every
  // match writes to the album.
  static Image Personal(Image image);
  // Which pplus-prev is there. 0: it can't be read right now.
  static u64 PreviousState(const Path& live);
  using Sources = std::map<Path, Path>;
  // The session's save with its unsure files from the last good copy, and which came from where.
  Image Compose(const Image& session, const Names& unsure, Sources* others) const;
  // Into `to`, which exists and is empty. `others`: files that come from another folder than `from`.
  static bool Copy(const Path& from, const Path& to, const Image& image, Writer write,
                   const Sources& others = {});
  // Where there is no save. It never replaces a good one, and moves a damaged one aside only with
  // `replace_damaged`.
  static bool PutBack(const Path& from, const Image& image, const Path& live, Installer installer,
                      const Sources& others = {}, bool replace_damaged = false);
  // The checked copy is no longer the player's newest state. No start may use it any more.
  bool DropChecked();
  Path m_live, m_session;
  Installer m_install;
  Writer m_write;
#ifdef _WIN32
  std::chrono::milliseconds m_patience{1000};
#else
  std::chrono::milliseconds m_patience{0};
#endif
  std::optional<Image> m_original, m_seed, m_checked;
  Path m_checked_path;
  // The save on disk is this boot's own first one, so the game never had to load it.
  bool m_created = false;
  // Of this run, from its first Claim on.
  u32 m_number = 0;
  u64 m_begun = 0;
};
}  // namespace Orca
