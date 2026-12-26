// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BrawlOnline/ProtoBackend.h"

#include <algorithm>
#include <string>
#include <cerrno>
#include <atomic>
#include <chrono>
#include <mutex>
#include <optional>
#include <thread>

#include <enet/enet.h>
#include <fmt/format.h>
#include <picojson.h>

#include "BrawlOnline/Config/OnlineSettings.h"
#include "BrawlOnline/Online/OnlineSession.h"
#include "Common/Config/Config.h"
#include "Common/ScopeGuard.h"
#include "Core/Core.h"
#include "Core/Omc/BrawlMatch.h"
#include "Core/Omc/Guest.h"
#include "Common/Logging/Log.h"
#include "Core/Orca/BoAllowlist.h"
#include "Core/Orca/BoProto/SeatGuard.h"
#include "Core/Orca/BrawlOnline/ProtoHooks.h"
#include "Core/Orca/BrawlOnline/ProtoResult.h"
#include "Core/Orca/BrawlOnline/ProtoTicket.h"
#include "Core/Orca/BrawlOnline/ProtoTwos.h"
#include "Core/Orca/Profile.h"

namespace Orca::BoProto::Backend
{
namespace
{
std::atomic<std::uint64_t> s_sent{0}, s_send_errors{0};
std::atomic<int> s_last_send_error{0};
std::mutex s_target_mutex;
std::string s_targets;

int SocketError()
{
#ifdef _WIN32
  return WSAGetLastError();
#else
  return errno;
#endif
}

// The game's own Wi-Fi menus hand over an already connected ENet host. Stop
// servicing ENet on it and retain its bound UDP socket, just as Mm::Client does.
struct Socket
{
  ::Online::P2PLink::HostPtr host, host6;
  Routes routes;  // writes and off-thread reads under s_target_mutex
  Mm::Rebind rebind;
  bool poll6 = false;

  bool Send(int port, const Wire::Bytes& packet) const
  {
    if (port < 0 || port >= 4 || packet.empty())
      return false;
    ENetAddress peer;
    {
      std::lock_guard lock(s_target_mutex);
      if (!routes.endpoints[port])
        return false;
      peer = *routes.endpoints[port];
    }
#ifndef ORCA_BO_LIVE
    // Non-live: never a packet to anyone outside this machine or the local network.
    if (!LocalPeer(peer))
      return false;
#else
    // LIVE: an agent or test seat sends nothing to a live player (SeatGuard.h).
    if (Orca::AgentSeat() && !LocalPeer(peer))
      ExitAgentSeatRefused("a peer not on this machine or the local network");
#endif
    ENetBuffer buffer{};
    buffer.data = const_cast<u8*>(packet.data());
    buffer.dataLength = packet.size();
    const auto& target = enet_address_is_ipv6(&peer) ? host6 : host;
    if (!target)
      return false;
    const int sent = enet_socket_send(target->socket, &peer, &buffer, 1);
    if (sent == static_cast<int>(packet.size()))
    {
      s_sent.fetch_add(1, std::memory_order_relaxed);
      return true;
    }
    s_send_errors.fetch_add(1, std::memory_order_relaxed);
    s_last_send_error.store(sent < 0 ? SocketError() : 0, std::memory_order_relaxed);
    return false;
  }

  std::optional<Mm::Client::Packet> Receive()
  {
    std::array<u8, 16385> bytes;
    ENetBuffer buffer{};
    buffer.data = bytes.data();
    buffer.dataLength = bytes.size();
    int empty = 0;
    for (int attempt = 0; attempt < 32; ++attempt)
    {
      ENetAddress source{};
      // Alternate sockets even when the first one has a steady stream.
      const bool ipv6 = poll6;
      poll6 = host6 && !poll6;
      const auto& source_host = ipv6 ? host6 : host;
      const int size = enet_socket_receive(source_host->socket, &source, &buffer, 1);
      if (size <= 0)
      {
        if (!host6 || ++empty == 2)
          break;
        continue;
      }
      empty = 0;
      if (bool(enet_address_is_ipv6(&source)) != ipv6)
        continue;
      int slot = routes.Find(source);
      if (slot < 0)
      {
        if (ipv6)
          continue;
        slot = rebind.Accept(source.host, source.port, {bytes.data(), size_t(size)});
        if (slot < 0 || !routes.endpoints[slot] || enet_address_is_ipv6(&*routes.endpoints[slot]))
          continue;
        char address[16]{};
        enet_address_get_host_ip(&source, address, sizeof(address));
        std::lock_guard lock(s_target_mutex);
        routes.endpoints[slot] = source;
        s_targets = fmt::format("P{}={}:{}", slot + 1, address, source.port);
      }
      return Mm::Client::Packet{slot, {bytes.begin(), bytes.begin() + size}};
    }
    return {};
  }
};

struct Connection
{
  Connection(const MatchFound& match, const ControlOptions& options)
      : control(match, options), mode(match.Rules()),
        set_play(bool(options.set_stage)), recovery(bool(options.restore))
  {
    lobby.local_port = match.local_slot;
    lobby.num_players = static_cast<int>(match.peers.size());
    lobby.active = true;
    lobby.pair_room = match.pair_room;
    lobby.game = 1;
    lobby.anyone_picks = options.anyone_picks.value_or(mode.stage == StagePolicy::Anyone);
    lobby.stages = options.stages;
    lobby.teams = match.room_teams || control.TwosTeams();
    lobby.team_colors = match.room_team_colors;
    lobby.stage_pickers = control.StagePickers();
    if (const auto* teams = control.TwosTeams())
      lobby.twos_teams = *teams;
    if (mode.twos_group)
    {
      twos.emplace(match.match_id);
      for (const auto& seat : match.peers)
        names[seat.slot] = seat.display_name.empty() ? fmt::format("P{}", seat.slot + 1) :
                                                     seat.display_name;
      lobby.twos = true;
    }
    ports = control.Ports();
  }

  Control control;
  std::unique_ptr<Mm::Client> client;
  Socket socket;
  std::unique_ptr<Transport> transport;
  Gprb::Session::Lobby lobby;
  ModeProperties mode;
  bool set_play, recovery;
  u32 desyncs = 0;
  u8 ports = 0;
  std::atomic<bool> ended = false;
  std::optional<TwosGroup> twos;
  std::optional<TwosGroup::End> notice;
  std::array<std::string, 4> names;
  bool await_pair_exit = false;

  bool Ready() const
  {
    const auto* lock = control.PlayerLock(lobby.local_port);
    return lock && lock->ready;
  }

  void EndGroup(TwosGroup::End end, std::string_view why = "2v2 group ended")
  {
    notice = std::move(end);
    if (!lobby.quit_left)
      transport->Leave(why);
    lobby.active = lobby.connected = false;
    lobby.ready_seconds = lobby.ready_ports = 0;
    ended = true;  // Publish the notice before Status exposes the disconnect.
  }

  void FailedStart()
  {
    lobby.disconnected = true;
    lobby.unheard = transport->Unheard();
    EndGroup(TwosGroup::Failed(lobby.unheard));
  }

  void LostGroup()
  {
    for (int port = 0; port < 4; ++port)
    {
      if (port == lobby.local_port || !control.Remote(port).left)
        continue;
      const auto& why = control.Remote(port).leave_reason;
      std::string text = why.find("2v2 group ended") != std::string::npos ? "The group broke up" :
                         why.find("2v2 ready timeout") != std::string::npos ?
                             names[port] + " didn't ready" : names[port] + " left";
      return EndGroup(TwosGroup::LostPeer(lobby.game, Ready(), std::move(text)));
    }
    if (const auto silent = transport->SilentPeer())
      return EndGroup(TwosGroup::LostPeer(lobby.game, Ready(), names[*silent] + " left"));
    FailedStart();
  }

  void Drive(const Omc::Guest& g)
  {
    if (ended)
      return;
    const auto now = TimeSync::Clock::now();
    if (twos && twos->Off())
      return EndGroup(TwosGroup::Failed(0));
    if (await_pair_exit)
      await_pair_exit = Omc::InMatchScene(g) || Omc::MatchScenePending(g);
    if (const auto outcome = Hooks::TakeResult())
    {
      lobby.desynced = outcome->end.desync;
      lobby.after_match = true;
      lobby.quit_left = outcome->quit_left;
      if (outcome->end.peer_left && !outcome->quit_left)
        lobby.disconnected = true;
      if (twos)
      {
        if (lobby.quit_left)
          return EndGroup({TwosGroup::Kind::Idle, "", 0});
        std::string left;
        for (int port = 0; port < 4; ++port)
          if (transport->Departed(port))
            left += (left.empty() ? "" : " & ") + names[port];
        if (!left.empty() || lobby.disconnected)
          return EndGroup({TwosGroup::Kind::Search,
                           left.empty() ? "The group broke up" : left + " left", 0});
        twos->ReadyUp(now);
      }
    }
    // A confirmed pause quit already stopped the transport. Let the guest
    // finish the scene without reporting our own cancellation as a network loss.
    if (lobby.after_match && lobby.quit_left && Omc::InMatchScene(g))
      return;
    if (lobby.after_match && !Omc::InMatchScene(g))
    {
      lobby.after_match = false;
      lobby.desynced = false;
      lobby.desync_cancelled = false;
      // A room can start again from its CSS, but this set cannot ask a
      // departed port for another lock or recovery history. Let Rooms
      // collect the completed game's wins and pickers before dropping it.
      if (!twos && (lobby.quit_left || transport->AnyDeparture()))
      {
        lobby.active = lobby.connected = false;
        ended = true;
        return;
      }
    }
    if (set_play)
      control.SetExtra(Gprb::Session::BoLocalExtra());
    if (!transport->Poll(now))
    {
      if (twos)
        return LostGroup();
      lobby.unheard = transport->Unheard();
      lobby.disconnected = true;
    }
    lobby.connected = transport->HeardPeer();
    lobby.remote_ready = transport->RemoteReady();
    lobby.setup_error = control.SetupError();
    lobby.sss_cursors = {};
    for (int port = 0; port < 4; ++port)
      if (const auto& c = control.Remote(port).cursor)
        lobby.sss_cursors[port] = {true, c->page, c->x, c->y, c->turns};
    if (lobby.teams)
    {
      lobby.ready_ports = 0;
      for (int port = 0; port < 4; ++port)
        if (const auto* lock = control.PlayerLock(port); lock && lock->ready)
          lobby.ready_ports |= static_cast<u8>(1 << port);
    }
    if (twos && lobby.connected && !lobby.setup_ready)
    {
      twos->ReadyUp(now);
      lobby.ready_seconds = twos->Seconds(now);
      if (twos->Expired(now, Ready()))
        return EndGroup({TwosGroup::Kind::Idle, "Removed - didn't ready in time", 0},
                        "2v2 ready timeout");
    }
    for (const auto& event : transport->TakeEvents())
    {
      using Kind = ControlEvent::Kind;
      if (event.kind == Kind::SetupDecided)
      {
        const auto& setup = control.Setup();
        if (recovery && setup.restore.is<picojson::object>())
        {
          auto restore = Gprb::Session::ReadBoRestore(setup.restore);
          if (!restore)
          {
            lobby.disconnected = true;
            continue;
          }
          lobby.restore = *restore;
        }
        else
          lobby.restore = {};
        lobby.teams = setup.teams;
        lobby.team_colors = setup.team_colors;
        lobby.setup_ready = true;
        lobby.remote_ready = true;
        lobby.stage = setup.stage;
        lobby.asl = setup.asl;
        for (size_t i = 0; i < setup.players.size(); ++i)
        {
          if (!setup.players[i])
            continue;
          const auto& player = *setup.players[i];
          lobby.players[i] = {true, player.kind, player.costume, player.pv,
                              player.team, player.px, player.skin};
        }
        if (twos)
        {
          twos->Locked();
          lobby.ready_seconds = 0;
        }
        if (!Hooks::Arm(*transport, lobby.local_port))
          lobby.disconnected = true;
      }
      else if (event.kind == Kind::NextGame)
      {
        lobby.game = control.CurrentGame().match_index + 1;
        if (twos)
          lobby.ready_seconds = twos->Seconds(now);
        if (const auto* teams = control.TwosTeams())
          lobby.twos_teams = *teams;
        lobby.setup_ready = false;
        lobby.remote_ready = false;
        lobby.players = {};
        lobby.stage = 0xffff;
        lobby.asl = 0;
      }
    }
    if (lobby.disconnected)
    {
      if (twos)
        return FailedStart();
      lobby.connected = false;
      lobby.active = false;
      ended = true;
    }
  }
};

// Each remote row's selected ENetPeer state and how many CONNECTED peers share its address,
// for the log line of a refused start.
// `only_down`: only the rows whose selected ENetPeer is not CONNECTED (empty: none).
std::string PeerStates(PunchedPeers v4, PunchedPeers v6, bool only_down = false)
{
  std::string text;
  for (const auto* family : {&v4, &v6})
  {
    for (size_t row = 0; row < family->selected.size(); ++row)
    {
      const ENetPeer* chosen = family->Selected(row);
      if (only_down && (!chosen || chosen->state == ENET_PEER_STATE_CONNECTED))
        continue;
      int alive = 0;
      for (const auto& peer : family->peers)
        alive += chosen && peer.state == ENET_PEER_STATE_CONNECTED &&
                 SameEndpoint(peer.address, chosen->address);
      text += fmt::format("{}{}{}: {} ({} connected at its address)", text.empty() ? "" : "; ",
                          family == &v4 ? "v4 row " : "v6 row ", row,
                          chosen ? static_cast<int>(chosen->state) : -1, alive);
    }
  }
  return text;
}

// A refused start tells the others at once, as a leave on the punched sockets (RefusalPackets),
// instead of going quiet while they wait for this seat. Repeated for about a second: a seat binds
// its session socket a few milliseconds after the connect (12-21: one seat missed a single burst).
void SendRefusal(const MatchFound& match, const Routes& routes, ::Online::P2PLink& link,
                 std::string_view why)
{
  int sent = 0;
  const auto packets = RefusalPackets(match, why);
  for (int round = 0; round < 5; ++round)
  {
    if (round)
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
    for (const auto& packet : packets)
    {
      if (packet.slot < 0 || packet.slot >= 4 || !routes.endpoints[packet.slot])
        continue;
      const ENetAddress& peer = *routes.endpoints[packet.slot];
#ifndef ORCA_BO_LIVE
      if (!LocalPeer(peer))
        continue;
#else
      if (Orca::AgentSeat() && !LocalPeer(peer))
        continue;
#endif
      const auto* host = enet_address_is_ipv6(&peer) ? link.GetHost6() : link.GetHost();
      if (!host)
        continue;
      ENetBuffer buffer{};
      buffer.data = const_cast<u8*>(packet.bytes.data());
      buffer.dataLength = packet.bytes.size();
      sent += enet_socket_send(host->socket, &peer, &buffer, 1) ==
              static_cast<int>(packet.bytes.size());
    }
  }
  NOTICE_LOG_FMT(BRAWLBACK, "BO protocol: refused the start; sent {} leave packets", sent);
}

// Only the handoff and cancellation cross the matchmaking thread boundary.
// In particular, Stop must never free a socket still borrowed by a CPU wait.
std::mutex s_mutex;
std::shared_ptr<Connection> s_pending;
std::shared_ptr<Connection> s_active;

// The CPU thread's last view of s_active's lobby, for the core's other threads (its Rooms thread
// watches the room game with it: without an active session it ends the game after 90 s).
std::mutex s_seen_mutex;
std::optional<Gprb::Session::Lobby> s_seen;

void PublishSeen()
{
  std::optional<Gprb::Session::Lobby> seen;
  if (s_active)
    seen = s_active->lobby;
  std::lock_guard lock(s_seen_mutex);
  s_seen = std::move(seen);
}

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
    // A cancelled pair can finish on the same loop top as the real ticket.
    // Its result belongs to the old transport only. Keep the new lobby pumping
    // while GameBridge ends the pair's scene, but do not lock in from it.
    if (s_active && s_active->lobby.pair_room)
      Hooks::TakeResult();
    if (next && next->twos)
    {
      const Omc::Guest guest(guard.GetSystem());
      next->await_pair_exit = Omc::InMatchScene(guest) || Omc::MatchScenePending(guest);
    }
    Leave();
    s_active = std::move(next);
  }
  if (s_active)
    s_active->Drive(Omc::Guest(guard.GetSystem()));
  PublishSeen();
}

class Session final : public ::Online::SessionBackend
{
public:
  const char* Name() const override { return "bo"; }
  std::optional<std::string> Start(const ::Online::Match& ticket, ::Online::P2PLink link,
                                   const picojson::object& selections) override
  {
    std::string error;
    auto roster = MatchForTicket(ticket, Orca::GetEnv("ORCA_BO_4P"), &error);
    if (!roster)
      return "BO protocol: " + error;
    auto& match = *roster;
    const auto* punched = link.GetHost();
    if (!punched)
      return "BO protocol requires a punched socket";
    PunchedPeers v6{};
    if (const auto* host6 = link.GetHost6())
      v6 = {{host6->peers, host6->peerCount}, link.GetPeers6()};
    const PunchedPeers v4{{punched->peers, punched->peerCount}, link.GetPeers()};
    const auto routes = SelectRoutes(match, v4, v6, ticket.connected);
    if (!routes)
    {
      constexpr const char* refused = "BO protocol requires one connected endpoint per remote player";
      ERROR_LOG_FMT(BRAWLBACK, "{} ({}); telling the other players", refused, PeerStates(v4, v6));
      SendRefusal(match, RefusalRoutes(match, v4, ticket.connected), link, "could not start");
      return refused;
    }
    if (const auto states = PeerStates(v4, v6, true); !states.empty())
      NOTICE_LOG_FMT(BRAWLBACK, "BO protocol: selected ENet peers no longer connected at the start "
                                "(released by the peer, or a two-way connect's duplicate); routing "
                                "to a connected duplicate or matchmaking's connected address: {}",
                     states);

    std::string targets;
    for (auto& seat : match.peers)
    {
      if (seat.local)
        continue;
      const auto& endpoint = *routes->endpoints[seat.slot];
      char address[ENET_IPV6_TEXT_MAX]{};
      if (enet_address_get_host_ip(&endpoint, address, sizeof(address)) != 0)
        return "BO protocol requires a valid endpoint";
#ifndef ORCA_BO_LIVE
      if (!LocalPeer(endpoint))
        return "BO protocol: the peer is not on this machine or the local network (a build without "
               "ORCA_BO_LIVE connects to nothing else)";
#else
      if (Orca::AgentSeat() && !LocalPeer(endpoint))
      {
        ERROR_LOG_FMT(BRAWLBACK, "{} (peer {})", AGENT_SEAT_REFUSED, address);
        ExitAgentSeatRefused("a peer not on this machine or the local network");
      }
#endif
      seat.ip = address;
      seat.port = endpoint.port;
      if (!targets.empty())
        targets += ", ";
      targets += fmt::format("P{}={}", seat.slot + 1,
                             ::Online::Endpoint{address, endpoint.port}.ToString());
    }
    // TakeHost releases any remaining IPv6 host, so claim it first.
    auto host6 = link.TakeHost6();
    auto host = link.TakeHost();
    ControlOptions options;
    // Match the scope of GameSetup::Begin in Ranked::OnSessionStart.
    // Room strikes can also apply to a single game (best_of == 0).
    const auto mode = match.Rules();
    if (mode.ChecksQuality(match.peers.size()))
      options.ignore_quality_ping = Gprb::Session::BoIgnoreQualityPing;
    if (mode.recovery == RecoveryPolicy::ReplaySet)
    {
      options.restore = [](int frame, const RecoveryFrame* record) {
        return Gprb::Session::BoRestore(frame, record, s_active->lobby.restore, s_active->ports);
      };
    }
    if (mode.stage == StagePolicy::Strikes)
    {
      options.set_stage = [](u32 game) -> std::optional<std::pair<u16, u16>> {
        const auto d = Gprb::Session::DecideBoStage(game);
        if (!d.applies || d.wait || d.stage == Gprb::Session::NO_STAGE)
          return {};
        return std::pair{d.stage, d.asl};
      };
    }
    options.selections = picojson::value(selections).serialize();
    options.stages = ticket.stages;
    options.alternate_stages = ticket.alternate_stages;
    options.anyone_picks = ticket.anyone_picks;
    // Her [Online] InputDelay: frames as set, or a profile picked from the round trip at each
    // game's start (re-read then: ProtoHooks). ORCA_BO_DELAY wins.
    ResolveDelay(options, Config::Get(Config::ONLINE_INPUT_DELAY), Orca::GetEnv("ORCA_BO_DELAY"));
    NOTICE_LOG_FMT(BRAWLBACK, "BO protocol: ENet peers [{}], our UDP port {}",
                   targets, host->address.port);
    s_sent = 0;
    s_send_errors = 0;
    s_last_send_error = 0;
    {
      std::lock_guard lock(s_target_mutex);
      s_targets = targets;
    }
    auto connection = std::make_shared<Connection>(match, options);
    auto& socket = connection->socket;
    socket = {std::move(host), std::move(host6), *routes, {}};
    connection->transport = std::make_unique<Transport>(
        connection->control, match,
        [&socket](int slot, const Wire::Bytes& data) { return socket.Send(slot, data); },
        [&socket] { return socket.Receive(); }, &socket.rebind);
    Publish(std::move(connection));
    return {};
  }
  void Stop() override { Detach(); }
  ::Online::SessionStatus Status() const override
  {
    std::lock_guard lock(s_mutex);
    // GameBridge cleans up on GET_MATCH_STATE only when this detail is set.
    // Both Drive and Leave publish a disconnected lobby through the atomic ended flag.
    if (s_pending && s_pending->ended)
      return {"bo", "ended", {}, {{"disconnected", picojson::value(true)}}};
    return {"bo", s_pending ? "running" : "idle", {}, {}};
  }
};
}  // namespace

bool Attach(std::unique_ptr<Mm::Client> client, MatchFound match, ControlOptions options)
{
  if (!Hooks::Selected() || !client || !PropertiesFor(match.mode).standalone ||
      AdmissionError(match, Orca::GetEnv("ORCA_BO_4P")) || !client->Connected(match))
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
  if (s_active->twos)
    return s_active->FailedStart();
  s_active->transport->Leave(reason);
  if (!s_active->lobby.pair_room)
    s_active->lobby = {};
  s_active->lobby.active = s_active->lobby.connected = false;
  s_active->lobby.disconnected = true;
  s_active->ended = true;
}

bool EnterBarrier()
{
  return !s_active || !s_active->twos || s_active->twos->EnterBarrier();
}

void TwosMatchOff(const std::string& match_id)
{
  if (!Hooks::Selected())
    return Gprb::Session::TwosMatchOff(match_id);
  std::lock_guard lock(s_mutex);
  if (s_pending && !s_pending->ended && s_pending->twos && s_pending->twos->MatchOff(match_id))
    s_pending->transport->Cancel();
}

std::optional<Gprb::Session::TwosEnd> TakeTwosEnd()
{
  if (!Hooks::Selected())
    return Gprb::Session::TakeTwosEnd();
  std::lock_guard lock(s_mutex);
  if (!s_pending || !s_pending->ended)
    return {};
  return std::exchange(s_pending->notice, std::nullopt);
}

void Shutdown()
{
  Hooks::Stop();
  Leave();
  Hooks::SetDriver(nullptr);
  Detach();
  s_active.reset();
  PublishSeen();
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
  if (Core::IsCPUThread())
  {
    if (!s_active)
      return {};
    auto lobby = s_active->lobby;
    lobby.in_match = Hooks::InMatch();
    return lobby;
  }
  // Any other thread: the CPU thread's last published view. The driver pauses during a match,
  // so the match itself comes from the hooks' shared flag. The flag is read first: it goes down
  // after FinishGame has published, so "match over" never comes with the lobby from before it.
  const bool in_match = Hooks::InMatchAnyThread();
  std::optional<Gprb::Session::Lobby> seen;
  {
    std::lock_guard lock(s_seen_mutex);
    seen = s_seen;
  }
  if (!seen)
    return {};
  seen->in_match = in_match;
  return *seen;
}

bool PeerAnswered()
{
  std::lock_guard lock(s_mutex);
  return s_pending && s_pending->control.PeerAnswered();
}

Gprb::Session::LinkRoundTrip GetLinkRoundTrip()
{
  if (!Core::IsCPUThread() || !s_active)
    return {};
  return s_active->control.FirstPings();
}

picojson::object GetPlayerExtra(int port)
{
  if (!Core::IsCPUThread() || !s_active)
    return {};
  return s_active->control.PeerExtra(port);
}

std::optional<Gprb::Session::LockIn> GetPlayerLock(int port)
{
  if (!Core::IsCPUThread() || !s_active)
    return {};
  const auto* l = s_active->control.PlayerLock(port);
  if (!l)
    return {};
  return Gprb::Session::LockIn{l->ready, l->css, l->kind, l->costume, l->stage, l->asl,
                               l->asl_high, s_active->lobby.game, l->pv, l->team, l->px, l->skin};
}

void FinishGame(const Outcome& outcome, const Checksum& final, int winner, u8 quit_by, bool runback,
                const PortFinish* finish)
{
  if (!s_active || s_active->ended)
    return;
  auto& session = *s_active;
  auto& lobby = session.lobby;
  // The hooks take the match flag down next, and the driver runs only after that. The core's Rooms
  // thread takes the next stage's pickers the first time it sees the match over (Rooms.cpp,
  // SuperviseGame), so it needs the game's outcome by then. Every way out publishes: without a
  // result, the lobby can have changed too.
  Common::ScopeGuard publish{[] { PublishSeen(); }};
  lobby.early = session.control.PoorStart() ||
                (lobby.game == 1 && outcome.end.end_frame <= Gprb::PeerData::QUALITY_EARLY_FRAMES);
  if (const auto cause = session.control.QualityAbort())
  {
    lobby.quality_aborted = true;
    lobby.quality_cause = *cause;
  }
  if (outcome.end.desync && session.mode.use_stock_desync_limit)
  {
    const u32 limit = Gprb::Session::BoDesyncLimit();
    lobby.desync_cancelled = limit && ++session.desyncs >= limit;
  }
  const auto result = GameResultFor(lobby, outcome, final, winner, quit_by, runback,
                                    session.mode, lobby.desync_cancelled, finish, session.recovery);
  if (!result)
    return;
  if (result->winner != 0xff)
  {
    lobby.last_winner = result->winner;
    CountWins(lobby, *result);
    session.control.SetWinner(result->winner, result->pickers);
    lobby.stage_pickers = session.control.StagePickers();
  }
  // Synchronous with the confirmed end, before GameBridge can observe a disconnect
  // or close the set. OnPeerGone, OnCleanup and result polling remain the core's.
  Gprb::Session::ReportBoGame(*result);
}

SendStats GetSendStats()
{
  SendStats stats{s_sent.load(std::memory_order_relaxed),
                  s_send_errors.load(std::memory_order_relaxed),
                  s_last_send_error.load(std::memory_order_relaxed), {}};
  std::lock_guard lock(s_target_mutex);
  stats.targets = s_targets;
  return stats;
}

bool Active()
{
  return Hooks::Selected() && GetLobby().active;
}

void SetSeenLobbyForTests(std::optional<Gprb::Session::Lobby> lobby)
{
  std::lock_guard lock(s_seen_mutex);
  s_seen = std::move(lobby);
}

void SetActiveForTests(const std::optional<MatchFound>& match)
{
  s_active = match ? std::make_shared<Connection>(*match, ControlOptions{}) : nullptr;
  if (match)
  {
    for (const auto& seat : match->peers)
      s_active->lobby.players[seat.slot].present = true;
  }
  PublishSeen();
}

void SetLocalLock(const Gprb::Session::LockIn& lock)
{
  if (!Hooks::Selected())
    return Gprb::Session::SetLocalLock(lock);
  if (!s_active || s_active->ended || s_active->lobby.after_match ||
      s_active->await_pair_exit || s_active->lobby.setup_ready ||
      !LockForGame(lock, s_active->lobby.game, s_active->mode))
    return;
  s_active->control.LockIn(s_active->lobby.local_port,
      {lock.char_kind, lock.costume, lock.css, lock.team, lock.stage_pick, lock.asl,
       lock.asl_high, lock.ready, lock.port_values, lock.port_extra, lock.skin});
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
