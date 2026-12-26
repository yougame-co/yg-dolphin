// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BrawlOnline/ProtoBackend.h"

#include <algorithm>
#include <atomic>
#include <mutex>

#include <enet/enet.h>
#include <picojson.h>

#include "BrawlOnline/Config/OnlineSettings.h"
#include "BrawlOnline/Online/OnlineSession.h"
#include "Common/Config/Config.h"
#include "Core/Core.h"
#include "Core/Omc/BrawlMatch.h"
#include "Core/Omc/Guest.h"
#include "Core/Orca/BoAllowlist.h"
#include "Core/Orca/BrawlOnline/ProtoHooks.h"
#include "Core/Orca/Profile.h"

namespace Orca::BoProto::Backend
{
namespace
{
// The game's own Wi-Fi menus hand over an already connected ENet host. Stop
// servicing ENet on it and retain its bound UDP socket, just as Mm::Client does.
struct Socket
{
  ::Online::P2PLink::HostPtr host;
  ENetAddress peer{};
  int slot = -1;

  bool Send(int port, const Wire::Bytes& packet) const
  {
    if (port != slot || packet.empty())
      return false;
#ifndef ORCA_BO_LIVE
    // Non-live: never a packet to anyone outside this machine or the local network.
    if (!Orca::BoNet::IsLocalOrLanIPv4(peer.host))
      return false;
#endif
    ENetBuffer buffer{};
    buffer.data = const_cast<u8*>(packet.data());
    buffer.dataLength = packet.size();
    return enet_socket_send(host->socket, &peer, &buffer, 1) == static_cast<int>(packet.size());
  }

  std::optional<Mm::Client::Packet> Receive() const
  {
    std::array<u8, 16385> bytes;
    ENetBuffer buffer{};
    buffer.data = bytes.data();
    buffer.dataLength = bytes.size();
    for (int attempt = 0; attempt < 32; ++attempt)
    {
      ENetAddress source{};
      const int size = enet_socket_receive(host->socket, &source, &buffer, 1);
      if (size <= 0)
        break;
      if (source.host == peer.host && source.port == peer.port)
        return Mm::Client::Packet{slot, {bytes.begin(), bytes.begin() + size}};
    }
    return {};
  }
};

struct Connection
{
  Connection(const MatchFound& match, const ControlOptions& options) : control(match, options)
  {
    lobby.local_port = match.local_slot;
    lobby.num_players = static_cast<int>(match.peers.size());
    lobby.active = true;
    lobby.game = 1;
    lobby.anyone_picks = options.anyone_picks.value_or(match.mode == 2);
    lobby.stages = options.stages;
    for (const auto& seat : match.peers)
      if (seat.slot >= 0 && seat.slot < 4)
        ports |= static_cast<u8>(1 << seat.slot);
    if (lobby.anyone_picks)
      lobby.stage_pickers = ports;
  }

  Control control;
  std::unique_ptr<Mm::Client> client;
  Socket socket;
  std::unique_ptr<Transport> transport;
  Gprb::Session::Lobby lobby;
  u8 ports = 0;
  std::atomic<bool> ended = false;

  void Drive(const Omc::Guest& g)
  {
    if (ended)
      return;
    if (const auto outcome = Hooks::TakeResult())
    {
      lobby.desynced = outcome->end.desync;
      lobby.after_match = true;
      if (outcome->end.peer_left)
        lobby.disconnected = true;
    }
    if (lobby.after_match && !Omc::InMatchScene(g))
    {
      lobby.after_match = false;
      lobby.desynced = false;
    }
    if (!transport->Poll(TimeSync::Clock::now()))
      lobby.disconnected = true;
    lobby.connected = transport->HeardPeer();
    lobby.remote_ready = transport->RemoteReady();
    for (const auto& event : transport->TakeEvents())
    {
      using Kind = ControlEvent::Kind;
      if (event.kind == Kind::SetupDecided)
      {
        const auto& setup = control.Setup();
        lobby.setup_ready = true;
        lobby.remote_ready = true;
        lobby.stage = setup.stage;
        lobby.asl = setup.asl;
        for (size_t i = 0; i < setup.players.size(); ++i)
        {
          if (!setup.players[i])
            continue;
          const auto& player = *setup.players[i];
          lobby.players[i] = {true, player.kind, player.costume, player.pv, player.team, player.px};
        }
        if (!Hooks::Arm(*transport, lobby.local_port))
          lobby.disconnected = true;
      }
      else if (event.kind == Kind::GameEnd)
      {
        const int winner = event.end.winner_slot;
        if (winner >= 0 && winner < 4)
        {
          ++lobby.session_wins[winner];
          lobby.last_winner = static_cast<u8>(winner);
          if (!lobby.anyone_picks)
            lobby.stage_pickers = static_cast<u8>(ports & ~(1 << winner));
        }
        else
          lobby.last_winner = 0xff;
      }
      else if (event.kind == Kind::NextGame)
      {
        lobby.game = control.CurrentGame().match_index + 1;
        lobby.setup_ready = false;
        lobby.remote_ready = false;
        lobby.players = {};
        lobby.stage = 0xffff;
        lobby.asl = 0;
      }
    }
    if (lobby.disconnected)
    {
      lobby.connected = false;
      lobby.active = false;
      ended = true;
    }
  }
};

// Only the handoff and cancellation cross the matchmaking thread boundary.
// In particular, Stop must never free a socket still borrowed by a CPU wait.
std::mutex s_mutex;
std::shared_ptr<Connection> s_pending;
std::shared_ptr<Connection> s_active;

void Publish(std::shared_ptr<Connection> next)
{
  std::lock_guard lock(s_mutex);
  if (s_pending)
    s_pending->transport->Cancel();
  s_pending = std::move(next);
}

void Drive(const Core::CPUThreadGuard& guard)
{
  std::shared_ptr<Connection> next;
  {
    std::lock_guard lock(s_mutex);
    next = s_pending;
  }
  if (next != s_active)
  {
    Leave();
    s_active = std::move(next);
  }
  if (s_active)
    s_active->Drive(Omc::Guest(guard.GetSystem()));
}

class Session final : public ::Online::SessionBackend
{
public:
  const char* Name() const override { return "bo"; }
  std::optional<std::string> Start(const ::Online::Match& ticket, ::Online::P2PLink link,
                                   const picojson::object& selections) override
  {
    if (ticket.mode < 1 || ticket.mode > 3 || ticket.players.size() != 2 || ticket.room_teams ||
        ticket.local_player_index < 0 || ticket.local_player_index >= 4)
      return "BO protocol requires a two-player non-ranked match";
    MatchFound match;
    match.local_slot = ticket.local_player_index;
    match.mode = ticket.mode;
    match.local_udp_port = ticket.local_port;
    match.is_host = ticket.room_host_port ? ticket.room_host_port - 1 == match.local_slot :
                                           ticket.is_host;
    match.match_id = ticket.match_id;
    int remote = -1;
    for (const auto& p : ticket.players)
    {
      if (p.port < 1 || p.port > 4 || p.is_local != (p.port - 1 == match.local_slot))
        return "BO protocol requires valid player ports";
      match.peers.push_back({p.port - 1, {}, 0, p.connect_code, p.display_name, p.is_local});
      if (!p.is_local)
        remote = p.port - 1;
    }
    const auto* const expected = link.GetPeers().size() == 1 ? link.GetPeers().front() : nullptr;
    auto host = link.TakeHost();
    if (!host || remote < 0)
      return "BO protocol requires a punched IPv4 socket";
    const auto peers = std::span(host->peers, host->peerCount);
    const auto peer = std::ranges::find_if(peers, [expected](const ENetPeer& p) {
      return &p == expected && p.state == ENET_PEER_STATE_CONNECTED;
    });
    if (peer == peers.end())
      return "BO protocol requires a connected peer";
    char address[16]{};
    if (enet_address_get_host_ip(&peer->address, address, sizeof(address)) != 0)
      return "BO protocol requires a valid IPv4 endpoint";
#ifndef ORCA_BO_LIVE
    if (!Orca::BoNet::IsLocalOrLanIPv4(peer->address.host))
      return "BO protocol: the peer is not on this machine or the local network (a build without "
             "ORCA_BO_LIVE connects to nothing else)";
#endif
    for (auto& seat : match.peers)
    {
      if (seat.slot == remote)
      {
        seat.ip = address;
        seat.port = peer->address.port;
      }
    }
    ControlOptions options;
    options.selections = picojson::value(selections).serialize();
    options.stages = ticket.stages;
    options.alternate_stages = ticket.alternate_stages;
    options.anyone_picks = ticket.anyone_picks;
    const int setting = Config::Get(Config::ONLINE_INPUT_DELAY);
    if (setting > 0)
      options.input_delay = std::min(setting, 9);
    const auto fixed = Orca::GetEnv("ORCA_BO_DELAY");
    if (fixed.size() == 1 && fixed[0] >= '0' && fixed[0] <= '9')
      options.input_delay = fixed[0] - '0';
    auto connection = std::make_shared<Connection>(match, options);
    auto& socket = connection->socket;
    socket = {std::move(host), peer->address, remote};
    connection->transport = std::make_unique<Transport>(
        connection->control, match,
        [&socket](int slot, const Wire::Bytes& data) { return socket.Send(slot, data); },
        [&socket] { return socket.Receive(); });
    Publish(std::move(connection));
    return {};
  }
  void Stop() override { Detach(); }
  ::Online::SessionStatus Status() const override
  {
    std::lock_guard lock(s_mutex);
    return {"bo", !s_pending ? "idle" : s_pending->ended ? "ended" : "running", {}, {}};
  }
};
}  // namespace

bool Attach(std::unique_ptr<Mm::Client> client, MatchFound match, ControlOptions options)
{
  if (!Hooks::Selected() || !client || match.peers.size() != 2 || match.mode < 1 || match.mode > 3)
    return false;
  auto connection = std::make_shared<Connection>(match, options);
  connection->client = std::move(client);
  connection->transport = std::make_unique<Transport>(connection->control, match, *connection->client);
  Publish(std::move(connection));
  return true;
}

void Detach()
{
  Publish(nullptr);
}

void Leave(std::string_view reason)
{
  if (!s_active || s_active->ended)
    return;
  s_active->transport->Leave(reason);
  s_active->lobby = {};
  s_active->lobby.disconnected = true;
  s_active->ended = true;
}

void Shutdown()
{
  Hooks::Stop();
  Leave();
  Hooks::SetDriver(nullptr);
  Detach();
  s_active.reset();
}

void Register()
{
  Hooks::SetDriver(Drive);
  ::Online::Session::RegisterFactory("bo", [] { return std::make_unique<Session>(); });
}

Gprb::Session::Lobby GetLobby()
{
  if (!Hooks::Selected())
    return Gprb::Session::GetLobby();
  if (!s_active)
    return {};
  auto lobby = s_active->lobby;
  lobby.in_match = Hooks::InMatch();
  return lobby;
}

void SetLocalLock(const Gprb::Session::LockIn& lock)
{
  if (!Hooks::Selected())
    return Gprb::Session::SetLocalLock(lock);
  if (!s_active || s_active->ended || s_active->lobby.after_match ||
      s_active->lobby.setup_ready || (lock.game && lock.game != s_active->lobby.game))
    return;
  s_active->control.LockIn(s_active->lobby.local_port,
      {lock.char_kind, lock.costume, lock.css, lock.team, lock.stage_pick, lock.asl,
       lock.asl_high, lock.ready, lock.port_values, lock.port_extra});
}

void SetLocalSssCursor(const Gprb::Session::SssCursor& cursor)
{
  if (!Hooks::Selected())
    return Gprb::Session::SetLocalSssCursor(cursor);
  if (!s_active || s_active->ended)
    return;
  if (cursor.on)
    s_active->control.SetCursor(std::array<int, 4>{cursor.page, cursor.x, cursor.y, cursor.turns});
  else
    s_active->control.SetCursor({});
}
}  // namespace Orca::BoProto::Backend
