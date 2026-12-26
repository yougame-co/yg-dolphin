// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <bit>
#include <cstddef>

#include "Common/CommonTypes.h"

namespace Rollback
{
// A set of granules of one page. Copy-on-write snapshots (Cow.h) save and restore this much at a
// time.
struct Granules
{
  static constexpr std::size_t SIZE = 64;
  // 16 KB pages (Apple Silicon) have 256 granules.
  static constexpr std::size_t MAX_COUNT = 256;

  std::array<u64, MAX_COUNT / 64> words{};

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
  std::size_t Count() const
  {
    std::size_t n = 0;
    for (const u64 w : words)
      n += static_cast<std::size_t>(std::popcount(w));
    return n;
  }
  bool operator==(const Granules& o) const { return words == o.words; }
  // Calls f(i) for each granule in the set, in order.
  template <typename F>
  void ForEach(F&& f) const
  {
    for (std::size_t i = 0; i < words.size(); ++i)
    {
      for (u64 w = words[i]; w != 0; w &= w - 1)
        f(i * 64 + static_cast<std::size_t>(std::countr_zero(w)));
    }
  }
};
}  // namespace Rollback
