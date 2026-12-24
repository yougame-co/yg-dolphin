// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// After a verified 1v1 (OMC0) match, publishes the replay both players share through the omc kit's
// archive (Externals/omc/docs/ARCHIVE.md, omc/archive.h): public by default. Opting out is the
// site's, by the listing's declared mode ("shareReplay": false); this copy only honours the other
// player's token saying no. The archive is two peers only, so never OMC1.
//
// Where each piece comes from:
//   - this player's declaration: the rooms seat path's digest (SeatDeclaration) of the signed claims
//     in the Find mpTicket this match came with (FromMpTicket). OMC0 carries no declarations, so the
//     other player's comes in its HELLO token (Token): the digest and its share flag, authenticated
//     by the session. The archive needs two nonzero digests and both flags; no site compares them
//     with a registered declaration.
//   - the replays base: `replays` in <issuer>/.well-known/omc/issuer.json, the issuer being the host
//     that signed the match's ticket (the receipt's, from the matchmaker). No ticket, an expired one
//     or one whose key the issuer withdrew: no archive.
//   - the agreement minor: the highest one Orca's OMC0 (0.4) and the issuer's OMC0 pool share.
//
// Only Freeze-side code runs on the CPU thread; the network and the file's projection run on a thread
// of their own. A publish never changes the match, its result, its receipt or the app's protocol.

#pragma once

#include <array>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Common/CommonTypes.h"

#include "omc/identity.h"
#include "omc/record.h"

namespace Omc::Archive
{
// Orca's OMC0 speaks agreement 0.4 (equivalence groups); identities, and so archives, start at 0.1.
constexpr u8 OMC0_MINOR = 4;

// A seat's 1v1 declaration: its digest, and whether it lets the match's replay be public.
struct Declaration
{
  std::array<u8, 32> digest{};
  bool share = true;
  bool operator==(const Declaration&) const = default;
};
// What the rooms seat path hashes (rooms pool-host.ts, native rooms.cpp): the compact JSON array
// ["pool-seat-declaration-1", g, m, k, l.compatibility], UTF-8, strings escaped as JSON.stringify
// does, no spaces and no trailing newline.
std::string SeatDeclarationBytes(std::string_view game, std::string_view mode, u64 players,
                                 std::string_view compatibility);
// Its SHA-256. Shares: this copy never vetoes (the site applies the listing's shareReplay).
Declaration SeatDeclaration(std::string_view game, std::string_view mode, u64 players,
                            std::string_view compatibility);
// The same from the app's mpTicket answer (the result object with its "ticket", or the bare ticket):
// its claims' g, m (as the ticket says, "unranked"), k and l.compatibility. The claims are read, not
// checked: the site keeps the signing key, and the digest only names the seat to the archive. Null:
// not a ticket, or a claim missing or of another type.
std::optional<Declaration> FromMpTicket(std::string_view answer);
// What this copy's HELLO token carries for the other player, version tagged: 0x01 ‖ digest ‖ share
// (0 or 1), 34 bytes.
std::vector<u8> Token(const Declaration& declaration);
// The other player's, from their HELLO token. Null: no token, a tag this build doesn't know (a later
// version, ignored), or a version 1 token of the wrong size or flag. Null means no declaration: SKIPPED.
std::optional<Declaration> FromToken(std::span<const u8> token);

// brawl-pplus@0: true only for a canonical setup record whose every name is the profile's own: the
// Code Menu lines omc_bpp0_rules writes, and the start values the builds write at the barrier: the
// fixed ones and a bounded task order of the game's own tasks and a stage's parts. All else in the
// record is fixed-size game data, so it can hold no player name, chat, path or address.
bool SafeSetup(std::span<const u8> setup);

struct IssuerKey
{
  std::array<u8, 8> id{};
  std::array<u8, 32> key{};
};
struct Issuer
{
  std::string replays;  // absolute https URL without a trailing slash, or empty: the issuer lists none
  u8 minor = 0;         // the highest agreement minor shared with OMC0_MINOR, 0: none
  std::vector<IssuerKey> keys;
  std::vector<std::array<u8, 8>> withdrawn;  // key ids: an entry names a key's id or the key itself
};
// https://<host>/.well-known/omc/issuer.json for a ticket's matchmaker (a host, maybe with a port);
// empty when it is not a plain host name.
std::string IssuerUrl(std::string_view host);
// Null: not an issuer document at all.
std::optional<Issuer> ReadIssuer(std::string_view json);

struct RecordFree
{
  void operator()(omc_record* record) const { omc_record_free(record); }
};
using Record = std::unique_ptr<omc_record, RecordFree>;
// An independent copy, for another thread.
Record Snapshot(const omc_record* record);

// Everything a publish needs, frozen at the match's end.
struct Match
{
  bool verified = false;      // OMC0_RESULT: both finished and agree on the result
  bool public_queue = false;  // a queue found the match; not a code, a friend's room or an invite
  bool host = false;
  std::optional<Declaration> mine, theirs;
  std::vector<u8> receipt;
  Record record;
  omc_key session{};  // this side's session key, which signed the receipt
};

enum class Outcome
{
  Archived,
  Skipped,
  Pending,
  Failed,
};
// ARCHIVED, SKIPPED, PENDING, FAILED.
const char* Name(Outcome outcome);
struct Report
{
  Outcome outcome = Outcome::Skipped;
  std::string why;
};

// The network and the clock, replaceable in tests; all four are needed. get: the body of a 200,
// else null. post: the HTTP status (0 for none) and the reply's body. wait: between retries. now:
// Unix seconds.
struct Transport
{
  std::function<std::optional<std::string>(const std::string& url)> get;
  std::function<int(const std::string& url, std::span<const u8> body, std::string* reply)> post;
  std::function<void(std::chrono::milliseconds)> wait;
  std::function<u64()> now;
};
// Common::HttpRequest: short timeouts, no cookies, no redirects.
Transport Http();

// What can be said without the network or the recording: a skip, or null to go on. Cheap enough for
// the CPU thread.
std::optional<Report> Check(const Match& match);
// The whole publish, on the calling thread: the ticket's date, the issuer (its replays, withdrawn keys
// and the ticket's signature), then omc_archive_publish, again while the other player's vote or the
// site's copy of the receipt is pending (identical calls are safe to retry). A vote the last round
// still finds no receipt for (404) is FAILED.
Report Publish(const Match& match, const Transport& transport);
// One line in the log.
void Log(const Report& report);
// Publish on a thread of its own, then Log. Never blocks the caller.
void PublishLater(Match match);
}  // namespace Omc::Archive
