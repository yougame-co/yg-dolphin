// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Sectors read in place of an SD card image's own: one file of the engine's that makes a game's
// read-only card into another, without a second 2 GB image (Tools/orca/make-card-overlay.py writes
// it). BO mode's own engine uses one, so a Project+ listing's card has Brawl Online's plugin.

#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <vector>

#include "Common/CommonTypes.h"

namespace File
{
class IOFile;
}

namespace Orca
{
class CardOverlay
{
public:
  static constexpr std::size_t SECTOR = 512;

  // Reads the overlay. False, with nothing loaded, for a file that isn't one.
  bool Load(const std::string& path);
  bool Empty() const { return m_sectors.empty(); }
  std::size_t SectorCount() const { return m_sectors.size(); }

  // Whether `card` is the image the overlay was made from, or already the one it makes: its size,
  // and each sector it replaces. Any other card must be read as it is.
  bool Fits(File::IOFile& card) const;

  // Puts the overlay's bytes over `data`, read from the card at `address`.
  void Apply(u64 address, std::span<u8> data) const;

private:
  struct Sector
  {
    u32 number;
    u32 base_crc;
    std::size_t offset;  // Into m_data.
  };
  std::vector<Sector> m_sectors;  // By number.
  std::vector<u8> m_data;
  u64 m_card_size = 0;
};
}  // namespace Orca
