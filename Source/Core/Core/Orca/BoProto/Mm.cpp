// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BoProto/Mm.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <fstream>
#include <mutex>
#include <random>
#include <thread>

#include <enet/enet.h>
#include <mbedtls/sha256.h>
#include <mbedtls/version.h>
#include <picojson.h>

#include "BrawlOnline/Online/GameBuild.h"
#include "BrawlOnline/Online/RoomMessages.h"
#include "BrawlOnline/Rollback/PeerData.h"
// The standalone bo-proto-tests (ORCA_ENGINE_VERSION) link the allowlist too.
#include "Core/Orca/BoAllowlist.h"
#ifndef ORCA_ENGINE_VERSION
#if defined(ORCA_BO_LIVE) && !defined(ORCA_ENGINE_VERSION)
#include "Common/Logging/Log.h"
#include "Core/Orca/BoProto/SeatGuard.h"
#include "Core/Orca/Profile.h"
#endif
#include "Core/Orca/Mod.h"
#endif

namespace Orca::BoProto::Mm
{
namespace
{
using Json = picojson::value;
using Object = picojson::object;
using Array = picojson::array;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr auto PLATFORM =
#if defined(_WIN32)
    "win";
#elif defined(__APPLE__)
    "mac";
#elif defined(__aarch64__)
    "linux-arm64";
#else
    "linux";
#endif

std::string Sha256(std::span<const u8> bytes)
{
  std::array<u8, 32> digest{};
#if MBEDTLS_VERSION_MAJOR >= 3
  const int result = mbedtls_sha256(bytes.data(), bytes.size(), digest.data(), 0);
#else
  const int result = mbedtls_sha256_ret(bytes.data(), bytes.size(), digest.data(), 0);
#endif
  if (result != 0)
    return "-";
  constexpr char hex[] = "0123456789abcdef";
  std::string text;
  for (u8 byte : digest)
  {
    text += hex[byte >> 4];
    text += hex[byte & 15];
  }
  return text;
}

std::optional<Json> Parse(std::string_view text)
{
  if (text.empty() || text.size() > 1024 * 1024 || !Gprb::PeerData::JsonSafeToParse(text, 32))
    return {};
  Json json;
  std::string error;
  auto end = picojson::parse(json, text.begin(), text.end(), &error);
  if (!error.empty() || !json.is<Object>() || std::any_of(end, text.end(), [](char c) {
        return c != ' ' && c != '\t' && c != '\r' && c != '\n';
      }))
    return {};
  return json;
}

std::string Field(const Json& json, const char* name)
{
  const auto& v = json.get(name);
  return v.is<std::string>() ? v.get<std::string>() : std::string{};
}

std::optional<User> ReadLogin(const std::filesystem::path& path)
{
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  const std::streamoff size = file.tellg();
  if (size <= 0 || size > 65536)
    return {};
  std::string text(static_cast<size_t>(size), '\0');
  file.seekg(0);
  if (!file.read(text.data(), size))
    return {};
  auto obj = Parse(text);
  if (!obj)
    return {};
  User user{Field(*obj, "uid"), Field(*obj, "playKey"), Field(*obj, "connectCode"),
            Field(*obj, "displayName")};
  if (user.uid.empty() || user.play_key.empty() || user.play_key.size() > 128)
    return {};
  return user;
}

Object Identity(const User& user, const Search& search, const char* type)
{
  Object request{{"type", Json(type)},
                 {"user", Json(Object{{"uid", Json(user.uid)}, {"playKey", Json(user.play_key)}})},
                 {"appVersion", Json(BRAWL_ONLINE_APP_VERSION)},
                 {"platform", Json(PLATFORM)},
                 {"engine", Json("orca")},
                 {"engineVersion", Json(EngineVersion())},
                 {"netcode", Json(static_cast<double>(NETCODE_VERSION))}};
  if (!search.game.empty())
    request["game"] = Json(search.game);
  return request;
}

Array CodeBytes(std::string_view code)
{
  Array out;
  auto append = [&](int n) { out.emplace_back(static_cast<double>(n)); };
  for (const unsigned char c : code)
  {
    if (c == '#')
    {
      append(0x81);
      append(0x94);
    }
    else if (c >= '0' && c <= '9')
    {
      append(0x82);
      append(0x4f + c - '0');
    }
    else if (c >= 'A' && c <= 'Z')
    {
      append(0x82);
      append(0x60 + c - 'A');
    }
    else if (c >= 'a' && c <= 'z')
    {
      append(0x82);
      append(0x81 + c - 'a');
    }
    else
    {
      append(c);
    }
  }
  return out;
}

#ifdef ORCA_BO_LIVE
#define NONLIVE_NOTE ""
#else
#define NONLIVE_NOTE                                                                             \
  " (REFUSED unless it is on this machine or the local network: a build without ORCA_BO_LIVE "  \
  "connects to nothing else)"
#endif

bool Address(const std::string& ip, u16 port, ENetAddress* dest)
{
  if (!port || ip.empty() || ip.find_first_not_of("0123456789.") != std::string::npos)
    return false;
#ifndef ORCA_BO_LIVE
  // A build without ORCA_BO_LIVE reaches only this machine or the local network: the stand-in's
  // matchmaking and the seats it hands back (BoAllowlist.h). Anything else is refused here, the one
  // place every server and peer address is made. The callers' errors say so.
  if (!Orca::BoNet::IsLocalOrLanHost(ip))
    return false;
#elif !defined(ORCA_ENGINE_VERSION)
  // LIVE: an agent or test seat still reaches only this machine or the local network (SeatGuard.h).
  if (!LiveHostAllowed(Orca::AgentSeat(), ip))
  {
    ERROR_LOG_FMT(BRAWLBACK, "{} ({})", AGENT_SEAT_REFUSED, ip);
    ExitAgentSeatRefused("a server or peer not on this machine or the local network");
  }
#endif
  dest->port = port;
  return enet_address_set_host_ip(dest, ip.c_str()) == 0 && dest->host != ENET_HOST_ANY &&
         dest->host != ENET_HOST_BROADCAST;
}

bool Endpoint(const std::string& endpoint, Peer& peer)
{
  const auto colon = endpoint.find(':');
  if (colon == std::string::npos)
    return false;
  const char* end = endpoint.data() + endpoint.size();
  u16 port = 0;
  const auto parsed = std::from_chars(endpoint.data() + colon + 1, end, port);
  const auto ip = endpoint.substr(0, colon);
  ENetAddress address{};
  if (parsed.ec != std::errc() || parsed.ptr != end || !Address(ip, port, &address))
    return false;
  peer.ip = ip;
  peer.port = port;
  return true;
}

u32 ConnectData(const std::string& id, int slot, const std::string& endpoint)
{
  u32 hash = 2166136261u;
  for (const unsigned char c : id + "|" + std::to_string(slot + 1) + "|" + endpoint)
    hash = (hash ^ c) * 16777619u;
  return hash ? hash : 1;
}
}  // namespace

std::string GameBuildKey(std::string_view path, std::optional<std::span<const u8>> boot,
                         const ReadFile& read)
{
  std::string folder;
  while (!path.empty())
  {
    const auto slash = path.find('/');
    const auto segment = path.substr(0, slash);
    if (!segment.empty() && segment != ".")
    {
      if (segment == "..")
        return {};
      if (!folder.empty())
        folder += '/';
      folder += segment;
    }
    if (slash == path.npos)
      break;
    path.remove_prefix(slash + 1);
  }
  if (folder.empty())
    return {};
  const auto& names = Online::GameBuild::CODESETS;
  std::array<std::string, 4> hashes{"-", "-", "-", "-"};
  for (std::string dir = folder; read && !dir.empty();)
  {
    bool found = false;
    for (size_t i = 0; i < names.size(); ++i)
    {
      constexpr size_t max_size = 4u << 20;
      if (auto b = read(dir + "/" + std::string(names[i]), max_size); b && b->size() <= max_size)
      {
        hashes[i] = Sha256(*b);
        found = true;
      }
    }
    const auto slash = dir.rfind('/');
    if (found || slash == dir.npos)
      break;
    dir.resize(slash);
  }
  std::string text = "boot=" + (boot && boot->size() <= (64u << 20) ? Sha256(*boot) : "-") + "\n";
  for (size_t i = 0; i < names.size(); ++i)
    text += std::string(names[i]) + "=" + hashes[i] + "\n";
  const auto hash = Sha256({reinterpret_cast<const u8*>(text.data()), text.size()});
  return folder + ":" + hash.substr(0, 32);
}

std::string EngineVersion()
{
#ifdef ORCA_ENGINE_VERSION
  return ORCA_ENGINE_VERSION;
#else
  return std::string(Mod::EngineVersion());
#endif
}

std::optional<std::string> RoomReady::Poll(const Search& search, Clock::time_point now)
{
  // The room fixture has 356 and 441 ms between the placed coin and START.
  if (m_ready || (m_placed && now - *m_placed < 350ms))
    return {};
  m_ready = m_placed.has_value();
  m_placed = now;
  Object request{{"type", Json("room-ready")}, {"ready", Json(m_ready)}};
  if (search.room_character)
  {
    request["character"] = Json(static_cast<double>(*search.room_character));
    request["costume"] = Json(static_cast<double>(search.room_costume));
  }
  return Json(request).serialize();
}

std::string Hello(const User& user, const Search& search)
{
  auto request = Identity(user, search, "hello");
  request["gameAlive"] = Json(true);
  request["pairRoom"] = Json(true);
  if (!search.chat_public_key.empty())
    request["chatKey"] = Json(search.chat_public_key);
  return Json(request).serialize();
}

std::string CreateTicket(const User& user, const Search& search, std::string_view lan_endpoint)
{
  auto request = Identity(user, search, "create-ticket");
  auto& player = request["user"].get<Object>();
  player["connectCode"] = Json(user.connect_code);
  player["displayName"] = Json(user.display_name);
  request["ipAddressLan"] = Json(std::string(lan_endpoint));
  request["search"] =
      Json(Object{{"mode", Json(static_cast<double>(search.mode))},
                  {"connectCode", Json(PropertiesFor(search.mode).code == CodePolicy::Empty ?
                                           Array{} : CodeBytes(search.code))}});
  return Json(request).serialize();
}

std::optional<Reply> ParseReply(std::string_view json, int mode, u16 local_port)
{
  const auto value = Parse(json);
  if (!value)
    return {};
  Reply reply;
  reply.type = Field(*value, "type");
  if (reply.type.empty())
    return {};
  reply.rejected = !Field(*value, "error").empty() || reply.type == "room-error";
  if (reply.type == "room-state" || reply.type == "room-start")
  {
    // Use the same membership and visibility validation as Rooms and RoomWatch.
    using Online::Rooms::Message;
    const auto room = Online::Rooms::Parse(std::string(json));
    if (room.kind == Message::Kind::RoomState)
    {
      reply.room_code = room.view->code;
      reply.room_host_slot = room.view->host - 1;
      reply.room_teams = room.view->teams;
      reply.room_team_colors = room.view->team_colors;
      reply.room_pickers = room.view->pickers;
    }
    else if (room.kind == Message::Kind::RoomStart)
    {
      reply.room_code = room.code;
      reply.room_host_slot = room.start_host - 1;
      reply.room_pickers = room.start_pickers;
    }
    else
      reply.rejected = true;
  }
  if (reply.rejected || reply.type != "get-ticket-resp")
    return reply;
  const auto& players = value->get("players");
  const auto& host = value->get("isHost");
  const auto properties = PropertiesFor(mode);
  if (!host.is<bool>() || !players.is<Array>() || !properties.AcceptsSeats(players.get<Array>().size()))
    return {};
  if (const auto& stages = value->get("stages"); stages.is<Array>())
  {
    for (const auto& stage : stages.get<Array>())
    {
      const auto id = Gprb::PeerData::JsonUInt(&stage, 65535);
      if (!id)
        return {};
      reply.stages.push_back(static_cast<u16>(*id));
    }
  }
  if (const auto& alternate = value->get("alternateStages"); alternate.is<bool>())
    reply.alternate_stages = alternate.get<bool>();
  if (const auto& anyone = value->get("anyonePicks"); anyone.is<bool>())
    reply.anyone_picks = anyone.get<bool>();
  auto& match = reply.match.emplace();
  match.mode = mode;
  if (const auto& pick = value->get("pickFromStages"); pick.is<bool>())
    match.pick_from_stages = pick.get<bool>();
  if (properties.roster == RosterKind::TicketSplits)
  {
    const auto& splits = value->get("splits");
    if (!splits.is<Array>())
      return {};
    for (const auto& row : splits.get<Array>())
    {
      if (!row.is<Array>() || row.get<Array>().size() != 4)
        continue;
      TeamSplit split{};
      for (size_t i = 0; i < split.size(); ++i)
        split[i] = static_cast<u8>(Gprb::PeerData::JsonUInt(&row.get(i), 1).value_or(255));
      if (std::ranges::count(split, 0) == 2 && std::ranges::count(split, 1) == 2)
        match.twos_splits.push_back(split);
      if (match.twos_splits.size() == MAX_TEAM_SPLITS)
        break;
    }
    if (match.twos_splits.empty())
      return {};
  }
  match.local_udp_port = local_port;
  match.match_id = Field(*value, "matchId");
  match.is_host = host.get<bool>();
  if (match.match_id.empty())
    return {};
  std::string local_ip;
  unsigned server_ports = 0;
  for (const auto& p : players.get<Array>())
  {
    if (!p.is<Object>() || !p.get("isLocalPlayer").is<bool>())
      return {};
    auto port = Gprb::PeerData::JsonUInt(&p.get("port"), 4);
    if (!port || !*port || (server_ports & (1u << (*port - 1))))
      return {};
    auto& peer = match.peers.emplace_back();
    peer.server_slot = static_cast<int>(*port) - 1;
    server_ports |= 1u << peer.server_slot;
    peer.local = p.get("isLocalPlayer").get<bool>();
    peer.slot = GameSlot(mode, peer.server_slot, peer.local, match.is_host);
    if (reply.connect_data[peer.slot])
      return {};
    peer.display_name = Field(p, "displayName");
    peer.connect_code = Field(p, "connectCode");
    const auto external = Field(p, "ipAddress");
    if (!Endpoint(external, peer))
      return {};
    reply.connect_data[peer.slot] = ConnectData(match.match_id, peer.server_slot, external);
    if (peer.local)
    {
      if (match.local_slot != -1)
        return {};
      match.local_slot = peer.slot;
      local_ip = peer.ip;
    }
  }
  if (match.local_slot == -1)
    return {};
  for (size_t i = 0; i < match.peers.size(); ++i)
  {
    auto& peer = match.peers[i];
    if (!peer.local && peer.ip == local_ip)
      Endpoint(Field(players.get(i), "ipAddressLan"), peer);  // fall back to external
  }
  return reply;
}

namespace
{
using Host = std::unique_ptr<ENetHost, decltype(&enet_host_destroy)>;

Host Bind(u16 port, size_t peers)
{
  const ENetAddress local{ENET_HOST_ANY, port};
  Host host(enet_host_create(&local, peers, 3, 0, 0), enet_host_destroy);
  if (host)
  {
    host->maximumPacketSize = 1024 * 1024;
    host->maximumWaitingData = 2 * host->maximumPacketSize;
  }
  return host;
}

std::string RouteTo(const ENetAddress& server)
{
  ENetSocket socket = enet_socket_create(ENET_SOCKET_TYPE_DATAGRAM);
  if (socket == ENET_SOCKET_NULL)
    return {};
  ENetAddress route{};
  char text[32]{};
  if (enet_socket_connect(socket, &server) == 0 && enet_socket_get_address(socket, &route) == 0)
    enet_address_get_host_ip(&route, text, sizeof(text));
  enet_socket_destroy(socket);
  return text;
}

bool Reliable(ENetPeer* peer, std::string_view json)
{
  auto* packet = enet_packet_create(json.data(), json.size(), ENET_PACKET_FLAG_RELIABLE);
  if (!packet)
    return false;
  if (enet_peer_send(peer, 0, packet) < 0)
  {
    enet_packet_destroy(packet);
    return false;
  }
  enet_host_flush(peer->host);
  return true;
}

std::optional<Reply> ReadEvent(const ENetEvent& ev, int mode, u16 port)
{
  std::unique_ptr<ENetPacket, decltype(&enet_packet_destroy)> packet(ev.packet,
                                                                     enet_packet_destroy);
  if (ev.channelID != 0)
    return {};
  return ParseReply({reinterpret_cast<const char*>(packet->data), packet->dataLength}, mode, port);
}

bool SendRaw(ENetHost* host, const ENetAddress& addr, std::span<const u8> bytes)
{
  ENetBuffer buf{};
  buf.data = const_cast<u8*>(bytes.data());
  buf.dataLength = bytes.size();
  return enet_socket_send(host->socket, &addr, &buf, 1) == static_cast<int>(bytes.size());
}
}  // namespace

struct Client::State
{
  bool initialized = enet_initialize() == 0;
  Host online{nullptr, enet_host_destroy};
  Host peer_host{nullptr, enet_host_destroy};
  ENetPeer* presence = nullptr;
  Clock::time_point next_alive{};
  std::array<ENetAddress, 4> endpoints{};
  std::mutex endpoint_lock;  // controller sends can race a change on the receive thread
  Rebind rebind;
  Reply assignment;
  bool connected = false;
  std::string error;

  ~State()
  {
    if (presence)
      enet_peer_disconnect_now(presence, 0);
    online.reset();
    peer_host.reset();
    if (initialized)
      enet_deinitialize();
  }

  bool Fail(const char* why)
  {
    error = why;
    return false;
  }

  bool Alive()
  {
    if (!presence || Clock::now() < next_alive)
      return true;
    next_alive = Clock::now() + 2s;
    return Reliable(presence, R"({"type":"game-alive"})");
  }

  bool OpenOnline(const Search& search, const User& user, const ENetAddress& server)
  {
    online = Bind(0, 1);
    if (!online || !enet_host_connect(online.get(), &server, 3, 0))
      return Fail("cannot open online connection");
    auto deadline = Clock::now() + 10s;
    std::optional<std::string> requested_room;
    std::optional<RoomReady> ready;
    while (Clock::now() < deadline)
    {
      if (ready)
      {
        const auto request = ready->Poll(search, Clock::now());
        if (request && !Reliable(presence, *request))
          return Fail("room ready failed");
      }
      ENetEvent event{};
      const int rc = enet_host_service(online.get(), &event, 25);
      if (rc < 0 || event.type == ENET_EVENT_TYPE_DISCONNECT || !Alive())
        return Fail("online connection failed");
      if (event.type == ENET_EVENT_TYPE_CONNECT)
      {
        if (!Reliable(event.peer, Hello(user, search)))
          return Fail("hello send failed");
      }
      if (event.type != ENET_EVENT_TYPE_RECEIVE)
        continue;
      auto reply = ReadEvent(event, search.mode, 0);
      if (!reply)
        continue;
      if (reply->rejected)
        return Fail("hello or room request rejected");
      if (reply->type == "hello-resp" && !presence)
      {
        presence = event.peer;
        if (!Alive())
          return Fail("game-alive failed");
        if (PropertiesFor(search.mode).roster != RosterKind::Room)
          return true;
        requested_room = Online::Rooms::NormalizeRoomCode(search.code);
        if (!requested_room)
          return Fail("invalid room code");
        const Object join{{"type", Json("room-join")}, {"code", Json(*requested_room)}};
        if (!Reliable(presence, Json(join).serialize()))
          return Fail("room join failed");
        deadline = Clock::now() + 180s;
      }
      else if (requested_room)
      {
        // A sent join is not an admission. Only the server can approve an invite or a rejoin.
        if (reply->type == "room-left")
          return Fail("left room");
        if (reply->room_code != *requested_room)
          continue;
        if (reply->type == "room-state")
        {
          if (!ready)
            ready.emplace();
          assignment = *reply;
        }
        else if (reply->type == "room-start" && ready)
        {
          if (reply->room_host_slot >= 0)
            assignment.room_host_slot = reply->room_host_slot;
          if (reply->room_pickers)
            assignment.room_pickers = reply->room_pickers;
          return true;
        }
      }
    }
    return Fail(requested_room ? "room start timed out" : "hello timed out");
  }
};

Client::Client() : m(std::make_unique<State>())
{
}
Client::~Client() = default;
std::string_view Client::Error() const
{
  return m->error;
}
const Reply& Client::Assignment() const
{
  return m->assignment;
}

void Client::PumpOnline()
{
  if (!m->presence)
    return;
  ENetEvent event{};
  while (enet_host_service(m->online.get(), &event, 0) > 0)
  {
    if (event.type == ENET_EVENT_TYPE_RECEIVE)
      enet_packet_destroy(event.packet);
    else if (event.type == ENET_EVENT_TYPE_DISCONNECT)
      m->presence = nullptr;
  }
  m->Alive();
}

std::optional<MatchFound> Client::Find(const Search& search, const std::filesystem::path& login)
{
  if (m->online || m->peer_host)
    m = std::make_unique<State>();
  m->error.clear();
  ENetAddress server{};
  const auto mode = PropertiesFor(search.mode);
  if (!m->initialized || !Address(search.server, search.server_port, &server) || !mode.standalone ||
      (mode.code == CodePolicy::Required && search.code.empty()))
  {
    m->Fail("invalid server, mode or code" NONLIVE_NOTE);
    return {};
  }

  auto user = ReadLogin(login);
  if (!user)
  {
    m->Fail("invalid login file");
    return {};
  }
  if (!m->OpenOnline(search, *user, server))
    return {};

  Host ticket{nullptr, enet_host_destroy};
  std::random_device rng;
  for (int i = 0; !ticket && i < (search.local_port ? 1 : 10); ++i)
    ticket =
        Bind(search.local_port ? search.local_port : static_cast<u16>(41000 + rng() % 10000), 1);
  const auto lan = search.lan_ip.empty() ? RouteTo(server) : search.lan_ip;
  if (!ticket || lan.empty() || !enet_host_connect(ticket.get(), &server, 3, 0))
  {
    m->Fail("cannot open ticket connection");
    return {};
  }
  const u16 port = ticket->address.port;
  auto deadline = Clock::now() + 10s;
  bool accepted = false;
  while (Clock::now() < deadline)
  {
    PumpOnline();
    ENetEvent event{};
    if (enet_host_service(ticket.get(), &event, 25) < 0 || event.type == ENET_EVENT_TYPE_DISCONNECT)
    {
      m->Fail("ticket connection failed");
      return {};
    }
    if (event.type == ENET_EVENT_TYPE_CONNECT)
    {
      if (!Reliable(event.peer, CreateTicket(*user, search, lan + ":" + std::to_string(port))))
      {
        m->Fail("ticket send failed");
        return {};
      }
      deadline = Clock::now() + 5s;
    }
    if (event.type != ENET_EVENT_TYPE_RECEIVE)
      continue;
    // ENet handles duplicate reliable sequences and queues coalesced commands individually.
    auto reply = ReadEvent(event, search.mode, port);
    if (!reply || reply->rejected)
    {
      m->Fail("invalid or rejected ticket reply");
      return {};
    }
    if (reply->type == "create-ticket-resp" && !accepted)
    {
      accepted = true;
      deadline = Clock::now() + 600s;
    }
    if (accepted && reply->match)
    {
      if (m->assignment.room_host_slot >= 0)
      {
        reply->room_host_slot = m->assignment.room_host_slot;
        auto& match = *reply->match;
        match.room_host = reply->room_host_slot;
        match.is_host = match.local_slot == match.room_host;
        match.room_teams = match.peers.size() > 2 && m->assignment.room_teams;
        match.room_team_colors = match.room_teams && m->assignment.room_team_colors;
        match.room_pickers = m->assignment.room_pickers.value_or(0);
      }
      m->assignment = std::move(*reply);
      enet_host_flush(ticket.get());
      enet_peer_disconnect_now(event.peer, 0);
      return m->assignment.match;
    }
  }
  m->Fail(accepted ? "assignment timed out" : "create ticket timed out");
  return {};
}

bool Client::ConnectPeers(MatchFound& match)
{
  m->connected = false;
  if (!m->initialized || match.local_slot < 0 || match.local_slot >= 4 || !match.local_udp_port)
    return m->Fail("invalid local peer");
  m->peer_host.reset();
  m->peer_host = Bind(match.local_udp_port, 10);
  if (!m->peer_host)
    return m->Fail("peer bind failed");
  m->endpoints = {};
  m->rebind = {};
  std::array<ENetPeer*, 4> outgoing{};
  std::array<bool, 4> connected{};
  int pending = 0;
  for (const auto& peer : match.peers)
  {
    if (peer.local)
      continue;
    if (peer.slot < 0 || peer.slot >= 4 || peer.slot == match.local_slot ||
        m->endpoints[peer.slot].port ||
        !Address(peer.ip, peer.port, &m->endpoints[peer.slot]))
      return m->Fail("invalid remote peer" NONLIVE_NOTE);
    constexpr u8 zero = 0;
    SendRaw(m->peer_host.get(), m->endpoints[peer.slot], {&zero, 1});
    ++pending;
  }
  if (!pending)
    return m->Fail("no remote peers");
  // Her 0.2.53 (Matchmaking.cpp OPEN_LEAD_MS): the connect's first packet leaves OPEN_LEAD after
  // the openers. Back to back, some NATs dropped the mapping the connect was using (her bug #739).
  // The host is bound already, so a peer's early packets wait in its socket.
  std::this_thread::sleep_for(OPEN_LEAD);
  for (const auto& peer : match.peers)
  {
    if (peer.local)
      continue;
    outgoing[peer.slot] = enet_host_connect(m->peer_host.get(), &m->endpoints[peer.slot], 3,
                                            m->assignment.connect_data[match.local_slot]);
    if (!outgoing[peer.slot])
      return m->Fail("peer connect failed");
  }

  auto deadline = Clock::now() + 8s;
  while (Clock::now() < deadline)
  {
    PumpOnline();
    ENetEvent event{};
    if (enet_host_service(m->peer_host.get(), &event, 10) < 0)
      return m->Fail("peer socket failed");
    if (event.type == ENET_EVENT_TYPE_RECEIVE)
      enet_packet_destroy(event.packet);
    // Her 0.2.59 (Matchmaking.cpp note_gave_up): a peer whose search ended during the connect
    // says so with LEFT_DISCONNECT_DATA; the match is off at once instead of a session waiting
    // for a player who is gone. Any other disconnect changes nothing, as before.
    if (event.type == ENET_EVENT_TYPE_DISCONNECT && event.data == LEFT_DISCONNECT_DATA)
    {
      const auto source = event.peer->address;
      for (const auto& peer : match.peers)
      {
        if (peer.local)
          continue;
        const auto& expected = m->endpoints[peer.slot];
        if (event.peer == outgoing[peer.slot] ||
            (expected.host == source.host && expected.port == source.port))
          return m->Fail("peer gave the match up");
      }
      continue;
    }
    if (event.type != ENET_EVENT_TYPE_CONNECT)
      continue;
    const auto source = event.peer->address;
    Peer* selected = nullptr;
    for (auto& peer : match.peers)
    {
      if (peer.local)
        continue;
      const auto slot = peer.slot;
      const auto& expected = m->endpoints[slot];
      if (event.peer != outgoing[slot] &&
          !(expected.host == source.host && expected.port == source.port) &&
          !(event.data && event.data == m->assignment.connect_data[slot]))
        continue;
      // A changed endpoint may only be claimed by one slot. Even a
      // connect-data collision must not choose the first ticket row.
      if (selected)
      {
        selected = nullptr;
        break;
      }
      selected = &peer;
    }
    if (!selected)
    {
      enet_peer_reset(event.peer);
      continue;
    }
    const int slot = selected->slot;
    if (!connected[slot])
    {
      connected[slot] = true;
      m->endpoints[slot] = source;
      char ip[32]{};
      enet_address_get_host_ip(&source, ip, sizeof(ip));
      selected->ip = ip;
      selected->port = source.port;
      if (--pending == 0)
        deadline = Clock::now() + 500ms;  // finish the other side's simultaneous connect
    }
  }
  // Keep the bound socket, but stop servicing peer ENet here. All subsequent packets are raw UDP.
  m->connected = !pending;
  return m->connected || m->Fail("peer ENet timed out");
}

bool Client::Connected(const MatchFound& match) const
{
  if (!m->connected || !m->peer_host || m->peer_host->address.port != match.local_udp_port)
    return false;
  for (const auto& peer : match.peers)
  {
    if (peer.local)
      continue;
    ENetAddress address{};
    if (peer.slot < 0 || peer.slot >= 4 || !Address(peer.ip, peer.port, &address))
      return false;
    const auto& route = m->endpoints[peer.slot];
    if (route.host != address.host || route.port != address.port)
      return false;
    for (int other = 0; other < peer.slot; ++other)
      if (m->endpoints[other].host == route.host && m->endpoints[other].port == route.port)
        return false;
  }
  return true;
}

bool Client::Send(int slot, std::span<const u8> bytes)
{
  if (!m->peer_host || slot < 0 || slot >= 4 || bytes.empty())
    return false;
  ENetAddress dest;
  {
    std::lock_guard lock(m->endpoint_lock);
    dest = m->endpoints[slot];
  }
  return dest.port && SendRaw(m->peer_host.get(), dest, bytes);
}

Rebind& Client::RouteCheck()
{
  return m->rebind;
}

// Stock 0.2.53 follows address changes only during connect (Matchmaking.cpp:1816-1850)
// and pins the peer address when gameplay starts (GameplaySession.cpp:3404,4383).
// We can follow her address changes here. If our address changes mid-match, her client
// still drops our packets. That direction needs her client to follow us too, as part
// of the shared library work with her. Orca alone cannot fix it.
int Rebind::Accept(u32 host, u16 port, std::span<const u8> bytes)
{
  if (!std::has_single_bit(m_remotes) || m_remotes > 15)
    return -1;
  const int slot = std::countr_zero(m_remotes);
  auto& window = m_windows[slot];
  if (!window.magic || !port || host == ENET_HOST_ANY || host == ENET_HOST_BROADCAST ||
      bytes.empty() || (bytes.front() != 'G' && bytes.front() != 'B'))
    return -1;
#if !defined(ORCA_BO_LIVE) || defined(ORCA_ENGINE_VERSION)
  if (!BoNet::IsLocalOrLanIPv4(host))
    return -1;
#else
  if (!LivePeerAllowed(Orca::AgentSeat(), host))
    return -1;
#endif
  // The destination magic has only 16 bits. Bound blind guesses even during a
  // stall. After a burst of wrong guesses, allow one retry per second.
  const auto now = Clock::now();
  if (now >= m_refill)
  {
    m_attempts = std::min(8, m_attempts + 1);
    m_refill = now + 1s;
  }
  return window.Accept(bytes, m_attempts) ? slot : -1;
}

std::optional<Client::Packet> Client::Receive()
{
  if (!m->peer_host)
    return {};
  std::array<u8, 16385> data;
  ENetBuffer buf{};
  buf.data = data.data();
  buf.dataLength = data.size();
  for (int attempt = 0; attempt < 32; ++attempt)
  {
    ENetAddress source{};
    const int n = enet_socket_receive(m->peer_host->socket, &source, &buf, 1);
    if (n <= 0)
      break;
    for (int slot = 0; slot < 4; ++slot)
    {
      const auto& addr = m->endpoints[slot];
      if (addr.port && addr.host == source.host && addr.port == source.port)
        return Packet{slot, Bytes(data.begin(), data.begin() + n)};
    }
    const int slot = m->rebind.Accept(source.host, source.port, {data.data(), size_t(n)});
    if (slot >= 0)
    {
      std::lock_guard lock(m->endpoint_lock);
      m->endpoints[slot] = source;
      return Packet{slot, Bytes(data.begin(), data.begin() + n)};
    }
  }
  return {};
}
}  // namespace Orca::BoProto::Mm
