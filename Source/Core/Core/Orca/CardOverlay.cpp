// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/CardOverlay.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>

#include "Common/FileUtil.h"
#include "Common/Hash.h"
#include "Common/IOFile.h"

namespace Orca
{
namespace
{
constexpr std::array<char, 8> MAGIC{'O', 'R', 'C', 'A', 'C', 'A', 'R', 'D'};
constexpr std::size_t HEADER = 24;
constexpr std::size_t ENTRY = 8 + CardOverlay::SECTOR;

u32 Read32(const u8* p)
{
  return u32(p[0]) | u32(p[1]) << 8 | u32(p[2]) << 16 | u32(p[3]) << 24;
}
}  // namespace

bool CardOverlay::Load(const std::string& path)
{
  m_sectors.clear();
  m_data.clear();
  m_card_size = 0;

  std::string file;
  if (!File::ReadFileToString(path, file) || file.size() < HEADER ||
      std::memcmp(file.data(), MAGIC.data(), MAGIC.size()) != 0)
  {
    return false;
  }
  const u8* const bytes = reinterpret_cast<const u8*>(file.data());
  const std::size_t count = Read32(bytes + 12);
  const u64 card_size = u64(Read32(bytes + 16)) | u64(Read32(bytes + 20)) << 32;
  if (Read32(bytes + 8) != 1 || (file.size() - HEADER) / ENTRY != count ||
      (file.size() - HEADER) % ENTRY != 0)
  {
    return false;
  }

  std::vector<Sector> sectors;
  std::vector<u8> data(count * SECTOR);
  sectors.reserve(count);
  for (std::size_t i = 0; i < count; ++i)
  {
    const u8* const entry = bytes + HEADER + i * ENTRY;
    const u32 number = Read32(entry);
    if ((!sectors.empty() && number <= sectors.back().number) ||
        (u64(number) + 1) * SECTOR > card_size)
    {
      return false;
    }
    sectors.push_back({number, Read32(entry + 4), i * SECTOR});
    std::memcpy(data.data() + i * SECTOR, entry + 8, SECTOR);
  }
  m_sectors = std::move(sectors);
  m_data = std::move(data);
  m_card_size = card_size;
  return true;
}

bool CardOverlay::Fits(File::IOFile& card) const
{
  if (m_sectors.empty() || !card.IsOpen() || card.GetSize() != m_card_size)
    return false;
  std::array<u8, SECTOR> sector;
  for (const Sector& s : m_sectors)
  {
    if (!card.Seek(u64(s.number) * SECTOR, File::SeekOrigin::Begin) ||
        !card.ReadBytes(sector.data(), sector.size()))
    {
      return false;
    }
    if (Common::ComputeCRC32(sector.data(), sector.size()) != s.base_crc &&
        std::memcmp(sector.data(), m_data.data() + s.offset, SECTOR) != 0)
    {
      return false;
    }
  }
  return true;
}

void CardOverlay::Apply(u64 address, std::span<u8> data) const
{
  const u64 end = address + data.size();
  auto it = std::ranges::lower_bound(m_sectors, address / SECTOR, {},
                                     [](const Sector& s) { return u64(s.number); });
  for (; it != m_sectors.end(); ++it)
  {
    const u64 start = u64(it->number) * SECTOR;
    if (start >= end)
      break;
    const u64 from = std::max(start, address);
    const u64 to = std::min(start + SECTOR, end);
    std::memcpy(data.data() + (from - address), m_data.data() + it->offset + (from - start),
                to - from);
  }
}
}  // namespace Orca
