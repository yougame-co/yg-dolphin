// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Who signs a match's result. Every match signs: with the seat YouGame gave this player when there is
// one, else with this computer's guest key, which no account vouches for. Nothing here talks to the
// network.

#pragma once

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "Common/CommonTypes.h"

#include "omc/identity.h"

namespace Omc::Signing
{
// How long a session key may play for its player.
constexpr u64 SEAT_SECONDS = 12 * 3600;

// The same seats and session key with a new nonce: an identity for one more match.
std::shared_ptr<const omc_identity> Renew(const omc_identity& from);
// The same identity, carrying a matchmaker's signed ticket (omc-client's session "ticket"), so the
// receipt says which matchmaker put the players together.
std::shared_ptr<const omc_identity> WithTicket(const omc_identity& from, std::span<const u8> ticket);
// The seat in YouGame's answer to playerSeat, for `session`. Null: the answer has none.
std::shared_ptr<const omc_identity> FromPlayerSeat(std::string_view answer, const omc_key& session);
// An ordered delegation for every local port of an OMC1 machine.
std::shared_ptr<const omc_identity> FromPlayerSeats(std::string_view answer, const omc_key& session,
                                                    size_t count);
// This computer's guest player key, kept in `file`, and made the first time. Nullopt: none can be.
std::optional<omc_key> GuestKey(const std::string& file);
// The player's seat a launcher handed the game (omc-client -matchmade, OMC_IDENTITY), for
// `profile`. Null: none handed (`*result` 1) or a bad one (-1).
std::shared_ptr<const omc_identity> Handed(const char* profile, int* result);
// One anonymous partner for the life of a private room. Never uses the on-disk guest key.
class LocalPartner
{
public:
  LocalPartner() = default;
  LocalPartner(const LocalPartner&) = delete;
  LocalPartner& operator=(const LocalPartner&) = delete;
  ~LocalPartner();
  void Clear();
  std::shared_ptr<const omc_identity> Join(const omc_identity& first, const char* profile, u64 now);

private:
  omc_key m_key{};
  bool m_created = false;
};

u64 FirstExpiry(const omc_identity& me);

// A new session key that `player` signs for here until `now` plus SEAT_SECONDS. No voucher.
std::shared_ptr<const omc_identity> Guest(const omc_key& player, const char* profile, u64 now);

// What the other side's seats say, checked before a match that counts.
enum class Seats
{
  None,   // they showed no identity or no seat: nothing gets signed
  Good,   // every seat is signed for their session key, for this profile, now
  Wrong,  // a seat that fails: the result would not check, so it counts for no one
};
Seats Check(const omc_identity* them, const char* profile, u64 now);
}  // namespace Omc::Signing
