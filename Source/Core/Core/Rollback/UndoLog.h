// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Undo logs for copy-on-write rollback snapshots (Cow.h). Each snapshot's log holds the old
// contents ("pre-images") of pages first written after it was taken.
//
// Logs are kept oldest first; log i covers writes between snapshot i and snapshot i + 1. To rebuild
// memory at snapshot s, take live memory and replace each page found in logs s..newest with its
// pre-image from the oldest of those logs. Pages in none of them have not changed since s.
//
// An entry may hold only some of its page's granules (GRANULE bytes each): the ones that changed.
// Rebuilding then works per granule, the oldest log holding a granule giving its bytes.
//
// Pure bookkeeping with no platform code: the caller reports first writes and restores pages
// itself. Not thread-safe; Cow.cpp holds its lock around every call.

#pragma once

#include <array>
#include <cstddef>
#include <deque>
#include <memory>
#include <vector>

#include "Common/CommonTypes.h"

namespace Rollback
{
class UndoLog
{
public:
  static constexpr std::size_t GRANULE = 64;
  // 16 KB pages (Apple Silicon) have 256 granules.
  static constexpr std::size_t MAX_GRANULES = 256;

  // A set of granules of one page.
  struct Granules
  {
    std::array<u64, MAX_GRANULES / 64> words{};

    static Granules First(std::size_t count)
    {
      Granules g;
      for (std::size_t i = 0; i < g.words.size(); ++i)
      {
        const std::size_t lo = i * 64;
        g.words[i] = count >= lo + 64 ? ~u64{0} : count > lo ? (u64{1} << (count - lo)) - 1 : 0;
      }
      return g;
    }
    bool Has(std::size_t i) const { return (words[i / 64] >> (i % 64)) & 1; }
    void Add(std::size_t i) { words[i / 64] |= u64{1} << (i % 64); }
    void Add(const Granules& o)
    {
      for (std::size_t i = 0; i < words.size(); ++i)
        words[i] |= o.words[i];
    }
    void Remove(const Granules& o)
    {
      for (std::size_t i = 0; i < words.size(); ++i)
        words[i] &= ~o.words[i];
    }
    bool Any() const
    {
      for (const u64 w : words)
      {
        if (w)
          return true;
      }
      return false;
    }
    bool operator==(const Granules& o) const { return words == o.words; }
    // Calls f(i) for each granule in the set, in order.
    template <typename F>
    void ForEach(F&& f) const
    {
      for (std::size_t i = 0; i < words.size(); ++i)
      {
        for (u64 w = words[i]; w != 0; w &= w - 1)
          f(i * 64 + static_cast<std::size_t>(CountTrailingZeros(w)));
      }
    }

  private:
    static int CountTrailingZeros(u64 w)
    {
      int n = 0;
      while (!(w & 1))
      {
        w >>= 1;
        ++n;
      }
      return n;
    }
  };

  // Ids start at `first_id` (nonzero) so a new log can continue an earlier one's numbering.
  UndoLog(std::size_t page_size, std::size_t page_count, u64 first_id = 1);
  UndoLog(const UndoLog&) = delete;
  UndoLog& operator=(const UndoLog&) = delete;

  std::size_t PageSize() const { return m_page_size; }
  std::size_t PageCount() const { return m_page_count; }
  std::size_t GranuleCount() const { return m_granules; }
  // Every granule of a page.
  const Granules& AllGranules() const { return m_all; }

  // Opens an empty log for a new snapshot, which becomes the newest. Returns its id; ids only grow
  // and are never 0.
  u64 Open();
  bool Has(u64 id) const;
  // The newest snapshot's id, or 0 when there is none.
  u64 Newest() const { return m_logs.empty() ? 0 : m_logs.back().id; }
  std::size_t SnapshotCount() const { return m_logs.size(); }
  // The id the next Open returns.
  u64 NextId() const { return m_next_id; }

  // Whether `page` has an entry in the newest log (whole or some granules).
  bool LoggedInNewest(std::size_t page) const;
  // Where LoggedInNewest looks for `page` (to prefetch it).
  const void* RecordedAt(std::size_t page) const { return &m_recorded_in[page]; }
  // Whether that entry holds the whole page, so a write to it needs no record.
  bool WholeInNewest(std::size_t page) const;
  // The whole-page pre-image in the newest log, or null.
  const u8* NewestPreImage(std::size_t page) const
  {
    return WholeInNewest(page) ? m_logs.back().entries[m_recorded_entry[page]].data : nullptr;
  }
  // Records `contents` (PageSize() bytes) as `page`'s pre-image in the newest log, keeping any
  // granules it already holds, unless the whole page is there or there is no snapshot. Returns
  // whether it recorded.
  bool Record(std::size_t page, const u8* contents);
  // Records granules `which` of `contents` (PageSize() bytes) as `page`'s pre-image in the newest
  // log, skipping granules it already holds. Returns how many it recorded.
  std::size_t RecordGranules(std::size_t page, const u8* contents, const Granules& which);
  // Pages in the newest log, in first-write order.
  std::vector<u32> NewestPages() const;

  // Staged recording (Cow's fused saves): `n` page buffers handed out at once (appended to *out),
  // filled elsewhere, on any thread, then adopted into the newest log in order. Buffers not used go
  // back with GiveBack.
  void TakeBuffers(std::size_t n, std::vector<u8*>* out);
  void GiveBack(u8* buffer) { m_free.push_back(buffer); }
  // Adds `page`'s entry to the newest log: `data` (from TakeBuffers) holds its granules `held`.
  // The same as RecordGranules(page, data, held) without the copy; the page must not be in the
  // newest log yet. Returns how many granules it recorded.
  std::size_t Adopt(std::size_t page, u8* data, const Granules& held);

  // Tests: f(page, data, granules) for each entry of snapshot `id`'s own log, in order.
  template <typename F>
  void ForEachEntry(u64 id, F&& f) const
  {
    const auto log = FindLog(id);
    if (log == m_logs.end())
      return;
    for (const Entry& entry : log->entries)
      f(static_cast<std::size_t>(entry.page), static_cast<const u8*>(entry.data), entry.held);
  }

  // Calls f(page, pre_image, granules) for the pages changed since snapshot `id`: granules
  // `granules` of `pre_image` (PageSize() bytes) are what the page held at `id`. A page may come
  // in several calls with disjoint granules; granules in none have not changed since `id`. Does
  // nothing if `id` is not held.
  template <typename F>
  void ForEachPreImage(u64 id, F&& f) const
  {
    const auto first = FindLog(id);
    if (first == m_logs.end())
      return;
    const u32 mark = NextMark();
    for (auto log = first; log != m_logs.end(); ++log)
    {
      for (const Entry& entry : log->entries)
      {
        Granules fresh = entry.held;
        if (m_scratch[entry.page] == mark)
        {
          fresh.Remove(m_cover[entry.page]);
          if (!fresh.Any())
            continue;
          m_cover[entry.page].Add(fresh);
        }
        else
        {
          m_scratch[entry.page] = mark;
          m_cover[entry.page] = fresh;
        }
        f(static_cast<std::size_t>(entry.page), static_cast<const u8*>(entry.data),
          static_cast<const Granules&>(fresh));
      }
    }
  }

  // Call after memory is restored to snapshot `id`: drops newer logs and empties `id`'s, which is
  // the newest again. Returns false and changes nothing if `id` is not held.
  bool RewindTo(u64 id);
  // Forgets snapshot `id`. Pre-images the next older log lacks move into it (a page unwritten
  // between the two snapshots held the same bytes at both). The oldest log is simply dropped.
  void Drop(u64 id);
  void Clear();

  // Pre-images held across all logs.
  std::size_t PagesHeld() const { return m_pages_held; }
  // Keeps at least `pages` free buffers so recording inside a fault handler rarely allocates.
  void Reserve(std::size_t pages);

private:
  struct Entry
  {
    u32 page;
    u8* data;
    Granules held;
  };
  struct Log
  {
    u64 id;
    std::vector<Entry> entries;
  };

  std::deque<Log>::iterator FindLog(u64 id);
  std::deque<Log>::const_iterator FindLog(u64 id) const;
  u32 NextMark() const;
  u8* TakeBuffer();
  void FreeEntries(Log* log);
  void CopyGranules(u8* to, const u8* from, const Granules& which) const;

  std::size_t m_page_size;
  std::size_t m_page_count;
  std::size_t m_granules;
  Granules m_all;
  std::deque<Log> m_logs;
  u64 m_next_id = 1;
  // Per page: the id of the newest log that recorded it, and its entry's index there.
  std::vector<u64> m_recorded_in;
  std::vector<u32> m_recorded_entry;
  // Per-page marks for one pass over several logs, with the granules seen so far (ForEachPreImage)
  // or an entry index (Drop).
  mutable std::vector<u32> m_scratch;
  mutable std::vector<Granules> m_cover;
  std::vector<u32> m_slot;
  mutable u32 m_mark = 0;
  std::size_t m_pages_held = 0;
  // Page buffers come from blocks of BLOCK_PAGES, recycled through the free list.
  std::vector<std::unique_ptr<u8[]>> m_blocks;
  std::vector<u8*> m_free;
};
}  // namespace Rollback
