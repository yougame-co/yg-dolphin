// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <picojson.h>

#include "Core/Omc/Peers.h"
#include "Core/Omc/Results.h"
#include "omc/mesh.h"

namespace Omc::YouGame
{
struct MeshPool
{
  std::string pool, mode, release;
  uint8_t k, min, max_local, local_players;
  std::vector<uint8_t> teams;
  TicketAuthority authority;
  // Private launches come from the broker. Keep the complete build, including
  // its commit, separate from the version string. The v4 HELLO carries neither (HelloRelease).
  picojson::object launch;
  bool MatchesLaunch(const picojson::object& request, const omc_identity& me) const;
  bool MatchesOffer(const picojson::value& fields) const;
  // Keep the exact JSON offered by /match. Its UUID must also be echoed on go.
  static std::string QueueMatchId(std::string_view offer);
  static bool MatchesGo(const picojson::value& go, std::string_view proposal,
                        std::string_view offer);
  static std::optional<MeshPool> Read(const picojson::value& declaration, std::string_view pool);
  // The app supplies hello.omcIssuer independently of the eventual match. The queue
  // assigns teams only when it groups four players.
  static std::optional<MeshPool> Queue(const picojson::value& issuer, std::string_view pool,
                                       std::string_view mode = "2v2");
  // Before TakePrivateRoom rewrites the request, verify the app's ticket and freeze
  // its private declaration. A renewal must name the same long room and launch.
  bool BindRoom(const picojson::value& ticket, const picojson::object& request,
                std::string_view slug, std::string_view version, std::string_view commit);
  bool menu_queue = false;
  bool menu_room = false;
  bool TwoLocal() const { return menu_room && mode == "2v2" && local_players == 2; }
  void Request(picojson::object& request) const;
  bool ValidHostedLaunch() const;
  // OMC1 HELLO field 10. A pool sends exactly the release it declares. A private launch sends
  // none: its offer already holds every Orca seat to one version and commit (SameRelease), and a
  // kit, which has no release, refuses any field 10.
  const char* HelloRelease() const;
};

constexpr size_t MAX_ROOM_OFFER = 8192;
constexpr size_t MAX_ROOM_TICKET = 4096;
constexpr size_t MAX_ENCODED_OFFER = 4 * ((MAX_ROOM_OFFER + 2) / 3);
// Rooms sets an offer's deadline to its own offer time + OFFER_LIFETIME (OMC1 room contract,
// step 15). This PC's clock can run behind the room's: by seconds (w5x4d: one seat's clock ran
// 1-2 s behind and saw every deadline past its bound), or minutes between time syncs. The bound
// only refuses a deadline the room didn't derive from its offer time, so it allows CLOCK_SKEW.
constexpr uint64_t OFFER_LIFETIME = 21600;
constexpr uint64_t CLOCK_SKEW = 900;

// Derived from the live room, independently of the offer and ticket.
struct DoublesRoster
{
  // Includes the first welcome, when only the host's two players may be present.
  static bool ValidLocalLobby(const picojson::value& state, std::string_view me);
  static std::optional<DoublesRoster> Read(const picojson::value& state, const MeshPool& pool,
                                           std::string_view me, bool frozen = false);
  // `why`: the check a refused offer failed, for one log line. Never keys or offer bytes.
  bool Matches(const picojson::value& fields, const MeshPool& pool,
               const picojson::object& request, std::string_view compatibility, uint64_t now,
               std::string* why = nullptr) const;
  bool operator==(const DoublesRoster&) const = default;

  std::vector<std::string> ids;
  std::array<std::string, 2> partners{};
  std::vector<uint8_t> roster = std::vector<uint8_t>(22);
  uint8_t local = 0;
};

std::string Base64(std::span<const uint8_t> bytes);
picojson::value PairProof(const omc_key& session, const picojson::value& frame);
// Null, and `why` names the check, if this machine's own seat or inputs can't sign the vote.
// `mode`: the mode the identity is for (an OMC1 vote's "2v2"; a 1v1 queue accept's, "unranked").
picojson::value DoublesIdentity(const omc_identity& me, std::string_view claim,
                                std::string_view fingerprint, uint64_t now,
                                std::string* why = nullptr, std::string_view mode = "2v2",
                                int local_players = 1);

// The room's final word for this attempt. Pending includes a server that
// never sends one. The game still verifies its own signed receipt.
enum class TeamVerdict : uint8_t
{
  Pending,
  Voided,
  Red,
  Blue,
  Draw,
  Individual
};
struct QueueMatch;

// Only Verify can construct the immutable input to team setup. All pointers in Config
// remain valid for this object's lifetime. The session constructor copies them.
class Admission
{
public:
  static std::shared_ptr<const Admission>
  Verify(const MeshPool& expected, const picojson::value& grant, std::string_view accepted_offer,
         std::string_view room, bool friends, std::string_view fingerprint,
         std::shared_ptr<const omc_identity> me, uint64_t now,
         const picojson::object* request = nullptr, const DoublesRoster* doubles = nullptr,
         std::string* why = nullptr);
  const MeshPool& Rules() const { return m_pool; }
  const Peers& Lineup() const { return m_peers; }
  const auto& Ids() const { return m_ids; }
  const auto& RosterDigest() const { return m_digest; }
  const omc_config_v4& Config() const { return m_config; }
  const std::string& Room() const { return m_room; }
  int64_t Revision() const { return m_revision; }
  TeamVerdict Verdict() const;
  std::optional<std::array<uint8_t, 4>> IndividualPlaces() const;
  // READY supplies the agreement digest. The ticket authority and offer are already frozen.
  ReceiptTrust TrustForReceipt(const Digest& agreement) const;
  // The site signs account vouchers with the RESULTS key that issues T, pinned from hello.omc1.
  std::vector<VoucherKey> VoucherKeys() const;
  bool Udp() const { return m_udp; }
  bool OpenUdp(omc_callbacks_v4* callbacks) const;
  ~Admission();
  Admission(const Admission&) = delete;

private:
  Admission(const MeshPool& pool, Peers peers) : m_pool(pool), m_peers(peers) {}
  MeshPool m_pool;
  std::string m_room;
  friend class MeshRoom;
  friend class RoomDecisions;
  std::shared_ptr<QueueMatch> m_queue;
  int64_t m_revision = 0;
  Peers m_peers;
  std::shared_ptr<const omc_identity> m_me;
  std::vector<std::string> m_ids;
  std::array<uint8_t, 32> m_digest{};
  std::vector<uint8_t> m_ticket;
  omc_config_v4 m_config{};
  omc_pair_v4 m_pairs[OMC_MAX_PEERS - 1]{};
  omc_route_v4 m_routes[OMC_MAX_PEERS]{};
  bool m_udp = false;
  uint16_t m_port = 0;
};

// Rooms may replay the last eight decisions even after the next match starts.
// Keep only their verdict state, never an old admission or its transport.
class RoomDecisions
{
public:
  void Track(const Admission& admission);
  void Frame(const picojson::value& frame);

private:
  std::deque<std::shared_ptr<QueueMatch>> m_matches;
};

// Finder thread. Only the returned callbacks cross to the session thread.
// The session owns authentication, sequence windows, ACKs and silence timers.
class MeshRoom
{
public:
  using Time = std::chrono::steady_clock::time_point;
  using Send = std::function<int(std::string_view)>;
  MeshRoom(const Admission& admission, Time now, Send send);
  MeshRoom(std::vector<std::string> ids, uint8_t local, Time now, Send send, bool udp = false);
  MeshRoom(const MeshRoom&) = delete;
  ~MeshRoom();
  bool Packet(std::string_view text);
  void Frame(const picojson::value& frame, Time now);
  void Tick(Time now);
  bool Pending(uint8_t peer) const;
  void Answer(uint8_t peer, omc_link link);
  void Closed(uint8_t peer);
  bool HasAnnouncedPeer() const;
  const auto& Names() const { return m_names; }  // Display only, in admitted peer order.
  bool Ready() const;
  bool Direct(uint8_t peer) const;
  bool Start(omc_callbacks_v4* out);
  // `why`: logged once by the finder when the room voids. The first void's reason stands.
  void Lost(uint8_t peer, std::string_view why = "voided", bool admission = false);
  // A peer can refuse the signed ticket before opening a transport. Bind that refusal
  // to the frozen offer even while the local seat is still waiting for its own grant.
  static std::string FailureFrame(std::string_view commit, bool admission);
  static std::optional<uint8_t> FailedPeer(const picojson::value& frame,
                                           std::span<const std::string> ids,
                                           std::string_view me, std::string_view commit);
  bool Voided() const { return m_void; }
  const std::string& Why() const { return m_why; }
  // The void came from the room's own frames (a welcome for another seat, a malformed player
  // list), not from a peer or a link: a conflict, never a provisional failure of the attempt.
  bool RoomConflict() const { return m_room_conflict; }
  bool SendsDrained() const;

private:
  struct Link
  {
    bool joined = false, closed = false;
    int minor = -1;  // Legacy link messages have no version. Minor zero is a real version.
    Time deadline{};
    Time next_send{};
    struct Sent
    {
      Time at;
      size_t bytes;
    };
    std::deque<Sent> sent;
    size_t sent_bytes = 0;
    // Only the latest INPUT update. Preserve its consecutive chunks across a ring wrap.
    std::deque<std::string> inputs;
    uint32_t input_head = 0, input_end = 0;
    std::string pending_leave;
    bool leave_sent = false;
  };
  bool TrySend(Link& link, std::string_view frame);
  int Write(std::string_view frame);
  void Message(uint8_t peer, const char* kind, const char* value);
  void Control(const picojson::value& frame);
  std::string m_ticket_digest, m_commit_digest;
  std::array<std::string, OMC_MAX_PEERS> m_names{};
  std::vector<std::string> m_ids;
  uint8_t m_local;
  Time m_now;
  Send m_send;
  omc_room_mesh_v4* m_room = nullptr;
  Link m_links[OMC_MAX_PEERS]{};
  omc_link_choice_v4 m_choices[OMC_MAX_PEERS]{};
  bool m_started = false, m_void = false, m_udp = false, m_room_conflict = false;
  std::string m_why;
  std::shared_ptr<QueueMatch> m_queue;
  unsigned m_fps = 150, m_per_link = 0;
  size_t m_bps = 320 * 1024, m_bytes_per_link = 0;
};
}  // namespace Omc::YouGame
