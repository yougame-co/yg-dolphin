// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// A FAT16/FAT32 SD card image's files, read from the image file. Ported from Brawl Online's core.
// Copied unchanged from Orca (Source/Core/Core/Omc/CardFat.h at 4935a83f96) for the OMC Dolphin kit.

#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "Common/CommonTypes.h"
#include "Common/IOFile.h"

namespace OmcKit::Card
{
struct FatVolume
{
  u64 bytes_per_sector = 0;
  u64 sectors_per_cluster = 0;
  u64 fat_offset = 0;    // bytes, in the image
  u64 fat_bytes = 0;     // one FAT
  u64 data_offset = 0;   // bytes, in the image: cluster 2
  u64 cluster_count = 0;
  bool fat32 = false;
  u32 root_cluster = 0;      // FAT32: the root directory's first cluster
  u64 root_dir_offset = 0;   // FAT16: the root directory's place and length, in the image
  u64 root_dir_bytes = 0;

  u64 ClusterBytes() const { return bytes_per_sector * sectors_per_cluster; }
};

// A FAT volume at the image's start or in its MBR's first FAT partition, with its first FAT.
struct OpenedFat
{
  FatVolume volume;
  std::vector<u8> fat;

  // The FAT entry of cluster number `n` (2 is the data area's first).
  u32 Entry(u64 n) const;
  bool EndOfChain(u32 e) const { return volume.fat32 ? e >= 0x0FFFFFF8 : e >= 0xFFF8; }
};

std::optional<OpenedFat> OpenFat(File::IOFile& image, u64 image_size);

// Every file under a folder of the card's root whose path from there `wanted` takes, with its bytes.
// False: the card can't be read whole.
bool VisitCardFiles(File::IOFile& image, u64 image_size, std::string_view folder,
                    const std::function<bool(const std::string&)>& wanted,
                    const std::function<void(const std::string&, const std::vector<u8>&)>& file);
}  // namespace OmcKit::Card
