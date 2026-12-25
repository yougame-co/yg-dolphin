// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinNoGUI/Netplay.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <enet/enet.h>
#include <fmt/format.h>
#include <xxh3.h>

#include "Common/CommonTypes.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/Logging/Log.h"
#include "Common/StringUtil.h"
#include "Common/Version.h"
#include "Core/Boot/Boot.h"
#include "Core/Config/NetplaySettings.h"
#include "Core/Core.h"
#include "Core/IOS/FS/FileSystem.h"
#include "Core/Movie.h"
#include "Core/NetPlayClient.h"
#include "Core/NetPlayServer.h"
#include "Core/Orca/Netplay.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Session/YouGameRoom.h"
#include "Core/Orca/SoloSave.h"
#include "Core/Orca/UX/ControllerSource.h"
#include "Core/State.h"
#include "Core/System.h"
#include "Core/TitleDatabase.h"
#include "Core/WiiRoot.h"
#include "DolphinNoGUI/Embed.h"
#include "DolphinNoGUI/Platform.h"
#include "UICommon/GameFile.h"

namespace OrcaNetplay
{
namespace
{
using Clock = std::chrono::steady_clock;

// The joiner waits this long for the host's NetPlay to answer through the tunnel.
constexpr auto CONNECT_GRACE = std::chrono::seconds(20);
// A host that keeps answering "the game is running" this long is not letting this joiner in (a host
// letting a friend into its running game stops it within seconds, or ORCA_PEER_TIMEOUT after a
// friend's Orca died mid-game): the joiner ends with `refused_running` instead of waiting out
// CONNECT_GRACE * 3.
constexpr auto RUNNING_GIVE_UP = std::chrono::seconds(25);
// A frame at 60 Hz, for the buffer from the slowest round trip.
constexpr double FRAME_MS = 1000.0 / 60.0;
// While a game runs, the host's auto pad buffer follows the players' pings: checked this often,
// raised at once, lowered only after the pings have stayed lower this long. (A mid-game join
// starts before the joiner's first ping, so the buffer stayed at 2 frames: over the relay, at
// about 80 ms, the game ran at 40% speed.)
constexpr auto BUFFER_CHECK = std::chrono::seconds(1);
constexpr auto BUFFER_LOWER_AFTER = std::chrono::seconds(10);
// Host: a friend the room marks away (their room connection dropped: Orca killed, crashed or offline) and who sent
// nothing for this long is dropped at once, instead of everyone's game freezing until ORCA_PEER_TIMEOUT. A room blip
// while their inputs still arrive (direct link) drops nobody.
constexpr auto AWAY_DROP_QUIET = std::chrono::seconds(2);
constexpr int MAX_DATAGRAM = 4096;
// A player joining mid-game: how long the host waits for them once its game has stopped, before it
// carries on alone from the same state.
constexpr auto JOIN_WAIT = std::chrono::seconds(20);
// How long a friend waits for the host's game to finish a save before they are turned away.
constexpr auto SAVE_WAIT = std::chrono::seconds(10);
// Datagrams a new seat sends while the host's game is still stopping, kept for when it is ready.
constexpr size_t MAX_HELD = 512;

void Line(const std::string& text)
{
  Embed::Out("orca netplay " + text);
  NOTICE_LOG_FMT(NETPLAY, "Orca netplay: {}", text);
}

// "np1:" and a hash of what has to match for two players to play: the NetPlay protocol's version
// and the game's sync identifier. Dolphin checks both again on connect; this keeps mismatched
// players out of each other's rooms.
std::string CompatibilityKey(const UICommon::GameFile& game)
{
  const NetPlay::SyncIdentifier id = game.GetSyncIdentifier();
  std::string text = fmt::format("{}|{}|{}|{}|{}|{}|", Common::GetNetplayDolphinVer(), id.game_id,
                                 id.revision, id.disc_number, id.is_datel, id.dol_elf_size);
  text.append(reinterpret_cast<const char*>(id.sync_hash.data()), id.sync_hash.size());
  return fmt::format("np1:{:016x}", XXH3_64bits(text.data(), text.size()));
}

ENetSocket LoopbackSocket(ENetAddress* bound)
{
  ENetSocket socket = enet_socket_create(ENET_SOCKET_TYPE_DATAGRAM);
  if (socket == ENET_SOCKET_NULL)
    return socket;
  ENetAddress address{};
  enet_address_set_host_ip(&address, "127.0.0.1");
  address.port = 0;
  if (enet_socket_bind(socket, &address) != 0 ||
      enet_socket_set_option(socket, ENET_SOCKOPT_NONBLOCK, 1) != 0 ||
      enet_socket_get_address(socket, bound) != 0)
  {
    enet_socket_destroy(socket);
    return ENET_SOCKET_NULL;
  }
  enet_socket_set_option(socket, ENET_SOCKOPT_RCVBUF, 1 << 22);
  enet_socket_set_option(socket, ENET_SOCKOPT_SNDBUF, 1 << 22);
  return socket;
}

// Joins NetPlay's ENet to the room. The host's NetPlayServer listens on loopback; each remote
// player gets a loopback socket of its own there, so the server sees one address per player. A
// joiner's NetPlayClient connects to a stand-in socket that forwards to the host's seat.
class Tunnel
{
public:
  // Host: `server_port` is the local NetPlayServer. Joiner: `host_seat` is the host's room seat.
  Tunnel(std::shared_ptr<Orca::Net::YouGameRoom> room, bool host, u16 server_port, int host_seat)
      : m_room(std::move(room)), m_host(host), m_host_seat(host_seat)
  {
    enet_address_set_host_ip(&m_server, "127.0.0.1");
    m_server.port = server_port;
    if (!m_host)
    {
      m_standin = LoopbackSocket(&m_standin_address);
      if (m_standin == ENET_SOCKET_NULL)
        return;
    }
    m_ok = true;
    m_thread = std::thread([this] { Run(); });
  }
  ~Tunnel()
  {
    m_stop = true;
    if (m_thread.joinable())
      m_thread.join();
    for (auto& [seat, socket] : m_proxies)
      enet_socket_destroy(socket);
    if (m_standin != ENET_SOCKET_NULL)
      enet_socket_destroy(m_standin);
  }
  bool Ok() const { return m_ok; }
  // Joiner: where its NetPlayClient connects.
  u16 StandInPort() const { return m_standin_address.port; }
  // Hold new connections (including returning players) until the host stops for the join.
  void HoldNewSeats(bool hold) { m_hold_new = hold; }
  // Host: the seats NetPlay sees, each with its loopback port and when a datagram last came from it.
  std::vector<std::tuple<int, u16, Clock::time_point>> Seats() const
  {
    std::lock_guard lock(m_seats_lock);
    std::vector<std::tuple<int, u16, Clock::time_point>> seats;
    for (const auto& [seat, port] : m_ports)
    {
      const auto last = m_last_from.find(seat);
      seats.emplace_back(seat, port, last == m_last_from.end() ? Clock::time_point{} : last->second);
    }
    return seats;
  }

private:
  void Run()
  {
    std::vector<u8> buffer(MAX_DATAGRAM);
    while (!m_stop)
    {
      bool busy = false;
      const auto taken_at = Clock::now();
      for (auto& [from, datagram] : m_room->TakeNetplay())
      {
        busy = true;
        if (m_host)
        {
          std::lock_guard lock(m_seats_lock);
          m_last_from[from] = taken_at;
        }
        ENetBuffer out{};
        out.data = datagram.data();
        out.dataLength = datagram.size();
        if (m_host)
        {
          if (m_hold_new && Orca::Netplay::HoldForRejoin(m_proxies.contains(from), datagram))
          {
            if (m_held.size() < MAX_HELD)
              m_held.emplace_back(from, std::move(datagram));
            continue;
          }
          const ENetSocket socket = ProxyFor(from);
          if (socket != ENET_SOCKET_NULL)
            enet_socket_send(socket, &m_server, &out, 1);
        }
        else if (from == m_host_seat && m_client_known)
        {
          enet_socket_send(m_standin, &m_client, &out, 1);
        }
      }
      if (m_host && !m_hold_new && !m_held.empty())
      {
        busy = true;
        for (auto& [from, datagram] : m_held)
        {
          ENetBuffer out{};
          out.data = datagram.data();
          out.dataLength = datagram.size();
          const ENetSocket socket = ProxyFor(from);
          if (socket != ENET_SOCKET_NULL)
            enet_socket_send(socket, &m_server, &out, 1);
        }
        m_held.clear();
      }
      const auto drain = [&](ENetSocket socket, int to_seat, bool learn_client) {
        for (int i = 0; i < 256; ++i)
        {
          ENetAddress from{};
          ENetBuffer in{};
          in.data = buffer.data();
          in.dataLength = buffer.size();
          const int got = enet_socket_receive(socket, &from, &in, 1);
          if (got <= 0)
            return;
          busy = true;
          if (learn_client)
          {
            m_client = from;
            m_client_known = true;
          }
          m_room->SendNetplay(
              to_seat, std::string_view(reinterpret_cast<const char*>(buffer.data()), got));
        }
      };
      if (m_host)
      {
        bool relay = false;
        for (auto& [seat, socket] : m_proxies)
        {
          drain(socket, seat, false);
          relay = relay || !m_room->NetplayDirect(seat);
        }
        Orca::Netplay::SetRelayInUse(relay);
      }
      else
      {
        drain(m_standin, m_host_seat, true);
      }
      if (!busy)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  ENetSocket ProxyFor(int seat)
  {
    if (const auto it = m_proxies.find(seat); it != m_proxies.end())
      return it->second;
    if (m_proxies.size() >= 16)
      return ENET_SOCKET_NULL;
    ENetAddress bound{};
    const ENetSocket socket = LoopbackSocket(&bound);
    if (socket == ENET_SOCKET_NULL)
    {
      ERROR_LOG_FMT(NETPLAY, "Orca netplay: no loopback socket for seat {}", seat);
      return socket;
    }
    NOTICE_LOG_FMT(NETPLAY, "Orca netplay: seat {} reaches NetPlay from 127.0.0.1:{}", seat,
                   bound.port);
    m_proxies.emplace(seat, socket);
    {
      std::lock_guard lock(m_seats_lock);
      m_ports[seat] = bound.port;
    }
    return socket;
  }

  std::shared_ptr<Orca::Net::YouGameRoom> m_room;
  const bool m_host;
  const int m_host_seat;
  ENetAddress m_server{};
  std::map<int, ENetSocket> m_proxies;
  ENetSocket m_standin = ENET_SOCKET_NULL;
  ENetAddress m_standin_address{};
  ENetAddress m_client{};
  bool m_client_known = false;
  bool m_ok = false;
  std::atomic<bool> m_stop{false};
  std::atomic<bool> m_hold_new{false};
  std::deque<std::pair<int, std::string>> m_held;
  mutable std::mutex m_seats_lock;
  std::map<int, u16> m_ports;
  std::map<int, Clock::time_point> m_last_from;
  std::thread m_thread;
};

class Driver;

// NetPlay's callbacks, from its client thread unless noted. Nothing here touches the core: it
// records what happened, and Driver::Pass acts on it on the main thread.
class UI final : public NetPlay::NetPlayUI
{
public:
  explicit UI(Driver& driver) : m_driver(driver) {}

  void BootGame(const std::string& filename,
                std::unique_ptr<BootSessionData> boot_session_data) override;
  void StopGame() override;
  bool IsHosting() const override;
  void Update() override { m_players_changed = true; }
  void AppendChat(const std::string& msg) override
  {
    INFO_LOG_FMT(NETPLAY, "Orca netplay chat: {}", msg);
  }
  void OnMsgChangeGame(const NetPlay::SyncIdentifier&, const std::string& name) override
  {
    INFO_LOG_FMT(NETPLAY, "Orca netplay: the host's game is {}", name);
    m_players_changed = true;
  }
  void OnMsgChangeGBARom(int, const NetPlay::GBAConfig&) override {}
  void OnMsgStartGame() override { m_start_message = true; }
  void OnMsgStopGame() override {}
  void OnMsgPowerButton() override {}
  void OnPlayerConnect(const std::string& player) override
  {
    INFO_LOG_FMT(NETPLAY, "Orca netplay: {} connected", player);
    m_players_changed = true;
  }
  void OnPlayerDisconnect(const std::string& player) override
  {
    INFO_LOG_FMT(NETPLAY, "Orca netplay: {} disconnected", player);
    m_players_changed = true;
  }
  void OnPadBufferChanged(u32 buffer) override { m_buffer = static_cast<int>(buffer); }
  void OnHostInputAuthorityChanged(bool) override {}
  void OnDesync(u32 frame, const std::string& player) override;
  void OnConnectionLost() override { End("lost"); }
  void OnConnectionError(const std::string& message) override
  {
    ERROR_LOG_FMT(NETPLAY, "Orca netplay: connection error: {}", message);
    {
      std::lock_guard lock(m_lock);
      m_last_error = message;
    }
    End("error");
  }
  void OnTraversalError(Common::TraversalClient::FailureReason) override {}
  void OnTraversalStateChanged(Common::TraversalClient::State) override {}
  void OnGameStartAborted() override { m_start_aborted = true; }
  void OnGolferChanged(bool, const std::string&) override {}
  void OnTtlDetermined(u8) override {}
  bool IsRecording() override { return false; }
  std::shared_ptr<const UICommon::GameFile>
  FindGameFile(const NetPlay::SyncIdentifier& sync_identifier,
               NetPlay::SyncIdentifierComparison* found) override;
  std::string FindGBARomPath(const std::array<u8, 20>&, std::string_view, int) override
  {
    return {};
  }
  void ShowGameDigestDialog(const std::string&) override {}
  void SetGameDigestProgress(int, int) override {}
  void SetGameDigestResult(int, const std::string&) override {}
  void AbortGameDigest() override {}
  void OnIndexAdded(bool, std::string) override {}
  void OnIndexRefreshFailed(std::string) override {}
  void ShowChunkedProgressDialog(const std::string& title, u64 size,
                                 std::span<const int>) override
  {
    INFO_LOG_FMT(NETPLAY, "Orca netplay: sending {} ({} bytes)", title, size);
    m_saves_sending = true;
  }
  void HideChunkedProgressDialog() override { m_saves_sending = false; }
  void SetChunkedProgress(int, u64) override {}
  void SetHostWiiSyncData(std::vector<u64> titles, std::string redirect_folder) override;

  void End(std::string reason)
  {
    std::lock_guard lock(m_lock);
    if (m_end_reason.empty())
      m_end_reason = std::move(reason);
  }

  Driver& m_driver;
  std::mutex m_lock;
  std::optional<std::pair<std::string, std::unique_ptr<BootSessionData>>> m_pending_boot;
  std::string m_end_reason;
  // The last connection error's text (NetPlayClient's English message), for the joiner's refusal lines.
  std::string m_last_error;
  std::atomic<bool> m_players_changed{false};
  std::atomic<bool> m_start_message{false};
  std::atomic<bool> m_start_aborted{false};
  std::atomic<bool> m_stop_requested{false};
  std::atomic<bool> m_saves_sending{false};
  std::atomic<int> m_buffer{-1};
  std::atomic<u32> m_desync_frame{0};
  std::atomic<bool> m_desynced{false};
};

class Driver
{
public:
  Driver(Platform& platform, std::shared_ptr<const UICommon::GameFile> game, BootFn boot)
      : m_platform(platform), m_game(std::move(game)), m_boot(std::move(boot)), m_ui(*this),
        m_opened_at(Clock::now())
  {
  }

  bool Open()
  {
    Orca::Net::RoomOptions options;
    options.netplay = true;
    options.compatibility = CompatibilityKey(*m_game);
    std::string id = m_game->GetGameID();
    Common::ToLower(&id);
    options.mode = "np-" + id;
    options.joining = Orca::GetEnv("ORCA_JOIN") == "1";
    options.room_code = Orca::GetEnv("ORCA_ROOM");
    if (!Orca::GetEnv("ORCA_NAME").empty())
      options.player_name = Orca::GetEnv("ORCA_NAME").substr(0, 32);
    m_name = options.player_name;
    // The host starts at once, alone, unless told to wait for more players (0: only the app's
    // `netplay start`). Friends who come later join the running game (BeginRejoin).
    const std::string autostart = Orca::GetEnv("ORCA_NETPLAY_AUTOSTART");
    m_autostart = options.joining ? 0 : 1;
    if (!autostart.empty())
      TryParse(autostart, &m_autostart);
    const std::string buffer = Orca::GetEnv("ORCA_NETPLAY_BUFFER");
    if (!buffer.empty() && buffer != "auto")
    {
      int value = 0;
      if (TryParse(buffer, &value) && value >= 0 && value <= 64)
        m_fixed_buffer = value;
    }
    NOTICE_LOG_FMT(NETPLAY, "Orca netplay: room mode {}, compatibility {}, {}", options.mode,
                   options.compatibility, options.joining ? "joining" : "hosting");
    m_room = std::make_shared<Orca::Net::YouGameRoom>(std::move(options));
    return true;
  }

  void Pass()
  {
    const auto now = Clock::now();
    if (m_ended)
      return;
    std::string end_reason;
    {
      std::lock_guard lock(m_ui.m_lock);
      end_reason = m_ui.m_end_reason;
    }
    // Core::Stop can dispatch jobs. Never hold the UI lock across it.
    if (!end_reason.empty())
      return Finish(end_reason);
    if (m_joining && Orca::Netplay::JoinStateRefused())
      return Finish("refused_state");
    const auto state = m_room->GetState();
    if (state == Orca::Net::RoomState::Ended)
    {
      const std::string code = m_room->ErrorCode();
      return Finish(code.empty() ? "room" : "room " + code);
    }
    if (state != Orca::Net::RoomState::Waiting)
      return;

    if (!m_announced && !m_room->Code().empty())
    {
      if (const auto joining = m_room->Joining())
      {
        m_announced = true;
        m_joining = *joining;
        Line(fmt::format("lobby {} {}", m_room->Code(), m_joining ? "join" : "host"));
        m_joined_at = now;
      }
    }
    if (!m_announced)
      return;

    for (const auto& event : m_room->TakePeerEvents())
    {
      if (event.kind == Orca::Net::PeerEvent::Kind::Arrived && event.host)
        m_host_seat = event.seat;
      // A friend arrives while the host plays: the game restarts for both from where it is.
      if (event.kind == Orca::Net::PeerEvent::Kind::Arrived && !event.host && m_server &&
          m_booted && m_rejoin == Rejoin::None)
      {
        m_rejoin_pending = true;
        m_rejoin_pending_since = now;
      }
      if (event.kind == Orca::Net::PeerEvent::Kind::Left && event.seat == m_host_seat &&
          !m_booted)
      {
        return Finish("host_left");
      }
    }

    if (!m_client)
    {
      if (!m_joining)
        StartHost();
      else if (m_host_seat >= 0 && now - m_joined_at <= CONNECT_GRACE * 3)
        StartJoin();
      else if (now - m_joined_at > CONNECT_GRACE * 3)
        return Finish(m_host_seat >= 0 ? "connect" : "no_host");
      return;
    }

    if (m_ui.m_players_changed.exchange(false))
      ReportPlayers();
    if (const int buffer = m_ui.m_buffer.exchange(-1); buffer >= 0)
      Line(fmt::format("buffer {}", buffer));
    FollowPings(now);
    DropGoneFriends(now);
    if (m_ui.m_desynced.exchange(false))
      Line(fmt::format("desync {}", m_ui.m_desync_frame.load()));
    // In the log only (no line for the app): the game's frame count every 10 s, so a test can see play advance.
    if (m_booted && now - m_frame_logged_at >= std::chrono::seconds(10))
    {
      m_frame_logged_at = now;
      NOTICE_LOG_FMT(NETPLAY, "Orca netplay: frame {}", Core::System::GetInstance().GetMovie().GetCurrentFrame());
    }
    if (m_ui.m_start_aborted.exchange(false))
    {
      Line("start_aborted");
      if (m_rejoin == Rejoin::Starting)
        RetryRejoin();
    }
    // The save that starts a rejoin pauses the core, which waits for the CPU thread; a CPU thread waiting on a
    // player's input (one whose Orca just stopped: up to ORCA_PEER_TIMEOUT, until NetPlay drops them and their
    // controllers go idle) would hang this thread, the one that owns the window and says `orca alive`, and the app
    // kills a quiet Orca after 10 s. So the rejoin starts on a pass where the CPU thread is not waiting.
    if (m_rejoin_pending && m_rejoin == Rejoin::None)
    {
      if (!m_server || !m_booted)
      {
        m_rejoin_pending = false;
      }
      else if (!Orca::Netplay::SavesQuiet() || Core::WiiSaveOpen())
      {
        // Never stop the game in the middle of a save. The friend can try again.
        if (now - m_rejoin_pending_since > SAVE_WAIT)
        {
          m_rejoin_pending = false;
          NOTICE_LOG_FMT(NETPLAY, "Orca netplay: the game kept saving, so the friend was turned away");
          Line("join_failed save");
        }
      }
      else if (!m_client->OrcaWaitingForInput())
      {
        m_rejoin_pending = false;
        BeginRejoin(now);
      }
      else if (!m_rejoin_waiting_logged)
      {
        m_rejoin_waiting_logged = true;
        NOTICE_LOG_FMT(NETPLAY, "Orca netplay: a friend arrived; the join waits for the game's input");
      }
    }
    if (m_rejoin != Rejoin::None)
      StepRejoin(now);
    if (m_ended)
      return;

    // The host starts when the app says so, or by itself once enough players are in.
    if (m_server && !m_start_requested && m_rejoin == Rejoin::None && m_autostart > 0 &&
        static_cast<int>(m_client->GetPlayers().size()) >= m_autostart)
    {
      RequestStart();
    }

    // Every player's client hears the start; it boots from here, on the main thread.
    // (Not while a game is still stopping for a rejoin: the start waits for that.)
    if (!m_booted && m_ui.m_start_message.exchange(false))
      m_client->StartGame(m_game->GetFilePath());

    std::optional<std::pair<std::string, std::unique_ptr<BootSessionData>>> pending;
    {
      std::lock_guard lock(m_ui.m_lock);
      pending.swap(m_ui.m_pending_boot);
    }
    if (pending && !m_booted)
    {
      m_booted = true;
      const bool from_state = pending->second->GetSavestatePath().has_value();
      Line("start");
      // How long joining took, in ms: for the host from the friend's arrival, for a joiner from
      // its own launch.
      if (m_rejoin == Rejoin::Starting)
        Line(fmt::format("join_ms {} host", Ms(now - m_join_t0)));
      else if (m_joining && !m_following)
        Line(fmt::format("join_ms {} {}", Ms(now - m_opened_at), from_state ? "state" : "fresh"));
      m_rejoin = Rejoin::None;
      Orca::Netplay::SetJoinStop(false);
      m_following = false;
      m_rejoin_tries = 0;
      auto boot = BootParameters::GenerateFromFile(pending->first, std::move(*pending->second));
      if (!boot || !m_boot(std::move(boot)))
        return Finish("boot");
      // While the game runs, NetPlay turns new players away: hold their datagrams until a rejoin.
      if (m_server && m_tunnel)
        m_tunnel->HoldNewSeats(true);
    }
    if (m_ui.m_stop_requested.exchange(false) && m_booted)
    {
      // A rejoin stops only the game: the host's own, or (for the other players) the host stopping
      // everyone's to let a new player in. Only the host stops a game, and it never does so but
      // for a rejoin; a host that leaves ends this player's NetPlay instead.
      if (m_rejoin == Rejoin::Stopping || !m_server)
      {
        if (!m_server)
        {
          m_following = true;
          Line("join_pause");
        }
        Core::Stop(Core::System::GetInstance());
      }
      else
      {
        Orca::Netplay::RequestHostQuit();
        m_platform.Stop();
      }
    }
    if (m_following && m_booted &&
        Core::GetState(Core::System::GetInstance()) == Core::State::Uninitialized)
    {
      m_booted = false;
    }
  }

  bool Restarting() const { return m_rejoin != Rejoin::None || m_following; }

  bool Command(const std::string& line)
  {
    std::istringstream in(line);
    std::string cmd, word;
    in >> cmd;
    if (cmd != "netplay")
      return false;
    in >> word;
    if (word == "start")
    {
      if (m_server && !m_start_requested)
        RequestStart();
      else
        Line("start_refused");
    }
    else if (word == "buffer")
    {
      std::string value;
      in >> value;
      int n = 0;
      if (value == "auto")
        m_fixed_buffer.reset();
      else if (TryParse(value, &n) && n >= 0 && n <= 64)
        m_fixed_buffer = n;
      if (m_server)
        SetBuffer(m_fixed_buffer ? *m_fixed_buffer : AutoBuffer());
    }
    else if (word == "leave")
    {
      // The app may send leave before quit, in a separate main-loop pass.
      Finish("left");
    }
    return true;
  }

  void Shutdown()
  {
    m_client.reset();
    Orca::Netplay::SetSaveHost(nullptr);
    m_server.reset();
    m_tunnel.reset();
    // The others hear this player go now; the room's thread finishes its goodbye as it closes.
    if (m_room)
      m_room->Leave();
    m_room.reset();
  }

  bool Hosting() const { return m_server != nullptr; }
  std::shared_ptr<const UICommon::GameFile> Game() const { return m_game; }
  NetPlay::NetPlayClient* Client() const { return m_client.get(); }

private:
  void StartHost()
  {
    Config::SetCurrent(Config::NETPLAY_USE_UPNP, false);
    Config::SetCurrent(Config::NETPLAY_ENABLE_QOS, false);
    Config::SetCurrent(Config::NETPLAY_USE_INDEX, false);
    Config::SetCurrent(Config::NETPLAY_SAVEDATA_LOAD, true);
    Config::SetCurrent(Config::NETPLAY_SAVEDATA_WRITE, false);
    Config::SetCurrent(Config::NETPLAY_SAVEDATA_SYNC_ALL_WII, false);
    Config::SetCurrent(Config::NETPLAY_SYNC_CODES, true);
    Config::SetCurrent(Config::NETPLAY_RECORD_INPUTS, false);
    Config::SetCurrent(Config::NETPLAY_STRICT_SETTINGS_SYNC, false);
    Config::SetCurrent(Config::NETPLAY_NETWORK_MODE, std::string("fixeddelay"));
    m_server = std::make_unique<NetPlay::NetPlayServer>(0, false, &m_ui,
                                                        NetPlay::NetTraversalConfig{});
    if (!m_server->is_connected)
      return Finish("server");
    const u16 port = m_server->GetPort();
    Core::TitleDatabase titles;
    m_server->ChangeGame(m_game->GetSyncIdentifier(), m_game->GetNetPlayName(titles));
    m_server->SetHostInputAuthority(false);
    if (m_game->GetPlatform() == DiscIO::Platform::GameCubeDisc ||
        Orca::Netplay::SoloSaveTitle(m_game->GetTitleID()))
      Orca::Netplay::SetSaveHost(&m_server->Guests(), Line);
    SetBuffer(m_fixed_buffer ? *m_fixed_buffer : 2);
    m_tunnel = std::make_unique<Tunnel>(m_room, true, port, -1);
    if (!m_tunnel->Ok())
      return Finish("tunnel");
    NOTICE_LOG_FMT(NETPLAY, "Orca netplay: hosting on 127.0.0.1:{}", port);
    Connect(port);
  }

  void StartJoin()
  {
    // The tunnel first: the client's constructor waits for the host's answer through it.
    if (!m_tunnel)
      m_tunnel = std::make_unique<Tunnel>(m_room, false, 0, m_host_seat);
    if (!m_tunnel->Ok())
      return Finish("tunnel");
    Connect(m_tunnel->StandInPort());
  }

  void Connect(u16 port)
  {
    m_client = std::make_unique<NetPlay::NetPlayClient>("127.0.0.1", port, &m_ui, m_name,
                                                        NetPlay::NetTraversalConfig{});
    if (!m_client->IsConnected())
    {
      const bool running = m_client->IsWaitingForGameStop();
      m_client.reset();
      // A joiner tries again (Pass, until CONNECT_GRACE * 3): a host in a game takes a moment to
      // stop it for them.
      if (!m_joining)
        return Finish("connect");
      std::string why;
      {
        std::lock_guard lock(m_ui.m_lock);
        m_ui.m_end_reason.clear();
        why = std::exchange(m_ui.m_last_error, {});
      }
      // The page hears at once why the join is waiting or failed (`join_waiting <why>`, then
      // `ended refused_<why>`), instead of nothing until the give-up.
      const std::string code = running                                            ? "running" :
                               why.find("is full") != std::string::npos           ? "full" :
                               why.find("version") != std::string::npos           ? "version" :
                               why.find("Nickname") != std::string::npos          ? "name" :
                               why.find("communicate") != std::string::npos       ? "no_answer" :
                                                                                     "other";
      if (code != "running" && code != "no_answer")
        return Finish("refused_" + code);
      const auto now = Clock::now();
      if (code == "running")
      {
        if (m_running_since == Clock::time_point{})
          m_running_since = now;
        else if (now - m_running_since > RUNNING_GIVE_UP)
          return Finish("refused_running");
      }
      if (code != m_join_waiting)
      {
        m_join_waiting = code;
        Line("join_waiting " + code);
      }
      return;
    }
    m_join_waiting.clear();
    ReportPlayers();
  }

  static long long Ms(Clock::duration d)
  {
    return std::chrono::duration_cast<std::chrono::milliseconds>(d).count();
  }

  // Host, a friend arriving mid-game: save the state now; StepRejoin stops the game once it is
  // written, lets the friend in and starts both players from it.
  void BeginRejoin(Clock::time_point now)
  {
    m_rejoin_waiting_logged = false;
    m_join_t0 = now;
    Line("join_pause");
    const std::string dir = File::GetUserPath(D_STATESAVES_IDX);
    m_state_path = dir + "orca-join-host.sav";
    File::CreateFullPath(dir);
    if (File::Exists(m_state_path))
      File::Delete(m_state_path);
    m_players_at_pause = static_cast<int>(m_client->GetPlayers().size());
    // zstd packs the raw state for the joiner; level 0 keeps the LZ4 file and LZO transport.
    // The restarted game reads its save from the host's own storage, not from the state. So the save goes back in
    // the same pause. If that fails there is no state, the friend is turned away and the game goes on.
    State::SaveAs(Core::System::GetInstance(), m_state_path, Orca::Netplay::JoinZstdLevel() == 0, [] {
      return Core::KeepSavesForJoin(Core::System::GetInstance());
    });
    m_rejoin = Rejoin::Saving;
    m_rejoin_since = now;
  }

  void StepRejoin(Clock::time_point now)
  {
    auto& system = Core::System::GetInstance();
    switch (m_rejoin.load())
    {
    case Rejoin::Saving:
      if (!State::SavesDone())
      {
        if (now - m_rejoin_since > std::chrono::seconds(15))
        {
          // The friend is turned away; the game goes on.
          Line("join_failed save");
          m_rejoin = Rejoin::None;
        }
        return;
      }
      if (!File::Exists(m_state_path))
      {
        Line("join_failed save");
        m_rejoin = Rejoin::None;
        return;
      }
      Line(fmt::format("join_saved {} {}", Ms(now - m_join_t0), File::GetSize(m_state_path)));
      m_server->Guests().AdmitGuest();
      Orca::Netplay::SetJoinStop(true);
      m_rejoin = Rejoin::Stopping;
      m_rejoin_since = now;
      // The server tells every player to stop; UI::StopGame then stops this core (Pass).
      m_client->RequestStopGame();
      return;
    case Rejoin::Stopping:
      if (Core::GetState(system) != Core::State::Uninitialized)
      {
        if (now - m_rejoin_since > std::chrono::seconds(15))
          Finish("join_stop");
        return;
      }
      m_booted = false;
      m_start_requested = false;
      m_rejoin = Rejoin::Waiting;
      m_rejoin_since = now;
      m_tunnel->HoldNewSeats(false);
      Line(fmt::format("join_stopped {}", Ms(now - m_join_t0)));
      return;
    case Rejoin::Waiting:
    {
      // Everyone boots from the saved state: the friend if they made it in, else the host alone.
      const int players = static_cast<int>(m_client->GetPlayers().size());
      const bool joined = players > m_players_at_pause;
      if (!joined && now - m_rejoin_since < JOIN_WAIT)
        return;
      if (!joined)
        Line("join_timeout");
      m_client->SetJoinStatePath(m_state_path);
      // The server sends it with the saves, which it syncs only with someone to send them to.
      if (players > 1)
        m_server->SetJoinState(m_state_path);
      m_rejoin = Rejoin::Starting;
      RequestStart();
      if (!m_start_requested)
        RetryRejoin();
      return;
    }
    default:
      return;
    }
  }

  // The start from the saved state failed (a player's sync, say): try again, then give up.
  void RetryRejoin()
  {
    if (++m_rejoin_tries > 2)
      return Finish("join_failed");
    m_start_requested = false;
    m_rejoin = Rejoin::Waiting;
    m_rejoin_since = Clock::now() - JOIN_WAIT;
    m_players_at_pause = 0;
  }

  int AutoBuffer() const
  {
    u32 ping = 0;
    if (m_client)
    {
      for (const NetPlay::Player* player : m_client->GetPlayers())
        ping = std::max(ping, player->ping);
    }
    return std::clamp(static_cast<int>(std::ceil(ping / FRAME_MS)) + 1, 2, 20);
  }

  // Host, game running: drop each friend the room marks away whose datagrams stopped (AWAY_DROP_QUIET). Their
  // controllers go idle and the game goes on, as after ORCA_PEER_TIMEOUT; coming back is the mid-game join as before.
  void DropGoneFriends(Clock::time_point now)
  {
    if (!m_server || !m_tunnel || !m_booted || m_rejoin != Rejoin::None)
      return;
    for (const auto& [seat, port, last] : m_tunnel->Seats())
    {
      if (const auto dropped = m_dropped_at.find(seat); dropped != m_dropped_at.end())
      {
        if (last <= dropped->second)
          continue;
        m_dropped_at.erase(dropped);  // they came back; a later loss drops them again
      }
      if (now - last < AWAY_DROP_QUIET || !m_room->PeerAway(seat))
        continue;
      Line(fmt::format("drop_away seat {} quiet_ms {}", seat, Ms(now - last)));
      m_server->DropOrcaPeerAtPort(port);
      m_dropped_at[seat] = now;
    }
  }

  void SetBuffer(int buffer)
  {
    m_set_buffer = buffer;
    m_buffer_low_since.reset();
    m_server->AdjustPadBufferSize(buffer);
  }

  // The host, while its game runs on the auto buffer: a player whose ping needs more frames gets
  // them now; a lower need waits BUFFER_LOWER_AFTER, so a ping wobble doesn't change it each time.
  void FollowPings(Clock::time_point now)
  {
    if (!m_server || !m_booted || m_fixed_buffer || m_rejoin != Rejoin::None ||
        now - m_buffer_checked_at < BUFFER_CHECK)
    {
      return;
    }
    m_buffer_checked_at = now;
    const int want = AutoBuffer();
    if (want > m_set_buffer)
      return SetBuffer(want);
    if (want >= m_set_buffer - 1)
    {
      m_buffer_low_since.reset();
      return;
    }
    if (!m_buffer_low_since)
      m_buffer_low_since = now;
    else if (now - *m_buffer_low_since >= BUFFER_LOWER_AFTER)
      SetBuffer(want);
  }

  void RequestStart()
  {
    m_start_requested = true;
    SetBuffer(m_fixed_buffer ? *m_fixed_buffer : AutoBuffer());
    if (!m_server->RequestStartGame())
    {
      m_start_requested = false;
      Line("start_refused");
    }
  }

  void ReportPlayers()
  {
    // The count is a lobby line: once a game runs (or a friend is joining it), the page shows no lobby.
    if (!m_client || m_booted || m_rejoin.load() != Rejoin::None)
      return;
    // NetPlay refreshes its player list on every ping too: the line says only a change in the count.
    const int players = static_cast<int>(m_client->GetPlayers().size());
    if (players == m_reported_players)
      return;
    m_reported_players = players;
    Line(fmt::format("players {}", players));
  }

  void Finish(const std::string& reason)
  {
    if (m_ended)
      return;
    m_ended = true;
    // Finish is terminal, unlike a normal stop to let a friend join.
    if (Orca::Netplay::RequestHostQuit())
      Core::Stop(Core::System::GetInstance());
    Line("ended " + reason);
    m_platform.Stop();
  }

  Platform& m_platform;
  std::shared_ptr<const UICommon::GameFile> m_game;
  BootFn m_boot;
  UI m_ui;
  std::shared_ptr<Orca::Net::YouGameRoom> m_room;
  std::unique_ptr<NetPlay::NetPlayServer> m_server;
  std::unique_ptr<NetPlay::NetPlayClient> m_client;
  std::unique_ptr<Tunnel> m_tunnel;
  std::string m_name = "Player";
  bool m_announced = false;
  bool m_joining = false;
  bool m_booted = false;
  bool m_ended = false;
  bool m_start_requested = false;
  int m_host_seat = -1;
  int m_reported_players = -1;
  Clock::time_point m_frame_logged_at{};
  int m_autostart = 0;
  std::optional<int> m_fixed_buffer;
  int m_set_buffer = 2;
  Clock::time_point m_buffer_checked_at{};
  std::optional<Clock::time_point> m_buffer_low_since;
  // DropGoneFriends: seats dropped, and when.
  std::map<int, Clock::time_point> m_dropped_at;
  Clock::time_point m_joined_at{};
  // Joiner: the last `join_waiting` reason sent, and since when the host has answered "the game is running".
  std::string m_join_waiting;
  Clock::time_point m_running_since{};
  enum class Rejoin
  {
    None,
    Saving,
    Stopping,
    Waiting,
    Starting
  };
  std::atomic<Rejoin> m_rejoin{Rejoin::None};
  // A friend arrived mid-game; the rejoin starts once the CPU thread isn't waiting on input (Pass).
  Clock::time_point m_rejoin_pending_since{};
  bool m_rejoin_pending = false;
  bool m_rejoin_waiting_logged = false;
  // Not the host: the host stopped the game to let a player in, and starts it again.
  std::atomic<bool> m_following{false};
  int m_rejoin_tries = 0;
  int m_players_at_pause = 0;
  Clock::time_point m_join_t0{};
  Clock::time_point m_rejoin_since{};
  Clock::time_point m_opened_at{};
  std::string m_state_path;
};

std::unique_ptr<Driver> s_driver;

void UI::BootGame(const std::string& filename, std::unique_ptr<BootSessionData> boot_session_data)
{
  std::lock_guard lock(m_lock);
  m_pending_boot.emplace(filename, std::move(boot_session_data));
}

void UI::StopGame()
{
  m_stop_requested = true;
}

bool UI::IsHosting() const
{
  return m_driver.Hosting();
}

void UI::OnDesync(u32 frame, const std::string& player)
{
  WARN_LOG_FMT(NETPLAY, "Orca netplay: desync at frame {} ({})", frame, player);
  m_desync_frame = frame;
  m_desynced = true;
}

std::shared_ptr<const UICommon::GameFile>
UI::FindGameFile(const NetPlay::SyncIdentifier& sync_identifier,
                 NetPlay::SyncIdentifierComparison* found)
{
  const auto game = m_driver.Game();
  const auto comparison = game->CompareSyncIdentifier(sync_identifier);
  if (found)
    *found = comparison;
  return comparison == NetPlay::SyncIdentifierComparison::SameGame ? game : nullptr;
}

void UI::SetHostWiiSyncData(std::vector<u64> titles, std::string redirect_folder)
{
  if (auto* client = m_driver.Client())
    client->SetWiiSyncData(nullptr, std::move(titles), std::move(redirect_folder));
}
}  // namespace

bool Begin(Platform& platform, const std::string& disc, BootFn boot)
{
  auto game = std::make_shared<UICommon::GameFile>(disc);
  if (!game->IsValid())
  {
    Embed::Out("error YG Dolphin couldn't read the game for netplay");
    return false;
  }
  enet_initialize();
  // The app's controllers, as in a session (never the session's in-game UI).
  Orca::UX::StartControllerStreamFromEnvironment();
  s_driver = std::make_unique<Driver>(platform, std::move(game), std::move(boot));
  if (!s_driver->Open())
  {
    s_driver.reset();
    return false;
  }
  platform.SetNetplayHooks(
      [] {
        if (s_driver)
          s_driver->Pass();
      },
      [](const std::string& line) { return s_driver && s_driver->Command(line); });
  return true;
}

bool Restarting()
{
  return s_driver && s_driver->Restarting();
}

void End()
{
  if (!s_driver)
    return;
  s_driver->Shutdown();
  s_driver.reset();
}
}  // namespace OrcaNetplay
