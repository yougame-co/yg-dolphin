// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string_view>

#include "Core/Orca/BoProto/Types.h"
#include "Core/Orca/BoProto/Wire.h"

namespace Orca::BoProto::Mm
{
using Bytes = std::vector<std::uint8_t>;
// Read relative to the SD root. Missing files return nullopt. The engine may also
// pass its existing Online::GameBuild::Key() directly in Search::game.
using ReadFile = std::function<std::optional<Bytes>(std::string_view, std::size_t)>;
std::string GameBuildKey(std::string_view path, std::optional<std::span<const std::uint8_t>> boot,
                         const ReadFile& read);

struct Search
{
  std::string server;  // numeric IPv4, no default host
  std::uint16_t server_port = DEFAULT_MM_PORT;
  std::uint16_t local_port = 0;  // 0 selects a free port
  int mode = 1;  // Find requires a mode with standalone support.
  std::string code;
  std::string game;
  std::optional<std::uint8_t> room_character;
  std::uint8_t room_costume = 0;
  std::string lan_ip;           // otherwise discover the local IPv4 route to server
  std::string chat_public_key;  // optional, chat is not required for matchmaking
};

// For constructing requests only. Do not log requests or identities.
struct User
{
  std::string uid, play_key, connect_code, display_name;
};
// Her 0.2.53 OPEN_LEAD_MS (Matchmaking.cpp): a P2P connect's first packet leaves this long after
// the router openers sent to the same peers (ConnectPeers).
constexpr std::chrono::milliseconds OPEN_LEAD{100};
// Her 0.2.59 P2PLink::LEFT_DISCONNECT_DATA (OnlineSession.h): the data of the disconnect a player
// sends when its search ends during the P2P connect (cancelled or replaced), so the others give
// the match up at once (her bug report #831). A plain disconnect (0) is not one.
constexpr std::uint32_t LEFT_DISCONNECT_DATA = 0x4C454654;  // "LEFT"

std::string EngineVersion();
std::string Hello(const User& user, const Search& search);
std::string CreateTicket(const User& user, const Search& search, std::string_view lan_endpoint);

// A scripted room join follows the CSS: place the coin, then confirm the same pick.
// Start polling on the first room-state. A server may omit an unchanged-state echo.
class RoomReady
{
public:
  std::optional<std::string> Poll(const Search& search, std::chrono::steady_clock::time_point now);

private:
  std::optional<std::chrono::steady_clock::time_point> m_placed;
  bool m_ready = false;
};

struct Reply
{
  std::string type;
  bool rejected = false;
  std::optional<MatchFound> match;
  std::string room_code;  // Validated room-state or room-start only.
  int room_host_slot = -1;
  bool room_teams = false, room_team_colors = false;
  std::optional<std::uint8_t> room_pickers;
  std::vector<std::uint16_t> stages;
  bool alternate_stages = false;
  std::optional<bool> anyone_picks;
  // ENet connect data by slot, derived from the original external address, even on LAN.
  std::array<std::uint32_t, 4> connect_data{};
};
std::optional<Reply> ParseReply(std::string_view json, int mode, std::uint16_t local_port);

// One receive window per punched link. The stock destination magic is
// shared, so a foreign IPv4 source is attributable only when the original
// roster names exactly one remote. Never narrow this mask after a departure.
class Rebind
{
public:
  void Begin(std::uint8_t remotes)
  {
    *this = {};
    m_remotes = remotes;
  }
  void Track(int slot, const Wire::Queue& queue)
  {
    if (slot >= 0 && slot < 4 && (m_remotes & (1u << slot)))
      m_windows[slot] = queue.Window();
  }
  int Accept(std::uint32_t host, std::uint16_t port, std::span<const std::uint8_t> bytes);

private:
  std::uint8_t m_remotes = 0;
  std::array<Wire::Queue::InputWindow, 4> m_windows{};
  int m_attempts = 8;
  std::chrono::steady_clock::time_point m_refill{};
};

class Client
{
public:
  Client();
  ~Client();
  // Blocking, for a matchmaking worker. Mode 3 joins and readies in an existing room.
  std::optional<MatchFound> Find(const Search& search, const std::filesystem::path& login);
  // Also usable without Find for a direct peer test (no server, no login).
  bool ConnectPeers(MatchFound& match);
  bool Connected(const MatchFound& match) const;
  const Reply& Assignment() const;
  bool Send(int slot, std::span<const std::uint8_t> data);
  struct Packet
  {
    int slot;
    Bytes bytes;
  };
  std::optional<Packet> Receive();
  Rebind& RouteCheck();
  void PumpOnline();
  std::string_view Error() const;

private:
  struct State;
  std::unique_ptr<State> m;
};
}  // namespace Orca::BoProto::Mm
