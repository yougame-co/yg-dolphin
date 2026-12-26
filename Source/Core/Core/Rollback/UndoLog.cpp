// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/UndoLog.h"

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace Rollback
{
namespace
{
constexpr std::size_t BLOCK_PAGES = 64;
}

UndoLog::UndoLog(std::size_t page_size, std::size_t page_count, u64 first_id)
    : m_page_size(page_size), m_page_count(page_count),
      m_granules(std::max<std::size_t>(1, page_size / GRANULE)), m_all(Granules::First(m_granules)),
      m_next_id(std::max<u64>(first_id, 1)), m_recorded_in(page_count, 0),
      m_recorded_entry(page_count, 0), m_scratch(page_count, 0), m_cover(page_count),
      m_slot(page_count, 0)
{
}

void UndoLog::CopyGranules(u8* to, const u8* from, const Granules& which) const
{
  if (which == m_all)
  {
    std::memcpy(to, from, m_page_size);
    return;
  }
  const std::size_t size = std::min(GRANULE, m_page_size);
  which.ForEach([&](std::size_t g) { std::memcpy(to + g * size, from + g * size, size); });
}

std::deque<UndoLog::Log>::iterator UndoLog::FindLog(u64 id)
{
  return std::find_if(m_logs.begin(), m_logs.end(), [id](const Log& log) { return log.id == id; });
}

std::deque<UndoLog::Log>::const_iterator UndoLog::FindLog(u64 id) const
{
  return std::find_if(m_logs.begin(), m_logs.end(), [id](const Log& log) { return log.id == id; });
}

u32 UndoLog::NextMark() const
{
  if (++m_mark == 0)
  {
    // Wrapped: clear so no stale mark equals a new one.
    std::fill(m_scratch.begin(), m_scratch.end(), 0);
    m_mark = 1;
  }
  return m_mark;
}

u64 UndoLog::Open()
{
  m_logs.push_back(Log{m_next_id++, {}});
  // Recording runs in a fault handler and should not allocate.
  m_logs.back().entries.reserve(std::max<std::size_t>(1024, m_page_count / 8));
  return m_logs.back().id;
}

bool UndoLog::Has(u64 id) const
{
  return id != 0 && FindLog(id) != m_logs.end();
}

bool UndoLog::LoggedInNewest(std::size_t page) const
{
  return !m_logs.empty() && m_recorded_in[page] == m_logs.back().id;
}

bool UndoLog::WholeInNewest(std::size_t page) const
{
  return LoggedInNewest(page) && m_logs.back().entries[m_recorded_entry[page]].held == m_all;
}

bool UndoLog::Record(std::size_t page, const u8* contents)
{
  return RecordGranules(page, contents, m_all) > 0;
}

std::size_t UndoLog::RecordGranules(std::size_t page, const u8* contents, const Granules& which)
{
  if (m_logs.empty() || !which.Any())
    return 0;
  Log& newest = m_logs.back();
  if (LoggedInNewest(page))
  {
    Entry& entry = newest.entries[m_recorded_entry[page]];
    Granules missing = which;
    missing.Remove(entry.held);
    if (!missing.Any())
      return 0;
    CopyGranules(entry.data, contents, missing);
    entry.held.Add(missing);
    std::size_t count = 0;
    missing.ForEach([&](std::size_t) { ++count; });
    return count;
  }
  u8* const data = TakeBuffer();
  CopyGranules(data, contents, which);
  m_recorded_in[page] = newest.id;
  m_recorded_entry[page] = static_cast<u32>(newest.entries.size());
  newest.entries.push_back(Entry{static_cast<u32>(page), data, which});
  ++m_pages_held;
  std::size_t count = 0;
  which.ForEach([&](std::size_t) { ++count; });
  return count;
}

void UndoLog::TakeBuffers(std::size_t n, std::vector<u8*>* out)
{
  Reserve(n);
  out->insert(out->end(), m_free.end() - static_cast<std::ptrdiff_t>(n), m_free.end());
  m_free.resize(m_free.size() - n);
}

std::size_t UndoLog::Adopt(std::size_t page, u8* data, const Granules& held)
{
  Log& newest = m_logs.back();
  m_recorded_in[page] = newest.id;
  m_recorded_entry[page] = static_cast<u32>(newest.entries.size());
  newest.entries.push_back(Entry{static_cast<u32>(page), data, held});
  ++m_pages_held;
  std::size_t count = 0;
  held.ForEach([&](std::size_t) { ++count; });
  return count;
}

std::vector<u32> UndoLog::NewestPages() const
{
  std::vector<u32> pages;
  if (m_logs.empty())
    return pages;
  pages.reserve(m_logs.back().entries.size());
  for (const Entry& entry : m_logs.back().entries)
    pages.push_back(entry.page);
  return pages;
}

bool UndoLog::RewindTo(u64 id)
{
  const auto target = FindLog(id);
  if (target == m_logs.end())
    return false;
  while (m_logs.back().id != id)
  {
    FreeEntries(&m_logs.back());
    m_logs.pop_back();
  }
  // Pages from the dropped logs carry ids that no longer match the newest. Reset the emptied log's
  // pages so they stop matching too.
  for (const Entry& entry : target->entries)
    m_recorded_in[entry.page] = 0;
  FreeEntries(&*target);
  return true;
}

void UndoLog::Drop(u64 id)
{
  const auto log = FindLog(id);
  if (log == m_logs.end())
    return;
  if (log == m_logs.begin())
  {
    FreeEntries(&*log);
    m_logs.pop_front();
    return;
  }
  const auto older = std::prev(log);
  const u32 mark = NextMark();
  for (std::size_t i = 0; i < older->entries.size(); ++i)
  {
    m_scratch[older->entries[i].page] = mark;
    m_slot[older->entries[i].page] = static_cast<u32>(i);
  }
  for (const Entry& entry : log->entries)
  {
    if (m_scratch[entry.page] == mark)
    {
      // The older log's granules are what the page held back then; it takes only the ones it
      // lacks, which did not change between the two snapshots.
      Entry& kept = older->entries[m_slot[entry.page]];
      Granules missing = entry.held;
      missing.Remove(kept.held);
      if (missing.Any())
      {
        CopyGranules(kept.data, entry.data, missing);
        kept.held.Add(missing);
      }
      m_free.push_back(entry.data);
      --m_pages_held;
    }
    else
    {
      older->entries.push_back(entry);
    }
  }
  log->entries.clear();
  const bool was_newest = std::next(log) == m_logs.end();
  m_logs.erase(log);
  if (was_newest)
  {
    // The older log is now the newest, so its pages are the ones that need no new record.
    const u64 newest = m_logs.back().id;
    const auto& entries = m_logs.back().entries;
    for (std::size_t i = 0; i < entries.size(); ++i)
    {
      m_recorded_in[entries[i].page] = newest;
      m_recorded_entry[entries[i].page] = static_cast<u32>(i);
    }
  }
}

void UndoLog::Clear()
{
  for (Log& log : m_logs)
    FreeEntries(&log);
  m_logs.clear();
  std::fill(m_recorded_in.begin(), m_recorded_in.end(), 0);
}

void UndoLog::Reserve(std::size_t pages)
{
  while (m_free.size() < pages)
  {
    // 64-byte aligned, so each granule is one cache line (Cow's streaming stores).
    m_blocks.push_back(std::make_unique<u8[]>(BLOCK_PAGES * m_page_size + 64));
    u8* const raw = m_blocks.back().get();
    u8* const block = raw + (64 - reinterpret_cast<uintptr_t>(raw) % 64) % 64;
    for (std::size_t i = 0; i < BLOCK_PAGES; ++i)
      m_free.push_back(block + i * m_page_size);
  }
}

u8* UndoLog::TakeBuffer()
{
  if (m_free.empty())
    Reserve(1);
  u8* const data = m_free.back();
  m_free.pop_back();
  return data;
}

void UndoLog::FreeEntries(Log* log)
{
  for (const Entry& entry : log->entries)
    m_free.push_back(entry.data);
  m_pages_held -= log->entries.size();
  log->entries.clear();
}
}  // namespace Rollback
