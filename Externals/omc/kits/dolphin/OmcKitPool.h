// Optional joint pool for OmcKitFind. Calls on Poll's thread except Pending.
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once

#include "OmcKit.h"

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <variant>

namespace OmcKitPool
{
// Exactly pool-proof-1. Times are host Unix milliseconds. IDs are anonymous.
struct Entry
{
  std::string id, owner, declaration, region;
  int64_t rating = 0, seq = 0, until = 0;
  bool withdraw = false;
  bool operator==(const Entry&) const = default;
};
struct Offer
{
  std::string id, member;
  std::vector<Entry> roster;
  int64_t until = 0;
  bool operator==(const Offer&) const = default;
};
using Signature = std::array<uint8_t, 64>;
struct Claim
{
  Offer offer;
  std::string status;
  std::map<std::string, Signature> votes;
  std::string reason{};  // "failed_start" on a cancelled, previously committed claim
};
struct Inbox
{
  std::vector<Offer> offers;  // simultaneous alternatives from the member inbox
  std::optional<Claim> claim;  // authenticated host response, including GET replies
};

// Private, verified mode data, never appended to the signed listing.
using Set = std::set<std::string>;
using Value = std::variant<double, std::string, Set>;
struct Attribute
{
  enum Match { Same, Different, Close, Overlap } match = Same;
  bool require = true;
  double within = 0;
};
struct Profile
{
  std::string declaration, pool, build, engine_release;
  size_t players = 2;
  bool require_build = false, require_region = false;
  std::optional<double> max_gap, max_ping_ms;
  double window = 0, widen = 0;
  std::vector<std::string> prefer;
  std::map<std::string, Attribute> attributes;
  std::map<std::string, Value> values;
  int64_t since = 0;
  bool blocked = false;
  std::optional<double> ping_ms;  // measured here, never a peer's assertion
};

struct Reservation
{
  Entry seat;
  Offer offer;
  OmcKit::Admission admission;
  bool cancelled = false, handed_off = false;
  int64_t since = 0;  // original search time, even when a commit consumes the alias
};
struct Go
{
  std::vector<uint8_t> ticket;
  omc_link link{};
#if OMC_KIT_V4
  // A private v4 go carries the service's exact signed commit and per-peer links.
  // Keep buffers alive until handoff. The callbacks' context lives until done.
  std::optional<omc_config_v4> group;
  omc_callbacks_v4 links{};
#endif
};

// Implement once per member transport. Keep network I/O off Poll. The host
// itself has no registration, proposal inbox, ticket delivery or reason route.
struct Service
{
  virtual ~Service() = default;
  // Drain asynchronous withdrawals even after Find has stopped polling this seat.
  virtual void Idle() {}
  virtual void Shutdown() {}
  virtual bool Failed() const { return false; }
  virtual int64_t Now() = 0;
  // Return nullopt for a normal library queue. Supply owner, declaration,
  // region and rating. Register the kit's fresh alias on the first Post.
  virtual std::optional<Entry> Select(std::string_view target, const OmcKit::Admission&) = 0;
  virtual std::optional<Profile> Describe(const Entry&) = 0;  // authenticated by version and hash
  virtual std::array<uint8_t, 32> PublicKey(std::string_view member) = 0;
  virtual Signature Sign(std::string_view bytes) = 0;  // Ed25519, e.g. omc_sign with empty purpose
  // Queue reliable POSTs, Member: member, Signature: standard base64 of signature.
  virtual void Post(std::string_view path, std::string_view member, std::string body,
                    Signature signature) = 0;
  // Keep delivering claim updates until play. A peer's didnt-start is a
  // cancelled claim with reason failed_start, including on recovery.
  virtual Inbox Read(const Entry&) = 0;
  // Send the /choices signature to the proposer, never to /votes.
  virtual void Choose(const Offer&, Signature) = 0;
  // GET /claims/{id}, delivered through Read. Rooms also takes Until and
  // Signature on reads, and signed /exit and /didnt-start on release.
  virtual void Recover(std::string_view id, int64_t until, Signature) = 0;
  virtual bool SignedExit() const { return false; }
  virtual void Reply(const Offer&, std::string_view reason) = 0;  // private queue, idempotent
  // Return only the verified private go for this exact committed roster.
  virtual std::optional<Go> TakeGo(const Offer&) = 0;
  // Durable per physical seat. Never return success before an atomic write.
  virtual bool Load(std::optional<Reservation>&) = 0;
  virtual bool Save(const std::optional<Reservation>&) = 0;
};

struct DualSearch
{
  std::function<bool()> still_here{};
  // Omit both for a server-owned queue. Then still_here checks the same
  // generation through HELLO and leave runs at connection, not at commit.
  std::function<void()> pause{}, resume{}, leave{};
};
// Install before searching. The service outlives Find. False on storage
// failure or an active search. Poll resumes a saved claim before seat reuse.
bool Install(Service& service, DualSearch dual = {});
// On the Poll thread, pass the other queue's current generation (zero when
// cancelled or disabled). Start it first. Leave must atomically claim this
// generation and return false if the other queue won. Both callbacks are
// retained through HELLO by default. OMC_KIT_POOL_FIRST takes a public
// Unranked generation when the member starts or Native confirms admission
// (an older library needs a proposal). On success the game cancels its server
// wait and calls GameSession::Release (or Cancel) to stop the owned search.
using CheckGeneration = std::function<bool(uint64_t)>;
void Search(uint64_t generation, CheckGeneration still_here, CheckGeneration leave,
            const char* target_json = R"({"mode":"unranked","ask_sign_in":false})");
// Any thread, including inside the game's own matchmaking lock. This is
// an unclaimed shared search for the same live wait, never an owned match.
bool Pending(uint64_t generation);
void Busy();        // our other queue paired us, even after go, before play
void DidntStart();  // our other go won after pool commit, before play
}  // namespace OmcKitPool
