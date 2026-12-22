// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BrawlOnline/OrcaLink.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <enet/enet.h>
#include <fmt/format.h>
#include <picojson.h>
#include <xxh3.h>
#include <zstd.h>

#include "BrawlOnline/Online/Matchmaking.h"
#include "BrawlOnline/Online/OnlineClient.h"
#include "BrawlOnline/Online/OnlineSession.h"
#include "Common/Logging/Log.h"
#include "Common/StringUtil.h"
#include "Common/Version.h"
#include "Core/Orca/BrawlOnline/BoMode.h"
#include "Core/Orca/BrawlOnline/YgRoomLink.h"
#include "Core/Orca/Engine/MatchTypes.h"
#include "Core/Orca/Games/Brawl/Results.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Reboot.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/Session/Session.h"
#include "Core/Orca/Session/YouGameRoom.h"
#include "Core/Rollback/LinkSession.h"
#include "Core/WiiRoot.h"

namespace Orca::BoMode
{
namespace
{
// Control messages (JSON, reliable) and session packets (unsequenced).
constexpr u8 CONTROL_CHANNEL = 0;
constexpr u8 SESSION_CHANNEL = 1;
// How long each step of the hand-off waits for the other side.
struct Waits
{
  std::chrono::milliseconds hello;
  // Seat 0 reads its save before it answers; the save itself may take a while on a slow link.
  std::chrono::milliseconds save_header;
  std::chrono::milliseconds save;
};
constexpr Waits ENET_WAITS{std::chrono::seconds(5), std::chrono::seconds(20),
                           std::chrono::seconds(120)};
// The room relays at most about 150 KB of save a second (YgRoomLink's 200 KB budget, base64), and
// the two players reach the room a moment apart.
constexpr Waits ROOM_WAITS{std::chrono::seconds(15), std::chrono::seconds(30),
                           std::chrono::seconds(600)};
// Bounds on a received save, checked before anything is unpacked.
constexpr u64 SAVE_MAX_BYTES = 64ull << 20;
constexpr u32 SAVE_MAX_FILES = 4096;
constexpr u32 SAVE_MAX_NAME = 255;

// A session setting: ORCA_BO_SESSION_<name> (what the packaging sets), else the test switch it
// was, ORCA_TEST_BO_SESSION_<name>.
std::string SessionSetting(const char* name)
{
  const std::string setting = std::string("ORCA_BO_SESSION_") + name;
  std::string value = Orca::GetEnv(setting.c_str());
  if (!value.empty())
    return value;
  const std::string test = std::string("ORCA_TEST_BO_SESSION_") + name;
  return Orca::GetEnv(test.c_str());
}

// A path with forward slashes, for comparing two spellings of one file.
std::string SlashPath(std::string path)
{
  std::replace(path.begin(), path.end(), '\\', '/');
  return path;
}

int EnvInt(const char* name, int fallback)
{
  const std::string value = Orca::GetEnv(name);
  if (value.empty())
    return fallback;
  char* end = nullptr;
  const long n = std::strtol(value.c_str(), &end, 10);
  return end && *end == '\0' && n >= 0 && n <= 3600 ? static_cast<int>(n) : fallback;
}

std::string ControlMessage(picojson::object message)
{
  return picojson::value(std::move(message)).serialize();
}

std::optional<picojson::object> ParseControl(const std::string& text)
{
  picojson::value value;
  if (!picojson::parse(value, text).empty() || !value.is<picojson::object>())
    return std::nullopt;
  return value.get<picojson::object>();
}

std::string Field(const picojson::object& message, const char* key)
{
  const auto it = message.find(key);
  return it != message.end() && it->second.is<std::string>() ? it->second.get<std::string>() :
                                                                std::string();
}

// A save as bytes: the file count, then each file's name and data, each led by its u32 size
// (little-endian).
std::string PackSave(const Orca::SaveFiles& files)
{
  std::string raw;
  const auto put = [&raw](u32 n) {
    for (int i = 0; i < 4; ++i)
      raw.push_back(static_cast<char>((n >> (8 * i)) & 0xff));
  };
  put(static_cast<u32>(files.size()));
  for (const auto& [name, data] : files)
  {
    put(static_cast<u32>(name.size()));
    raw += name;
    put(static_cast<u32>(data.size()));
    raw.append(reinterpret_cast<const char*>(data.data()), data.size());
  }
  return raw;
}

// A file name inside the save's data folder: no empty parts, no "." or "..", no backslash.
bool SaveNameOk(const std::string& name)
{
  if (name.empty() || name.size() > SAVE_MAX_NAME || name.find('\\') != std::string::npos ||
      name.find('\0') != std::string::npos)
  {
    return false;
  }
  std::size_t start = 0;
  while (start <= name.size())
  {
    const std::size_t end = std::min(name.find('/', start), name.size());
    const std::string part = name.substr(start, end - start);
    if (part.empty() || part == "." || part == "..")
      return false;
    start = end + 1;
  }
  return true;
}

std::optional<Orca::SaveFiles> UnpackSave(const std::string& raw)
{
  std::size_t at = 0;
  const auto get = [&](u32* n) {
    if (raw.size() - at < 4)
      return false;
    *n = 0;
    for (int i = 0; i < 4; ++i)
      *n |= static_cast<u32>(static_cast<u8>(raw[at + i])) << (8 * i);
    at += 4;
    return true;
  };
  u32 count = 0;
  if (!get(&count) || count > SAVE_MAX_FILES)
    return std::nullopt;
  Orca::SaveFiles files;
  for (u32 i = 0; i < count; ++i)
  {
    u32 size = 0;
    if (!get(&size) || size > raw.size() - at)
      return std::nullopt;
    std::string name = raw.substr(at, size);
    at += size;
    if (!SaveNameOk(name) || !get(&size) || size > raw.size() - at)
      return std::nullopt;
    std::vector<u8> data(size);
    if (size != 0)
      std::memcpy(data.data(), raw.data() + at, size);
    at += size;
    files.emplace_back(std::move(name), std::move(data));
  }
  if (at != raw.size())
    return std::nullopt;
  return files;
}

// One ENet connection to the other player, serviced by its own thread so the connection stays up
// while the window boots again. Every ENet call is made on that thread.
class EnetLink final : public PeerLink
{
public:
  EnetLink(::Online::P2PLink::HostPtr host, ENetPeer* peer)
      : m_host(std::move(host)), m_peer(peer),
        m_channels(static_cast<u8>(std::max<std::size_t>(peer->channelCount, 1)))
  {
    m_thread = std::thread([this] { Run(); });
  }

  ~EnetLink() override
  {
    m_stop.store(true);
    if (m_thread.joinable())
      m_thread.join();
  }

  EnetLink(const EnetLink&) = delete;
  EnetLink& operator=(const EnetLink&) = delete;

  void Send(u8 channel, std::string data, bool reliable)
  {
    std::lock_guard lock(m_mutex);
    m_outgoing.push_back({Channel(channel), std::move(data), reliable});
  }

  std::vector<std::string> Take(u8 channel)
  {
    std::lock_guard lock(m_mutex);
    std::vector<std::string> taken;
    std::deque<Message> kept;
    for (Message& message : m_incoming)
    {
      if (message.channel == Channel(channel))
        taken.push_back(std::move(message.data));
      else
        kept.push_back(std::move(message));
    }
    m_incoming = std::move(kept);
    return taken;
  }

  void SendControl(std::string message) override
  {
    Send(CONTROL_CHANNEL, std::move(message), true);
  }
  void SendSession(std::string packet) override
  {
    Send(SESSION_CHANNEL, std::move(packet), false);
  }
  std::vector<std::string> TakeControl() override { return Take(CONTROL_CHANNEL); }
  std::vector<std::string> TakeSession() override { return Take(SESSION_CHANNEL); }
  bool ControlWaiting() const override { return Waiting(CONTROL_CHANNEL); }

  // Waits up to `timeout` for a control message.
  std::optional<std::string> WaitControl(std::chrono::milliseconds timeout) override
  {
    std::unique_lock lock(m_mutex);
    std::optional<std::string> found;
    m_arrived.wait_for(lock, timeout, [&] {
      const auto it = std::ranges::find_if(
          m_incoming, [&](const Message& m) { return m.channel == Channel(CONTROL_CHANNEL); });
      if (it == m_incoming.end())
        return !m_connected.load();
      found = std::move(it->data);
      m_incoming.erase(it);
      return true;
    });
    return found;
  }

  bool Connected() const override { return m_connected.load(); }

  // A message on `channel` is waiting to be taken.
  bool Waiting(u8 channel) const
  {
    std::lock_guard lock(m_mutex);
    return std::ranges::any_of(m_incoming,
                               [&](const Message& m) { return m.channel == Channel(channel); });
  }

private:
  struct Message
  {
    u8 channel;
    std::string data;
    bool reliable;
  };

  // A peer made with fewer channels gets everything on its last one.
  u8 Channel(u8 channel) const { return std::min<u8>(channel, m_channels - 1); }

  void Run()
  {
    ENetHost* const host = m_host.get();
    while (!m_stop.load())
    {
      Flush();
      ENetEvent event;
      while (enet_host_service(host, &event, 1) > 0)
      {
        if (event.type == ENET_EVENT_TYPE_RECEIVE)
        {
          if (event.peer == m_peer)
          {
            std::lock_guard lock(m_mutex);
            m_incoming.push_back(
                {event.channelID,
                 std::string(reinterpret_cast<const char*>(event.packet->data),
                             event.packet->dataLength),
                 false});
          }
          enet_packet_destroy(event.packet);
          m_arrived.notify_all();
        }
        else if (event.type == ENET_EVENT_TYPE_DISCONNECT && event.peer == m_peer)
        {
          m_connected.store(false);
          m_arrived.notify_all();
        }
      }
    }
    // Whatever is queued (a "bye") goes ahead of the disconnect, which waits briefly for its
    // answer.
    Flush();
    if (m_connected.load())
    {
      enet_peer_disconnect(m_peer, 0);
      const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
      ENetEvent event;
      while (std::chrono::steady_clock::now() < until && enet_host_service(host, &event, 10) >= 0)
      {
        if (event.type == ENET_EVENT_TYPE_RECEIVE)
          enet_packet_destroy(event.packet);
        else if (event.type == ENET_EVENT_TYPE_DISCONNECT)
          break;
      }
      enet_peer_reset(m_peer);
    }
  }

  void Flush()
  {
    std::deque<Message> outgoing;
    {
      std::lock_guard lock(m_mutex);
      outgoing.swap(m_outgoing);
    }
    if (outgoing.empty() || !m_connected.load())
      return;
    for (const Message& message : outgoing)
    {
      ENetPacket* packet = enet_packet_create(
          message.data.data(), message.data.size(),
          message.reliable ? ENET_PACKET_FLAG_RELIABLE : ENET_PACKET_FLAG_UNSEQUENCED);
      if (packet && enet_peer_send(m_peer, message.channel, packet) != 0)
        enet_packet_destroy(packet);
    }
    enet_host_flush(m_host.get());
  }

  ::Online::P2PLink::HostPtr m_host;
  ENetPeer* const m_peer;
  const u8 m_channels;
  mutable std::mutex m_mutex;
  std::condition_variable m_arrived;
  std::deque<Message> m_outgoing;
  std::deque<Message> m_incoming;
  std::atomic<bool> m_connected{true};
  std::atomic<bool> m_stop{false};
  std::thread m_thread;
};

// The session's seed save, the same on both sides: seat 0 reads its own (the configured NAND's)
// and sends it; seat 1 takes it. Both then hand it to the session boot (Orca::SetSeedSaveFiles),
// so the session hash's save matches. An error when there is no common save.
std::optional<Orca::SaveFiles> ShareSave(PeerLink& link, bool sender, u64 title_id,
                                         const Waits& waits, std::string* error)
{
  if (sender)
  {
    const std::optional<Orca::SaveFiles> files = Core::ReadConfiguredSave(title_id);
    if (!files)
    {
      *error = "couldn't read this player's save";
      link.SendControl(ControlMessage({{"t", picojson::value("save")},
                                       {"error", picojson::value("couldn't read the save")}}));
      return std::nullopt;
    }
    const std::string raw = PackSave(*files);
    std::string zipped(ZSTD_compressBound(raw.size()), '\0');
    const std::size_t size = ZSTD_compress(zipped.data(), zipped.size(), raw.data(), raw.size(), 3);
    if (ZSTD_isError(size))
    {
      *error = "couldn't pack this player's save";
      return std::nullopt;
    }
    zipped.resize(size);
    const u64 hash = XXH3_64bits(raw.data(), raw.size());
    link.SendControl(
        ControlMessage({{"t", picojson::value("save")},
                        {"files", picojson::value(static_cast<double>(files->size()))},
                        {"raw", picojson::value(static_cast<double>(raw.size()))},
                        {"packed", picojson::value(static_cast<double>(size))},
                        {"hash", picojson::value(fmt::format("{:016x}", hash))}}));
    // Over the room this one message goes in chunks of about 8 KB (YgRoomLink).
    link.SendControl(std::move(zipped));
    NOTICE_LOG_FMT(BRAWLBACK, "BO orca session: sent this player's save: {} files, {} KB ({} KB "
                              "packed), hash {:016x}",
                   files->size(), raw.size() / 1024, size / 1024, hash);
    return files;
  }

  const std::optional<std::string> header_text = link.WaitControl(waits.save_header);
  const std::optional<picojson::object> header =
      header_text ? ParseControl(*header_text) : std::nullopt;
  if (!header || Field(*header, "t") != "save")
  {
    *error = "the other player didn't send its save";
    return std::nullopt;
  }
  if (!Field(*header, "error").empty())
  {
    *error = "the other player " + Field(*header, "error");
    return std::nullopt;
  }
  const auto number = [&](const char* key) -> u64 {
    const auto it = header->find(key);
    return it != header->end() && it->second.is<double>() && it->second.get<double>() >= 0 ?
               static_cast<u64>(it->second.get<double>()) :
               0;
  };
  const u64 raw_size = number("raw");
  if (raw_size == 0 || raw_size > SAVE_MAX_BYTES)
  {
    *error = "the other player's save is too big";
    return std::nullopt;
  }
  const std::optional<std::string> zipped = link.WaitControl(waits.save);
  if (!zipped)
  {
    *error = "the other player's save didn't arrive";
    return std::nullopt;
  }
  const unsigned long long content = ZSTD_getFrameContentSize(zipped->data(), zipped->size());
  std::string raw(raw_size, '\0');
  if (content != raw_size ||
      ZSTD_decompress(raw.data(), raw.size(), zipped->data(), zipped->size()) != raw_size)
  {
    *error = "the other player's save didn't unpack";
    return std::nullopt;
  }
  const u64 hash = XXH3_64bits(raw.data(), raw.size());
  std::optional<Orca::SaveFiles> files = UnpackSave(raw);
  if (!files || files->size() != number("files") ||
      fmt::format("{:016x}", hash) != Field(*header, "hash"))
  {
    *error = "the other player's save is malformed";
    return std::nullopt;
  }
  NOTICE_LOG_FMT(BRAWLBACK,
                 "BO orca session: took the other player's save: {} files, {} KB, hash {:016x}",
                 files->size(), raw.size() / 1024, hash);
  return files;
}

// Both sides' session hashes, compared once both are known.
struct HashCheck
{
  std::mutex mutex;
  std::string local;
  std::string remote;
  bool decided = false;

  // Returns the mismatch to end the session with, once both hashes are in.
  std::optional<std::string> Set(bool is_local, std::string key)
  {
    std::lock_guard lock(mutex);
    (is_local ? local : remote) = std::move(key);
    if (decided || local.empty() || remote.empty())
      return std::nullopt;
    decided = true;
    NOTICE_LOG_FMT(BRAWLBACK, "BO orca session: hashes local {} remote {}: {}", local, remote,
                   local == remote ? "same" : "different");
    if (local == remote)
      return std::nullopt;
    return "the two games differ (session hash " + local + " here, " + remote + " there)";
  }
};

// The session's transport: Orca's direct packets as the link's session packets. Control messages
// arriving meanwhile (the other side's hash, its goodbye) are handled here too.
class LinkTransport final : public Orca::Net::Transport
{
public:
  LinkTransport(std::shared_ptr<PeerLink> link, std::shared_ptr<HashCheck> hashes)
      : m_link(std::move(link)), m_hashes(std::move(hashes))
  {
  }

  void Send(const Orca::Net::Packet& packet) override
  {
    m_link->SendSession(Orca::Net::EncodeDirectPacket(packet));
  }

  std::vector<Orca::Net::Packet> Receive() override
  {
    for (const std::string& text : m_link->TakeControl())
    {
      const std::optional<picojson::object> message = ParseControl(text);
      if (!message)
        continue;
      const std::string type = Field(*message, "t");
      if (type == "hash")
      {
        NOTICE_LOG_FMT(BRAWLBACK, "BO orca session: the other side's hash {}, profile {}",
                       Field(*message, "key"), Field(*message, "profile"));
        if (auto mismatch = m_hashes->Set(false, Field(*message, "key")))
          ::Rollback::LinkSession::Stop(std::move(*mismatch));
      }
      else if (type == "bye")
      {
        ::Rollback::LinkSession::Stop("the other player left (" + Field(*message, "why") + ")");
      }
    }
    std::vector<Orca::Net::Packet> packets;
    for (const std::string& text : m_link->TakeSession())
    {
      Orca::Net::Packet packet;
      if (Orca::Net::DecodePacket(text, &packet))
        packets.push_back(std::move(packet));
    }
    return packets;
  }

  // Still connected while a control message (the other side's "bye") waits to be read, so the
  // session ends with its reason rather than a lost connection.
  bool Connected() const override { return m_link->Connected() || m_link->ControlWaiting(); }

private:
  std::shared_ptr<PeerLink> m_link;
  std::shared_ptr<HashCheck> m_hashes;
};

#ifdef ORCA_BO_YOUGAME
// The running match's room, for ReportRankedResult.
RankedFinish& TheRankedFinish()
{
  static auto* const finish = new RankedFinish;
  return *finish;
}

// A Ranked match's result, read from the game as the session runs (LinkSession's on_frame, CPU
// thread). What is rated is the first game with a winner: this path has no set of its own (the
// core's Ranked set counts the wins of its own gameplay session, which the orca backend replaces,
// so its set never ends here; and the match block's ranked set, SetBlock, is written only by
// Orca's own rooms), and Orca's reader judges each game. The first decided game is the simplest
// verdict both seats read from the same final frames. A draw or a void game rates nothing and the
// next game decides; a disconnect or a desync before any decided game reports nothing, and the
// room voids the match.
std::function<void(const ::Core::CPUThreadGuard&, int, int, bool)>
RankedResultsHook(int local_seat)
{
  struct State
  {
    bool started = false;
    bool decided = false;
  };
  auto state = std::make_shared<State>();
  return [state, local_seat](const ::Core::CPUThreadGuard& guard, int frame, int final_frame,
                             bool resimulating) {
    if (state->decided)
      return;
    if (!state->started)
    {
      state->started = true;
      Orca::UX::Tracker().Reset();
      NOTICE_LOG_FMT(BRAWLBACK, "BO orca session: ranked results {}",
                     Orca::UX::ResultsVerified() ? "are read from the game" :
                                                   "can't be read from this game: no report");
    }
    // Every pass, re-runs too: a re-run's reading replaces the predicted one.
    Orca::UX::ReadResultsFrame(guard, frame);
    if (resimulating)
      return;
    const std::vector<Orca::Engine::GameResult> games =
        Orca::UX::Tracker().Confirm(final_frame, -1);
    for (const Orca::Engine::GameResult& game : games)
    {
      NOTICE_LOG_FMT(BRAWLBACK, "BO orca session: a game ended at frame {}: {}", game.frame,
                     game.kind == Orca::Engine::GameResult::Kind::Win ?
                         fmt::format("port {} won", game.winner_port + 1) :
                     game.kind == Orca::Engine::GameResult::Kind::Draw ?
                         std::string("a draw") :
                         "void (" + game.why + ")");
    }
    const std::optional<bool> won = RankedWinFromGames(games, local_seat);
    if (!won)
      return;
    state->decided = true;
    ReportRankedResult(*won);
  };
}

// A YouGame player id from the core's uid ("yg:" + the room's player id, YgMatchmaking.cpp).
std::string RoomPlayerId(const std::string& uid)
{
  constexpr std::string_view PREFIX = "yg:";
  return uid.starts_with(PREFIX) ? uid.substr(PREFIX.size()) : std::string();
}
#endif

class OrcaBackend final : public ::Online::SessionBackend
{
public:
  const char* Name() const override { return "orca"; }

  std::optional<std::string> Start(const ::Online::Match& match, ::Online::P2PLink link,
                                   const picojson::object&) override
  {
    m_state->stopping.store(false);
    const std::string profile = SessionSetting("PROFILE");
    const std::string launcher = SessionSetting("LAUNCHER");
    const std::string sd_card = SessionSetting("SD");
    if (profile.empty() || launcher.empty())
      return Fail("no session profile (ORCA_BO_SESSION_PROFILE and _LAUNCHER)");
    if (match.players.size() != 2 || match.local_player_index < 0 || match.local_player_index > 1)
      return Fail("this session plays two players");
    if (!Orca::Reboot::Supported())
      return Fail("this frontend can't boot again");

    // The link: the core's ENet connection, or (on the YouGame network) the match's room.
    std::shared_ptr<PeerLink> peer_link;
    Waits waits = ENET_WAITS;
#ifdef ORCA_BO_YOUGAME
    std::shared_ptr<YgRoomLink> room;
    const bool ranked =
        match.mode == static_cast<int>(::Online::Matchmaking::Mode::Ranked);
#endif
    if (link.IsOpen())
    {
      ::Online::P2PLink::HostPtr host = link.TakeHost();
      if (!host)
        return Fail("no connection");
      ENetPeer* peer = nullptr;
      for (std::size_t i = 0; i < host->peerCount; ++i)
      {
        if (host->peers[i].state == ENET_PEER_STATE_CONNECTED)
        {
          peer = &host->peers[i];
          break;
        }
      }
      if (!peer)
        return Fail("the other player isn't connected");
      peer_link = std::make_shared<EnetLink>(std::move(host), peer);
    }
#ifdef ORCA_BO_YOUGAME
    else if (YouGameNet())
    {
      std::shared_ptr<YgConn> conn = TakeRoom(match.match_id);
      if (!conn)
        return Fail("the match's room is gone");
      std::string my_id, peer_id;
      for (const ::Online::PlayerInfo& player : match.players)
        (player.is_local ? my_id : peer_id) = RoomPlayerId(player.uid);
      if (my_id.empty() || peer_id.empty() || my_id == peer_id)
        return Fail("the match names no YouGame players");
      room = std::make_shared<YgRoomLink>(std::move(conn), my_id, peer_id);
      if (!room->Connected())
        return Fail(room->DownReason());
      peer_link = room;
      waits = ROOM_WAITS;
      NOTICE_LOG_FMT(BRAWLBACK, "BO orca session: over YouGame room {} ({}), as {} against {}",
                     match.match_id, ranked ? "ranked" : "unranked", my_id, peer_id);
    }
#endif
    else
    {
      return Fail("no connection");
    }

    // Both sides name the same profile, or nothing boots.
    peer_link->SendControl(ControlMessage({{"t", picojson::value("hello")},
                                           {"profile", picojson::value(profile)},
                                           {"build", picojson::value(Common::GetScmDescStr())}}));
    const std::optional<std::string> reply = peer_link->WaitControl(waits.hello);
    const std::optional<picojson::object> hello = reply ? ParseControl(*reply) : std::nullopt;
    if (!hello || Field(*hello, "t") != "hello")
      return Fail("the other player didn't answer");
    NOTICE_LOG_FMT(BRAWLBACK, "BO orca session: profile {} here, {} there; build {} there",
                   profile, Field(*hello, "profile"), Field(*hello, "build"));
    if (Field(*hello, "profile") != profile)
      return Fail("the other player's profile is " + Field(*hello, "profile"));

    // Both sides seed the session with seat 0's save, when the profile names a save title.
    std::string profile_error;
    const std::optional<Orca::Profile> loaded =
        Orca::LoadProfile(profile, std::nullopt, &profile_error);
    if (!loaded)
      return Fail(profile_error);
    if (!sd_card.empty())
    {
      // The profile reads its card next to the launcher (Profile.cpp, PrepareLauncherBoot); a
      // setting naming another file would boot a card nobody checked.
      std::string folder;
      ::SplitPath(launcher, &folder, nullptr, nullptr);
      const std::string read = loaded->sd_image.empty() ? std::string() : folder + loaded->sd_image;
      if (SlashPath(read) != SlashPath(sd_card))
      {
        return Fail(read.empty() ? "profile " + profile + " reads no SD card, but " + sd_card +
                                       " was given" :
                                   "the session SD card must be " + read + " (next to the "
                                   "launcher), not " + sd_card);
      }
    }
    Orca::SetSeedSaveFiles(std::nullopt);
    if (loaded->save_title)
    {
      std::string save_error;
      std::optional<Orca::SaveFiles> save = ShareSave(
          *peer_link, match.local_player_index == 0, *loaded->save_title, waits, &save_error);
      if (!save)
        return Fail(save_error);
      Orca::SetSeedSaveFiles(std::move(save));
    }

#ifdef ORCA_BO_YOUGAME
    if (room && ranked)
    {
      // The room settles a result only for a round in play: both seats press Ready (rooms
      // "ready"; sdk.js sends {"t":"ready"}), and both `finish` reports must agree.
      room->SendRoomFrame(R"({"t":"ready"})");
    }
    if (room)
      TheRankedFinish().Begin(room, ranked);
#endif

    auto hashes = std::make_shared<HashCheck>();
    ::Rollback::LinkSession::Setup setup;
    setup.config.seats = 2;
    setup.config.local_seat = match.local_player_index;
    setup.config.input_delay = 2;
    setup.config.max_delay = 6;
    setup.config.max_rollback = 7;
    setup.config.checksum_every = 60;
    // The two windows boot at slightly different times; the first one waits for the other.
    setup.give_up_after = std::chrono::seconds(20);
    setup.transport = std::make_unique<LinkTransport>(peer_link, hashes);
    setup.on_start = [peer_link, hashes, profile] {
      const std::string key = Orca::Online::CompatibilityKey();
      NOTICE_LOG_FMT(BRAWLBACK, "BO orca session: started; session hash {}, profile {}", key,
                     profile);
      peer_link->SendControl(ControlMessage({{"t", picojson::value("hash")},
                                             {"key", picojson::value(key)},
                                             {"profile", picojson::value(profile)}}));
      if (auto mismatch = hashes->Set(true, key))
        ::Rollback::LinkSession::Stop(std::move(*mismatch));
    };
#ifdef ORCA_BO_YOUGAME
    // Ranked only: unranked and direct matches report nothing.
    if (room && ranked)
      setup.on_frame = RankedResultsHook(match.local_player_index);
#endif
    // The core may replace this backend while the session runs: the callback keeps its own state.
#ifdef ORCA_BO_YOUGAME
    if (room)
    {
      setup.on_end = [room, state = m_state](const std::string& reason) {
        state->phase.store(Phase::Ended);
        if (!reason.empty())
        {
          room->SendControl(ControlMessage(
              {{"t", picojson::value("bye")}, {"why", picojson::value(reason)}}));
        }
        // A Ranked result went out when its game ended (RankedResultsHook); a match that ends
        // before one reports nothing, and the room voids it.
        TheRankedFinish().End(room);
        // The bye (and a result) go out first; then the room is left.
        room->Close(reason.empty() ? std::string("session dropped") : reason);
        if (reason.empty())
          return;
        // The core's search is still "connected": without its cleanup the next search fails
        // ("already connected"). Not on this (CPU) thread: the cleanup stops the session backend,
        // which is ending this very session. A cleanup that is the reason for this end (the
        // game's own, through Stop) needs no second one.
        if (!state->stopping.load())
          std::thread([] { ::Online::Client::Cleanup(); }).detach();
        Orca::Reboot::Ask({.path = Orca::Reboot::FirstBoot(),
                           .env = {{"ORCA_SESSION", ""}, {"ORCA_PROFILE", ""}},
                           .reason = "the session ended: " + reason});
      };
    }
    else
#endif
    {
      setup.on_end = [peer_link, state = m_state](const std::string& reason) {
        state->phase.store(Phase::Ended);
        if (reason.empty())
          return;
        peer_link->SendControl(ControlMessage(
            {{"t", picojson::value("bye")}, {"why", picojson::value(reason)}}));
        Orca::Reboot::Ask({.path = Orca::Reboot::FirstBoot(),
                           .env = {{"ORCA_SESSION", ""}, {"ORCA_PROFILE", ""}},
                           .reason = "the session ended: " + reason});
      };
    }
    ::Rollback::LinkSession::Arm(std::move(setup));
    m_state->phase.store(Phase::Starting);

    if (!Orca::Reboot::Ask({.path = launcher,
                            .env = {{"ORCA_SESSION", "1"}, {"ORCA_PROFILE", profile}},
                            .reason = "an Orca session for match " + match.match_id}))
    {
      ::Rollback::LinkSession::Stop("");
      Orca::SetSeedSaveFiles(std::nullopt);
      return Fail("couldn't boot the session");
    }
    return std::nullopt;
  }

  void Stop() override
  {
    m_state->stopping.store(true);
    // A session already ending (its on_end running) needs nothing more.
    if (m_state->phase.load() != Phase::Ended && ::Rollback::LinkSession::Active())
      ::Rollback::LinkSession::Stop("left");
  }

  ::Online::SessionStatus Status() const override
  {
    ::Online::SessionStatus status;
    status.backend = "orca";
    {
      std::lock_guard lock(m_state->mutex);
      status.error = m_state->error;
    }
    const Phase phase = m_state->phase.load();
    status.phase = phase == Phase::Idle     ? "idle" :
                   phase == Phase::Ended    ? "ended" :
                   ::Rollback::LinkSession::Running() ? "running" :
                                                        "starting";
    return status;
  }

private:
  enum class Phase
  {
    Idle,
    Starting,
    Ended,
  };

  std::optional<std::string> Fail(std::string error)
  {
    ERROR_LOG_FMT(BRAWLBACK, "BO orca session: {}", error);
    std::lock_guard lock(m_state->mutex);
    m_state->error = error;
    return error;
  }

  struct State
  {
    std::atomic<Phase> phase{Phase::Idle};
    // Stop() was called: the core is ending the session itself (its cleanup, or a new match).
    std::atomic<bool> stopping{false};
    std::mutex mutex;
    std::string error;
  };
  std::shared_ptr<State> m_state = std::make_shared<State>();
};

// One round of ORCA_TEST_BO_SESSION_LINK: connect on 127.0.0.1, hand the backend a match, and (the
// host) end the session after its time. False when the round couldn't start.
bool RunTestRound(bool is_host, int local_port, int peer_port, int round)
{
  const char* role = is_host ? "host" : "join";
  ENetAddress local{};
  enet_address_set_host(&local, "127.0.0.1");
  local.port = static_cast<u16>(local_port);
  ::Online::P2PLink::HostPtr host{enet_host_create(&local, 1, 2, 0, 0)};
  if (!host)
  {
    ERROR_LOG_FMT(BRAWLBACK, "BO orca session test: can't bind 127.0.0.1:{}", local_port);
    return false;
  }
  ENetAddress remote{};
  enet_address_set_host(&remote, "127.0.0.1");
  remote.port = static_cast<u16>(peer_port);
  // The joiner dials again whenever an attempt times out (the host may still be booting).
  if (!is_host)
    enet_host_connect(host.get(), &remote, 2, 0);
  ENetPeer* peer = nullptr;
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(90);
  while (!peer && std::chrono::steady_clock::now() < until)
  {
    ENetEvent event;
    if (enet_host_service(host.get(), &event, 50) > 0)
    {
      if (event.type == ENET_EVENT_TYPE_CONNECT)
        peer = event.peer;
      else if (event.type == ENET_EVENT_TYPE_RECEIVE)
        enet_packet_destroy(event.packet);
      else if (event.type == ENET_EVENT_TYPE_DISCONNECT && !is_host)
        enet_host_connect(host.get(), &remote, 2, 0);
    }
  }
  if (!peer)
  {
    ERROR_LOG_FMT(BRAWLBACK, "BO orca session test: no connection on port {}", local_port);
    return false;
  }
  NOTICE_LOG_FMT(BRAWLBACK, "BO orca session test: round {} connected as {} ({} -> {})", round,
                 role, local_port, peer_port);

  ::Online::Match match;
  match.match_id = fmt::format("test-{}", round);
  match.mode = 2;
  match.is_host = is_host;
  match.local_player_index = is_host ? 0 : 1;
  match.local_port = static_cast<u16>(local_port);
  for (int port = 1; port <= 2; ++port)
  {
    ::Online::PlayerInfo player;
    player.port = port;
    player.is_local = (port == 1) == is_host;
    player.display_name = port == 1 ? "host" : "join";
    match.players.push_back(player);
  }
  if (const auto error = ::Online::Session::Select("orca"))
  {
    ERROR_LOG_FMT(BRAWLBACK, "BO orca session test: {}", *error);
    return false;
  }
  if (const auto error =
          ::Online::Session::Start(match, ::Online::P2PLink(std::move(host), {peer})))
  {
    ERROR_LOG_FMT(BRAWLBACK, "BO orca session test: {}", *error);
    return false;
  }
  if (is_host)
  {
    // The host ends the session after its time.
    const auto start_until = std::chrono::steady_clock::now() + std::chrono::seconds(120);
    while (!::Rollback::LinkSession::Running() && ::Rollback::LinkSession::Active() &&
           std::chrono::steady_clock::now() < start_until)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (!::Rollback::LinkSession::Running())
      return false;
    const auto play_until = std::chrono::steady_clock::now() +
                            std::chrono::seconds(EnvInt("ORCA_TEST_BO_SESSION_SECONDS", 60));
    while (::Rollback::LinkSession::Running() && std::chrono::steady_clock::now() < play_until)
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
    if (::Rollback::LinkSession::Running())
      ::Online::Session::Stop();
  }
  // Both sides wait for the session to end and the window to boot what it booted first.
  const auto end_until = std::chrono::steady_clock::now() + std::chrono::minutes(10);
  while ((::Rollback::LinkSession::Active() || Orca::Reboot::Pending()) &&
         std::chrono::steady_clock::now() < end_until)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  }
  return !::Rollback::LinkSession::Active();
}

// ORCA_TEST_BO_SESSION_LINK: two processes on this machine connect and hand themselves a match,
// ORCA_TEST_BO_SESSION_ROUNDS times (default 1; each round uses the ports plus 10 per round).
void RunTestLink(std::string spec)
{
  std::istringstream in(spec);
  std::string role;
  int local_port = 0;
  int peer_port = 0;
  in >> role >> local_port >> peer_port;
  const bool is_host = role == "host";
  const int rounds = std::clamp(EnvInt("ORCA_TEST_BO_SESSION_ROUNDS", 1), 1, 5);
  if ((!is_host && role != "join") || local_port <= 0 || local_port > 65535 - 50 ||
      peer_port <= 0 || peer_port > 65535 - 50)
  {
    ERROR_LOG_FMT(BRAWLBACK, "BO orca session test: ORCA_TEST_BO_SESSION_LINK '{}' is not "
                             "'host|join <local port> <peer port>'",
                  spec);
    return;
  }
  if (enet_initialize() != 0)
  {
    ERROR_LOG_FMT(BRAWLBACK, "BO orca session test: enet_initialize failed");
    return;
  }
  const int delay = EnvInt("ORCA_TEST_BO_SESSION_DELAY", 15);
  for (int round = 1; round <= rounds; ++round)
  {
    // Let BO mode (or the boot back after a session) come up first.
    std::this_thread::sleep_for(std::chrono::seconds(delay));
    const int offset = (round - 1) * 10;
    if (!RunTestRound(is_host, local_port + offset, peer_port + offset, round))
      return;
    NOTICE_LOG_FMT(BRAWLBACK, "BO orca session test: round {} of {} done", round, rounds);
  }
}
}  // namespace

namespace
{
bool TestSwitch()
{
  return Orca::GetEnv("ORCA_TEST_BO_ORCA_SESSION") == "1";
}
}  // namespace

bool OrcaLinkEnabled()
{
  return TestSwitch() || YouGameNet();
}

void RegisterOrcaLink()
{
  if (!OrcaLinkEnabled())
    return;
  ::Online::Session::RegisterFactory("orca", [] { return std::make_unique<OrcaBackend>(); });
  NOTICE_LOG_FMT(BRAWLBACK, "BO mode: session backend 'orca' registered ({})",
                 TestSwitch() ? "test switch" : "YouGame network");
  if (!TestSwitch())
    return;
  if (std::string spec = Orca::GetEnv("ORCA_TEST_BO_SESSION_LINK"); !spec.empty())
    std::thread(RunTestLink, std::move(spec)).detach();
}

bool ReportRankedResult(bool i_won)
{
#ifdef ORCA_BO_YOUGAME
  return TheRankedFinish().Report(i_won);
#else
  (void)i_won;
  return false;
#endif
}
}  // namespace Orca::BoMode
