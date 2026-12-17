// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string_view>

#include "Core/Orca/BoProto/Types.h"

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
  int mode = 1;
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
  int room_host_slot = -1;
  std::vector<std::uint16_t> stages;
  bool alternate_stages = false;
  std::optional<bool> anyone_picks;
  // ENet connect data by slot, derived from the original external address, even on LAN.
  std::array<std::uint32_t, 4> connect_data{};
};
std::optional<Reply> ParseReply(std::string_view json, int mode, std::uint16_t local_port);

class Client
{
public:
  Client();
  ~Client();
  // Blocking, for a matchmaking worker. Mode 3 joins and readies in an existing room.
  std::optional<MatchFound> Find(const Search& search, const std::filesystem::path& login);
  // Also usable without Find for a direct peer test (no server, no login).
  bool ConnectPeers(MatchFound& match);
  const Reply& Assignment() const;
  bool Send(int slot, std::span<const std::uint8_t> data);
  struct Packet
  {
    int slot;
    Bytes bytes;
  };
  std::optional<Packet> Receive();
  void PumpOnline();
  std::string_view Error() const;

private:
  struct State;
  std::unique_ptr<State> m;
};
}  // namespace Orca::BoProto::Mm
