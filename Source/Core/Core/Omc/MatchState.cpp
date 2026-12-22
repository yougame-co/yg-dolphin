// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/MatchState.h"

#include <algorithm>

#include "omc/hash.h"

namespace Omc
{
std::vector<u8> MatchState::Proof() const
{
  if (count > 4)
    return {};
  if (count <= 2)
  {
    std::vector<u8> row(OMC_BPP0_PROOF_BYTES);
    omc_bpp0_proof_row(&base, row.data());
    return row;
  }

  constexpr size_t common = 21, fighter = 22;
  static_assert(common + 2 * fighter == OMC_BPP0_PROOF_BYTES);
  std::vector<u8> row(2 + common + count * fighter);
  row[0] = 1;
  row[1] = count;
  omc_bpp0_proof_row(&base, row.data() + 2);
  omc_bpp0_l1 tail{};
  std::ranges::copy(extra, tail.fighter);
  std::array<u8, OMC_BPP0_PROOF_BYTES> encoded;
  omc_bpp0_proof_row(&tail, encoded.data());
  std::copy_n(encoded.begin() + common, (count - 2) * fighter,
              row.begin() + 2 + OMC_BPP0_PROOF_BYTES);
  return row;
}

u64 MatchState::Hash() const
{
  if (count <= 2)
    return omc_bpp0_l1_hash(&base);
  const auto bytes = Proof();
  return omc_xxh3(bytes.data(), bytes.size());
}
}  // namespace Omc
