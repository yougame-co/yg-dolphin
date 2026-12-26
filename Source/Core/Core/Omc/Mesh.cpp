// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/Mesh.h"
#include "Core/Omc/TeamRoom.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstring>
#include <mutex>
#include <utility>

#include <mbedtls/base64.h>

#include "Common/Logging/Log.h"
#include "Common/StringUtil.h"
#include "Core/Omc/KitCaps.h"
#include "Core/Orca/SafeJson.h"
#include "Core/Orca/UX/ControllerSource.h"
#include "omc/brawl_pplus0.h"
#include "omc/hash.h"

namespace Omc::YouGame
{
namespace
{
using Json = picojson::value;
using Bytes = std::span<const uint8_t>;
using namespace std::chrono_literals;

std::string Text(const Json& v)
{
  return v.is<std::string>() ? v.get<std::string>() : "";
}

int Number(const Json& v, int max = 255)
{
  if (!v.is<double>())
    return -1;
  const double n = v.get<double>();
  return n >= 0 && n <= max && static_cast<int>(n) == n ? static_cast<int>(n) : -1;
}

bool Decode(std::string_view text, std::span<uint8_t> out)
{
  if (text.size() != 2 * out.size())
    return false;
  for (auto& b : out)
  {
    const auto end = text.data() + 2;
    const auto [ptr, err] = std::from_chars(text.data(), end, b, 16);
    if (ptr != end || err != std::errc{})
      return false;
    text.remove_prefix(2);
  }
  return true;
}

bool Hex(std::string_view text, size_t bytes)
{
  return text.size() == 2 * bytes && text.find_first_not_of("0123456789abcdef") == text.npos;
}

bool Uuid(std::string_view s)
{
  return s.size() == 36 && s[8] == '-' && s[13] == '-' && s[18] == '-' && s[23] == '-' &&
         std::ranges::count(s, '-') == 4 && s.find_first_not_of("0123456789abcdef-") == s.npos;
}

// For a refusal's log line (`why`). Names a check, never a key, claim or offer bytes.
bool Refuse(std::string* why, std::string_view check)
{
  if (why)
    *why = check;
  return false;
}

std::string Signed(int64_t n)
{
  return (n >= 0 ? "+" : "") + std::to_string(n);
}

// A room's number may be anything: clamp before the cast.
std::string Seconds(double s)
{
  if (!std::isfinite(s))
    return "not a number";
  return Signed(static_cast<int64_t>(std::clamp(s, -1e15, 1e15)));
}

std::string PeerLost(size_t i, std::string_view what)
{
  return "mesh: peer " + std::to_string(i) + std::string(what);
}

bool Count(const Json& v, size_t n)
{
  return v.is<picojson::array>() && v.get<picojson::array>().size() == n;
}

bool Four(const Json& v)
{
  return Count(v, 4);
}

bool RoomCompatibility(std::string_view value, const std::string& pool)
{
  const auto prefix = pool + ":b";
  return value.starts_with(prefix) && value.size() == prefix.size() + 16 + 5 &&
         value.ends_with(":t:yg") && Hex(value.substr(prefix.size(), 16), 8);
}

// A mixed room can have a host with no Orca build. Only an app-bound room by code can
// omit the build as a group. If supplied, the usual complete build checks still apply.
bool UnversionedCodeRoom(const Json& fields, const MeshPool& pool)
{
  if (!pool.menu_room || (pool.mode != "ffa" && pool.mode != "2v2"))
    return false;
  const auto& d = fields.get("declaration");
  return d.is<picojson::object>() && d.get("codeRoom") == Json(true) &&
         !fields.contains("release") && !fields.contains("orca_branch") &&
         !fields.contains("orca_build") && !d.contains("branch") && !d.contains("version") &&
         !d.contains("commit");
}

// A launch's offer states its release as the whole orca_build. Otherwise it is the declaration's
// string, or none: absent or empty, for a pool that declares no release (the kits' pools).
bool SameRelease(const Json& v, const MeshPool& pool)
{
  const auto& release = v.get("release");
  if (!pool.launch.empty())
    return release == pool.launch.at("orca_build") || UnversionedCodeRoom(v, pool);
  if (release.is<picojson::null>())
    return pool.release.empty();
  return release.is<std::string>() && release.get<std::string>() == pool.release;
}

bool SameRules(const Json& v, const MeshPool& pool)
{
  if (!v.is<picojson::object>() || Text(v.get("pool")) != pool.pool ||
      Text(v.get("mode")) != pool.mode || !SameRelease(v, pool) ||
      Number(v.get("k")) != pool.k || Number(v.get("min")) != pool.min ||
      Number(v.get("maxLocal")) != pool.max_local || !v.get("teams").is<picojson::array>())
    return false;
  const auto& teams = v.get("teams").get<picojson::array>();
  if (pool.menu_queue && pool.teams.empty())
  {
    // The search has no team preference. The exact offer is bound by the ticket,
    // whose corresponding port rows are checked again before admitting the match.
    return Four(v.get("teams")) && std::ranges::count(teams, Json(0.)) == 2 &&
           std::ranges::count(teams, Json(1.)) == 2;
  }
  if (teams.size() != pool.teams.size())
    return false;
  for (size_t i = 0; i < pool.teams.size(); ++i)
    if (Number(v.get("teams").get(i)) != pool.teams[i])
      return false;
  return true;
}

bool Address(const Json& v, char (&out)[22])
{
  const auto s = Text(v);
  if (s.empty() || s.size() >= sizeof(out) || s.find_first_not_of("0123456789.:") != s.npos)
    return false;
  std::copy(s.begin(), s.end(), out);
  return true;
}

bool Route(const Json& v, omc_route_v4& out)
{
  if (!v.is<picojson::object>() || !v.get("direct").is<picojson::array>())
    return false;
  for (const auto& addr : v.get("direct").get<picojson::array>())
  {
    if (out.n_direct == std::size(out.direct) || !Address(addr, out.direct[out.n_direct++]))
      return false;
  }
  if (!v.contains("relay"))
    return out.n_direct != 0;
  if (!Address(v.get("relay"), out.relay))
    return false;
  out.relay_kind = v.contains("seatKey") ? OMC_RELAY_SEAT : OMC_RELAY_TURN;
  return out.relay_kind == OMC_RELAY_TURN || Decode(Text(v.get("seatKey")), out.seat_key);
}

// omc_ticket_read checks canonical TLV order, lengths and the mandatory legacy prefix.
// OMC1 adds exactly R, P, H(offer) and the final signature, with a distinct purpose.
bool Extensions(Bytes data, Bytes& roster, Bytes& policy, Bytes& digest)
{
  unsigned next = 7;
  while (data.size() >= 5)
  {
    const auto key = data[0];
    const uint32_t size = uint32_t(data[1]) << 24 | data[2] << 16 | data[3] << 8 | data[4];
    if (size > data.size() - 5 || key == 0)
      return false;
    const auto value = data.subspan(5, size);
    data = data.subspan(5 + size);
    if (key <= 6)
      continue;
    if (key == 15)
      return data.empty() && size == 64 && next == 10;
    if (key != next++ || key > 9)
      return false;
    (key == 7 ? roster : key == 8 ? policy : digest) = value;
  }
  return false;
}
}  // namespace

std::optional<MeshPool> MeshPool::Read(const Json& v, std::string_view name)
{
  if (!name.starts_with("omc-1:") || !v.is<picojson::object>() ||
      !v.get("caps").is<picojson::array>() || !v.get("teams").is<picojson::array>())
    return {};
  bool advertised = false;
  for (const auto& cap : v.get("caps").get<picojson::array>())
  {
    const auto s = Text(cap);
    if (s.starts_with("omc1:") && (std::exchange(advertised, true) || s != KitCaps::Wire))
      return {};
  }
  MeshPool p{};
  p.pool = name;
  p.mode = Text(v.get("mode"));
  if (v.contains("queue") || v.contains("lobby") || v.contains("orca_build"))
  {
    const auto& lobby = v.get("lobby");
    const auto& build = v.get("orca_build");
    if (Text(v.get("queue")) != "private" || Text(v.get("slug")).empty() ||
        Text(v.get("orca_branch")).empty() || Text(v.get("room")).empty() ||
        !lobby.is<picojson::object>() || Number(lobby.get("version")) != 1 ||
        Text(lobby.get("compatibility")) != name || !build.is<picojson::object>() ||
        Text(build.get("commit")).empty())
      return {};
    for (auto key : {"slug", "queue", "room", "mode", "players", "local_players", "lobby",
                     "orca_branch", "orca_build"})
      p.launch[key] = v.get(key);
    p.release = Text(build.get("version"));
    p.k = Number(v.get("players"));
    p.min = Number(lobby.get("minPlayers"));
    p.max_local = Number(lobby.get("maxLocalPlayers"));
    p.local_players = Number(v.get("local_players"));
  }
  else
  {
    p.release = Text(v.get("release"));
    p.k = Number(v.get("k"));
    p.min = Number(v.get("min"));
    p.max_local = Number(v.get("maxLocal"));
    p.local_players = Number(v.get("localPlayers"));
  }
  p.authority.issuer = Text(v.get("issuerName"));
  const auto visible = [](unsigned char c) { return c >= 0x21 && c <= 0x7e; };
  if (!p.launch.empty() && (p.mode == "2v2" || p.mode == "ffa") &&
      (!Hex(Text(v.get("keyId")), 8) || !Hex(Text(v.get("issuer")), 32)))
    return {};
  // The release may be none: HELLO then carries no field 10 (MeshMatch::Open).
  if (!advertised || p.mode.empty() || p.mode.size() > 63 ||
      p.release.size() > 64 || !std::ranges::all_of(p.release, visible) ||
      !std::ranges::all_of(p.mode, visible) || p.authority.issuer.empty() ||
      p.authority.issuer.size() >= sizeof(omc_ticket::matchmaker) ||
      !std::ranges::all_of(p.authority.issuer, visible) ||
      !Decode(Text(v.get("keyId")), p.authority.key_id) ||
      !Decode(Text(v.get("issuer")), p.authority.key))
    return {};
  if (p.k > 4 || p.min < 2 || p.min > p.k || !p.max_local || p.max_local > p.k ||
      !p.local_players || p.local_players > p.max_local)
    return {};
  for (const auto& team : v.get("teams").get<picojson::array>())
  {
    if (Number(team) < 0)
      return {};
    p.teams.push_back(Number(team));
  }
  if (p.teams.size() != p.k || (p.launch.empty() && !SameRules(v, p)))
    return {};
  return p;
}

std::optional<MeshPool> MeshPool::Queue(const Json& issuer, std::string_view name,
                                         std::string_view mode)
{
  if (mode == "ffa" ? name != "omc-1:pplus-ffa" : mode != "2v2" || name == "omc-1:pplus-ffa")
    return {};
  if (!issuer.is<picojson::object>() || !name.starts_with("omc-1:") || name.size() <= 6 ||
      name.size() > 32 || name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789._:-", 6) !=
                              name.npos)
    return {};
  MeshPool p{};
  p.pool = name;
  p.mode = mode;
  p.k = p.min = Info(OnlineMode::Teams).players;
  p.max_local = p.local_players = 1;
  p.menu_queue = true;
  auto& a = p.authority;
  a.issuer = Text(issuer.get("issuerName"));
  const auto id = Text(issuer.get("keyId"));
  const auto key = Text(issuer.get("issuer"));
  if (a.issuer.empty() || a.issuer.size() >= sizeof(omc_ticket::matchmaker) ||
      a.issuer.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789.-") != a.issuer.npos ||
      !Hex(id, 8) || !Hex(key, 32) || !Decode(id, a.key_id) || !Decode(key, a.key))
    return {};
  Digest hash;
  omc_sha256(a.key.data(), a.key.size(), hash.data());
  if (!std::ranges::equal(a.key_id, Bytes(hash).first(8)))
    return {};
  return p;
}

bool MeshPool::BindRoom(const Json& ticket, const picojson::object& request, std::string_view slug,
                        std::string_view version, std::string_view commit)
{
  if ((!menu_queue && !menu_room) || !ticket.is<picojson::object>() ||
      Text(ticket.get("mode")) != mode || (mode != "2v2" && mode != "ffa"))
    return false;

  const Json asked(request);
  const auto room = Text(ticket.get("room"));
  const auto code = Text(ticket.get("room_code"));
  const auto typed = Text(asked.get("room"));
  if (!VoidLines("admission", 0, room, 0) || asked.contains("direct") ||
      asked.contains("omc_engine_release") || asked.get("ranked") != Json(false) ||
      Text(asked.get("queue")) != "private" ||
      (ticket.contains("queue") && ticket.get("queue") != asked.get("queue")))
    return false;
  if (menu_room)
  {
    if (typed != room || asked.contains("create_room") ||
        (mode == "ffa" && (code.size() != 4 || code.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") != code.npos)))
      return false;
  }
  else
  {
    if (code.size() != 4 || code.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") != code.npos)
      return false;
    if (asked.contains("create_room"))
    {
      if (asked.contains("room") || asked.get("create_room") != Json(true) ||
          ticket.get("create_room") != Json(true))
        return false;
    }
    else if (typed != code || ticket.get("create_room") == Json(true))
      return false;
  }

  // Only the app can supply this declaration. Don't copy fields from the offer
  // or infer the launch from an unsigned room name or a successful queue ticket.
  if (local_players == 2 &&
      (mode != "2v2" || max_local != 2 || k != 4 || min != 4 ||
       Number(ticket.get("local_players")) != 2 || Number(asked.get("local_players")) != 2 ||
       !Hex(Text(asked.get("omc_player_2")), 32) || !Hex(Text(asked.get("omc_player")), 32) ||
       asked.get("omc_player_2") == asked.get("omc_player")))
    return false;
  const auto& declaration = ticket.get("omc1");
  auto bound = Read(declaration, pool);
  if (!bound || (local_players == 2 && bound->teams != std::vector<uint8_t>{0, 0, 1, 1}) ||
      !bound->ValidHostedLaunch() || bound->mode != mode || bound->k != k ||
      bound->min != min || bound->local_players != local_players || bound->max_local != max_local ||
      !authority.Matches(bound->authority.issuer, bound->authority.key_id) ||
      authority.key != bound->authority.key || Text(declaration.get("slug")) != slug ||
      Text(declaration.get("room")) != room || bound->release != version ||
      Text(declaration.get("orca_build").get("commit")) != commit ||
      (declaration.contains("portTeams") && declaration.get("portTeams") != declaration.get("teams")))
    return false;
  for (const auto& [key, value] : bound->launch)
  {
    if (ticket.contains(key) && ticket.get(key) != value)
      return false;
    if (key != "room" && (asked.contains(key) || key == "mode" || key == "players" ||
                          key == "lobby") && asked.get(key) != value)
      return false;
  }
  if (menu_room)
    return launch == bound->launch && teams == bound->teams;
  bound->menu_room = true;
  *this = std::move(*bound);
  return true;
}

void MeshPool::Request(picojson::object& request) const
{
  if (menu_room)
  {
    // The app accepts only menu ticket fields. Build identity stays in the declaration.
    for (const auto* key : {"queue", "room", "mode", "players", "local_players", "lobby"})
      request[key] = launch.at(key);
    request["ranked"] = Json(false);
    return;
  }
  if (!launch.empty())
  {
    for (const auto& [key, value] : launch)
      request[key] = value;
    return;
  }
  request["players"] = Json(double(k));
  request["mode"] = Json(mode);
  request["ranked"] = Json(false);
  request["lobby"] = Json(picojson::object{
      {"version", Json(1.)}, {"minPlayers", Json(double(min))},
      {"maxLocalPlayers", Json(double(max_local))}, {"compatibility", Json(pool)}});
  if (menu_queue)
  {
    // Exact app allowlist. The native library's nested omc1 and camel-case fields
    // are for standalone games. No room or build release on the initial search.
    for (const auto& [key, value] : TeamRoom::TicketFields())
      request[key] = value;
    if (local_players == 2)
      request["local_players"] = Json(2.);
    if (mode == "ffa")
      request["queue"] = Json("private");
    return;
  }
  request["localPlayers"] = Json(double(local_players));
  picojson::array map;
  for (auto team : teams)
    map.emplace_back(double(team));
  // The native library forwards lobby verbatim. The app can also extract
  // these fields directly from mpTicket.
  picojson::object omc1{
      {"pool", Json(pool)}, {"mode", Json(mode)}, {"k", Json(double(k))},
      {"min", Json(double(min))}, {"maxLocal", Json(double(max_local))}, {"teams", Json(map)},
      {"minor", Json(double(OMC_WIRE_MINOR_V4))}};
  // As declared: none when the pool declares none.
  if (!release.empty())
    omc1["release"] = Json(release);
  request["omc1"] = Json(std::move(omc1));
  auto& lobby = request["lobby"].get<picojson::object>();
  lobby["omc1"] = request["omc1"];
  lobby["localPlayers"] = request["localPlayers"];
}

bool MeshPool::MatchesLaunch(const picojson::object& request, const omc_identity& me) const
{
  if (launch.empty() || me.n_seats != local_players)
    return false;
  for (const auto& [key, value] : launch)
  {
    if (menu_room && !request.contains(key) &&
        (key == "slug" || key == "orca_branch" || key == "orca_build" || key == "local_players"))
      continue;
    if (!request.contains(key) || request.at(key) != value)
      return false;
  }
  Digest session{}, player{}, fingerprint{};
  const Json v(request);
  if (TwoLocal() && (!Decode(Text(v.get("omc_player_2")), player) ||
                     !std::ranges::equal(player, me.seats[1].player) ||
                     v.get("omc_player") == v.get("omc_player_2")))
    return false;
  return Decode(Text(v.get("omc_session")), session) && std::ranges::equal(session, me.session.id) &&
         Decode(Text(v.get("omc_player")), player) && std::ranges::equal(player, me.seats[0].player) &&
         Decode(Text(v.get("omc_fingerprint")), fingerprint);
}

std::string MeshPool::QueueMatchId(std::string_view offer)
{
  Json fields;
  if (offer.size() > 65536 || !Orca::Json::ParseWholeJson(offer, &fields).empty() ||
      !fields.is<picojson::object>())
    return {};
  const auto id = Text(fields.get("matchId"));
  return Uuid(id) ? id : std::string{};
}

bool MeshPool::MatchesGo(const Json& go, std::string_view proposal, std::string_view offer)
{
  if (!go.is<picojson::object>() || proposal.empty() || Text(go.get("proposal")) != proposal ||
      !go.get("omc1").is<picojson::object>() || Number(go.get("slot"), 3) < 0 ||
      go.get("slot") != go.get("omc1").get("machine"))
    return false;
  const auto id = QueueMatchId(offer);
  return !id.empty() && Text(go.get("matchId")) == id;
}

bool MeshPool::MatchesOffer(const Json& fields) const
{
  if (!SameRules(fields, *this))
    return false;
  if (launch.empty())
    return true;
  if (!UnversionedCodeRoom(fields, *this) && fields.get("orca_branch") != launch.at("orca_branch"))
    return false;
  for (auto key : {"slug", "room", "queue"})
    if (fields.get(key) != launch.at(key))
      return false;
  // An offer carrying both the projection and the desktop declaration must
  // agree in both representations. Local seats are checked per machine from R.
  for (auto key : {"players", "orca_build"})
    if (fields.contains(key) && fields.get(key) != launch.at(key))
      return false;
  if (!fields.contains("lobby"))
    return !TwoLocal();
  if (!TwoLocal())
    return fields.get("lobby") == launch.at("lobby");

  // The app pins the pool. Rooms echoes its narrower compatibility, also bound to
  // the welcome by DoublesRoster::Matches. Every other lobby field stays exact.
  const auto compatibility = Text(fields.get("compatibility"));
  if (!RoomCompatibility(compatibility, pool))
    return false;
  auto lobby = launch.at("lobby");
  lobby.get<picojson::object>()["compatibility"] = Json(compatibility);
  return fields.get("lobby") == lobby;
}

bool MeshPool::ValidHostedLaunch() const
{
  Digest hash;
  omc_sha256(authority.key.data(), authority.key.size(), hash.data());
  return !launch.empty() && Uuid(Text(launch.at("orca_branch"))) &&
         Hex(Text(launch.at("orca_build").get("commit")), 20) &&
         pool.size() > 6 && pool.size() <= 32 &&
         pool.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789._:-", 6) == pool.npos &&
         authority.issuer.find_first_of(":/") == authority.issuer.npos &&
         std::ranges::equal(authority.key_id, Bytes(hash).first(8)) &&
         (mode == "ffa" ? pool == "omc-1:pplus-ffa" && k == 4 && min == 4 && max_local == 1 &&
                              local_players == 1 && std::ranges::count(teams, OMC_TEAM_NONE) == 4 :
                          std::ranges::count(teams, 0) == 2 && std::ranges::count(teams, 1) == 2);
}

const char* MeshPool::HelloRelease() const
{
  return launch.empty() ? release.c_str() : "";
}

// One connection owns a team. Check the same projection for a half-full lobby and for
// the frozen start. A reconnect must bring back both participant ids, including the guest.
static std::optional<std::array<std::string, 4>>
LocalPairs(const Json& state, const Json& seats, std::string_view me, bool allow_away)
{
  const auto& players = state.get("players");
  if ((!Count(players, 1) && !Count(players, 2)) ||
      !Count(seats, 2 * players.get<picojson::array>().size()))
    return {};
  std::array<std::string, 4> ids, connections;
  for (const auto& seat : seats.get<picojson::array>())
  {
    if (!seat.is<picojson::object>())
      return {};
    const int port = Number(seat.get("port"), 3);
    const auto id = Text(seat.get("id"));
    if (port < 0 || Number(seat.get("slot")) != port || Number(seat.get("team")) != port / 2 ||
        Number(seat.get("localIndex")) != port % 2 || !ids[port].empty() || id.empty() ||
        id.size() > 128 || id.contains('\0') || std::ranges::find(ids, id) != ids.end())
      return {};
    if (port % 2 && (!id.starts_with("local:") || !Uuid(std::string_view(id).substr(6)) ||
                     !seat.contains("user") || !seat.get("user").is<picojson::null>()))
      return {};
    ids[port] = id;
    connections[port] = Text(seat.get("connectionId"));
  }
  if (ids[0].empty() || ids[0] != Text(state.get("host")) || me.empty() ||
      (ids[0] != me && ids[2] != me))
    return {};
  for (size_t i = 0; i < seats.get<picojson::array>().size(); i += 2)
  {
    if (ids[i].empty() || ids[i + 1].empty() || ids[i].starts_with("local:") ||
        ids[i] != connections[i] || ids[i] != connections[i + 1] ||
        !std::ranges::any_of(players.get<picojson::array>(), [&](const Json& player) {
          return player.is<picojson::object>() && Text(player.get("id")) == ids[i] &&
                 (allow_away || !player.contains("away"));
        }))
      return {};
  }
  return ids;
}

bool DoublesRoster::ValidLocalLobby(const Json& state, std::string_view me)
{
  if (!state.is<picojson::object>() || !state.get("ready").is<picojson::array>())
    return false;
  const auto ids = LocalPairs(state, state.get("participants"), me, true);
  if (!ids)
    return false;
  const auto& ready = state.get("ready").get<picojson::array>();
  if (ready.size() > 2 || (ready.size() == 2 &&
      (ready[0] != Json(ids->at(0)) || ready[1] != Json(ids->at(2)))))
    return false;
  return std::ranges::all_of(ready, [&](const Json& id) {
    return id == Json(ids->at(0)) || (!ids->at(2).empty() && id == Json(ids->at(2)));
  });
}

std::optional<DoublesRoster> DoublesRoster::Read(const Json& state, const MeshPool& pool,
                                                std::string_view me, bool frozen)
{
  if (!state.is<picojson::object>())
    return {};
  const auto& players = state.get("players");
  const auto& seats = state.get(frozen ? "matchParticipants" : "participants");
  const auto host = Text(state.get("host"));
  if (pool.TwoLocal())
  {
    if (!Four(seats) || Text(state.get("lifecycle")) != "game" ||
        pool.teams != std::vector<uint8_t>{0, 0, 1, 1})
      return {};
    const auto ids = LocalPairs(state, seats, me, false);
    if (!ids)
      return {};
    DoublesRoster out;
    out.ids = {ids->at(0), ids->at(2)};
    out.partners = {ids->at(1), ids->at(3)};
    out.local = me == host ? 0 : 1;
    out.roster = {2, 4, 3, 12, 0, 0, 0, 0, 1, 0, 1, 0, 2, 1, 0, 1, 3, 1, 1, 1};
    return out;
  }
  if (host.empty() || !Four(players) || !Four(seats) || pool.teams.size() != 4 ||
      Text(state.get("lifecycle")) != "game")
    return {};
  std::array<std::string, 4> ports;
  for (const auto& seat : seats.get<picojson::array>())
  {
    if (!seat.is<picojson::object>())
      return {};
    const int slot = Number(seat.get("slot"), 3);
    const auto id = Text(seat.get("id"));
    if (slot < 0 || !ports[slot].empty() || id.empty() || id.size() > 128 || id.contains('\0') ||
        std::ranges::find(ports, id) != ports.end() || Text(seat.get("connectionId")) != id ||
        Number(seat.get("localIndex")) != 0 || Number(seat.get("port")) != slot ||
        Number(seat.get("team")) != (pool.mode == "ffa" ? slot : pool.teams[slot]) ||
        !std::ranges::any_of(players.get<picojson::array>(), [&](const Json& player) {
          return player.is<picojson::object>() && Text(player.get("id")) == id &&
                 !player.contains("away");
        }))
      return {};
    ports[slot] = id;
  }
  if ((pool.menu_room && ports[0] != host) || std::ranges::find(ports, host) == ports.end() ||
      std::ranges::find(ports, me) == ports.end())
    return {};
  DoublesRoster out;
  out.roster[0] = out.roster[1] = 4;
  out.ids.push_back(host);
  for (uint8_t port = 0; port < 4; ++port)
  {
    const uint8_t peer = ports[port] == host ? 0 : static_cast<uint8_t>(out.ids.size());
    if (peer)
      out.ids.push_back(ports[port]);
    if (ports[port] == me)
      out.local = peer;
    out.roster[2 + peer] = 1 << port;
    const uint8_t row[]{port, peer, 0, pool.teams[port]};
    std::ranges::copy(row, out.roster.begin() + 6 + port * 4);
  }
  return out;
}

bool DoublesRoster::Matches(const Json& fields, const MeshPool& pool, const picojson::object& request,
                            std::string_view compatibility, uint64_t now, std::string* why) const
{
  const int count = pool.TwoLocal() ? 2 : 4;
  if (ids.size() != size_t(count) || roster.size() != 18 + ids.size() || local >= ids.size() ||
      pool.teams.size() != 4 || !request.contains("omc_session") ||
      !request.contains("omc_player") || !request.contains("omc_fingerprint") ||
      !fields.is<picojson::object>())
    return Refuse(why, "offer: not a four-seat projection");
  if (!pool.MatchesOffer(fields))
    return Refuse(why, "offer: rules or launch differ from the pinned declaration");
  const auto& d = fields.get("declaration");
  const auto& deadline = fields.get("deadline");
  const auto& peers = fields.get("peers");
  const auto& rows = fields.get("rows");
  const auto& build = pool.launch.at("orca_build");
  if (fields.get("code") != fields.get("room"))
    return Refuse(why, "offer: code is not the room");
  if (Text(fields.get("issuer")) != pool.authority.issuer)
    return Refuse(why, "offer: issuer is not the pinned issuer");
  if (!Uuid(Text(fields.get("game"))) || !Uuid(Text(fields.get("matchId"))))
    return Refuse(why, "offer: game or matchId is not a UUID");
  if (!deadline.is<double>())
    return Refuse(why, "offer: no deadline");
  // The room's offer time + OFFER_LIFETIME by the room's clock, which may run ahead of this
  // PC's. The commit's T carries the same deadline and Admission::Verify refuses it once past.
  const double at = deadline.get<double>();
  if (!(at >= double(now) && at <= double(now + OFFER_LIFETIME + CLOCK_SKEW)))
  {
    if (why)
      *why = "offer: deadline " + Seconds(at - double(now)) +
             " s from this PC's clock, outside 0 to " +
             std::to_string(OFFER_LIFETIME + CLOCK_SKEW) + " s";
    return false;
  }
  if (uint64_t(at) != at)
    return Refuse(why, "offer: deadline is not whole seconds");
  if (Text(fields.get("compatibility")) != compatibility)
    return Refuse(why, "offer: compatibility is not the room's");
  if (!RoomCompatibility(compatibility, pool.pool))
    return Refuse(why, "offer: compatibility is not this pool's");
  if (!Count(peers, count) || !Four(rows) || !Count(fields.get("ids"), count) || !d.is<picojson::object>())
    return Refuse(why, "offer: peers, rows, ids or declaration malformed");

  const auto profile = d.contains("omcProfile") ? Text(d.get("omcProfile")) : Text(d.get("profile"));
  if (profile != OMC_BPP0_PROFILE || !d.get("profile").is<std::string>() ||
      !d.get("home").is<std::string>())
    return Refuse(why, "offer: declaration profile or home");
  if (d.get("id") != fields.get("mode") || d.get("pool") != fields.get("pool") ||
      d.get("branch") != fields.get("orca_branch"))
    return Refuse(why, "offer: declaration mode, pool or branch");
  if (!UnversionedCodeRoom(fields, pool) &&
      (d.get("version") != build.get("version") || d.get("commit") != build.get("commit")))
    return Refuse(why, "offer: declaration is for another Orca build");
  if (d.get("portTeams") != fields.get("teams") || Number(d.get("major")) != 1 ||
      Number(d.get("players")) != 4 || Number(d.get("teams")) != (pool.mode == "ffa" ? 4 : 2) ||
      Number(d.get("minPeers")) != count || Number(d.get("maxPeers")) != count)
    return Refuse(why, "offer: declaration teams, players or peers");
  if (Text(d.get("policy")) != "void_all" || Number(d.get("queue")) != 0 ||
      Number(d.get("friends")) != 1 || Number(d.get("replay"), 1) < 0 ||
      (d.contains("shareReplay") && !d.get("shareReplay").is<bool>()) ||
      (Number(d.get("replay")) && d.get("shareReplay") != Json(true)))
    return Refuse(why, "offer: declaration policy, queue, friends or replay");

  Digest digest{}, offered{};
  omc_sha256(roster.data(), roster.size(), digest.data());
  const auto hash = Text(fields.get("rosterHash"));
  if (hash != Text(fields.get("rosterDigest")) || !Hex(hash, 32) || !Decode(hash, offered) ||
      digest != offered)
    return Refuse(why, "offer: roster hash is not the live roster's");
  for (size_t i = 0; i < 4; ++i)
  {
    const auto& row = rows.get(i);
    const auto offset = 2 + ids.size() + 4 * i;
    if (!row.is<picojson::object>() || Number(row.get("port")) != int(i) ||
        Number(row.get("peer")) != roster[offset + 1] ||
        Number(row.get("seat")) != roster[offset + 2] || Number(row.get("team")) != pool.teams[i])
      return Refuse(why, "offer: row is not the live roster's");
  }
  for (size_t i = 0; i < ids.size(); ++i)
  {
    const auto& peer = peers.get(i);
    const auto refuse = [&](std::string_view check) {
      if (why)
        *why = "offer: peer " + std::to_string(i) + " " + std::string(check);
      return false;
    };
    // This launch has no equivalence group (HELLO omits field 9).
    if (!peer.is<picojson::object>())
      return refuse("malformed");
    if (Text(fields.get("ids").get(i)) != ids[i] || Text(peer.get("player")) != ids[i])
      return refuse("is not the live seat");
    if (!Hex(Text(peer.get("session")), 32) || !Hex(Text(peer.get("playerKey")), 32))
      return refuse("session or player key malformed");
    if (peer.get("fingerprint") != request.at("omc_fingerprint"))
      return refuse("card fingerprint is not this PC's");
    if (pool.TwoLocal())
    {
      const auto& keys = peer.get("playerKeys");
      if (!Count(keys, 2) || keys.get(0) != peer.get("playerKey") ||
          !Hex(Text(keys.get(1)), 32) || keys.get(0) == keys.get(1) ||
          (i == local && (!request.contains("omc_player_2") || keys.get(1) != request.at("omc_player_2"))))
        return refuse("invalid local players");
      if (i && std::ranges::any_of(keys.get<picojson::array>(), [&](const Json& key) {
            const auto& first = peers.get(0).get("playerKeys");
            return key == first.get(0) || key == first.get(1);
          }))
        return refuse("repeated player");
    }
    for (size_t j = 0; j < i; ++j)
      if (peers.get(j).get("session") == peer.get("session"))
        return refuse("shares a session");
  }
  if (peers.get(local).get("session") != request.at("omc_session") ||
      peers.get(local).get("playerKey") != request.at("omc_player"))
    return Refuse(why, "offer: this seat's session or player key is not this PC's ticket's");
  return true;
}

std::string Base64(Bytes bytes)
{
  std::string result(4 * ((bytes.size() + 2) / 3) + 1, '\0');
  size_t len = 0;
  if (mbedtls_base64_encode(reinterpret_cast<uint8_t*>(result.data()), result.size(), &len,
                            bytes.data(), bytes.size()))
    return {};
  result.resize(len);
  return result;
}

Json PairProof(const omc_key& session, const Json& frame)
{
  if (!frame.is<picojson::object>() || Text(frame.get("t")) != "pair")
    return {};
  const auto id = Text(frame.get("id"));
  const auto partner = Text(frame.get("partner"));
  Digest other;
  if (!Hex(id, 16) || !Hex(partner, 32) || !Decode(partner, other) ||
      std::ranges::equal(other, session.id))
    return {};
  // omcPairBytes: compact UTF-8 JSON. The label is already in the array.
  const auto bytes = Json(picojson::array{Json("omc pair1"), Json(id), Json(partner)}).serialize();
  uint8_t signature[64];
  if (omc_sign(&session, "", bytes.data(), bytes.size(), signature))
    return {};
  const auto encoded = Base64(signature);
  if (encoded.empty())
    return {};
  return Json(picojson::object{{"id", Json(id)}, {"partner", Json(partner)}, {"sig", Json(encoded)}});
}

Json DoublesIdentity(const omc_identity& me, std::string_view claim, std::string_view fingerprint,
                     uint64_t now, std::string* why, std::string_view mode, int local_players)
{
  uint8_t raw[16], fp[32], sig[64];
  const auto refuse = [why](std::string_view check) {
    Refuse(why, check);
    return Json();
  };
  if (me.n_seats != local_players || (local_players != 1 && (local_players != 2 || mode != "2v2")))
    return refuse("vote: wrong number of local seats");
  if (!Hex(claim, 16) || !Decode(claim, raw))
    return refuse("vote: claim is not 16 bytes");
  if (!Hex(fingerprint, 32) || !Decode(fingerprint, fp))
    return refuse("vote: no card fingerprint");
  picojson::array seats;
  for (int i = 0; i < me.n_seats; ++i)
  {
    const auto& seat = me.seats[i];
    if (i && (seat.n_vouchers || std::ranges::equal(seat.player, me.seats[0].player)))
      return refuse("vote: invalid local partner");
    if (omc_seat_check(&seat, OMC_BPP0_PROFILE, me.session.id, i, 0))
      return refuse("vote: this seat's delegation doesn't verify");
    // Rooms checks the vote's notAfter again (now <= notAfter <= now + a day) by its own clock.
    if (omc_seat_check(&seat, OMC_BPP0_PROFILE, me.session.id, i, now))
    {
      if (why)
        *why = "vote: this seat's delegation ends " +
               Signed(static_cast<int64_t>(seat.not_after - now)) +
               " s from this PC's clock, outside 0 to " + std::to_string(OMC_DAY) + " s";
      return {};
    }
    seats.emplace_back(picojson::object{{"player", Json(Base64(seat.player))},
                                        {"notAfter", Json(double(seat.not_after))},
                                        {"delegation", Json(Base64(seat.delegation))}});
  }
  if (omc_sign(&me.session, "yougame accept1", raw, sizeof(raw), sig))
    return refuse("vote: could not sign");
  return Json(picojson::object{{"session", Json(Base64(me.session.id))}, {"sig", Json(Base64(sig))},
                               {"profile", Json(OMC_BPP0_PROFILE)}, {"fingerprint", Json(Base64(fp))},
                               {"mode", Json(std::string(mode))},
                               {"seats", Json(std::move(seats))}});
}

// The finder owns room traffic. Only the verdict crosses to the CPU, including
// when the finder has released its room and the game is still sending final ACKs.
struct QueueMatch
{
  std::string room, match_id, offer;
  int64_t revision = 0;
  std::vector<uint8_t> teams;
  bool ffa = false;
  std::array<uint8_t, 4> individual{};
  std::atomic<TeamVerdict> verdict{TeamVerdict::Pending};

  void Decide(const Json& frame, bool cancelled)
  {
    if (verdict.load() != TeamVerdict::Pending || match_id.empty() ||
        Text(frame.get("room")) != room || frame.get("rev") != Json(double(revision)) ||
        Text(frame.get("matchId")) != match_id)
      return;
    if (cancelled)
    {
      const auto reason = Text(frame.get("reason"));
      if (!reason.empty())
      {
        verdict.store(TeamVerdict::Voided);
        // A new server reason still settles the game. Log only short, single-line codes.
        const bool code = reason.size() <= 32 &&
                          reason.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-") ==
                              reason.npos;
        NOTICE_LOG_FMT(ROLLBACK, "omc1: room voided the match at rev {} ({})", revision,
                       code ? reason : "unknown");
      }
      return;
    }
    if (Text(frame.get("status")) != "confirmed" || !frame.contains("ratings") ||
        !frame.get("ratings").is<picojson::null>() || !Four(frame.get("places")) || teams.size() != 4)
      return;
    std::array<bool, 4> seen{};
    std::array<int, 2> places{};
    for (const auto& row : frame.get("places").get<picojson::array>())
    {
      if (!row.is<picojson::object>())
        return;
      const int port = Number(row.get("port"), 3);
      const int place = Number(row.get("placement"), ffa ? 4 : 3);
      if (port < 0 || place < 1 || std::exchange(seen[port], true))
        return;
      if (ffa)
      {
        individual[port] = static_cast<uint8_t>(place);
        continue;
      }
      if (teams[port] > 1)
        return;
      auto& team = places[teams[port]];
      if (team && team != place)
        return;
      team = place;
    }
    if (ffa)
    {
      // A shared place is legitimate, including a four-way tie.
      if (std::ranges::find(individual, 1) != individual.end())
        verdict.store(TeamVerdict::Individual);
      return;
    }
    // Each team has two ports. A losing pair may share second or third.
    if (places[0] == 1 && places[1] == 1)
      verdict.store(TeamVerdict::Draw);
    else if (places[0] == 1 && places[1] > 1)
      verdict.store(TeamVerdict::Red);
    else if (places[1] == 1 && places[0] > 1)
      verdict.store(TeamVerdict::Blue);
  }
};

void RoomDecisions::Track(const Admission& admission)
{
  if (!admission.m_queue)
    return;
  m_matches.push_back(admission.m_queue);
  if (m_matches.size() > 8)
    m_matches.pop_front();
}

void RoomDecisions::Frame(const Json& frame)
{
  const auto type = Text(frame.get("t"));
  if (type != "matchVoid" && type != "match-result")
    return;
  for (const auto& match : m_matches)
    match->Decide(frame, type == "matchVoid");
}

TeamVerdict Admission::Verdict() const
{
  return m_queue ? m_queue->verdict.load() : TeamVerdict::Pending;
}

std::optional<std::array<uint8_t, 4>> Admission::IndividualPlaces() const
{
  if (Verdict() != TeamVerdict::Individual)
    return {};
  return m_queue->individual;
}

std::shared_ptr<const Admission>
Admission::Verify(const MeshPool& expected, const Json& grant, std::string_view offer,
                  std::string_view room, bool friends, std::string_view fingerprint,
                  std::shared_ptr<const omc_identity> me, uint64_t now, const picojson::object* request,
                  const DoublesRoster* doubles, std::string* why)
{
  // Each refusal names its check for the finder's log line. Never a secret, key or ticket byte.
  const auto refuse = [why](std::string_view check) {
    Refuse(why, check);
    return std::shared_ptr<const Admission>{};
  };
  if (expected.mode == "ffa" && expected.menu_queue)
    return refuse("grant: free-for-all requires a private room");
  if (expected.menu_queue && (friends || !grant.is<picojson::object>() || grant.contains("port")))
    return refuse("grant: the app queue requires an unranked relay room");
  if (!expected.launch.empty() &&
      (!friends || !request || !me || !expected.MatchesLaunch(*request, *me) ||
       Text(request->at("omc_fingerprint")) != fingerprint))
    return refuse("grant: this seat's ticket doesn't match the launch");
  Json fields;
  if (!me || me->n_seats != expected.local_players || !grant.is<picojson::object>() ||
      !grant.get("pairs").is<picojson::array>() || !now || room.empty() || offer.empty())
    return refuse("grant: malformed, or no seat");
  if (offer.size() > (doubles ? MAX_ROOM_OFFER : 65536) ||
      !Orca::Json::ParseWholeJson(offer, &fields).empty() ||
      !expected.MatchesOffer(fields) || Text(fields.get("room")) != room ||
      !fields.get("ids").is<picojson::array>())
    return refuse("grant: the accepted offer is not this room's");
  const auto hex = Text(grant.get("ticket"));
  if (hex.size() < 138 || hex.size() > (doubles ? 2 * MAX_ROOM_TICKET : 32768) ||
      (doubles && (!Hex(hex, hex.size() / 2) || grant.contains("port"))))
    return refuse("grant: ticket size or encoding");
  std::vector<uint8_t> bytes(hex.size() / 2);
  omc_ticket t{};
  Bytes r, p, binding;
  std::array<uint8_t, 32> fp{}, commit{}, digest{};
  omc_sha256(offer.data(), offer.size(), commit.data());
  if (!Decode(hex, bytes) || omc_ticket_read(&t, bytes.data(), bytes.size()) ||
      !Extensions(bytes, r, p, binding))
    return refuse("grant: ticket malformed");
  if (!expected.authority.Matches(t.matchmaker, t.key_id))
    return refuse("grant: ticket issuer or keyId is not the pinned authority");
  if (omc_verify(expected.authority.key.data(), "omc1 ticket", bytes.data(), bytes.size() - 69,
                 bytes.data() + bytes.size() - 64))
    return refuse("grant: ticket signature");
  if (t.not_after < now)
    return refuse("grant: ticket deadline already past by this PC's clock");
  if (std::strcmp(t.profile, OMC_BPP0_PROFILE) || t.mode != expected.mode)
    return refuse("grant: ticket profile or mode");
  if (!Decode(fingerprint, fp) || !std::ranges::equal(fp, t.fingerprint))
    return refuse("grant: ticket fingerprint is not this PC's card");
  if (!std::ranges::equal(commit, binding))
    return refuse("grant: ticket doesn't bind the accepted offer");
  if (!Decode(Text(fields.get("rosterDigest")), digest))
    return refuse("grant: offer has no roster digest");
  omc_sha256(r.data(), r.size(), fp.data());
  const int local = Number(grant.get("machine"), OMC_MAX_PEERS - 1);
  if (local < 0)
    return refuse("grant: machine");
  if (doubles)
  {
    const auto& declaration = fields.get("declaration");
    if (!Count(fields.get("peers"), expected.TwoLocal() ? 2 : 4) || local != doubles->local ||
        !std::ranges::equal(r, doubles->roster))
      return refuse("grant: ticket roster or machine is not the live roster's");
    if (fields.get("deadline") != Json(double(t.not_after)))
      return refuse("grant: ticket deadline is not the offer's");
    if (!declaration.is<picojson::object>() || p.size() != 4 || p[0] || p[1] || p[2] != 1 ||
        p[3] != Number(declaration.get("replay"), 1))
      return refuse("grant: ticket policy is not the declaration's");
  }
  const auto peers = Peers::Parse(r, p, static_cast<uint8_t>(local));
  if (!peers || fp != digest || peers->IsFriends() != friends || peers->IsRanked() ||
      peers->Roster().n_ports != t.n_seats || t.n_seats < 3 || t.n_seats < expected.min ||
      t.n_seats > expected.k ||
      fields.get("ids").get<picojson::array>().size() != peers->PeerCount())
    return refuse("grant: ticket roster, policy or seat count");
  auto out = std::shared_ptr<Admission>(new Admission(expected, *peers));
  out->m_room = room;
  if (expected.menu_queue && out->m_pool.teams.empty())
  {
    for (const auto& team : fields.get("teams").get<picojson::array>())
      out->m_pool.teams.push_back(static_cast<uint8_t>(Number(team)));
  }
  if (expected.menu_queue)
  {
    // Each random room hosts one match. Its go and subsequent receipt-routing
    // echo use revision 1. Any revision carried in the signed JSON must agree.
    if (grant.get("revision") != Json(1.) ||
        (fields.contains("rev") && fields.get("rev") != grant.get("revision")) ||
        (fields.contains("revision") && fields.get("revision") != grant.get("revision")))
      return refuse("grant: queue room revision");
    if (!Uuid(Text(fields.get("matchId"))))
      return refuse("grant: queue offer has no valid matchId");
    out->m_revision = 1;
  }
  const auto revision = expected.launch.empty() ? "rev" : "revision";
  if (!expected.launch.empty() && (!fields.contains(revision) || Text(fields.get("claim")).empty()))
    return refuse("grant: offer has no revision or claim");
  if (fields.contains(revision))
  {
    // JSON numbers must represent the signed room revision exactly.
    const auto& rev = fields.get(revision);
    if (!rev.is<double>() || !(rev.get<double>() >= 0 && rev.get<double>() <= 9007199254740991.0))
      return refuse("grant: offer revision");
    out->m_revision = static_cast<int64_t>(rev.get<double>());
    if (static_cast<double>(out->m_revision) != rev.get<double>())
      return refuse("grant: offer revision");
  }
  // A private room can issue several offers. Only the admitted revision can settle this one.
  if (expected.menu_queue || expected.menu_room)
  {
    out->m_queue = std::make_shared<QueueMatch>();
    auto& match = *out->m_queue;
    match.room = room;
    match.revision = out->m_revision;
    match.ffa = expected.mode == "ffa";
    match.match_id = Text(fields.get("matchId"));
    match.teams = out->m_pool.teams;
    if (expected.menu_queue)
    {
      match.offer = Base64({reinterpret_cast<const uint8_t*>(offer.data()), offer.size()});
      if (match.offer.empty())
        return refuse("grant: queue offer encoding");
    }
  }
  for (const auto& v : fields.get("ids").get<picojson::array>())
  {
    auto id = Text(v);
    if (id.empty() || id.size() > 128 || id.find('\0') != id.npos ||
        std::ranges::find(out->m_ids, id) != out->m_ids.end())
      return refuse("grant: offer ids");
    out->m_ids.push_back(std::move(id));
  }
  if (doubles && doubles->ids != out->m_ids)
    return refuse("grant: offer ids are not the live roster's");
  int mine = 0;
  for (int i = 0; i < t.n_seats; ++i)
  {
    const auto& row = peers->Roster().ports[i];
    const auto& seat = t.seats[i];
    // BO's group driver assigns each controller to its peer index. An existing
    // private Orca room can still elect a playing host at a different port.
    const bool wrong_port = expected.TwoLocal() ? row.port != 2 * row.peer_id + row.local_seat :
                                                  row.port != row.peer_id;
    if (((expected.menu_queue || expected.menu_room) && wrong_port) ||
        row.local_seat >= expected.max_local || row.port >= out->m_pool.teams.size() ||
        row.team_id != out->m_pool.teams[row.port] || row.peer_id != seat.machine ||
        row.local_seat != seat.seat || row.team_id != seat.team)
      return refuse("grant: ticket seats are not the roster's");
    if (doubles)
    {
      Digest key;
      const auto& player = fields.get("peers").get(row.peer_id);
      if (!player.is<picojson::object>() ||
          (expected.TwoLocal() && (!Count(player.get("playerKeys"), 2) ||
                                   player.get("playerKeys").get(0) != player.get("playerKey"))))
        return refuse("grant: missing seat keys");
      const auto& offered = expected.TwoLocal() ? player.get("playerKeys").get(row.local_seat) :
                                                 player.get("playerKey");
      if (!Decode(Text(offered), key) ||
          !std::ranges::equal(key, seat.player))
        return refuse("grant: ticket player key is not the offer's");
    }
    if (row.peer_id == local)
    {
      if (mine >= me->n_seats || !std::ranges::equal(seat.player, me->seats[mine].player))
        return refuse("grant: ticket names another player for this seat");
      if (omc_seat_check(&me->seats[mine], t.profile, me->session.id, mine, now))
        return refuse("grant: this seat's delegation doesn't verify by this PC's clock");
      ++mine;
    }
  }
  const auto& pairs = grant.get("pairs").get<picojson::array>();
  if (mine != me->n_seats || pairs.size() + 1 != peers->PeerCount())
    return refuse("grant: seat or pair count");
  out->m_udp = grant.contains("port");
  if (out->m_udp)
  {
    const int port = Number(grant.get("port"), 65535);
    if (port < 0)
      return refuse("grant: port");
    out->m_port = port;
  }
  for (size_t i = 0; i < pairs.size(); ++i)
  {
    const auto& v = pairs[i];
    auto& pair = out->m_pairs[i];
    if (!v.is<picojson::object>() || !v.get("secret").is<std::string>())
      return refuse("grant: pair malformed");
    const auto& secret = v.get("secret").get<std::string>();
    if (!Decode(secret, pair.pair_secret))
      return refuse("grant: pair malformed");
    pair.peer_id = Number(v.get("machine"));
    const auto remote = i < size_t(local) ? i : i + 1;
    if ((doubles && (pair.peer_id != remote ||
                     !Hex(secret, 32) || v.get<picojson::object>().size() != 2)) ||
        pair.peer_id >= peers->PeerCount() || pair.peer_id == local ||
        std::ranges::all_of(pair.pair_secret, [](auto b) { return !b; }) ||
        (out->m_udp && !Route(v, out->m_routes[pair.peer_id])))
      return refuse("grant: pair machine, secret or route");
    for (size_t j = 0; j < i; ++j)
      if (pair.peer_id == out->m_pairs[j].peer_id ||
          std::ranges::equal(pair.pair_secret, out->m_pairs[j].pair_secret))
        return refuse("grant: repeated pair");
  }
  out->m_me = std::move(me);
  out->m_digest = digest;
  out->m_ticket = std::move(bytes);
  auto& c = out->m_config;
  c.struct_size = sizeof(c);
  c.roster = peers->Roster();
  c.local_peer = local;
  c.me = out->m_me.get();
  c.pairs = out->m_pairs;
  c.n_pairs = pairs.size();
  c.ticket = out->m_ticket.data();
  c.ticket_len = out->m_ticket.size();
  c.profile = OMC_BPP0_PROFILE;
  c.mode = out->m_pool.mode.c_str();
  c.engine_release = out->m_pool.HelloRelease();
  c.unix_time = now;
  std::ranges::copy(expected.authority.key, c.issuer);
  std::ranges::copy(t.fingerprint, c.fingerprint);
  std::ranges::copy(commit, c.commit_digest);
  return out;
}

ReceiptTrust Admission::TrustForReceipt(const Digest& agreement) const
{
  ReceiptTrust trust{m_pool.authority, {}, agreement, VoucherKeys()};
  std::ranges::copy(m_config.commit_digest, trust.commit.begin());
  return trust;
}

std::vector<VoucherKey> Admission::VoucherKeys() const
{
  // "omc vouch1" names this issuer and keyId in fields 1 and 2, as T does.
  const auto& site = m_pool.authority;
  return {{site.issuer, site.key_id, site.key}};
}

Admission::~Admission()
{
  std::fill_n(reinterpret_cast<volatile uint8_t*>(m_pairs), sizeof(m_pairs), uint8_t{});
  std::fill_n(reinterpret_cast<volatile uint8_t*>(m_routes), sizeof(m_routes), uint8_t{});
}

bool Admission::OpenUdp(omc_callbacks_v4* callbacks) const
{
  return m_udp && omc_udp_mesh_v4(&m_config, m_port, m_routes, 1, callbacks) == 0;
}

MeshRoom::MeshRoom(const Admission& admission, Time now, Send send)
    : MeshRoom(admission.Ids(), admission.Lineup().LocalPeer(), now, std::move(send), admission.Udp())
{
  m_queue = admission.m_queue;
  // LINK binds the complete signed binary ticket. FAILED binds the exact offered JSON,
  // which a machine can still identify when it rejects its own ticket.
  Digest digest{};
  omc_sha256(admission.m_ticket.data(), admission.m_ticket.size(), digest.data());
  m_ticket_digest = Common::BytesToHexString(digest);
  m_commit_digest = Common::BytesToHexString(admission.Config().commit_digest);
}

MeshRoom::MeshRoom(std::vector<std::string> ids, uint8_t local, Time now, Send send, bool udp)
    : m_ids(std::move(ids)), m_local(local), m_now(now), m_send(std::move(send)), m_udp(udp)
{
  if (m_ids.size() > OMC_MAX_PEERS || local >= m_ids.size())
  {
    m_void = true;
    m_why = "mesh: peer list";
    return;
  }
  const char* names[OMC_MAX_PEERS]{};
  for (size_t i = 0; i < m_ids.size(); ++i)
  {
    names[i] = m_ids[i].c_str();
    m_links[i].deadline = now + 60s;
    m_choices[i].mine = m_choices[i].theirs = OMC_RR_SILENT;
  }
  omc_room_host host{};
  host.ctx = this;
  host.send_frame = [](void* ctx, const char* data, size_t size) {
    return static_cast<MeshRoom*>(ctx)->Write({data, size});
  };
  host.log = [](void*, const char*) {};
  m_room = omc_room_mesh_new_v4(&host, local, static_cast<uint8_t>(m_ids.size()), names);
  m_void = !m_room;
  if (m_void)
    m_why = "mesh: no room relay";
}

MeshRoom::~MeshRoom()
{
  omc_room_mesh_free_v4(m_room);
  for (auto& c : m_choices)
    if (c.direct.done)
      c.direct.done(c.direct.ctx);
}

int MeshRoom::Write(std::string_view text)
{
  // Rooms counts full JSON envelopes per socket. Only relayed edges share
  // that budget. L1-A re-sends unacknowledged rows and controls with fresh seq.
  if (text.starts_with(R"({"t":"omc",)"))
  {
    Json frame;
    if (!m_per_link || !Orca::Json::ParseWholeJson(text, &frame).empty() ||
        !frame.is<picojson::object>())
      return -1;
    const auto it = std::ranges::find(m_ids, Text(frame.get("to")));
    if (it == m_ids.end())
      return -1;
    auto& link = m_links[it - m_ids.begin()];
    // Only locally generated packets. The first 39 bytes include the type,
    // the 26-byte header and INPUT's head, ACK, first frame and row count.
    const auto& data = frame.get("d").get<std::string>();
    constexpr uint8_t T_INPUT = 32, T_LEAVE = 34;
    uint8_t header[39]{};
    size_t size = 0;
    const size_t chars = data.size() >= 52 ? 52 : 8;
    if (data.size() < chars ||
        mbedtls_base64_decode(header, sizeof(header), &size,
                              reinterpret_cast<const uint8_t*>(data.data()), chars) || size < 6)
      return -1;
    if (header[5] == T_INPUT && m_ids.size() > 2)
    {
      // send_inputs1 emits at most four contiguous packets per update. A newer
      // update replaces the previous one, including all its unacknowledged rows.
      // Keep chunks in order: input1 ignores a chunk after a gap.
      const auto read32 = [&](size_t at) {
        return uint32_t(header[at]) << 24 | uint32_t(header[at + 1]) << 16 |
               uint32_t(header[at + 2]) << 8 | header[at + 3];
      };
      const auto head = read32(26), first = read32(34);
      if (size < sizeof(header) || !header[38] || link.input_head != head ||
          link.input_end != first || link.inputs.size() >= 4)
        link.inputs.clear();
      link.input_head = head;
      link.input_end = first + header[38];
      link.inputs.emplace_back(text);
      return 0;
    }
    if (header[5] != T_LEAVE)
      return TrySend(link, text) ? 0 : -1;
    // The pump can deliver all three copies in one tick. Keep just one until accepted.
    if (!link.leave_sent && link.pending_leave.empty())
      link.pending_leave = text;
    return 0;
  }
  // libomc sends its initial relay capability with only d.to. The native
  // online library routes on outer to, while older Orcas still need d.to.
  if (text.starts_with(R"({"t":"msg",)"))
  {
    Json frame;
    if (Orca::Json::ParseWholeJson(text, &frame).empty() && frame.is<picojson::object>() &&
        frame.get("d").is<picojson::object>() && Text(frame.get("d").get("k")) == "relay" &&
        frame.get("d").get("to").is<std::string>())
    {
      frame.get<picojson::object>()["to"] = frame.get("d").get("to");
      return m_send(frame.serialize());
    }
  }
  return m_send(text);
}

bool MeshRoom::TrySend(Link& link, std::string_view frame)
{
  while (!link.sent.empty() && link.sent.front().at + 1s <= m_now)
  {
    link.sent_bytes -= link.sent.front().bytes;
    link.sent.pop_front();
  }
  if (link.sent.size() >= m_per_link || link.next_send > m_now ||
      (m_ids.size() > 2 && link.sent_bytes + frame.size() > m_bytes_per_link) ||
      m_send(frame) != 0)
    return false;
  const auto step = std::chrono::microseconds(1000000 / m_per_link);
  link.next_send = std::max(link.next_send, m_now - step) + step;
  link.sent.push_back({m_now, frame.size()});
  link.sent_bytes += frame.size();
  return true;
}

bool MeshRoom::SendsDrained() const
{
  return std::ranges::all_of(m_links, [](const Link& link) { return link.pending_leave.empty(); });
}

void MeshRoom::Message(uint8_t peer, const char* kind, const char* value)
{
  picojson::object msg{{"k", Json(kind)}, {"v", Json(value)}, {"to", Json(m_ids[peer])}};
  if (std::string_view(kind) == "link" && !m_ticket_digest.empty())
  {
    msg["major"] = Json(double(OMC_WIRE_MAJOR_V4));
    msg["minor"] = Json(double(OMC_WIRE_MINOR_V4));
    msg["ticket"] = Json(m_ticket_digest);
  }
  else if (std::string_view(kind) == "void_all" && !m_commit_digest.empty())
  {
    // The companion to failed must not undo the stale-offer check on a rematch.
    msg["commit_digest"] = Json(m_commit_digest);
  }
  const auto frame = Json(picojson::object{
      {"t", Json("msg")}, {"to", Json(m_ids[peer])}, {"d", Json(msg)}});
  if (m_send(frame.serialize()) != 0)
    Lost(peer);
}

bool MeshRoom::Packet(std::string_view text)
{
  // The common room envelope is already serialized. Leave base64 and
  // connection/header binding to L1-B, without a JSON round trip per packet.
  if (!text.starts_with(R"({"t":"omc",)") || text.find('\\') != text.npos)
    return false;
  if (!m_void && !m_udp)
    omc_room_mesh_frame_v4(m_room, text.data(), text.size());
  return true;
}

std::string MeshRoom::FailureFrame(std::string_view commit, bool admission)
{
  const picojson::object msg{{"k", Json("failed")},
                             {"v", Json(admission ? "update_required" : "void_all")},
                             {"commit_digest", Json(std::string(commit))}};
  return Json(picojson::object{{"t", Json("msg")}, {"d", Json(msg)}}).serialize();
}

std::optional<uint8_t> MeshRoom::FailedPeer(const Json& frame, std::span<const std::string> ids,
                                            std::string_view me, std::string_view commit)
{
  if (!frame.is<picojson::object>() || !frame.get("d").is<picojson::object>())
    return std::nullopt;
  const auto& msg = frame.get("d");
  const auto from = Text(frame.get("from"));
  const auto peer = std::ranges::find(ids, from);
  if (peer == ids.end() || me.empty() || from == me ||
      (frame.contains("to") && Text(frame.get("to")) != me) ||
      (msg.contains("to") && Text(msg.get("to")) != me) || commit.empty() ||
      Text(msg.get("commit_digest")) != commit)
  {
    WARN_LOG_FMT(ROLLBACK, "omc: ignored mesh failure outside this offer or roster");
    return std::nullopt;
  }
  return static_cast<uint8_t>(peer - ids.begin());
}

void MeshRoom::Control(const Json& frame)
{
  const auto& msg = frame.get("d");
  if (!msg.is<picojson::object>())
    return;
  const auto kind = Text(msg.get("k"));
  const auto& me = m_ids[m_local];
  if (kind == "failed" || (kind == "void_all" && msg.contains("commit_digest")))
  {
    if (const auto peer = FailedPeer(frame, m_ids, me, m_commit_digest))
    {
      const bool admission = Text(msg.get("v")) == "update_required";
      Lost(*peer, PeerLost(*peer, " voided the attempt"), admission);
    }
    return;
  }
  const auto it = std::ranges::find(m_ids, Text(frame.get("from")));
  if (it == m_ids.end() || *it == me || (frame.contains("to") && Text(frame.get("to")) != me) ||
      (msg.contains("to") && Text(msg.get("to")) != me))
    return;
  const auto i = static_cast<uint8_t>(it - m_ids.begin());
  if (kind == "relay" && !m_udp)
  {
    // The service can consume the outer address when delivering the message.
    // Give libomc the inner address it expects, only for an admitted sender.
    if (!msg.contains("to") && m_ticket_digest.empty())
      return;
    auto relay = frame;
    relay.get("d").get<picojson::object>()["to"] = Json(me);
    const auto raw = relay.serialize();
    omc_room_mesh_frame_v4(m_room, raw.data(), raw.size());
    return;
  }
  // Rooms also broadcasts legacy void_all. The remote sender and any supplied
  // targets were checked above. Digest-bearing copies took the stricter path.
  if (kind == "void_all")
    return Lost(i, PeerLost(i, " voided the attempt"));
  if (kind != "link" || m_started)
    return;

  const bool bound = msg.contains("major") || msg.contains("minor") || msg.contains("ticket");
  if (!bound && !msg.contains("to"))
    return;  // An older Orca always supplies d.to.
  const int minor = bound ? Number(msg.get("minor")) : -1;
  if (bound && (Number(msg.get("major")) != OMC_WIRE_MAJOR_V4 || minor < 0 ||
                m_ticket_digest.empty() || Text(msg.get("ticket")) != m_ticket_digest))
    return Lost(i, PeerLost(i, " sent an incompatible link version or ticket digest"), true);
  const auto answer = Text(msg.get("v"));
  auto& theirs = m_choices[i].theirs;
  if ((answer != "yes" && answer != "no") ||
      (theirs != OMC_RR_SILENT &&
       (theirs != (answer == "yes" ? OMC_RR_YES : OMC_RR_NO) || m_links[i].minor != minor)))
    return Lost(i, PeerLost(i, " changed its link answer or minor"), true);
  m_links[i].minor = minor;
  theirs = answer == "yes";
  if (m_links[i].closed && Direct(i))
    Lost(i, PeerLost(i, "'s direct link closed"));
}

void MeshRoom::Frame(const Json& frame, Time now)
{
  if (m_void || !frame.is<picojson::object>())
    return;
  m_now = now;
  const auto t = Text(frame.get("t"));
  // After every welcome the app learns where to send this match's receipt.
  // We already accepted on /match. Never vote, reopen links or take a new offer.
  if (m_queue && !m_queue->offer.empty() && t == "omc1-offer")
  {
    if (frame.get("revision") != Json(double(m_queue->revision)) ||
        Text(frame.get("offer")) != m_queue->offer)
    {
      m_room_conflict = true;
      Lost(OMC_NO_PEER, "mesh: room offer differs from the accepted proposal");
    }
    return;
  }
  if (m_queue && (t == "matchVoid" || t == "match-result"))
    return m_queue->Decide(frame, t == "matchVoid");
  if (t == "msg")
    return Control(frame);
  auto raw = frame.serialize();
  // picojson escapes slash. The room adapter consumes raw base64 directly
  // between the quotes, including '/' in the alphabet.
  if (t == "omc")
  {
    for (size_t pos = 0; (pos = raw.find("\\/", pos)) != raw.npos; ++pos)
      raw.erase(pos, 1);
  }
  if (!m_udp && omc_room_mesh_frame_v4(m_room, raw.data(), raw.size()) == OMC_RR_PEER_LEFT)
    return Lost(OMC_NO_PEER, "mesh: a peer left the room relay");
  if (t == "welcome")
  {
    if (Text(frame.get("me")) != m_ids[m_local])
    {
      m_room_conflict = true;
      return Lost(OMC_NO_PEER, "mesh: the room's welcome names another seat");
    }
    const auto& room = frame.get("room");
    if (!room.is<picojson::object>() || !room.get("omc").is<picojson::object>())
      m_fps = 0;
    else
    {
      const auto& omc = room.get("omc");
      if (m_ids.size() > 2)
      {
        // Leave 10% headroom on each announced rate. Old rooms advertised
        // only the relay capability and used 150 frames and 320 KiB per second.
        const int fps = Number(omc.get("fps"), 65535);
        const int bps = Number(omc.get("bps"), 16 * 1024 * 1024);
        m_fps = fps > 0 ? fps * 9 / 10 : 150;
        m_bps = bps > 0 ? bps * 9 / 10 : 320 * 1024;
      }
      else if (omc.contains("fps"))
        m_fps = std::clamp(Number(omc.get("fps"), 65535), 0, 150);
    }
  }
  if (!frame.contains("players"))
    return;
  if (!frame.get("players").is<picojson::array>())
  {
    m_room_conflict = true;
    return Lost(OMC_NO_PEER, "mesh: the room's player list is malformed");
  }
  const auto& players = frame.get("players").get<picojson::array>();
  for (uint8_t i = 0; i < m_ids.size(); ++i)
  {
    const auto player = std::ranges::find_if(players, [&](const Json& row) {
      return row.is<picojson::object>() && Text(row.get("id")) == m_ids[i];
    });
    const bool here = player != players.end();
    if (here && !m_started)
    {
      auto name = Text(player->get("name"));
      std::erase_if(name, [](unsigned char ch) { return ch < 32 || ch == 127; });
      // Some room snapshots substitute the connection id for a missing display name.
      if (name.size() <= 128 && name.find_first_not_of(' ') != name.npos &&
          std::ranges::find(m_ids, name) == m_ids.end())
        m_names[i] = std::move(name);
    }
    if (i == m_local)
      continue;
    auto& link = m_links[i];
    if (!here && link.joined)
      return Lost(i, PeerLost(i, " left the room"));
    if (here && !link.joined && now >= link.deadline)
      return Lost(i, PeerLost(i, " joined after its deadline"));
    if (here && !link.joined)
    {
      link.joined = true;
      link.deadline = now + 20s;
      // The welcome's capability may have preceded this connection.
      if (!m_udp && t != "welcome" && m_fps)
        Message(i, "relay", "1");
    }
  }
}

bool MeshRoom::Pending(uint8_t peer) const
{
  return !m_void && peer < m_ids.size() && m_links[peer].joined &&
         m_choices[peer].mine == OMC_RR_SILENT;
}

void MeshRoom::Answer(uint8_t peer, omc_link link)
{
  if (!Pending(peer))
  {
    if (link.done)
      link.done(link.ctx);
    return;
  }
  auto& c = m_choices[peer];
  c.direct = link;
  c.mine = link.send && link.read;
  Message(peer, "link", c.mine ? "yes" : "no");
}

void MeshRoom::Closed(uint8_t peer)
{
  if (peer >= m_ids.size() || m_void)
    return;
  // A remote NO may close its unused direct candidate before the room
  // delivers that NO. Remember the close until both answers are known.
  m_links[peer].closed = true;
  if (Pending(peer))
    Answer(peer, {});
  else if (Direct(peer))
    Lost(peer, PeerLost(peer, "'s direct link closed"));
}

bool MeshRoom::Direct(uint8_t peer) const
{
  return peer < m_ids.size() && m_choices[peer].mine == OMC_RR_YES &&
         m_choices[peer].theirs == OMC_RR_YES;
}

bool MeshRoom::HasAnnouncedPeer() const
{
  for (uint8_t i = 0; i < m_ids.size(); ++i)
    if (i != m_local && m_links[i].joined && (m_udp || m_choices[i].theirs != OMC_RR_SILENT))
      return true;
  return false;
}

bool MeshRoom::Ready() const
{
  if (m_void || m_started)
    return false;
  for (uint8_t i = 0; i < m_ids.size(); ++i)
  {
    if (i == m_local)
      continue;
    if (m_udp && m_links[i].joined)
      continue;
    if (!m_links[i].joined || m_choices[i].mine == OMC_RR_SILENT ||
        m_choices[i].theirs == OMC_RR_SILENT ||
        (!Direct(i) && !omc_room_mesh_can_relay_v4(m_room, i)))
      return false;
  }
  return true;
}

bool MeshRoom::Start(omc_callbacks_v4* out)
{
  if (m_udp || !Ready() || !out)
    return false;
  unsigned relays = 0;
  for (uint8_t i = 0; i < m_ids.size(); ++i)
    if (i != m_local && !Direct(i))
      ++relays;
  m_per_link = relays ? m_fps / relays : 0;
  m_bytes_per_link = relays ? m_bps / relays : 0;
  out->struct_size = sizeof(*out);
  if ((relays && !m_per_link) || omc_room_mesh_start_v4(m_room, m_choices, out))
  {
    Lost(OMC_NO_PEER, "mesh: the transport could not start");
    return false;
  }
  for (uint8_t i = 0; i < m_ids.size(); ++i)
  {
    auto& link = m_choices[i].direct;
    if (!Direct(i) && link.done)
      link.done(link.ctx);
    link = {};  // selected links now belong exclusively to out->done
  }
  m_started = true;
  return true;
}

void MeshRoom::Tick(Time now)
{
  if (m_void)
    return;
  m_now = now;
  if (m_started)
  {
    omc_room_mesh_pump_v4(m_room);
    for (auto& link : m_links)
    {
      if (!link.pending_leave.empty())
      {
        link.inputs.clear();
        if (TrySend(link, link.pending_leave))
        {
          link.leave_sent = true;
          link.pending_leave.clear();
        }
      }
      while (!link.inputs.empty() && TrySend(link, link.inputs.front()))
        link.inputs.pop_front();
    }
    return;
  }
  for (uint8_t i = 0; i < m_ids.size(); ++i)
  {
    if (m_udp && m_links[i].joined)
      continue;
    if (i != m_local && now >= m_links[i].deadline &&
        (!m_links[i].joined || Pending(i) || m_choices[i].theirs == OMC_RR_SILENT ||
         (!Direct(i) && !omc_room_mesh_can_relay_v4(m_room, i))))
      return Lost(i, PeerLost(i, m_links[i].joined ? " didn't link in time" :
                                                     " didn't join in time"));
  }
}

void MeshRoom::Lost(uint8_t, std::string_view why, bool admission)
{
  if (std::exchange(m_void, true))
    return;
  m_why = why;
  if (!m_commit_digest.empty())
    m_send(FailureFrame(m_commit_digest, admission || m_room_conflict));
  for (uint8_t i = 0; i < m_ids.size(); ++i)
    if (i != m_local)
      Message(i, "void_all", "1");
}
}  // namespace Omc::YouGame

namespace Omc::TeamRoom
{
picojson::object TicketFields()
{
  return {{"queue", picojson::value("casual")}, {"local_players", picojson::value(1.)}};
}

namespace
{
using Json = picojson::value;
using YouGame::Number;
using YouGame::Text;

struct Room
{
  Page page;
  std::array<std::string, 4> ids;
  s64 revision = -1;
  bool active = false;
  bool consent = false;
  bool changing = false;
  bool finding_pair = false;
  bool team_changes = false;
  bool two_local = false;
  std::string vote;
  std::optional<Action> action;

  bool Idle() const { return page.state == State::Waiting || page.state == State::Ready; }
  bool Together() const
  {
    const auto& seats = page.seats;
    return team_changes && page.state == State::Waiting && seats[0].occupied && seats[1].occupied &&
           !seats[0].away && !seats[1].away && seats[0].team == 0 && seats[1].team == 0 &&
           !seats[2].occupied && !seats[3].occupied;
  }
  void ClearVote()
  {
    vote.clear();
    consent = false;
  }
};

std::mutex s_mutex;
Room s_room;

bool ChangeTeam(std::optional<u8> target, u8 team)
{
  std::lock_guard lock(s_mutex);
  auto& r = s_room;
  if (!r.Idle() || !r.page.can_change_team || r.changing || team > 1)
    return false;
  const auto& seats = r.page.seats;
  const auto mine = std::ranges::find(seats, true, &Seat::you);
  if (mine == seats.end() || (target && !seats[0].you))
    return false;
  const auto port = target.value_or(mine->port);
  if (!port || port >= seats.size() || !seats[port].occupied || seats[port].away ||
      seats[port].team == team)
    return false;
  picojson::object cmd{{"t", Json("team")}, {"revision", Json(double(r.revision))},
                       {"team", Json(double(team))}};
  if (target)
    cmd["id"] = Json(r.ids[port]);
  r.action = Action{false, Json(cmd).serialize()};
  r.changing = true;
  r.page.can_find_pair = r.page.can_change_team = false;
  return true;
}
}  // namespace

Page View()
{
  std::lock_guard lock(s_mutex);
  return s_room.page;
}

bool SetTeam(u8 team)
{
  return ChangeTeam(std::nullopt, team);
}

bool SetTeamForPort(u8 port, u8 team)
{
  return ChangeTeam(port, team);
}

bool FindPair()
{
  std::lock_guard lock(s_mutex);
  auto& r = s_room;
  if (!r.page.can_find_pair || !r.Together() || !r.page.seats[0].you || r.changing)
    return false;
  r.action = Action{false, R"({"t":"find-pair"})"};
  r.changing = r.finding_pair = true;
  r.page.can_find_pair = r.page.can_change_team = false;
  r.page.text = "Finding opponents...";
  return true;
}

bool AcceptPair()
{
  std::lock_guard lock(s_mutex);
  const auto& r = s_room;
  return r.Together() && (r.page.seats[0].you ? r.finding_pair : r.page.seats[1].you);
}

bool Ready()
{
  std::lock_guard lock(s_mutex);
  auto& r = s_room;
  if (r.page.state != State::Ready || r.changing)
    return false;
  if (r.two_local && !Orca::UX::PinLocalTeam())
  {
    r.page.text = "Connect two controllers and press a button on each.";
    return false;
  }
  r.consent = true;
  r.page.can_change_team = false;
  r.page.state = State::Starting;
  r.page.text.clear();
  return true;
}

void Leave()
{
  std::lock_guard lock(s_mutex);
  if (!s_room.active || s_room.page.state == State::Left)
    return;
  s_room = {};
  Orca::UX::BeginLocalTeam(false);
  s_room.active = true;  // Suppress late votes until the finder starts another search.
  s_room.action = Action{true, {}};
}

void Begin(const OnlineSearch& search)
{
  std::lock_guard lock(s_mutex);
  s_room = {};
  s_room.active = Private(search.mode);
  s_room.two_local = search.mode == OnlineMode::LocalTeams;
  Orca::UX::BeginLocalTeam(s_room.two_local);
  if (s_room.active)
  {
    s_room.page.state = State::Waiting;
    s_room.page.code = search.code;
  }
}

void Observe(std::string_view room, std::string_view me, const Json& snapshot, bool team_changes,
             bool ffa)
{
  std::lock_guard lock(s_mutex);
  auto& r = s_room;
  if (!r.active || r.page.state == State::Left || r.page.state == State::Failed ||
      !snapshot.is<picojson::object>() || me.empty() || room.empty() ||
      (!r.page.code.empty() && r.page.code != room))
    return;
  const auto& rev = snapshot.get("revision");
  if (!rev.is<double>() || !(rev.get<double>() >= 0 && rev.get<double>() <= 9007199254740991.0))
    return;
  const auto revision = static_cast<s64>(rev.get<double>());
  if (double(revision) != rev.get<double>() || revision < r.revision ||
      (revision == r.revision && r.page.state == State::Playing))
    return;

  // Consent belongs to exactly one roster, including when a newer lobby
  // interrupts a ready press before the finder gets to send its vote.
  if (revision > r.revision)
  {
    r.ClearVote();
    r.action.reset();
    r.changing = r.finding_pair = false;
    r.ids = {};
    r.revision = revision;
    r.page = {};
    r.page.code = room;
    r.page.state = State::Waiting;
  }
  if (r.two_local && !YouGame::DoublesRoster::ValidLocalLobby(snapshot, me))
  {
    r.ClearVote();
    r.action.reset();
    r.page = {};
    r.page.state = State::Failed;
    r.page.text = "This room needs two players on each computer.";
    return;
  }
  const auto& rows = snapshot.get("participants");
  const auto& players = snapshot.get("players");
  const auto& ready = snapshot.get("ready");
  if (!rows.is<picojson::array>() || !players.is<picojson::array>() || !ready.is<picojson::array>() ||
      rows.get<picojson::array>().size() > 4 || players.get<picojson::array>().size() > 4)
    return;
  Page page;
  page.code = room;
  std::array<std::string, 4> ids;
  for (u8 i = 0; i < 4; ++i)
    page.seats[i].port = i;
  for (const auto& row : rows.get<picojson::array>())
  {
    if (!row.is<picojson::object>())
      return;
    const auto port = Number(row.get("port"), 3);
    const auto team = Number(row.get("team"), ffa ? 3 : 1);
    const auto id = Text(row.get("id"));
    const auto owner = Text(row.get("connectionId"));
    if (port < 0 || team < 0 || (ffa && team != port) || Number(row.get("slot")) != port || !ids[port].empty() ||
        (!r.two_local && (Number(row.get("localIndex")) != 0 || owner != id)) ||
        id.empty() || id.size() > 128 || id.contains('\0') || std::ranges::find(ids, id) != ids.end())
      return;
    const auto& list = players.get<picojson::array>();
    const auto player = std::ranges::find_if(list, [&](const Json& p) {
      return p.is<picojson::object>() && Text(p.get("id")) == owner;
    });
    if (player == list.end())
      return;
    ids[port] = id;
    auto& seat = page.seats[port];
    seat.name = r.two_local ? Text(row.get("name")) : Text(player->get("name"));
    if (r.two_local && (seat.name == id || seat.name == owner))
      seat.name.clear();
    std::erase_if(seat.name, [](unsigned char ch) { return ch < 32 || ch == 127; });
    if (seat.name.empty() || seat.name.size() > 128)
      seat.name = "Player " + std::to_string(port + 1);
    seat.team = ffa ? 0xff : static_cast<u8>(team);
    seat.occupied = true;
    seat.away = player->contains("away");
    seat.you = owner == me;
    seat.ready = std::ranges::find(ready.get<picojson::array>(), Json(owner)) !=
                 ready.get<picojson::array>().end();
  }
  if (ids[0].empty() || ids[0] != Text(snapshot.get("host")) ||
      std::ranges::find(ids, me) == ids.end())
    return;
  const bool playing = snapshot.get("playing") == Json(true);
  const bool full = snapshot.get("full") == Json(true) && snapshot.get("playing") == Json(false) &&
                    std::ranges::all_of(page.seats, [](const Seat& s) {
                      return s.occupied && !s.away;
                    }) &&
                    (ffa || std::ranges::count(page.seats, 0, &Seat::team) == 2);
  if (r.ids != ids || playing)
  {
    r.changing = r.finding_pair = false;
    r.action.reset();
  }
  if (r.ids != ids || !full)
    r.ClearVote();
  r.ids = std::move(ids);
  r.team_changes = team_changes && !ffa && !r.two_local;
  page.state = playing ? State::Playing : !full ? State::Waiting :
               r.consent ? State::Starting : State::Ready;
  page.can_change_team = r.team_changes && !r.changing && !r.consent && !playing;
  r.page = std::move(page);
  r.page.can_find_pair = r.Together() && !r.changing && r.page.seats[0].you;
}

void Playing()
{
  std::lock_guard lock(s_mutex);
  if (s_room.page.state != State::Starting)
    return;
  s_room.ClearVote();
  s_room.page.state = State::Playing;
}

void Refused(std::string_view code, const Json& frame)
{
  std::lock_guard lock(s_mutex);
  auto& r = s_room;
  if (!r.changing)
    return;
  // A stale command gets a compact projection before the complete lobby. Name the
  // people we already know by id, never by their previous port. Only the full
  // snapshot can grant Ready, refresh the offer or authorize another command.
  const auto rev = frame.is<picojson::object>() ? frame.get("revision") : Json();
  if (rev.is<double>() && rev.get<double>() > r.revision &&
      rev.get<double>() <= 9007199254740991. && std::floor(rev.get<double>()) == rev.get<double>())
  {
    r.revision = static_cast<s64>(rev.get<double>());
    r.ClearVote();
    r.page.state = State::Waiting;
    r.team_changes = false;
    const auto& seats = frame.get("seats");
    std::array<Seat, 4> updated{};
    std::array<std::string, 4> ids;
    if (seats.is<picojson::array>() && seats.get<picojson::array>().size() <= 4)
    {
      bool valid = true;
      for (const auto& row : seats.get<picojson::array>())
      {
        if (!row.is<picojson::object>())
        {
          valid = false;
          break;
        }
        const auto id = Text(row.get("id"));
        const auto port = Number(row.get("port"), 3);
        if (id.empty() || id.size() > 128 || port < 0 || Number(row.get("slot")) != port ||
            Number(row.get("team")) != port / 2 || !ids[port].empty() ||
            std::ranges::find(ids, id) != ids.end())
        {
          valid = false;
          break;
        }
        ids[port] = id;
        auto& seat = updated[port];
        const auto old = std::ranges::find(r.ids, id);
        if (old != r.ids.end())
          seat = r.page.seats[old - r.ids.begin()];
        else
          seat.name = "Player " + std::to_string(port + 1);
        seat.occupied = true;
        seat.port = static_cast<u8>(port);
        seat.team = static_cast<u8>(port / 2);
        seat.ready = false;
      }
      if (valid && !ids[0].empty() && ids[0] == r.ids[0])
      {
        r.ids = std::move(ids);
        r.page.seats = std::move(updated);
      }
    }
  }
  r.page.text = r.finding_pair ? "Two teammates are needed" :
                code == "team_full" ? "That team is full" :
                code == "host_fixed" ? "The host stays on port 1" :
                code == "stale_revision" ? "The room changed" : "Team changes unavailable";
  r.changing = r.finding_pair = false;
  r.action.reset();
  r.page.can_change_team = r.team_changes && r.Idle();
  r.page.can_find_pair = r.Together() && r.page.seats[0].you;
}

void Failed(std::string_view text)
{
  std::lock_guard lock(s_mutex);
  if (!s_room.active || s_room.page.state == State::Left)
    return;
  s_room.ClearVote();
  s_room.action.reset();
  s_room.changing = false;
  s_room.page.state = State::Failed;
  s_room.page.can_change_team = false;
  s_room.page.text = text;
}

bool HoldVote(s64 revision, std::string_view vote)
{
  std::lock_guard lock(s_mutex);
  auto& r = s_room;
  if (!r.active)
    return false;
  if (revision != r.revision ||
      (r.page.state != State::Ready && r.page.state != State::Starting))
    return true;
  if (r.consent)
  {
    r.vote.clear();  // A retry can race the finder draining a ready press.
    return false;
  }
  r.vote = vote;
  return true;
}

std::optional<Action> TakeAction()
{
  std::lock_guard lock(s_mutex);
  if (s_room.action)
    return std::exchange(s_room.action, std::nullopt);
  if (s_room.consent && !s_room.vote.empty())
    return Action{false, std::exchange(s_room.vote, {}), true};
  return {};
}
}  // namespace Omc::TeamRoom
