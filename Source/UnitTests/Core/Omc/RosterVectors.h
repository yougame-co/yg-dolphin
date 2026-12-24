// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <charconv>
#include <cstdint>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Common/Swap.h"

namespace Omc::Test
{
using Bytes = std::span<const std::uint8_t>;

// The D0 library has no receipt reader implementation. Extract only the two
// golden fields under test from the completed receipt's agreement (field 1).
inline std::vector<std::uint8_t> ReadReceipt(const char* name, std::string_view prefix)
{
  std::ifstream file(std::string(OMC1_VECTORS "/") + name + ".txt");
  std::string line;
  while (std::getline(file, line))
  {
    if (!line.starts_with(prefix))
      continue;
    std::string_view hex(line);
    hex.remove_prefix(prefix.size());
    if (hex.ends_with('\r'))
      hex.remove_suffix(1);
    std::vector<std::uint8_t> bytes;
    while (hex.size() >= 2)
    {
      std::uint8_t value;
      const auto end = hex.data() + 2;
      const auto [ptr, error] = std::from_chars(hex.data(), end, value, 16);
      if (error != std::errc{} || ptr != end)
        return {};
      bytes.push_back(value);
      hex.remove_prefix(2);
    }
    if (hex.empty())
      return bytes;
    break;
  }
  return {};
}

inline Bytes Field(Bytes list, std::uint8_t key)
{
  while (list.size() >= 5)
  {
    const auto size = Common::swap32(list.data() + 1);
    if (size > list.size() - 5)
      break;
    if (list[0] == key)
      return list.subspan(5, size);
    list = list.subspan(5 + size);
  }
  return {};
}

}  // namespace Omc::Test
