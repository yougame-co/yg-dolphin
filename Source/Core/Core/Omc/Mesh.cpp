// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/Mesh.h"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <utility>

#include <mbedtls/base64.h>

#include "Core/Omc/KitCaps.h"
#include "Core/Orca/SafeJson.h"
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

bool SameRules(const Json& v, const MeshPool& pool)
{
  const auto release = pool.launch.empty() ? Json(pool.release) : pool.launch.at("orca_build");
  if (!v.is<picojson::object>() || Text(v.get("pool")) != pool.pool ||
      Text(v.get("mode")) != pool.mode || v.get("release") != release ||
      Number(v.get("k")) != pool.k || Number(v.get("min")) != pool.min ||
      Number(v.get("maxLocal")) != pool.max_local || !v.get("teams").is<picojson::array>() ||
      v.get("teams").get<picojson::array>().size() != pool.teams.size())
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
  if (!advertised || p.mode.empty() || p.mode.size() > 63 || p.release.empty() ||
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

void MeshPool::Request(picojson::object& request) const
{
  if (!launch.empty())
  {
    for (const auto& [key, value] : launch)
      request[key] = value;
    return;
  }
  picojson::array map;
  for (auto team : teams)
    map.emplace_back(double(team));
  request["players"] = Json(double(k));
  request["localPlayers"] = Json(double(local_players));
  request["mode"] = Json(mode);
  request["ranked"] = Json(false);
  request["lobby"] = Json(picojson::object{
      {"version", Json(1.)}, {"minPlayers", Json(double(min))},
      {"maxLocalPlayers", Json(double(max_local))}, {"compatibility", Json(pool)}});
  // The native library forwards lobby verbatim. The app can also extract
  // these fields directly from mpTicket.
  request["omc1"] = Json(picojson::object{
      {"pool", Json(pool)}, {"mode", Json(mode)}, {"k", Json(double(k))},
      {"min", Json(double(min))}, {"maxLocal", Json(double(max_local))}, {"teams", Json(map)},
      {"release", Json(release)}, {"minor", Json(double(OMC_WIRE_MINOR_V4))}});
  auto& lobby = request["lobby"].get<picojson::object>();
  lobby["omc1"] = request["omc1"];
  lobby["localPlayers"] = request["localPlayers"];
}

bool MeshPool::MatchesLaunch(const picojson::object& request, const omc_identity& me) const
{
  if (launch.empty() || me.n_seats != local_players)
    return false;
  for (const auto& [key, value] : launch)
    if (!request.contains(key) || request.at(key) != value)
      return false;
  Digest session{}, player{}, fingerprint{};
  const Json v(request);
  return Decode(Text(v.get("omc_session")), session) && std::ranges::equal(session, me.session.id) &&
         Decode(Text(v.get("omc_player")), player) && std::ranges::equal(player, me.seats[0].player) &&
         Decode(Text(v.get("omc_fingerprint")), fingerprint);
}

bool MeshPool::MatchesOffer(const Json& fields) const
{
  if (!SameRules(fields, *this))
    return false;
  if (launch.empty())
    return true;
  for (auto key : {"slug", "room", "queue", "orca_branch"})
    if (fields.get(key) != launch.at(key))
      return false;
  // An offer carrying both the projection and the desktop declaration must
  // agree in both representations. Local seats are checked per machine from R.
  for (auto key : {"players", "lobby", "orca_build"})
    if (fields.contains(key) && fields.get(key) != launch.at(key))
      return false;
  return true;
}

std::shared_ptr<const Admission>
Admission::Verify(const MeshPool& expected, const Json& grant, std::string_view offer,
                  std::string_view room, bool friends, std::string_view fingerprint,
                  std::shared_ptr<const omc_identity> me, uint64_t now, const picojson::object* request)
{
  if (!expected.launch.empty() &&
      (!friends || !request || !me || !expected.MatchesLaunch(*request, *me) ||
       Text(request->at("omc_fingerprint")) != fingerprint))
    return {};
  Json fields;
  if (!me || me->n_seats != expected.local_players || !grant.is<picojson::object>() ||
      !grant.get("pairs").is<picojson::array>() || !now || room.empty() || offer.empty() ||
      offer.size() > 65536 || !Orca::Json::ParseWholeJson(offer, &fields).empty() ||
      !expected.MatchesOffer(fields) || Text(fields.get("room")) != room ||
      !fields.get("ids").is<picojson::array>())
    return {};
  const auto hex = Text(grant.get("ticket"));
  if (hex.size() < 138 || hex.size() > 32768)
    return {};
  std::vector<uint8_t> bytes(hex.size() / 2);
  omc_ticket t{};
  Bytes r, p, binding;
  std::array<uint8_t, 32> fp{}, commit{}, digest{};
  omc_sha256(offer.data(), offer.size(), commit.data());
  if (!Decode(hex, bytes) || omc_ticket_read(&t, bytes.data(), bytes.size()) ||
      !Extensions(bytes, r, p, binding) ||
      !expected.authority.Matches(t.matchmaker, t.key_id) ||
      omc_verify(expected.authority.key.data(), "omc1 ticket", bytes.data(), bytes.size() - 69,
                 bytes.data() + bytes.size() - 64) ||
      t.not_after < now || std::strcmp(t.profile, OMC_BPP0_PROFILE) || t.mode != expected.mode ||
      !Decode(fingerprint, fp) || !std::ranges::equal(fp, t.fingerprint) ||
      !std::ranges::equal(commit, binding) || !Decode(Text(fields.get("rosterDigest")), digest))
    return {};
  omc_sha256(r.data(), r.size(), fp.data());
  const int local = Number(grant.get("machine"), OMC_MAX_PEERS - 1);
  if (local < 0)
    return {};
  const auto peers = Peers::Parse(r, p, static_cast<uint8_t>(local));
  if (!peers || fp != digest || peers->IsFriends() != friends || peers->IsRanked() ||
      peers->Roster().n_ports != t.n_seats || t.n_seats < 3 || t.n_seats < expected.min ||
      t.n_seats > expected.k ||
      fields.get("ids").get<picojson::array>().size() != peers->PeerCount())
    return {};
  auto out = std::shared_ptr<Admission>(new Admission(expected, *peers));
  out->m_room = room;
  const auto revision = expected.launch.empty() ? "rev" : "revision";
  if (!expected.launch.empty() && (!fields.contains(revision) || Text(fields.get("claim")).empty()))
    return {};
  if (fields.contains(revision))
  {
    // JSON numbers must represent the signed room revision exactly.
    const auto& rev = fields.get(revision);
    if (!rev.is<double>() || !(rev.get<double>() >= 0 && rev.get<double>() <= 9007199254740991.0))
      return {};
    out->m_revision = static_cast<int64_t>(rev.get<double>());
    if (static_cast<double>(out->m_revision) != rev.get<double>())
      return {};
  }
  for (const auto& v : fields.get("ids").get<picojson::array>())
  {
    auto id = Text(v);
    if (id.empty() || id.size() > 128 || id.find('\0') != id.npos ||
        std::ranges::find(out->m_ids, id) != out->m_ids.end())
      return {};
    out->m_ids.push_back(std::move(id));
  }
  int mine = 0;
  for (int i = 0; i < t.n_seats; ++i)
  {
    const auto& row = peers->Roster().ports[i];
    const auto& seat = t.seats[i];
    if (row.local_seat >= expected.max_local || row.port >= expected.teams.size() ||
        row.team_id != expected.teams[row.port] || row.peer_id != seat.machine ||
        row.local_seat != seat.seat || row.team_id != seat.team)
      return {};
    if (row.peer_id == local)
    {
      if (mine >= me->n_seats || !std::ranges::equal(seat.player, me->seats[mine].player) ||
          omc_seat_check(&me->seats[mine], t.profile, me->session.id, mine, now))
        return {};
      ++mine;
    }
  }
  const auto& pairs = grant.get("pairs").get<picojson::array>();
  if (mine != me->n_seats || pairs.size() + 1 != peers->PeerCount())
    return {};
  out->m_udp = grant.contains("port");
  if (out->m_udp)
  {
    const int port = Number(grant.get("port"), 65535);
    if (port < 0)
      return {};
    out->m_port = port;
  }
  for (size_t i = 0; i < pairs.size(); ++i)
  {
    const auto& v = pairs[i];
    auto& pair = out->m_pairs[i];
    if (!v.is<picojson::object>() || !Decode(Text(v.get("secret")), pair.pair_secret))
      return {};
    pair.peer_id = Number(v.get("machine"));
    if (pair.peer_id >= peers->PeerCount() || pair.peer_id == local ||
        std::ranges::all_of(pair.pair_secret, [](auto b) { return !b; }) ||
        (out->m_udp && !Route(v, out->m_routes[pair.peer_id])))
      return {};
    for (size_t j = 0; j < i; ++j)
      if (pair.peer_id == out->m_pairs[j].peer_id ||
          std::ranges::equal(pair.pair_secret, out->m_pairs[j].pair_secret))
        return {};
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
  c.engine_release = out->m_pool.release.c_str();
  c.unix_time = now;
  std::ranges::copy(expected.authority.key, c.issuer);
  std::ranges::copy(t.fingerprint, c.fingerprint);
  std::ranges::copy(commit, c.commit_digest);
  return out;
}

ReceiptTrust Admission::TrustForReceipt(const Digest& agreement) const
{
  ReceiptTrust trust{m_pool.authority, {}, agreement, {}};
  std::ranges::copy(m_config.commit_digest, trust.commit.begin());
  return trust;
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

MeshRoom::MeshRoom(std::vector<std::string> ids, uint8_t local, Time now, Send send, bool udp)
    : m_ids(std::move(ids)), m_local(local), m_now(now), m_send(std::move(send)), m_udp(udp)
{
  if (m_ids.size() > OMC_MAX_PEERS || local >= m_ids.size())
  {
    m_void = true;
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
  // The rooms Worker counts omc frames per socket. Three 60 Hz streams exceed
  // 150 fps. Pace each relayed edge independently, retaining the sliding cap
  // even across bursts. L1-A re-sends unacked rows and controls with fresh seq.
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
    // Only locally generated OMC1 packets reach this callback. Decode the first six
    // bytes (magic, minor, type). Unlike ordinary traffic LEAVE has no later retry.
    const auto& data = frame.get("d").get<std::string>();
    constexpr uint8_t T_LEAVE = 34;
    uint8_t header[6];
    size_t size = 0;
    const bool leave = data.size() >= 8 &&
                       mbedtls_base64_decode(header, sizeof(header), &size,
                                             reinterpret_cast<const uint8_t*>(data.data()), 8) == 0 &&
                       size == sizeof(header) && header[5] == T_LEAVE;
    if (!leave)
      return TrySend(link, text) ? 0 : -1;
    // The pump can deliver all three copies in one tick. Keep just one until accepted.
    if (!link.leave_sent && link.pending_leave.empty())
      link.pending_leave = text;
    return 0;
  }
  return m_send(text);
}

bool MeshRoom::TrySend(Link& link, std::string_view frame)
{
  while (!link.sent.empty() && link.sent.front() + 1s <= m_now)
    link.sent.pop_front();
  if (link.sent.size() >= m_per_link || link.next_send > m_now || m_send(frame) != 0)
    return false;
  const auto step = std::chrono::microseconds(1000000 / m_per_link);
  link.next_send = std::max(link.next_send, m_now - step) + step;
  link.sent.push_back(m_now);
  return true;
}

bool MeshRoom::SendsDrained() const
{
  return std::ranges::all_of(m_links, [](const Link& link) { return link.pending_leave.empty(); });
}

void MeshRoom::Message(uint8_t peer, const char* kind, const char* value)
{
  picojson::object msg{{"k", Json(kind)}, {"v", Json(value)}, {"to", Json(m_ids[peer])}};
  const auto frame = Json(picojson::object{{"t", Json("msg")}, {"d", Json(msg)}});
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

void MeshRoom::Frame(const Json& frame, Time now)
{
  if (m_void || !frame.is<picojson::object>())
    return;
  m_now = now;
  const auto t = Text(frame.get("t"));
  auto raw = frame.serialize();
  // picojson escapes slash. The room adapter consumes raw base64 directly
  // between the quotes, including '/' in the alphabet.
  if (t == "omc")
  {
    for (size_t pos = 0; (pos = raw.find("\\/", pos)) != raw.npos; ++pos)
      raw.erase(pos, 1);
  }
  if (!m_udp && omc_room_mesh_frame_v4(m_room, raw.data(), raw.size()) == OMC_RR_PEER_LEFT)
    return Lost(OMC_NO_PEER);
  if (t == "msg")
  {
    const auto& msg = frame.get("d");
    const auto it = std::ranges::find(m_ids, Text(frame.get("from")));
    if (!msg.is<picojson::object>() || it == m_ids.end() || *it == m_ids[m_local] ||
        Text(msg.get("to")) != m_ids[m_local])
      return;
    const uint8_t i = it - m_ids.begin();
    const auto kind = Text(msg.get("k"));
    if (kind == "void_all")
      return Lost(i);
    if (kind != "link" || m_started)
      return;
    const auto answer = Text(msg.get("v"));
    auto& theirs = m_choices[i].theirs;
    if ((answer != "yes" && answer != "no") ||
        (theirs != OMC_RR_SILENT && theirs != (answer == "yes" ? OMC_RR_YES : OMC_RR_NO)))
      return Lost(i);
    theirs = answer == "yes";
    if (m_links[i].closed && Direct(i))
      Lost(i);
    return;
  }
  if (t == "welcome")
  {
    if (Text(frame.get("me")) != m_ids[m_local])
      return Lost(OMC_NO_PEER);
    const auto& room = frame.get("room");
    if (!room.is<picojson::object>() || !room.get("omc").is<picojson::object>())
      m_fps = 0;
    else
    {
      const auto& omc = room.get("omc");
      if (omc.contains("fps"))
        m_fps = std::clamp(Number(omc.get("fps"), 65535), 0, 150);
    }
  }
  if (!frame.contains("players"))
    return;
  if (!frame.get("players").is<picojson::array>())
    return Lost(OMC_NO_PEER);
  const auto& players = frame.get("players").get<picojson::array>();
  for (uint8_t i = 0; i < m_ids.size(); ++i)
  {
    if (i == m_local)
      continue;
    const bool here = std::ranges::any_of(players, [&](const Json& player) {
      return player.is<picojson::object>() && Text(player.get("id")) == m_ids[i];
    });
    auto& link = m_links[i];
    if ((!here && link.joined) || (here && !link.joined && now >= link.deadline))
      return Lost(i);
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
    Lost(peer);
}

bool MeshRoom::Direct(uint8_t peer) const
{
  return peer < m_ids.size() && m_choices[peer].mine == OMC_RR_YES &&
         m_choices[peer].theirs == OMC_RR_YES;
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
  out->struct_size = sizeof(*out);
  if ((relays && !m_per_link) || omc_room_mesh_start_v4(m_room, m_choices, out))
  {
    Lost(OMC_NO_PEER);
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
      if (!link.pending_leave.empty() && TrySend(link, link.pending_leave))
      {
        link.leave_sent = true;
        link.pending_leave.clear();
      }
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
      return Lost(i);
  }
}

void MeshRoom::Lost(uint8_t)
{
  if (std::exchange(m_void, true))
    return;
  for (uint8_t i = 0; i < m_ids.size(); ++i)
    if (i != m_local)
      Message(i, "void_all", "1");
}
}  // namespace Omc::YouGame
