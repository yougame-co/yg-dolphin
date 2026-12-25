// Optional YouGame Native pool v1. Called on the Find poll thread.
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once
#include "OmcKitPool.h"

namespace OmcKitPool
{
using PublicBytes = std::array<uint8_t, 32>;

// The private member exchange carries only public listings and owner messages.
// A choice is the base64 /choices signature for seat. A held notice is a hint
// to recover the decision from Rooms. A private message can never imply a hold.
struct Mail
{
  enum Kind { Proposal, Choice, Held, Reason } kind;
  Offer offer;
  std::string seat, value;
};

struct Connection
{
  std::array<uint8_t, 32> secret{};  // agreed privately by the two computers
  omc_link link{};
};

struct YouGame
{
  std::string game, service, mode, pool, declaration, region, channel;
  int64_t rating = 0;
  bool guest = false;
  // One private, local path per physical seat across modes and restarts.
  // Defaults to pool-seat.json under the kit's data directory.
  std::string journal;
  PublicBytes issuer{};  // trusted staging results key
  std::function<Signature(std::string_view)> sign;
  std::function<std::optional<PublicBytes>(std::string_view)> key;
  std::function<std::optional<Profile>(const Entry&)> describe;
  // Nonblocking queues. Authenticate the sender and route by alias.
  std::function<std::vector<Mail>(const Entry&)> receive;
  std::function<void(const Mail&)> send;
  // Prepare once the commit is verified. Return a link only for the exact
  // roster and binary signed ticket. Ownership transfers to the kit.
  std::function<std::optional<Connection>(const Offer&, const std::vector<uint8_t>&)> connect;
  // Owner provisioning only. Omit both for an already registered member.
  std::function<bool(std::string_view url, std::string_view body)> owner_post;
  std::function<std::optional<std::pair<int, std::string>>()> owner_result;
  std::function<void(std::string_view)> error;
  std::function<int64_t()> now;  // optional synchronized Unix milliseconds
};

// Returns false on bad settings, an unreadable reservation or active Find.
// Older SDKs leave ordinary Find available when there is no pending reservation.
bool InstallYouGame(YouGame member, DualSearch dual = {});
// Use the app's registered member. False when only ordinary Find is available.
bool InstallYouGame(DualSearch dual = {});
}  // namespace OmcKitPool
