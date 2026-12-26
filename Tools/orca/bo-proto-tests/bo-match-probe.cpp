// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Stand-in only. No engine, results or gameplay. Stock starts GekkoNet *after*
// character lock and the setup barrier. This probe acts as a scripted second
// seat up to that boundary, never sending at_start, go, or any gameplay inputs.
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <thread>

#include <picojson.h>
#include <xxhash.h>

#include "BrawlOnline/Rollback/PeerData.h"
#include "Core/Orca/BoProto/Mm.h"
#include "Core/Orca/BoProto/Wire.h"

namespace
{
using namespace Orca::BoProto;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Json = picojson::value;
using Object = picojson::object;

int Number(std::string_view text)
{
  int n = 0;
  const auto end = text.data() + text.size();
  const auto result = std::from_chars(text.data(), end, n);
  return result.ec == std::errc{} && result.ptr == end ? n : -1;
}

bool StandIn(std::string_view ip)
{
  std::array<int, 4> parts{};
  for (int i = 0; i < 4; ++i)
  {
    const auto dot = ip.find('.');
    if ((dot == ip.npos) != (i == 3))
      return false;
    const auto part = ip.substr(0, dot);
    const int n = Number(part);
    if (n < 0 || n > 255 || (part.size() > 1 && part.front() == '0'))
      return false;
    parts[i] = n;
    if (i != 3)
      ip.remove_prefix(dot + 1);
  }
  return parts[0] == 127 || parts[0] == 10 || (parts[0] == 192 && parts[1] == 168) ||
         (parts[0] == 172 && parts[1] >= 16 && parts[1] <= 31);
}

bool Flag(const Json& state, const char* key)
{
  return state.get(key).is<bool>() && state.get(key).get<bool>();
}

// Verify the host's advertised setup key before acknowledging its sync. This
// establishes a wire handshake only. There is no local guest state to compare.
bool ValidKey(const Json& state)
{
  const auto& key = state.get("setup_key");
  const auto& hash = state.get("setup");
  if (!key.is<std::string>() || !hash.is<std::string>() ||
      state.get("setup_start") != Json(double(START_GAME_FRAME)) ||
      state.get("setup_cv") != Json(double(COUNTDOWN_INPUT_VERSION)))
    return false;
  auto bytes = Gprb::PeerData::ParseHex(key.get<std::string>(), key.get<std::string>().size() / 2);
  auto expected = Gprb::PeerData::ParseHex(hash.get<std::string>(), 8);
  if (!bytes || bytes->empty() || !expected)
    return false;
  for (int shift = 24; shift >= 0; shift -= 8)
    bytes->push_back(static_cast<u8>(START_GAME_FRAME >> shift));
  bytes->push_back(COUNTDOWN_INPUT_VERSION);
  u64 value = 0;
  for (u8 b : *expected)
    value = (value << 8) | b;
  return XXH3_64bits(bytes->data(), bytes->size()) == value;
}

// If mm elected the probe as host, it needs actual init, sync and task blocks.
// Replay only the local two-Fox fixture for that mode, with countdown input off.
std::optional<Object> HostScript(int mode)
{
  const char* root = std::getenv("BO_GOLDEN_DIR");
  if (!root)
    return {};
  const char* name = mode == 3 ? "room" : mode == 2 ? "direct" : "unranked";
  std::ifstream file(std::filesystem::path(root) / name / "packets.jsonl");
  for (std::string line; std::getline(file, line);)
  {
    Json row;
    if (!picojson::parse(row, line).empty() || !row.is<Object>())
      continue;
    const Json& state = row.get("control");
    if (!state.is<Object>() || !Flag(state, "host") || !state.get("holds").is<picojson::array>() ||
        !state.get("sync").is<Object>() || !ValidKey(state))
      continue;
    auto script = state.get<Object>();
    for (const auto* key : {"cd_ahead", "cdl", "sg"})
      script.erase(key);
    script["name"] = Json("Orca probe");
    return script;
  }
  return {};
}

Object Lock(int slot, int mode)
{
  Object lock{{"asl", Json(0.0)},
              {"costume", Json(mode == 3 ? 1.0 : 0.0)},
              {"css", Json(7.0)},
              {"game", Json(1.0)},
              {"kind", Json(7.0)},
              {"pv", Json(std::string(120, '0'))},
              {"ready", Json(true)},
              {"stage", Json(65535.0)},
              {"team", Json(mode == 3 ? double(slot) : 255.0)}};
  return {{"t", Json("st")},
          {"v", Json(1.0)},
          {"gb", Json(1.0)},
          {"sp", Json(1.0)},
          {"host", Json(false)},
          {"slot", Json(double(slot))},
          {"name", Json("Orca probe")},
          {"game", Json("RSBE01")},
          {"sel", Json(Object{})},
          {"match", Json(0.0)},
          {"at_s", Json(false)},
          {"applied", Json(false)},
          {"at_start", Json(false)},
          {"go", Json(false)},
          {"setup", Json("0000000000000000")},
          {"lock", Json(lock)},
          {"winner", Json(255.0)},
          {"behind", Json(false)}};
}

bool Run(Mm::Client& client, const MatchFound& match, int slot, bool direct)
{
  Wire::Sync sync(Wire::NewMagic());
  Wire::Reassembler fragments;
  auto state = Lock(match.local_slot, match.mode);
  std::optional<Object> script;
  if (!direct && match.is_host)
  {
    script = HostScript(match.mode);
    if (!script || match.local_slot != 0)
    {
      std::cerr << "Probe host needs BO_GOLDEN_DIR and slot 0 for the scripted two-seat setup\n";
      return false;
    }
    for (const auto* key : {"seed", "host", "lock"})
      state[key] = script->at(key);
  }
  const auto deadline = Clock::now() + 75s;
  auto next_state = Clock::time_point{};
  bool ready = direct;
  std::string last;
  u32 id = 0;
  size_t first = 0;
  auto send = [&](const Wire::Message& msg) {
    return client.Send(slot, Wire::Encode(Wire::Gameplay{{msg}}));
  };
  while (Clock::now() < deadline)
  {
    const auto now = Clock::now();
    const auto ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    client.PumpOnline();
    while (const auto packet = client.Receive())
    {
      auto d = Wire::Decode(packet->bytes);
      if (!d || packet->slot != slot)
        continue;
      if (const auto* ping = std::get_if<Wire::Ping>(&*d); ping && !ping->pong)
        client.Send(slot, Wire::Encode(Wire::Ping{ping->stamp_us, true}));
      if (const auto* game = std::get_if<Wire::Gameplay>(&*d); ready && game)
      {
        for (const auto& msg : game->messages)
        {
          if (const auto reply = sync.Receive(msg, ms); reply && !send(*reply))
            return false;
        }
      }
      if (direct)
        continue;
      std::optional<std::string> text;
      if (const auto* c = std::get_if<Wire::Control>(&*d))
        text = c->json;
      if (const auto* f = std::get_if<Wire::Fragment>(&*d))
        text = fragments.Add(slot, *f);
      if (!text)
        continue;
      Json peer;
      if (!picojson::parse(peer, *text).empty() || !peer.is<Object>())
        continue;
      if (peer.get("t") == Json("leave"))
      {
        std::cerr << "Peer left before sync\n";
        return false;
      }
      if (peer.get("t") != Json("st") || peer.get("slot") != Json(double(slot)))
        continue;
      if (script && !ready && peer.get("lock").is<Object>() && Flag(peer.get("lock"), "ready"))
      {
        state = *script;
        if (!Flag(peer, "at_s"))
        {
          state.erase("holds");
          state.erase("holds_until");
        }
        else
        {
          if (peer.get("setup") != script->at("setup"))
          {
            std::cerr << "Stock setup differs from the host fixture\n";
            return false;
          }
          ready = Flag(peer, "applied");
        }
      }
      else if (!script && !ready && Flag(peer, "host") && Flag(peer, "at_s") && ValidKey(peer))
      {
        state["at_s"] = Json(true);
        state["setup"] = peer.get("setup");
        state["hold"] = Json(0.0);
        state["hold_after"] = Json(true);
        ready = peer.get("holds").is<picojson::array>() && peer.get("sync").is<Object>();
        state["applied"] = Json(ready);
        if (ready)
          next_state = now;
      }
    }
    if (!direct && now >= next_state)
    {
      const auto json = Json(state).serialize();
      if (json != last)
      {
        ++id;
        first = 0;
        last = json;
      }
      for (const auto& piece : Wire::EncodeControl(json, id, true, first++))
        if (!client.Send(slot, piece))
          return false;
      next_state = now + 50ms;
    }
    if (ready)
    {
      if (auto msg = sync.Poll(ms); msg && !send(*msg))
        return false;
      if (sync.Synced())
        return true;
    }
    std::this_thread::sleep_for(1ms);
  }
  std::cerr << (ready ? "Sync timed out" : "Countdown barrier timed out") << '\n';
  return false;
}
}  // namespace

int main(int argc, char** argv)
{
  if (argc < 5 || argc > 7)
  {
    std::cerr << "bo-match-probe <stand-in IPv4> <test login path> <1|2|3> <code or -> "
                 "[local-port] [advertised IPv4]\n"
                 "bo-match-probe --peer <local-port> <peer IPv4> <peer-port> [--script]\n";
    return 2;
  }
  const bool direct = std::string_view(argv[1]) == "--peer";
  const bool scripted = direct && argc == 6 && std::string_view(argv[5]) == "--script";
  if (direct && argc != 5 && !scripted)
    return 2;
  const int port = direct ? Number(argv[2]) : argc > 5 ? Number(argv[5]) : 0;
  if (port < 0 || port > 65535 || !StandIn(direct ? argv[3] : argv[1]))
    return 2;
  Mm::Client client;
  MatchFound match;
  if (direct)
  {
    const int remote = Number(argv[4]);
    if (!port || remote <= 0 || remote > 65535 || remote == port)
      return 2;
    match.mode = 3;
    match.is_host = port < remote;
    match.local_slot = match.is_host ? 0 : 1;
    match.local_udp_port = static_cast<u16>(port);
    match.peers = {{match.local_slot, {}, match.local_udp_port, "LOCAL", {}, true},
                   {1 - match.local_slot, argv[3], static_cast<u16>(remote), "PROBE", {}, false}};
  }
  else
  {
    Mm::Search search;
    search.server = argv[1];
    search.room_character = 7;
    search.room_costume = 1;
    search.mode = Number(argv[3]);
    if (search.mode < 1 || search.mode > 3)  // scripted two-seat fixture only
      return 2;
    search.code = argv[4];
    search.local_port = static_cast<u16>(port);
    if (argc == 7)
    {
      if (!StandIn(argv[6]))
        return 2;
      search.lan_ip = argv[6];
    }
    // This console has no mounted game. Identify the stock stand-in fixture build.
    search.game = "Project+:bc298983bc1e2e55afc2156e77069341";
    const auto found = client.Find(search, argv[2]);
    if (!found)
    {
      std::cerr << client.Error() << '\n';
      return 1;
    }
    match = *found;
  }
  const auto peer =
      std::find_if(match.peers.begin(), match.peers.end(), [](const Peer& p) { return !p.local; });
  if (match.peers.size() != 2 || peer == match.peers.end() || !StandIn(peer->ip))
  {
    std::cerr << "Expected a single private test peer\n";
    return 2;
  }
  std::cout << "MATCHED " << match.local_slot << " host=" << match.is_host
            << " peer=" << peer->connect_code << std::endl;
  if (!client.ConnectPeers(match))
  {
    std::cerr << client.Error() << '\n';
    return 1;
  }
  if (!Run(client, match, peer->slot, direct && !scripted))
    return 1;
  std::cout << "SYNCED" << std::endl;
  return 0;
}
