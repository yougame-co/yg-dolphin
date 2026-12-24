// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <charconv>

#include "MeshFixture.h"

namespace OmcMeshTests
{
inline bool PublicProof(const Json& proof, omc_identity* me)
{
  const auto decode = [](const Json& field, std::span<uint8_t> bytes) {
    if (!field.is<std::string>())
      return false;
    auto text = std::string_view(field.get<std::string>());
    if (text.size() != 2 * bytes.size())
      return false;
    for (auto& byte : bytes)
    {
      const auto [ptr, error] = std::from_chars(text.data(), text.data() + 2, byte, 16);
      if (error != std::errc{} || ptr != text.data() + 2)
        return false;
      text.remove_prefix(2);
    }
    return true;
  };
  if (!proof.is<picojson::object>() || proof.get("seat") != Json(0.) ||
      !proof.get("notAfter").is<double>())
    return false;
  auto& seat = me->seats[0];
  me->n_seats = 1;
  seat.not_after = static_cast<uint64_t>(proof.get("notAfter").get<double>());
  return decode(proof.get("session"), me->session.id) && decode(proof.get("player"), seat.player) &&
         decode(proof.get("delegation"), seat.delegation);
}
}  // namespace OmcMeshTests
