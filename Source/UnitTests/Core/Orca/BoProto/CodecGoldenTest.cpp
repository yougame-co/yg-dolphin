// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>

#include <gtest/gtest.h>
#include <picojson.h>

#include "Core/Orca/BoProto/Mm.h"
#include "Core/Orca/BoProto/Wire.h"

namespace Orca::BoProto
{
namespace
{
using Json = picojson::value;
using Array = picojson::array;
using Object = picojson::object;
using Bytes = Wire::Bytes;

int Int(const Json& j, const char* key)
{
  return static_cast<int>(j.get(key).get<double>());
}

std::string String(const Json& j, const char* key)
{
  return j.get(key).get<std::string>();
}

void LE(Bytes& bytes, std::uint64_t n, int width)
{
  for (int i = 0; i < width; ++i)
  {
    bytes.push_back(static_cast<std::uint8_t>(n));
    n >>= 8;
  }
}

void Hex(Bytes& bytes, const std::string& hex)
{
  for (size_t i = 0; i < hex.size(); i += 2)
    bytes.push_back(static_cast<std::uint8_t>(std::strtoul(hex.substr(i, 2).c_str(), nullptr, 16)));
}

// The sanitized JSONL has fields, lengths, and decompressed pads, not payload
// dumps. Reconstruct the independent verify_bytes.py reference without zpp,
// GekkoNet, or any production framing/compression functions.
void ReferenceMessage(Bytes& bytes, const Json& msg)
{
  const auto start = bytes.size();
  const int type = Int(msg, "type");
  LE(bytes, type, 1);
  LE(bytes, Int(msg, "magic"), 2);
  LE(bytes, Int(msg, "variant"), 1);
  switch (type)
  {
  case 1:
  {
    Bytes data;
    for (const auto& hex : msg.get("inputs").get<Array>())
      Hex(data, hex.get<std::string>());
    const int compressed = Int(msg, "compressed");
    if (compressed)
    {
      for (size_t i = data.size(); i-- > 64;)
        data[i] ^= data[i - 64];
      Bytes rle;
      for (size_t i = 0; i < data.size();)
      {
        size_t end = i + 1;
        while (end - i < 255 && end < data.size() && data[end] == data[i])
          ++end;
        LE(rle, end - i, 1);
        rle.push_back(data[i]);
        i = end;
      }
      data = std::move(rle);
    }
    ASSERT_EQ(data.size(), Int(msg, "length"));
    LE(bytes, Int(msg, "start_frame"), 4);
    LE(bytes, Int(msg, "input_count"), 2);
    LE(bytes, Int(msg, "total_size"), 2);
    LE(bytes, compressed, 1);
    LE(bytes, data.size(), 4);
    bytes.insert(bytes.end(), data.begin(), data.end());
    break;
  }
  case 3:
    LE(bytes, Int(msg, "ack_frame"), 4);
    LE(bytes, Int(msg, "frame_advantage"), 1);
    break;
  case 4:
  case 5:
    LE(bytes, Int(msg, "rng_data"), 2);
    break;
  case 6:
    LE(bytes, Int(msg, "frame"), 4);
    LE(bytes, static_cast<std::uint32_t>(msg.get("checksum").get<double>()), 4);
    break;
  case 7:
    LE(bytes, static_cast<std::uint64_t>(msg.get("send_time").get<double>()), 8);
    LE(bytes, Int(msg, "received"), 1);
    break;
  case 8:
    break;
  default:
    FAIL() << "unrecognized golden message " << type;
  }
  ASSERT_EQ(bytes.size() - start, Int(msg, "size"));
}

void Binary(const Json& row)
{
  Bytes bytes;
  const auto type = String(row, "type");
  LE(bytes, Int(row, "byte0"), 1);
  if (type == "B" || type == "G")
  {
    for (const auto& msg : row.get("messages").get<Array>())
    {
      if (type == "B")
        LE(bytes, Int(msg, "size"), 2);
      ReferenceMessage(bytes, msg);
    }
  }
  else if (type == "P" || type == "Q")
  {
    LE(bytes, static_cast<std::uint64_t>(row.get("stamp_us").get<double>()), 8);
  }
  else if (type == "S")
  {
    LE(bytes, Int(row, "version"), 1);
    LE(bytes, Int(row, "frame"), 4);
    LE(bytes, static_cast<std::uint32_t>(row.get("seq").get<double>()), 4);
    Hex(bytes, String(row, "pad"));
  }
  else if (type == "K")
    LE(bytes, Int(row, "bits"), 1);
  else
    ASSERT_EQ(type, "probe");
  ASSERT_EQ(bytes.size(), Int(row, "bytes"));
  const auto packet = Wire::Decode(bytes);
  ASSERT_TRUE(packet);
  ASSERT_EQ(Wire::Encode(*packet), bytes);
  if (type == "S")
  {
    const auto* s = std::get_if<Wire::Suggestion>(&*packet);
    ASSERT_NE(s, nullptr);
    EXPECT_EQ(s->frame, Int(row, "frame"));
    EXPECT_EQ(s->seq, row.get("seq").get<double>());
    Bytes pad;
    Hex(pad, String(row, "pad"));
    ASSERT_EQ(pad.size(), PAD_BYTES);
    EXPECT_TRUE(std::equal(pad.begin(), pad.end(), s->pad.begin()));
    const auto encoded = Wire::EncodeSuggestion(*s);
    EXPECT_TRUE(std::equal(encoded.begin(), encoded.end(), bytes.begin(), bytes.end()));
  }
  if (const auto* game = std::get_if<Wire::Gameplay>(&*packet))
  {
    size_t i = 0;
    for (const auto& msg : game->messages)
    {
      const auto& original = row.get("messages").get(i++);
      if (Int(original, "type") != 1)
        continue;
      const auto* inputs = std::get_if<Wire::Inputs>(&msg.body);
      ASSERT_NE(inputs, nullptr);
      ASSERT_EQ(inputs->pads.size(), Int(original, "input_count"));
      for (size_t j = 0; j < inputs->pads.size(); ++j)
      {
        Bytes pad;
        Hex(pad, original.get("inputs").get(j).get<std::string>());
        ASSERT_TRUE(
            std::equal(pad.begin(), pad.end(), inputs->pads[j].begin(), inputs->pads[j].end()));
      }
    }
  }
}

// JSONL attaches the complete object to the last arriving piece. Slice the
// serialized object by the captured lengths, then replay in original arrival order.
void ControlRows(const std::vector<Json>& rows, int expected_fragments)
{
  std::map<int, Bytes> pieces;
  for (const auto& row : rows)
  {
    if (!row.get("pieces").is<Array>())
      continue;
    const auto text = row.get("control").serialize();
    size_t pos = 0;
    int index = 0;
    for (const auto& number : row.get("pieces").get<Array>())
    {
      const int n = static_cast<int>(number.get<double>());
      const auto& part = rows.at(n - 1);
      ASSERT_EQ(Int(part, "index"), index++);
      const size_t len = Int(part, "bytes") - 7;
      ASSERT_LE(pos + len, text.size());
      Bytes bytes{'F'};
      LE(bytes, static_cast<std::uint32_t>(part.get("id").get<double>()), 4);
      LE(bytes, Int(part, "index"), 1);
      LE(bytes, Int(part, "count"), 1);
      bytes.insert(bytes.end(), text.begin() + pos, text.begin() + pos + len);
      ASSERT_TRUE(pieces.emplace(n, std::move(bytes)).second);
      pos += len;
    }
    ASSERT_EQ(pos, text.size());
  }
  ASSERT_EQ(pieces.size(), expected_fragments);
  Wire::Reassembler reassembly;
  for (const auto& row : rows)
  {
    const int n = Int(row, "n");
    SCOPED_TRACE(n);
    const auto type = String(row, "type");
    if (type != "F" && type != "C")
      continue;
    Bytes bytes;
    if (type == "F")
    {
      bytes = pieces.at(n);
    }
    else
    {
      const auto text = row.get("control").serialize();
      bytes.assign(1, 'C');
      bytes.insert(bytes.end(), text.begin(), text.end());
    }
    ASSERT_EQ(bytes.size(), Int(row, "bytes"));
    auto decoded = Wire::Decode(bytes);
    ASSERT_TRUE(decoded);
    ASSERT_EQ(Wire::Encode(*decoded), bytes);
    std::optional<std::string> json;
    if (type == "C")
      json = std::get<Wire::Control>(*decoded).json;
    else
      json = reassembly.Add(Int(row, "src"), std::get<Wire::Fragment>(*decoded));
    ASSERT_EQ(json.has_value(), row.get("control").is<Object>());
    if (json)
      ASSERT_EQ(*json, row.get("control").serialize());
  }
}

void Request(const Json& original, int mode)
{
  auto expected = original.get<Object>();
  expected["engine"] = Json("orca");
  expected["engineVersion"] = Json(ORCA_ENGINE_VERSION);
  ASSERT_NE(std::string(ORCA_ENGINE_VERSION), "");
  // The captures are 0.2.49's. Her later releases keep the wire (0.2.53: NETCODE_VERSION, the
  // countdown input, SetupHash and PPOM unchanged) and only announce their own release, which this
  // build reads from the vendored core's PIN.txt.
  ASSERT_EQ(expected.at("appVersion").get<std::string>(), "0.2.49");
  expected["appVersion"] = Json(BRAWL_ONLINE_APP_VERSION);
  // The captures came from Windows. Each client must advertise its own platform.
  ASSERT_EQ(expected.at("platform"), Json("win"));
#if defined(__APPLE__)
  expected["platform"] = Json("mac");
#elif !defined(_WIN32) && defined(__aarch64__)
  expected["platform"] = Json("linux-arm64");
#elif !defined(_WIN32)
  expected["platform"] = Json("linux");
#endif
  auto& identity = expected.at("user").get<Object>();
  const Mm::User user{"UID_A", "PLAYKEY_A", "AA#1", "Test"};
  identity["uid"] = Json(user.uid);
  identity["playKey"] = Json(user.play_key);
  Mm::Search search;
  search.mode = mode;
  search.game = "Project+:bc298983bc1e2e55afc2156e77069341";
  std::string text;
  if (String(original, "type") == "hello")
  {
    ASSERT_TRUE(expected.contains("chatKey"));
    search.chat_public_key = "CHATKEY_A";
    expected["chatKey"] = Json(search.chat_public_key);
    text = Mm::Hello(user, search);
  }
  else
  {
    identity["connectCode"] = Json(user.connect_code);
    identity["displayName"] = Json(user.display_name);
    const auto& chars = original.get("search").get("connectCode").get<Array>();
    ASSERT_EQ(chars.size() % 2, 0u);
    for (size_t i = 0; i < chars.size(); i += 2)
    {
      const int b = static_cast<int>(chars[i + 1].get<double>());
      search.code += static_cast<char>(b == 0x94 ? '#' :
                                       b < 0x60  ? b - 0x4f + '0' :
                                                   b - 0x60 + 'A');
    }
    text = Mm::CreateTicket(user, search, String(original, "ipAddressLan"));
  }
  Json actual;
  ASSERT_TRUE(picojson::parse(actual, text).empty());
  // Never put a request in a diagnostic.
  ASSERT_TRUE(actual == Json(expected));
}

TEST(BoProtoGolden, RoomReadyAndEngineVersion)
{
  const auto* root = std::getenv("BO_GOLDEN_DIR");
  if (!root || !*root)
    GTEST_SKIP() << "Set BO_GOLDEN_DIR to the sanitized JSONL root";
  std::ifstream file(std::filesystem::path(root) / "room" / "packets.jsonl");
  ASSERT_TRUE(file.good());
  using namespace std::chrono;
  std::array<Mm::RoomReady, 2> ready;
  std::array<int, 2> picks{}, identities{};
  EXPECT_EQ(Mm::EngineVersion(), ORCA_ENGINE_VERSION);
  for (std::string line; std::getline(file, line);)
  {
    Json row;
    ASSERT_TRUE(picojson::parse(row, line).empty());
    const auto direction = String(row, "direction");
    if (!row.get("commands").is<Array>() || (direction != "A>mm" && direction != "B>mm"))
      continue;
    const int seat = direction[0] == 'B';
    SCOPED_TRACE(Int(row, "n"));
    for (const auto& cmd : row.get("commands").get<Array>())
    {
      const auto& json = cmd.get("json");
      if (!json.is<Object>())
        continue;
      const auto kind = String(json, "type");
      if (kind == "hello" || kind == "create-ticket")
      {
        // All fields replay as captured except synthetic identities, version and platform.
        ASSERT_EQ(String(json, "engineVersion"), "v0.2.49");
        ASSERT_EQ(kind, identities[seat] == 0 ? "hello" : "create-ticket");
        ASSERT_NO_FATAL_FAILURE(Request(json, 3));
        ++identities[seat];
      }
      if (kind != "room-ready" || identities[seat] != 1)
        continue;
      const auto now = steady_clock::time_point{} + microseconds(Int(row, "time_us"));
      Mm::Search search;
      search.mode = 3;
      search.room_character = 7;
      search.room_costume = static_cast<std::uint8_t>(seat);
      ASSERT_EQ(json.get("ready"), Json(picks[seat] == 1));
      const auto sent = ready[seat].Poll(search, now);
      ASSERT_TRUE(sent);
      EXPECT_EQ(*sent, json.serialize());
      EXPECT_FALSE(ready[seat].Poll(search, now + 25ms));
      ++picks[seat];
    }
  }
  for (int seat : {0, 1})
  {
    EXPECT_EQ(identities[seat], 2);
    EXPECT_EQ(picks[seat], 2);
    EXPECT_FALSE(ready[seat].Poll({}, steady_clock::time_point::max()));
  }
}

struct Fixture
{
  const char* name;
  int mode, peer_count, replies, suggestions;
};

TEST(BoProtoGolden, AllFiveTraces)
{
  const auto* root = std::getenv("BO_GOLDEN_DIR");
  if (!root || !*root)
    GTEST_SKIP() << "Set BO_GOLDEN_DIR to the sanitized JSONL root";
  for (const Fixture& fixture : {Fixture{"room", 3, 3009, 64, 45},
                                 {"direct", 2, 3557, 15, 51},
                                 {"unranked", 1, 3254, 16, 43},
                                 {"rematch", 2, 6843, 17, 92},
                                 {"leave", 3, 1862, 47, 14}})
  {
    SCOPED_TRACE(fixture.name);
    std::ifstream file(std::filesystem::path(root) / fixture.name / "packets.jsonl");
    ASSERT_TRUE(file.good());
    std::vector<Json> rows;
    std::map<std::string, int> counts;
    int replies = 0, requests = 0, assignments = 0, binary = 0, peer_count = 0;
    for (std::string line; std::getline(file, line);)
    {
      auto& row = rows.emplace_back();
      ASSERT_TRUE(picojson::parse(row, line).empty());
      SCOPED_TRACE(Int(row, "n"));
      const auto direction = String(row, "direction");
      const auto type = String(row, "type");
      if (direction == "A>B" || direction == "B>A")
      {
        ++peer_count;
        ++counts[type];
        if (type != "ENet" && type != "F" && type != "C")
        {
          ASSERT_NO_FATAL_FAILURE(Binary(row));
          ++binary;
        }
      }
      else if (row.get("commands").is<Array>())
      {
        for (const auto& cmd : row.get("commands").get<Array>())
        {
          const auto& json = cmd.get("json");
          if (!json.is<Object>())
            continue;
          const auto kind = String(json, "type");
          if (direction.starts_with("mm>"))
          {
            const auto reply = Mm::ParseReply(json.serialize(), fixture.mode, Int(row, "dst"));
            ASSERT_TRUE(reply);
            ASSERT_EQ(reply->type, kind);
            ASSERT_FALSE(reply->rejected);
            ++replies;
            if (kind == "get-ticket-resp")
            {
              ++assignments;
              ASSERT_TRUE(reply->match);
              const auto& match = *reply->match;
              ASSERT_EQ(match.peers.size(), 2u);
              ASSERT_EQ(match.local_udp_port, Int(row, "dst"));
              ASSERT_EQ(match.is_host, json.get("isHost").get<bool>());
              ASSERT_EQ(match.match_id, String(json, "matchId"));
              ASSERT_EQ(reply->stages.size(), json.get("stages").get<Array>().size());
              for (size_t i = 0; i < match.peers.size(); ++i)
              {
                const auto& peer = match.peers[i];
                const auto& player = json.get("players").get(i);
                ASSERT_EQ(peer.server_slot, Int(player, "port") - 1);
                ASSERT_EQ(peer.slot, fixture.mode == 3 ? peer.server_slot :
                                      (peer.local == match.is_host ? 0 : 1));
                ASSERT_EQ(peer.local, player.get("isLocalPlayer").get<bool>());
                ASSERT_EQ(peer.local, match.local_slot == peer.slot);
                ASSERT_NE(reply->connect_data[peer.slot], 0u);
                if (!peer.local)
                  ASSERT_EQ(peer.ip + ":" + std::to_string(peer.port),
                            String(player, "ipAddressLan"));
              }
            }
          }
          else if (kind == "hello" || kind == "create-ticket")
          {
            ASSERT_NO_FATAL_FAILURE(Request(json, fixture.mode));
            ++requests;
          }
        }
      }
    }
    ASSERT_NO_FATAL_FAILURE(ControlRows(rows, counts["F"]));
    EXPECT_EQ(counts["S"], fixture.suggestions);
    EXPECT_EQ(peer_count, fixture.peer_count);
    EXPECT_EQ(replies, fixture.replies);
    EXPECT_EQ(requests, 4);
    EXPECT_GE(assignments, 2);
    std::cout << fixture.name << " binary=" << binary << " S=" << counts["S"]
              << " GBPQ=" << counts["G"] + counts["B"] + counts["P"] + counts["Q"]
              << " C=" << counts["C"] << " F=" << counts["F"] << " requests=" << requests
              << " replies=" << replies << " assignments=" << assignments << '\n';
  }
}

TEST(BoProtoMm, GameBuildKey)
{
  const Bytes boot{'b', 'o', 'o', 't'};
  const auto key = Mm::GameBuildKey(
      "/Project+//./rsbe/", boot, [](std::string_view path, size_t limit) -> std::optional<Bytes> {
        EXPECT_EQ(limit, 4u << 20);
        if (path == "Project+/NETPLAY.GCT")
          return Bytes{'c', 'o', 'd', 'e'};
        return {};
      });
  EXPECT_EQ(key, "Project+/rsbe:ba9a5708804941066054dcc2d91fb946");
}

TEST(BoProtoMm, ErrorsAndInvalidSlots)
{
  for (const auto* bad :
       {"{}", "[]", R"({"type":"hello-resp"}{})", R"({"type":"get-ticket-resp","players":[]})",
        R"({"type":"get-ticket-resp","matchId":"m","isHost":true,"players":[
                            {"port":2,"isLocalPlayer":true,"ipAddress":"127.0.0.1:42000"},
                            {"port":2,"isLocalPlayer":false,"ipAddress":"127.0.0.1:42001"}]})"})
    EXPECT_FALSE(Mm::ParseReply(bad, 2, 42));
  const auto error = Mm::ParseReply(R"({"type":"create-ticket-resp","error":"test"})", 2, 42);
  ASSERT_TRUE(error);
  EXPECT_TRUE(error->rejected);
  EXPECT_FALSE(error->match);
}
}  // namespace
}  // namespace Orca::BoProto
