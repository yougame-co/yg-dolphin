// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <SFML/Network/TcpListener.hpp>
#include <SFML/Network/TcpSocket.hpp>
#include <gtest/gtest.h>
#include <picojson.h>

#include "Core/Omc/Archive.h"
#include "Core/Omc/CupLive.h"
#include "Core/Omc/FriendWatch.h"
#include "Core/Omc/MatchSet.h"
#include "Core/Omc/OMC0/session.h"
#include "Core/Omc/Signing.h"
#include "OmcKitLive.h"
#include "omc/archive.h"
#include "omc/brawl_pplus0.h"
#include "omc/hash.h"
#include "omc/live.h"
#include "toy.h"

namespace
{
using namespace Omc;
using namespace std::chrono_literals;

std::string Hex(const void* p, size_t n)
{
  std::string out;
  for (size_t i = 0; i < n; ++i)
  {
    char two[3];
    std::snprintf(two, sizeof two, "%02x", static_cast<const u8*>(p)[i]);
    out += two;
  }
  return out;
}

std::vector<u8> FromHex(std::string_view hex)
{
  std::vector<u8> out;
  for (size_t i = 0; i + 1 < hex.size(); i += 2)
    out.push_back(static_cast<u8>(std::stoi(std::string(hex.substr(i, 2)), nullptr, 16)));
  return out;
}

u64 Now()
{
  return static_cast<u64>(std::time(nullptr));
}

// The kit's test keys: 32 times the same byte (tests/test_identity.c).
omc_key KeyOf(int n)
{
  omc_key k;
  u8 secret[32];
  std::memset(secret, n, sizeof secret);
  omc_key_load(&k, secret);
  return k;
}

// ---- the kit's complete receipt vector, played by Orca's OMC0 ----

struct Vector
{
  std::string kind, id, match;
  std::vector<u8> bytes;
};

std::map<std::string, Vector> Vectors()
{
  std::ifstream in(OMC_VECTORS "/receipts.txt");
  std::map<std::string, Vector> out;
  std::string line;
  while (std::getline(in, line))
  {
    if (line.empty() || line[0] == '#')
      continue;
    std::istringstream words(line);
    std::string name, kind, id, match, hex;
    words >> name >> kind >> id >> match >> hex;
    out[name] = {kind, id, match, FromHex(hex)};
  }
  return out;
}

constexpr u32 TOY_LAST = TOY_FIRST + 99;
constexpr u64 VECTOR_NOW = 1800000000u;

struct ToySide
{
  omc0_session* s = nullptr;
  ToySide* peer = nullptr;
  int port = 0;
  u32 bot = 0;
  u8 in[TOY_BYTES]{};
  bool playing = false, over = false;
  std::vector<std::vector<u8>> box;
  toy t{};
  std::array<toy, 64> saved{};
  std::vector<u8> receipt;
};

void ToySend(void* ctx, const void* p, size_t n)
{
  ToySide* const to = static_cast<ToySide*>(ctx)->peer;
  if (to->box.size() < 64)
    to->box.emplace_back(static_cast<const u8*>(p), static_cast<const u8*>(p) + n);
}

// test_identity.c's frame(), for the match its "complete" line comes from.
void ToyFrame(ToySide* d, u64 now)
{
  static const u8 setup[8] = {0, 0, 0, 7, 0, 0, 7, 8};
  for (const auto& packet : d->box)
    omc0_receive(d->s, packet.data(), packet.size(), now);
  d->box.clear();
  if (d->playing)
  {
    toy_bot(&d->bot, d->in);
    omc0_add_input(d->s, d->port, d->in);
  }
  int n = 0;
  for (const omc0_event* e = omc0_update(d->s, now, &n); n--; ++e)
  {
    switch (e->type)
    {
    case OMC0_CONNECTED:
      if (!d->port)
        omc0_setup(d->s, setup, sizeof setup, 1, 2);
      break;
    case OMC0_SETUP:
      if (d->port)
        break;
      omc0_barrier(d->s, e->data, e->len);
      [[fallthrough]];
    case OMC0_BARRIER:
      toy_start(&d->t, e->data);
      omc0_ready(d->s, toy_l1(&d->t));
      break;
    case OMC0_START:
      d->playing = true;
      break;
    case OMC0_SAVE:
      d->saved[e->frame % 64] = d->t;
      break;
    case OMC0_LOAD:
      d->t = d->saved[e->frame % 64];
      break;
    case OMC0_ADVANCE:
      toy_run(&d->t, e->inputs);
      if (e->frame % TOY_EVERY == 0)
        omc0_add_hash(d->s, e->frame, toy_l1(&d->t));
      if (e->frame == TOY_LAST)
      {
        omc_result r{};
        r.final_frame = TOY_LAST;
        r.final_l1 = toy_l1(&d->t);
        r.n_ports = 2;
        r.ports[0].placement = 1;
        r.ports[1].port = 1;
        r.ports[1].placement = 2;
        r.ports[0].stocks = 2;
        r.ports[0].damage_bits = 0x42280000u;
        omc0_finish(d->s, &r);
      }
      break;
    case OMC0_RESULT:
    case OMC0_DESYNC:
    case OMC0_LEFT:
    {
      size_t len = 0;
      if (const void* p = omc0_session_receipt(d->s, &len))
        d->receipt.assign(static_cast<const u8*>(p), static_cast<const u8*>(p) + len);
      d->playing = false;
      d->over = true;
      break;
    }
    default:
      break;
    }
  }
}

// ---- a Project+ 1v1 between two Orca sessions ----

constexpr u32 FIRST = OMC_BPP0_START_FRAME, EVERY = 30, LAST = FIRST + 99;
constexpr const char* ISSUER_HOST = "issuer.test";
constexpr const char* REPLAYS = "https://issuer.test/api/omc/replays";

// A real brawl-pplus@0 setup record: the profile's rules and the start values builds write.
std::vector<u8> BppSetupWith(const std::vector<std::string>& extra_start, bool live = false)
{
  const auto s = std::make_unique<omc_bpp0_setup>();
  s->ports[0].character = 0x02;
  s->ports[1].character = 0x05;
  s->ports[2].state = s->ports[3].state = 3;
  omc_bpp0_rules(s.get());
  for (const char* name : {"game_frame", "rng.0", "serial", "frame_end_present", "alt_costume.1",
                           "task_order.13.StLoaderPlayer", "task_order.13.StLoaderPlayer#2",
                           "task_order.57.ftManager"})
    EXPECT_EQ(omc_bpp0_add_value(s->start, &s->n_start, name, 7), 0);
  if (live)
  {
    s->start[0].value = 1;  // game_frame at the barrier
    s->countdown_pad[2][0x38] = s->countdown_pad[3][0x38] = 0xff;
  }
  for (const std::string& name : extra_start)
    EXPECT_EQ(omc_bpp0_add_value(s->start, &s->n_start, name.c_str(), 1), 0) << name;
  std::vector<u8> out(OMC_BPP0_MAX_SETUP);
  out.resize(omc_bpp0_setup_encode(s.get(), out.data(), out.size()));
  EXPECT_FALSE(out.empty());
  return out;
}

std::vector<u8> BppSetup(const char* extra_start = nullptr)
{
  return BppSetupWith(extra_start ? std::vector<std::string>{extra_start} :
                                    std::vector<std::string>{});
}

// Unpadded base64url, as a Find ticket's claims are written.
std::string B64Url(std::string_view bytes)
{
  static constexpr char CHARS[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  std::string out;
  u32 bits = 0;
  int count = 0;
  for (const char c : bytes)
  {
    bits = bits << 8 | static_cast<u8>(c);
    count += 8;
    while (count >= 6)
    {
      count -= 6;
      out += CHARS[(bits >> count) & 63];
    }
  }
  if (count)
    out += CHARS[(bits << (6 - count)) & 63];
  return out;
}

// A seat's declaration as its Find ticket gives it. Both seats of one pool and mode have the same;
// `pool` differs here only so the tests see host and guest in order.
Archive::Declaration Seat(const char* pool = "omc-0:pplus")
{
  return Archive::SeatDeclaration("project-plus", "unranked", 2, pool);
}

// Two players with their seats, the matchmaker's ticket both carry, and their 1v1 declarations.
struct World
{
  omc_key issuer{}, player[2]{}, session[2]{};
  std::array<u8, 8> key_id{};
  std::vector<u8> ticket;
  omc_identity id[2]{};
  std::array<Archive::Declaration, 2> declaration{Seat(), Seat("omc-0:pplus-guest")};
  std::array<bool, 2> sends_token{true, true};
  // A HELLO token to send in place of Token(declaration), as another build might.
  std::array<std::optional<std::vector<u8>>, 2> raw_token;
  u64 not_after = Now() + 600;  // the ticket's

  // `ticket_mode`: the mode the matchmaker's ticket names (the match plays "1v1"). `forged`: another
  // key signs the ticket, which still names the issuer's key id.
  explicit World(const char* ticket_mode = "1v1", bool forged = false)
  {
    EXPECT_EQ(omc_key_new(&issuer), 0);
    u8 digest[32];
    omc_sha256(issuer.id, 32, digest);
    std::memcpy(key_id.data(), digest, key_id.size());
    omc_ticket t{};
    std::snprintf(t.matchmaker, sizeof t.matchmaker, "%s", ISSUER_HOST);
    std::snprintf(t.profile, sizeof t.profile, "%s", OMC_BPP0_PROFILE);
    std::snprintf(t.mode, sizeof t.mode, "%s", ticket_mode);
    std::memcpy(t.key_id, key_id.data(), key_id.size());
    std::memset(t.id, 0x77, sizeof t.id);
    t.fingerprint[0] = 1;
    t.n_seats = 2;
    t.seats[1].machine = 1;
    t.not_after = not_after;
    for (int i = 0; i < 2; ++i)
    {
      EXPECT_EQ(omc_key_new(&player[i]), 0);
      EXPECT_EQ(omc_key_new(&session[i]), 0);
      std::memcpy(t.seats[i].player, player[i].id, 32);
    }
    omc_key forger{};
    if (forged)
      EXPECT_EQ(omc_key_new(&forger), 0);
    ticket.resize(1024);
    ticket.resize(omc_ticket_write(&t, forged ? &forger : &issuer, ticket.data(), ticket.size()));
    EXPECT_FALSE(ticket.empty());
    for (int i = 0; i < 2; ++i)
    {
      EXPECT_EQ(omc_identity_new(&id[i], &session[i]), 0);
      EXPECT_EQ(omc_seat_sign(&id[i].seats[0], &player[i], OMC_BPP0_PROFILE, session[i].id, 0,
                              Now() + 3600),
                0);
      id[i].n_seats = 1;
      id[i].ticket = ticket.data();
      id[i].ticket_len = ticket.size();
    }
  }

  // `listed_id`: the key id the document gives the key, in place of its own.
  std::string IssuerJson(bool replays = true, const omc_key* signer = nullptr,
                         const std::vector<std::string>& withdrawn = {},
                         const std::array<u8, 8>* listed_id = nullptr) const
  {
    const omc_key& key = signer ? *signer : issuer;
    u8 digest[32];
    omc_sha256(key.id, 32, digest);
    if (listed_id)
      std::memcpy(digest, listed_id->data(), listed_id->size());
    std::string list;
    for (const std::string& entry : withdrawn)
      list += (list.empty() ? "\"" : ",\"") + entry + "\"";
    std::string json = R"({"results":"https://issuer.test/api/results","keys":[{"id":")" +
                       Hex(digest, 8) + R"(","key":")" + Hex(key.id, 32) + R"("}],"withdrawn":[)" +
                       list + R"(],"version":{"major":1,"minor":0},)"
                       R"("pools":[{"id":0,"major":0,"minMinor":0,"minor":4,"newest":true}])";
    if (replays)
      json += std::string(R"(,"replays":")") + REPLAYS + "/\"";
    return json + "}";
  }
};

// A stand-in for the live service. One worker writes each receiver. Inspect only after Drain.
struct Receiver
{
  using Clock = std::chrono::steady_clock;
  std::thread::id game_thread = std::this_thread::get_id();
  bool on_game_thread = false;
  int status = 200;
  Clock::duration outage{};  // from the first batch on, every post but the closing one fails this long
  Clock::time_point down_since{};
  std::promise<void> voted, sent;
  std::shared_future<void> blocked;
  bool timed_out = false;
  std::vector<std::string> listings;
  std::vector<std::vector<u8>> frames;
  std::vector<Clock::time_point> posted;
  Clock::time_point closed{};

  static int Post(void* context, const char* suffix, const u8* data, size_t size)
  {
    auto& out = *static_cast<Receiver*>(context);
    out.on_game_thread |= std::this_thread::get_id() == out.game_thread;
    out.posted.push_back(Clock::now());
    if (*suffix && out.outage > Clock::duration{})
    {
      if (out.down_since == Clock::time_point{})
      {
        out.down_since = Clock::now();
        out.sent.set_value();
      }
      if (Clock::now() - out.down_since < out.outage)
        return 503;
      out.frames.emplace_back(data, data + size);
      return out.status;
    }
    if (*suffix)
    {
      out.frames.emplace_back(data, data + size);
      if (out.frames.size() == 1)
        out.sent.set_value();
    }
    else
    {
      out.listings.emplace_back(reinterpret_cast<const char*>(data), size);
      if (out.listings.back().find(R"("expires":0,)") != std::string::npos)
      {
        out.closed = Clock::now();
        return 200;
      }
      if (out.listings.size() == 1)
      {
        out.voted.set_value();
        if (out.blocked.valid())
          out.timed_out = out.blocked.wait_for(5s) != std::future_status::ready;
      }
    }
    return out.status;
  }
};

struct LiveTrial
{
  static constexpr char GRANT[] =
      R"({"id":"00112233445566778899aabbccddeeff","winsRequired":2,"bestOf":3,"expires":5400000})";
  std::string cup = R"({"games":[],"live":"https://staging.yougame.co/api/omc/live"})";
  OnlineMode mode = OnlineMode::Cup;
  Receiver receivers[2];
  bool expect_votes = true;
  bool quit = false, drop = false;
  FriendWatchPermission* watch[2]{};  // no cup: what the room told this side
  std::function<void(int)> step;     // before each step of the match
  Receiver::Clock::time_point ended{};
};

struct Side
{
  LiveTrial* trial = nullptr;
  CupLive feed;
  bool started = false, offline = false;
  omc0_session* s = nullptr;
  Side* peer = nullptr;
  int port = 0;
  bool over = false, desync = false;
  u64 state = 0;
  std::array<u64, 64> saved{};
  std::vector<std::vector<u8>> box;
  std::vector<u8> receipt;
  const std::vector<u8>* setup = nullptr;
};

void SendTo(void* ctx, const void* p, size_t n)
{
  Side* const to = static_cast<Side*>(ctx)->peer;
  if (to->offline)
    return;
  to->box.emplace_back(static_cast<const u8*>(p), static_cast<const u8*>(p) + n);
}

u64 L1(u64 state)
{
  return omc_xxh3(&state, sizeof state);
}

void Frame(Side* d, u64 now)
{
  for (const auto& packet : d->box)
    omc0_receive(d->s, packet.data(), packet.size(), now);
  d->box.clear();
  const u8 input[OMC_BPP0_PAD_BYTES] = {static_cast<u8>(d->port + 1)};
  if (!d->over)
    omc0_add_input(d->s, d->port, input);
  int n = 0;
  for (const omc0_event* e = omc0_update(d->s, now, &n); n--; ++e)
  {
    switch (e->type)
    {
    case OMC0_CONNECTED:
      if (d->port == 0)
        omc0_setup(d->s, d->setup->data(), d->setup->size(), 1, 2);
      break;
    case OMC0_SETUP:
      if (d->port != 0)
        break;
      omc0_barrier(d->s, e->data, e->len);
      [[fallthrough]];
    case OMC0_BARRIER:
      d->state = 7;
      omc0_ready(d->s, L1(d->state));
      break;
    case OMC0_START:
      if (d->trial)
      {
        MatchSet match;
        ASSERT_TRUE(match.Begin(d->trial->mode, d->port, LiveTrial::GRANT, now, d->trial->cup));
        d->feed.Start(d->s, static_cast<u8>(d->port), match, Receiver::Post,
                      &d->trial->receivers[d->port]);
        d->started = true;
      }
      break;
    case OMC0_SAVE:
      d->saved[e->frame % 64] = d->state;
      break;
    case OMC0_LOAD:
      d->state = d->saved[e->frame % 64];
      break;
    case OMC0_ADVANCE:
      d->state = d->state * 31 + e->inputs[0] + e->inputs[d->trial ? OMC_BPP0_PAD_BYTES : 4] * 7;
      if (d->desync && e->frame == 170)
        d->state ^= 1;
      if (e->frame % EVERY == 0)
        omc0_add_hash(d->s, e->frame, L1(d->state));
      if (e->frame == LAST)
      {
        omc_result r{};
        r.final_frame = LAST;
        r.final_l1 = L1(d->state);
        r.n_ports = 2;
        r.ports[0].placement = 1;
        r.ports[1].port = 1;
        r.ports[1].placement = 2;
        omc0_finish(d->s, &r);
      }
      break;
    case OMC0_RESULT:
    case OMC0_DESYNC:
    case OMC0_LEFT:
    {
      if (d->trial)
      {
        if (d->port == 0 && !d->trial->drop)
          d->trial->ended = Receiver::Clock::now();
        if (e->type == OMC0_RESULT)
          d->feed.Finish(d->s);
        else
          d->feed.Stop();
      }
      size_t len = 0;
      if (const void* p = omc0_session_receipt(d->s, &len))
        d->receipt.assign(static_cast<const u8*>(p), static_cast<const u8*>(p) + len);
      d->over = true;
      break;
    }
    default:
      break;
    }
  }
  if (d->trial && d->trial->watch[d->port])
  {
    d->feed.Watch(d->s, static_cast<u8>(d->port), d->trial->watch[d->port]->Current(),
                  Receiver::Post, &d->trial->receivers[d->port]);
  }
  else if (d->trial)
  {
    d->feed.Capture(d->s);
  }
}

// What each side keeps at the match's end, as Live does: its receipt, a copy of its recording and the
// other player's declaration from their HELLO token.
struct Played
{
  std::array<std::vector<u8>, 2> receipts;
  std::array<Archive::Record, 2> records;
  std::array<std::optional<Archive::Declaration>, 2> theirs;
};

// `extra_start`: a start value more in the match's setup.
Played Play(const World& w, bool desync = false, const char* extra_start = nullptr,
            LiveTrial* trial = nullptr)
{
  static const u8 fp[32] = {1};
  const std::vector<u8> setup = trial ? BppSetupWith({}, true) : BppSetup(extra_start);
  Side h, g;
  h.trial = g.trial = trial;
  g.port = 1;
  h.peer = &g;
  g.peer = &h;
  g.desync = desync;
  h.setup = g.setup = &setup;
  std::array<std::vector<u8>, 2> tokens;
  for (int i = 0; i < 2; ++i)
  {
    Side* const d = i ? &g : &h;
    if (w.raw_token[i])
      tokens[i] = *w.raw_token[i];
    else if (w.sends_token[i])
      tokens[i] = Archive::Token(w.declaration[i]);
    omc0_config c{};
    c.host = i == 0;
    c.secret = "archive test";
    c.secret_len = 12;
    c.profile = OMC_BPP0_PROFILE;
    c.build = "test";
    c.input_bytes = trial ? OMC_BPP0_PAD_BYTES : 4;
    c.first_frame = FIRST;
    c.hash_every = EVERY;
    c.frame_us = 16683;
    c.delay = 1;
    c.max_prediction = 7;
    c.send = SendTo;
    c.ctx = d;
    c.me = &w.id[i];
    c.unix_time = Now();
    c.token = tokens[i].empty() ? nullptr : tokens[i].data();
    c.token_len = tokens[i].size();
    d->s = omc0_session_new(&c);
    EXPECT_NE(d->s, nullptr);
    omc0_offer_mode(d->s, "1v1", fp);
  }
  u64 now = 0;
  for (int i = 0; i < 400 && !(h.over && g.over); ++i, now += 16683)
  {
    if (trial && trial->step)
      trial->step(i);
    Frame(&h, now);
    Frame(&g, now);
    if (trial && h.started && g.started)
    {
      h.started = g.started = false;
      // The simulated game otherwise finishes in milliseconds, before the worker gets a turn.
      if (trial->expect_votes)
      {
        for (auto& receiver : trial->receivers)
          EXPECT_EQ(receiver.voted.get_future().wait_for(3s), std::future_status::ready);
        if (trial->receivers[0].status == 200)
          EXPECT_EQ(trial->receivers[0].sent.get_future().wait_for(3s), std::future_status::ready);
      }
      if (trial->drop)
      {
        // Lose both directions after START, including the packets in flight.
        trial->ended = Receiver::Clock::now();
        h.offline = g.offline = true;
        h.box.clear();
        g.box.clear();
        now += 8000000;
      }
      if (trial->quit)
      {
        trial->ended = Receiver::Clock::now();
        h.feed.Stop();
        h.over = true;
        omc0_leave(h.s, "quit");
      }
    }
  }
  EXPECT_TRUE(h.over && g.over);
  Played out;
  for (int i = 0; i < 2; ++i)
  {
    Side* const d = i ? &g : &h;
    out.receipts[i] = d->receipt;
    out.records[i] = Archive::Snapshot(omc0_session_record(d->s));
    omc0_peer_info peer{};
    if (omc0_peer(d->s, &peer) == 0 && peer.token)
      out.theirs[i] = Archive::FromToken({peer.token, peer.token_len});
    omc0_session_free(d->s);
  }
  return out;
}

TEST(OmcCupLive, BothSignOnlyHostSendsAllConfirmedRowsAndClosesAfterResult)
{
  const World w;
  LiveTrial trial;
  const Played played = Play(w, false, nullptr, &trial);
  // Both sessions and both publishers are gone. The worker owns everything it still needs.
  ASSERT_TRUE(CupLive::Drain());
  const Receiver& host = trial.receivers[0];
  const Receiver& guest = trial.receivers[1];
  EXPECT_GE(host.closed - trial.ended, 5s);
  EXPECT_EQ(guest.closed, Receiver::Clock::time_point{});
  EXPECT_TRUE(guest.frames.empty());
  ASSERT_GE(host.frames.size(), 2u);
  EXPECT_EQ(played.receipts[0], played.receipts[1]);
  omc_receipt result{};
  ASSERT_EQ(omc_receipt_read(&result, played.receipts[0].data(), played.receipts[0].size()), 0);
  ASSERT_EQ(result.kind, OMC_COMPLETE);

  // Construct the expected listing independently from the receipt and the Cup contract.
  omc_live_manifest manifest{};
  std::memcpy(manifest.match, result.match, sizeof manifest.match);
  std::memcpy(manifest.setup, result.setup, sizeof manifest.setup);
  std::snprintf(manifest.game, sizeof manifest.game, "%s", OMC_BPP0_PROFILE);
  std::snprintf(manifest.mode, sizeof manifest.mode, "%s", OMC_BPP0_1V1);
  manifest.policy.minor = 4;
  manifest.policy.audience = OMC_LIVE_PUBLIC;
  constexpr std::string_view declaration = R"(["omc-cup-live-1","brawl-pplus@0"])";
  u64 expires[2]{};
  u8 signatures[2][64]{};
  for (int i = 0; i < 2; ++i)
  {
    const Receiver& receiver = trial.receivers[i];
    EXPECT_FALSE(receiver.on_game_thread);
    ASSERT_FALSE(receiver.listings.empty());
    const auto& body = receiver.listings.front();
    EXPECT_EQ(body.find(Hex(w.ticket.data(), w.ticket.size())), std::string::npos);
    picojson::value listing;
    ASSERT_TRUE(picojson::parse(listing, body).empty());
    ASSERT_TRUE(listing.get("signer").is<double>());
    EXPECT_EQ(listing.get("signer").get<double>(), i);
    ASSERT_TRUE(listing.get("expires").is<double>());
    expires[i] = static_cast<u64>(listing.get("expires").get<double>());
    ASSERT_TRUE(listing.get("signature").is<std::string>());
    const auto signature = FromHex(listing.get("signature").get<std::string>());
    ASSERT_EQ(signature.size(), sizeof signatures[i]);
    std::memcpy(signatures[i], signature.data(), signature.size());
    std::memcpy(manifest.peers[i], w.session[i].id, sizeof manifest.peers[i]);
    omc_sha256(declaration.data(), declaration.size(), manifest.policy.declarations[i]);
  }
  EXPECT_EQ(omc_live_check(&manifest, expires, signatures, Now()), 0);

  omc_live_cursor cursor{};
  std::vector<u8> rows;
  for (const auto& packet : host.frames)
  {
    ASSERT_EQ(omc_live_verify(&cursor, &manifest, packet.data(), packet.size()), 0);
    if (cursor.seq > 1)
      rows.insert(rows.end(), packet.begin() + 64, packet.end() - 64);
  }
  ASSERT_TRUE(played.records[0]);
  u32 first = 0, count = 0;
  ASSERT_EQ(omc_record_inputs(played.records[0].get(), &first, &count, nullptr, nullptr, nullptr), 0);
  EXPECT_EQ(cursor.next, first + count);
  ASSERT_EQ(cursor.width, 2u * OMC_BPP0_PAD_BYTES);
  ASSERT_EQ(rows.size(), count * cursor.width);
  for (u32 i = 0; i < count; ++i)
  {
    const auto* row = omc_record_input(played.records[0].get(), first + i);
    ASSERT_NE(row, nullptr);
    EXPECT_EQ(std::memcmp(row, rows.data() + i * cursor.width, cursor.width), 0);
  }
}

TEST(OmcCupLive, NoPermissionOrUntrustedAddressNeverPosts)
{
  const World w;
  for (const char* cup : {R"({"games":[]})", R"({"games":[],"watch":true})",
                          R"({"games":[],"live":""})", R"({"games":[],"live":true})",
                          R"({"games":[],"live":"http://yougame.co/api/omc/live"})",
                          R"({"games":[],"live":"https://notyougame.co/api/omc/live"})",
                          R"({"games":[],"live":"https://yougame.co:443/api/omc/live"})",
                          R"({"games":[],"live":"https://yougame.co/api/omc/live?extra"})"})
  {
    LiveTrial trial;
    trial.cup = cup;
    trial.expect_votes = false;
    const Played played = Play(w, false, nullptr, &trial);
    ASSERT_TRUE(CupLive::Drain());
    EXPECT_FALSE(played.receipts[0].empty());
    EXPECT_EQ(played.receipts[0], played.receipts[1]);
    for (const auto& receiver : trial.receivers)
      EXPECT_TRUE(receiver.listings.empty() && receiver.frames.empty());
  }
}

TEST(OmcCupLive, AddressCannotCarryOverOrAuthorizeAnotherModeOrUnmatchedTickets)
{
  LiveTrial trial;
  MatchSet match;
  ASSERT_TRUE(match.Begin(OnlineMode::Cup, 0, LiveTrial::GRANT, 0, trial.cup));
  ASSERT_FALSE(match.LiveBase().empty());
  ASSERT_TRUE(match.Begin(OnlineMode::Cup, 0, LiveTrial::GRANT, 0, R"({"games":[0]})"));
  EXPECT_TRUE(match.LiveBase().empty());

  World w;
  trial.expect_votes = false;
  trial.mode = OnlineMode::Ranked;
  Play(w, false, nullptr, &trial);
  ASSERT_TRUE(CupLive::Drain());
  for (const auto& receiver : trial.receivers)
    EXPECT_TRUE(receiver.listings.empty() && receiver.frames.empty());
  LiveTrial missing;
  missing.expect_votes = false;
  w.id[1].ticket = nullptr;
  w.id[1].ticket_len = 0;
  Play(w, false, nullptr, &missing);
  ASSERT_TRUE(CupLive::Drain());
  for (const auto& receiver : missing.receivers)
    EXPECT_TRUE(receiver.listings.empty() && receiver.frames.empty());
}

TEST(OmcCupLive, DropQuitAndDesyncWithdrawBothSeatsWithoutWaitingForResult)
{
  const World w;
  enum class End { Drop, Quit, Desync };
  for (const auto end : {End::Drop, End::Quit, End::Desync})
  {
    LiveTrial trial;
    trial.quit = end == End::Quit;
    trial.drop = end == End::Drop;
    Play(w, end == End::Desync, nullptr, &trial);
    ASSERT_TRUE(CupLive::Drain());
    for (const auto& receiver : trial.receivers)
    {
      EXPECT_NE(receiver.closed, Receiver::Clock::time_point{});
      EXPECT_LT(receiver.closed - trial.ended, 3s);
    }
  }
}

// The relay is away when the match ends and comes back after that: viewers still get its end.
TEST(OmcCupLive, WhatIsLeftGoesOutAfterTheMatch)
{
  const World w;
  LiveTrial trial;
  trial.receivers[0].outage = 8s;
  const Played played = Play(w, false, nullptr, &trial);
  ASSERT_TRUE(CupLive::Drain(40s));
  const Receiver& host = trial.receivers[0];
  EXPECT_GE(host.closed - trial.ended, 8s);
  ASSERT_GE(host.frames.size(), 2u);
  std::size_t rows = 0;
  for (std::size_t i = 1; i < host.frames.size(); ++i)
    rows += (host.frames[i].size() - 128) / (2 * OMC_BPP0_PAD_BYTES);
  u32 first = 0, count = 0;
  ASSERT_TRUE(played.records[0]);
  ASSERT_EQ(omc_record_inputs(played.records[0].get(), &first, &count, nullptr, nullptr, nullptr), 0);
  EXPECT_EQ(rows, count);
}

// Every batch leaves in small pieces at one rate for the whole program.
TEST(OmcCupLive, TheUploadStaysUnderItsRateAlsoForTwoMatches)
{
  constexpr u32 RATE = 24000;
  EXPECT_EQ(OmcKit::LivePace{}.rate, RATE);
  const std::vector<u8> batch(12000, 7);
  const auto send = [&] {
    OmcKit::LiveBody body(batch.data(), batch.size(), RATE, nullptr);
    std::vector<char> room(65536);
    std::size_t sent = 0;
    while (const std::size_t n = body.Next(room.data(), room.size()))
    {
      EXPECT_LE(n, 1200u);
      sent += n;
    }
    EXPECT_EQ(sent, batch.size());
  };
  const auto start = std::chrono::steady_clock::now();
  std::thread other(send);
  send();
  other.join();
  // 24,000 bytes. The first pieces may leave at once.
  EXPECT_GE(std::chrono::steady_clock::now() - start, 850ms);
}

TEST(OmcCupLive, ABrokenOffMatchOrAClosedGameEndsAnUploadAtOnce)
{
  const std::vector<u8> batch(16000, 7);
  for (const bool closing : {true, false})
  {
    std::atomic<bool> end{false}, never{false};
    OmcKit::LiveBody body(batch.data(), batch.size(), 2400, closing ? &end : &never,
                          closing ? &never : &end);
    std::vector<char> room(65536);
    EXPECT_EQ(body.Next(room.data(), room.size()), 1200u);
    std::thread later([&] {
      std::this_thread::sleep_for(100ms);
      end = true;
    });
    const auto start = std::chrono::steady_clock::now();
    std::size_t last = 0;
    while ((last = body.Next(room.data(), room.size())) != OmcKit::LiveBody::GIVE_UP && last)
    {
    }
    EXPECT_EQ(last, OmcKit::LiveBody::GIVE_UP);
    EXPECT_LT(std::chrono::steady_clock::now() - start, 1s);
    later.join();
  }
}

TEST(OmcCupLive, HeldRequestFailureOrMissingPeerCannotHoldTheMatch)
{
  const World w;
  for (int status : {202, 404, 503})
  {
    LiveTrial trial;
    std::promise<void> release;
    for (auto& receiver : trial.receivers)
      receiver.status = status;
    if (status == 503)
      trial.receivers[0].blocked = release.get_future().share();
    const Played played = Play(w, false, nullptr, &trial);
    release.set_value();
    ASSERT_TRUE(CupLive::Drain());
    EXPECT_EQ(played.receipts[0], played.receipts[1]);
    omc_receipt result{};
    ASSERT_EQ(omc_receipt_read(&result, played.receipts[0].data(), played.receipts[0].size()), 0);
    EXPECT_EQ(result.kind, OMC_COMPLETE);
    for (const auto& receiver : trial.receivers)
    {
      EXPECT_FALSE(receiver.on_game_thread);
      EXPECT_FALSE(receiver.timed_out);
      EXPECT_TRUE(receiver.frames.empty());
    }
  }
}

// ---- a friend watches ----

constexpr char FRIEND_LIVE[] =
    R"({"t":"live","v":1,"base":"https://staging.yougame.co/api/omc/live","for":60})";
constexpr char FRIEND_STOP[] = R"({"t":"live","v":1,"stop":1})";
constexpr int MID_GAME = 60;  // steps of Play: the game runs from about step 5 to 110

void Tell(FriendWatchPermission& watch, std::string_view text)
{
  picojson::value message;
  ASSERT_TRUE(picojson::parse(message, std::string(text)).empty());
  watch.Hear(message.get<picojson::object>(), text.size());
}

// What a room with this one other player leaves of `text`.
FriendWatch Heard(std::string_view text)
{
  FriendWatchPermission watch;
  watch.Seats("room", "peer");
  Tell(watch, text);
  return watch.Current();
}

// Every confirmed row, once and in order.
void ExpectAllRows(const Receiver& receiver, const omc_record* record)
{
  constexpr size_t WIDTH = 2 * OMC_BPP0_PAD_BYTES;
  std::vector<u8> rows;
  for (size_t i = 1; i < receiver.frames.size(); ++i)
    rows.insert(rows.end(), receiver.frames[i].begin() + 64, receiver.frames[i].end() - 64);
  u32 first = 0, count = 0;
  ASSERT_NE(record, nullptr);
  ASSERT_EQ(omc_record_inputs(record, &first, &count, nullptr, nullptr, nullptr), 0);
  ASSERT_EQ(rows.size(), count * WIDTH);
  for (u32 i = 0; i < count; ++i)
    EXPECT_EQ(std::memcmp(omc_record_input(record, first + i), rows.data() + i * WIDTH, WIDTH), 0);
}

int Withdrawals(const Receiver& receiver)
{
  return static_cast<int>(std::ranges::count_if(receiver.listings, [](const std::string& body) {
    return body.find(R"("expires":0,)") != std::string::npos;
  }));
}

struct FriendTrial : LiveTrial
{
  FriendTrial()
  {
    mode = OnlineMode::Ranked;
    expect_votes = false;
    for (int i = 0; i < 2; ++i)
      room[i].Seats("room", i ? "host" : "guest");
  }
  // Until this side's feed is on the line.
  void AwaitSent(int side)
  {
    EXPECT_EQ(receivers[side].voted.get_future().wait_for(3s), std::future_status::ready);
    EXPECT_EQ(receivers[side].sent.get_future().wait_for(3s), std::future_status::ready);
  }
  FriendWatchPermission room[2];
};

TEST(OmcFriendWatch, OnlyTheTwoAddressesCount)
{
  for (const std::string base :
       {"https://staging.yougame.co/api/omc/live", "https://yougame.co/api/omc/live"})
  {
    const auto heard = Heard(R"({"t":"live","v":1,"base":")" + base + R"(","for":60})");
    ASSERT_TRUE(heard.permit) << base;
    EXPECT_TRUE(heard.permit->Open());
    EXPECT_EQ(heard.base, base);
  }
  for (const std::string base :
       {"", "http://yougame.co/api/omc/live", "https://yougame.co/api/omc/live/",
        "https://yougame.co/api/omc/live?x", "https://yougame.co/api/omc/liv",
        "https://yougame.co:443/api/omc/live", "https://www.yougame.co/api/omc/live",
        "https://any.yougame.co/api/omc/live", "https://YouGame.co/api/omc/live",
        "https://yougame.co.example/api/omc/live", "https://x@yougame.co/api/omc/live",
        "https://127.0.0.1/api/omc/live"})
  {
    EXPECT_FALSE(Heard(R"({"t":"live","v":1,"base":")" + base + R"(","for":60})").permit) << base;
  }
}

TEST(OmcFriendWatch, NeverLongerThanAMinuteOnOneMessage)
{
  const std::string start = R"({"t":"live","v":1,"base":"https://yougame.co/api/omc/live","for":)";
  for (const char* time : {"0", "-1", "61", "3600", "1e9", "1.5", "\"60\"", "true", "null", "[60]"})
    EXPECT_FALSE(Heard(start + time + "}").permit) << time;
  EXPECT_FALSE(Heard(R"({"t":"live","v":1,"base":"https://yougame.co/api/omc/live"})").permit);

  FriendWatchPermission watch;
  watch.Seats("room", "peer");
  Tell(watch, start + "60}");
  Tell(watch, start + "60}");  // renewed, never added up
  const auto permit = watch.Current().permit;
  ASSERT_TRUE(permit);
  const auto now = OmcKit::LivePermit::Clock::now();
  EXPECT_TRUE(permit->Open(now + 55s));
  EXPECT_FALSE(permit->Open(now + 60s + 1ms));
  // Each message replaces the old time, a shorter one too.
  Tell(watch, start + "1}");
  EXPECT_FALSE(permit->Open(now + 5s));

  OmcKit::LivePermit direct;
  EXPECT_FALSE(direct.Open());
  direct.Allow(3600s);
  EXPECT_FALSE(direct.Open(OmcKit::LivePermit::Clock::now() + 61s));
}

TEST(OmcFriendWatch, ABrokenOrTooLargeMessageChangesNothing)
{
  constexpr char rest[] = R"("base":"https://yougame.co/api/omc/live","for":60)";
  for (const std::string head :
       {R"({"t":"live",)", R"({"t":"live","v":2,)", R"({"t":"live","v":"1",)"})
    EXPECT_FALSE(Heard(head + rest + "}").permit) << head;
  EXPECT_FALSE(Heard(R"({"t":"live","v":1,"base":7,"for":60})").permit);
  const std::string large = R"({"t":"live","v":1,"pad":")" + std::string(500, 'x') + "\",";
  EXPECT_FALSE(Heard(large + rest + "}").permit);

  // What was allowed stays as it is.
  FriendWatchPermission watch;
  watch.Seats("room", "peer");
  Tell(watch, FRIEND_LIVE);
  const auto permit = watch.Current().permit;
  for (const char* text : {R"({"t":"live","v":1,"stop":0})", R"({"t":"live","v":1,"stop":true})",
                           R"({"t":"live","v":2,"stop":1})", R"({"t":"live","v":1})",
                           R"({"t":"live","v":1,"base":"https://example.com","for":5})"})
  {
    Tell(watch, text);
    EXPECT_TRUE(watch.Current().permit == permit && permit->Open()) << text;
  }
}

TEST(OmcFriendWatch, HoldsForThisRoomAndTheseTwoPlayers)
{
  FriendWatchPermission watch;
  Tell(watch, FRIEND_LIVE);
  EXPECT_FALSE(watch.Current().permit);  // in no room
  watch.Seats("room", "");
  Tell(watch, FRIEND_LIVE);
  EXPECT_FALSE(watch.Current().permit);  // nobody there to have said yes

  watch.Seats("room", "peer");
  Tell(watch, FRIEND_LIVE);
  const auto permit = watch.Current().permit;
  ASSERT_TRUE(permit);
  // The same two again, and the next game after a match.
  watch.Seats("room", "peer");
  watch.Left(true);
  EXPECT_FALSE(watch.Current().permit);
  watch.Seats("room", "peer");
  EXPECT_EQ(watch.Current().permit, permit);

  // The seat empty, then the same player back: only a new word counts.
  watch.Seats("room", "");
  EXPECT_FALSE(watch.Current().permit);
  watch.Seats("room", "peer");
  EXPECT_FALSE(watch.Current().permit);
  Tell(watch, FRIEND_LIVE);
  EXPECT_TRUE(watch.Current().permit);

  // Somebody else. A stop still reaches the match with the old player. A new word is a new permit.
  watch.Seats("room", "stranger");
  EXPECT_FALSE(watch.Current().permit);
  EXPECT_FALSE(permit->Withdrawn());
  Tell(watch, FRIEND_STOP);
  EXPECT_TRUE(permit->Withdrawn());
  Tell(watch, FRIEND_LIVE);
  const auto other = watch.Current().permit;
  ASSERT_TRUE(other);
  EXPECT_NE(other, permit);
  EXPECT_TRUE(other->Open());

  watch.Seats("another room", "stranger");
  EXPECT_FALSE(watch.Current().permit);
  Tell(watch, FRIEND_LIVE);
  EXPECT_NE(watch.Current().permit, other);
  watch.Left(false);
  EXPECT_FALSE(watch.Current().permit);
  watch.Seats("another room", "stranger");
  EXPECT_FALSE(watch.Current().permit);
}

TEST(OmcFriendWatch, TheOtherPlayerIsTheOnlyOther)
{
  const auto other = [](const char* text) {
    picojson::value frame;
    EXPECT_TRUE(picojson::parse(frame, std::string(text)).empty());
    return FriendWatchPermission::OtherPlayer(frame.get<picojson::object>(), "me");
  };
  EXPECT_EQ(other(R"({"players":[{"id":"me"},{"id":"a"}]})"), "a");
  EXPECT_EQ(other(R"({"players":[{"id":"me"}]})"), "");
  EXPECT_EQ(other(R"({"players":[{"id":"me"},{"id":"a"},{"id":"b"}]})"), "");
  EXPECT_EQ(other(R"({"players":[7,null,{"id":3},{"name":"x"}]})"), "");
  EXPECT_EQ(other(R"({"players":7})"), "");
  EXPECT_EQ(other("{}"), "");
}

// The room asks one side in the middle of the game. That side alone signs, not for the public, and
// sends the game from its first input.
TEST(OmcFriendWatch, StartsInTheMiddleOfAGameAndSendsAllOfIt)
{
  const World w;
  for (const int side : {0, 1})
  {
    FriendTrial trial;
    trial.watch[0] = &trial.room[0];
    trial.watch[1] = &trial.room[1];
    trial.step = [&](int step) {
      if (step == MID_GAME)
        Tell(trial.room[side], FRIEND_LIVE);
      if (step == MID_GAME + 1)
        trial.AwaitSent(side);
    };
    const Played played = Play(w, false, nullptr, &trial);
    ASSERT_TRUE(CupLive::Drain());
    EXPECT_EQ(played.receipts[0], played.receipts[1]);
    const Receiver& sender = trial.receivers[side];
    EXPECT_TRUE(trial.receivers[1 - side].posted.empty());
    EXPECT_FALSE(sender.on_game_thread);
    ASSERT_NO_FATAL_FAILURE(ExpectAllRows(sender, played.records[side].get()));
    EXPECT_EQ(Withdrawals(sender), 1);
    EXPECT_GE(sender.closed - trial.ended, 5s);

    omc_receipt result{};
    ASSERT_EQ(omc_receipt_read(&result, played.receipts[0].data(), played.receipts[0].size()), 0);
    omc_live_manifest manifest{};
    std::memcpy(manifest.match, result.match, sizeof manifest.match);
    std::memcpy(manifest.setup, result.setup, sizeof manifest.setup);
    std::snprintf(manifest.game, sizeof manifest.game, "%s", OMC_BPP0_PROFILE);
    std::snprintf(manifest.mode, sizeof manifest.mode, "%s", OMC_BPP0_1V1);
    manifest.policy.minor = 4;
    manifest.policy.audience = OMC_LIVE_PRIVATE;
    manifest.policy.publisher = static_cast<u8>(side);
    constexpr std::string_view declaration = R"(["omc-friend-live-1","brawl-pplus@0"])";
    for (int i = 0; i < 2; ++i)
    {
      std::memcpy(manifest.peers[i], w.session[i].id, sizeof manifest.peers[i]);
      omc_sha256(declaration.data(), declaration.size(), manifest.policy.declarations[i]);
    }
    omc_live_cursor cursor{};
    for (const auto& packet : sender.frames)
      ASSERT_EQ(omc_live_verify(&cursor, &manifest, packet.data(), packet.size()), 0);
    picojson::value listing;
    ASSERT_TRUE(picojson::parse(listing, sender.listings.front()).empty());
    EXPECT_EQ(listing.get("signer").get<double>(), side);
    EXPECT_EQ(listing.get("manifest").get("audience").to_str(), "private");
    EXPECT_EQ(listing.get("manifest").get("cup").to_str(), "");
    EXPECT_EQ(listing.get("manifest").get("publisher").to_str(),
              Hex(w.session[side].id, sizeof w.session[side].id));
    EXPECT_EQ(sender.listings.front().find(Hex(w.ticket.data(), w.ticket.size())),
              std::string::npos);
  }
}

// Nobody watches any more: not a byte, and no withdrawal. The next word sends what is missing.
TEST(OmcFriendWatch, PausesWhenTheTimeRunsOutAndGoesOnLater)
{
  const World w;
  FriendTrial trial;
  trial.watch[0] = &trial.room[0];
  Receiver::Clock::time_point out{}, again{};
  trial.step = [&](int step) {
    if (step == 30)
    {
      Tell(trial.room[0],
           R"({"t":"live","v":1,"base":"https://yougame.co/api/omc/live","for":2})");
      out = Receiver::Clock::now() + 2s;
    }
    if (step == 31)
    {
      trial.AwaitSent(0);
      ASSERT_LT(Receiver::Clock::now(), out);
    }
    if (step == MID_GAME)
      std::this_thread::sleep_until(out + 1500ms);
    if (step == MID_GAME + 20)
    {
      again = Receiver::Clock::now();
      Tell(trial.room[0], FRIEND_LIVE);
    }
  };
  const Played played = Play(w, false, nullptr, &trial);
  ASSERT_TRUE(CupLive::Drain());
  const Receiver& host = trial.receivers[0];
  for (const auto at : host.posted)
    EXPECT_TRUE(at <= out + 50ms || at >= again);
  EXPECT_LT(host.posted.front(), out);
  EXPECT_GE(host.posted.back(), again);
  EXPECT_EQ(Withdrawals(host), 1);
  EXPECT_GE(host.closed, trial.ended + 5s);
  ExpectAllRows(host, played.records[0].get());
}

TEST(OmcFriendWatch, AGameThatEndsWhilePausedSendsNothingMore)
{
  const World w;
  FriendTrial trial;
  trial.watch[0] = &trial.room[0];
  Receiver::Clock::time_point out{};
  trial.step = [&](int step) {
    if (step == 30)
    {
      Tell(trial.room[0],
           R"({"t":"live","v":1,"base":"https://yougame.co/api/omc/live","for":2})");
      out = Receiver::Clock::now() + 2s;
    }
    if (step == 31)
      trial.AwaitSent(0);
    if (step == MID_GAME)
      std::this_thread::sleep_until(out + 300ms);
  };
  Play(w, false, nullptr, &trial);
  ASSERT_TRUE(CupLive::Drain());
  ASSERT_FALSE(trial.receivers[0].posted.empty());
  EXPECT_LE(trial.receivers[0].posted.back(), out + 50ms);
  EXPECT_EQ(Withdrawals(trial.receivers[0]), 0);
}

// A player said no: closed at once and for good. The next game gets its feed on a new word.
TEST(OmcFriendWatch, AStopWithdrawsAtOnceAndThatGameStaysClosed)
{
  const World w;
  FriendTrial trial;
  trial.watch[0] = &trial.room[0];
  Receiver::Clock::time_point stopped{};
  trial.step = [&](int step) {
    if (step == 30)
      Tell(trial.room[0], FRIEND_LIVE);
    if (step == 31)
      trial.AwaitSent(0);
    if (step == MID_GAME)
    {
      stopped = Receiver::Clock::now();
      Tell(trial.room[0], FRIEND_STOP);
      EXPECT_FALSE(trial.room[0].Current().permit);
    }
    if (step == MID_GAME + 1)
      std::this_thread::sleep_for(500ms);
    if (step == MID_GAME + 2)
      Tell(trial.room[0], FRIEND_LIVE);
  };
  Play(w, false, nullptr, &trial);
  ASSERT_TRUE(CupLive::Drain());
  const Receiver& host = trial.receivers[0];
  EXPECT_EQ(Withdrawals(host), 1);
  EXPECT_LT(host.closed - stopped, 1s);
  EXPECT_LE(host.posted.back(), host.closed);

  // The word above still stands for these two players' next game, from its first input.
  FriendTrial next;
  next.watch[0] = &trial.room[0];
  next.step = [&](int step) {
    if (step == MID_GAME)
      next.AwaitSent(0);
  };
  const Played played = Play(w, false, nullptr, &next);
  ASSERT_TRUE(CupLive::Drain());
  ExpectAllRows(next.receivers[0], played.records[0].get());
}

TEST(OmcFriendWatch, ACupMatchIgnoresIt)
{
  const World w;
  LiveTrial trial;
  FriendWatchPermission rooms[2];
  for (int i = 0; i < 2; ++i)
  {
    rooms[i].Seats("room", "peer");
    Tell(rooms[i], FRIEND_LIVE);
    trial.watch[i] = &rooms[i];
  }
  Play(w, false, nullptr, &trial);
  ASSERT_TRUE(CupLive::Drain());
  EXPECT_TRUE(trial.receivers[1].frames.empty());
  for (const auto& receiver : trial.receivers)
  {
    ASSERT_FALSE(receiver.listings.empty());
    for (const auto& listing : receiver.listings)
      EXPECT_NE(listing.find(R"("audience":"public")"), std::string::npos);
  }
}

TEST(OmcFriendWatch, WithoutAWordNothingIsSent)
{
  const World w;
  FriendTrial trial;
  trial.watch[0] = &trial.room[0];
  trial.watch[1] = &trial.room[1];
  Play(w, false, nullptr, &trial);
  ASSERT_TRUE(CupLive::Drain());
  for (const auto& receiver : trial.receivers)
    EXPECT_TRUE(receiver.posted.empty());
}

// The address was checked, so an answer never sends the upload anywhere else.
TEST(OmcFriendWatch, AnUploadFollowsNoRedirect)
{
  sf::TcpListener listener;
  ASSERT_EQ(listener.listen(0, sf::IpAddress::LocalHost), sf::Socket::Status::Done);
  listener.setBlocking(false);
  const std::string origin = "http://127.0.0.1:" + std::to_string(listener.getLocalPort());
  std::atomic<bool> stop{false};
  int connections = 0;
  std::thread server([&] {
    while (!stop)
    {
      sf::TcpSocket socket;
      if (listener.accept(socket) != sf::Socket::Status::Done)
      {
        std::this_thread::sleep_for(1ms);
        continue;
      }
      ++connections;
      char buffer[4096];
      size_t received = 0;
      static_cast<void>(socket.receive(buffer, sizeof buffer, received));
      const std::string answer = "HTTP/1.1 307 Temporary Redirect\r\nLocation: " + origin +
                                 "/elsewhere\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
      static_cast<void>(socket.send(answer.data(), answer.size()));
    }
  });
  OmcKit::LiveTarget target;
  target.base = origin + "/api/omc/live";
  constexpr u8 body[] = {'{', '}'};
  EXPECT_EQ(OmcKit::PostLiveOver("http", target, "", body, sizeof body), 307);
  std::this_thread::sleep_for(200ms);
  stop = true;
  server.join();
  EXPECT_EQ(connections, 1);
}

// What Live's PublishReplay freezes for side `i` (0 host, 1 guest) of a public queue's match.
Archive::Match Frozen(const World& w, const Played& p, int i)
{
  Archive::Match m;
  m.verified = true;
  m.public_queue = true;
  m.host = i == 0;
  m.mine = w.declaration[i];
  m.theirs = p.theirs[i];
  m.receipt = p.receipts[i];
  m.record = Archive::Snapshot(p.records[i].get());
  m.session = w.session[i];
  return m;
}

// The issuer's site: its issuer.json and a replays service as ARCHIVE.md describes it, keeping
// every call. Votes by signature position (host, guest); 202 until the other's is in.
struct Site
{
  std::string issuer;
  std::vector<std::string> gets, posts;
  std::vector<int> statuses;
  std::vector<std::chrono::milliseconds> waits;
  std::vector<int> transient;  // answered first, in order, to any POST
  std::array<std::optional<std::string>, 2> votes;
  u8 signatures[2][64]{};
  std::vector<u8> file;
  int uploads = 0;
  picojson::value manifest;
  u64 clock = Now();  // this machine's, Unix seconds
  // Votes before this (the waits so far: each Publish from the match's end) get 404: the site
  // doesn't have the match's receipt yet.
  std::chrono::milliseconds receipt_at{};

  std::chrono::milliseconds Elapsed() const
  {
    std::chrono::milliseconds sum{};
    for (const auto wait : waits)
      sum += wait;
    return sum;
  }

  Archive::Transport Transport()
  {
    Archive::Transport t;
    t.get = [this](const std::string& url) -> std::optional<std::string> {
      gets.push_back(url);
      if (issuer.empty())
        return std::nullopt;
      return issuer;
    };
    t.post = [this](const std::string& url, std::span<const u8> body, std::string* reply) {
      posts.push_back(url);
      statuses.push_back(Answer(url, body, reply));
      return statuses.back();
    };
    t.wait = [this](std::chrono::milliseconds d) { waits.push_back(d); };
    t.now = [this] { return clock; };
    return t;
  }

  int Answer(const std::string& url, std::span<const u8> body, std::string* reply)
  {
    if (!transient.empty())
    {
      const int status = transient.front();
      transient.erase(transient.begin());
      return status;
    }
    if (body.size() < 4)
      return 400;
    const size_t n = size_t{body[0]} << 24 | size_t{body[1]} << 16 | size_t{body[2]} << 8 | body[3];
    if (n > 4096 || body.size() < 4 + n)
      return 400;
    picojson::value v;
    if (!picojson::parse(v, std::string(body.begin() + 4, body.begin() + 4 + n)).empty() ||
        !v.is<picojson::object>() || !v.get("signatures").is<picojson::array>() ||
        v.get("signatures").get<picojson::array>().size() != 2)
      return 400;
    manifest = v.get("manifest");
    const auto& pair = v.get("signatures").get<picojson::array>();
    if (url == std::string(REPLAYS) + "/votes")
    {
      if (Elapsed() < receipt_at)
        return 404;
      const int side = pair[0].is<std::string>() ? 0 : 1;
      if (body.size() != 4 + n || !pair[side].is<std::string>() || !pair[1 - side].is<picojson::null>())
        return 400;
      votes[side] = pair[side].get<std::string>();
      if (!votes[1 - side])
        return 202;
      *reply = *votes[1 - side];
      return 200;
    }
    if (url == REPLAYS)
    {
      for (int i = 0; i < 2; ++i)
      {
        if (!pair[i].is<std::string>())
          return 400;
        const auto sig = FromHex(pair[i].get<std::string>());
        if (sig.size() != 64)
          return 400;
        std::memcpy(signatures[i], sig.data(), 64);
      }
      file.assign(body.begin() + 4 + n, body.end());
      return ++uploads == 1 ? 201 : 200;
    }
    return 404;
  }
};

int SafeSetup(void*, const uint8_t* setup, size_t len)
{
  return Archive::SafeSetup({setup, len}) ? 1 : 0;
}

// The policy a watcher checks a downloaded replay against.
omc_archive Policy(const World& w)
{
  omc_archive a{};
  a.size = sizeof a;
  std::snprintf(a.profile, sizeof a.profile, "%s", OMC_BPP0_PROFILE);
  std::snprintf(a.mode, sizeof a.mode, "%s", "1v1");
  a.minor = 4;
  a.public_audience = 1;
  a.share_replay[0] = a.share_replay[1] = 1;
  for (int i = 0; i < 2; ++i)
    std::memcpy(a.declarations[i], w.declaration[i].digest.data(), 32);
  a.safe_setup = SafeSetup;
  return a;
}
}  // namespace

// Step 1, feasibility: Orca's OMC0 makes the kit's own complete receipt, byte for byte, from the
// kit's synthetic match (vectors/receipts.txt, test_identity.c).
TEST(OmcArchive, OrcasCompleteReceiptIsTheKitsVector)
{
  const auto vectors = Vectors();
  ASSERT_TRUE(vectors.contains("complete") && vectors.contains("ticket") &&
              vectors.contains("voucher"));
  const Vector& want = vectors.at("complete");
  const std::vector<u8>& ticket = vectors.at("ticket").bytes;
  const std::vector<u8>& voucher = vectors.at("voucher").bytes;
  static const u8 fp[32] = {1, 2, 3};
  static const u8 toy_setup[8] = {0, 0, 0, 7, 0, 0, 7, 8};
  EXPECT_EQ(toy_check("1v1", toy_setup, 8, nullptr, 0, 3), 0);

  ToySide h, g;
  g.port = 1;
  h.bot = 11;
  g.bot = 12;
  h.peer = &g;
  g.peer = &h;
  omc_identity me[2]{};
  for (int i = 0; i < 2; ++i)
  {
    ToySide* const d = i ? &g : &h;
    const omc_key player = KeyOf(1 + i), session = KeyOf(3 + i);
    ASSERT_EQ(omc_identity_new(&me[i], &session), 0);
    std::memset(me[i].nonce, 0x10 + i, sizeof me[i].nonce);
    ASSERT_EQ(omc_seat_sign(&me[i].seats[0], &player, TOY_PROFILE, session.id, 0, VECTOR_NOW + 3600), 0);
    me[i].n_seats = 1;
    if (i == 0)
    {
      me[i].seats[0].voucher[0] = voucher.data();
      me[i].seats[0].voucher_len[0] = voucher.size();
      me[i].seats[0].n_vouchers = 1;
    }
    me[i].ticket = ticket.data();
    me[i].ticket_len = ticket.size();
    omc0_config c{};
    c.host = i == 0;
    c.secret = "conformance";
    c.secret_len = 11;
    c.profile = TOY_PROFILE;
    c.build = "test";
    c.input_bytes = TOY_BYTES;
    c.first_frame = TOY_FIRST;
    c.hash_every = TOY_EVERY;
    c.frame_us = 16683;
    c.delay = 1;
    c.max_prediction = 7;
    c.send = ToySend;
    c.ctx = d;
    c.me = &me[i];
    c.unix_time = VECTOR_NOW;
    d->s = omc0_session_new(&c);
    ASSERT_NE(d->s, nullptr);
    omc0_offer_mode(d->s, "1v1", fp);
  }
  u64 now = 0;
  for (int i = 0; i < 400; ++i, now += 16683)
  {
    ToyFrame(&h, now);
    ToyFrame(&g, now);
  }
  omc0_session_free(h.s);
  omc0_session_free(g.s);
  ASSERT_TRUE(h.over && g.over);
  EXPECT_EQ(h.receipt, g.receipt);
  EXPECT_EQ(h.receipt, want.bytes) << Hex(h.receipt.data(), h.receipt.size());
  omc_receipt r{};
  ASSERT_EQ(omc_receipt_read(&r, h.receipt.data(), h.receipt.size()), 0);
  EXPECT_EQ(r.kind, OMC_COMPLETE);
  EXPECT_EQ(want.kind, "complete");
  EXPECT_EQ(Hex(r.id, 32), want.id);
  EXPECT_EQ(Hex(r.match, 16), want.match);
}

// Step 1 and the publish: a real Project+ 1v1 between two Orca sessions. Its receipt passes the
// archive's check (allowed: complete, profile, mode, both declarations, at most 32 KiB) and its
// recording the projection, and the two peers trade signatures by /votes before one uploads.
TEST(OmcArchive, PublishesAVerifiedMatchThroughTheVotes)
{
  const World w;
  const Played p = Play(w);
  for (int i = 0; i < 2; ++i)
  {
    omc_receipt r{};
    ASSERT_EQ(omc_receipt_read(&r, p.receipts[i].data(), p.receipts[i].size()), 0);
    EXPECT_EQ(r.kind, OMC_COMPLETE);
    EXPECT_STREQ(r.profile, OMC_BPP0_PROFILE);
    EXPECT_STREQ(r.mode, "1v1");
    EXPECT_LE(p.receipts[i].size(), 32768u);
    ASSERT_NE(r.ticket, nullptr);
    ASSERT_TRUE(p.theirs[i].has_value());
    EXPECT_EQ(*p.theirs[i], w.declaration[1 - i]);  // the HELLO token got across
  }
  EXPECT_EQ(p.receipts[0], p.receipts[1]);
  // Live marks each player's own recording. The file both sign has no such key.
  for (const auto& record : p.records)
    ASSERT_EQ(omc_record_set(record.get(), "no_pause", "1"), 0);

  Site site;
  site.issuer = w.IssuerJson();
  const auto t = site.Transport();
  const std::string issuer_url = "https://issuer.test/.well-known/omc/issuer.json";
  const std::string votes = std::string(REPLAYS) + "/votes";

  // The host votes first: the guest's vote isn't in, so it stays pending through its retries.
  auto report = Archive::Publish(Frozen(w, p, 0), t);
  EXPECT_EQ(report.outcome, Archive::Outcome::Pending) << report.why;
  EXPECT_EQ(site.gets, std::vector<std::string>{issuer_url});
  EXPECT_EQ(site.posts, std::vector<std::string>(3, votes));
  EXPECT_EQ(site.statuses, std::vector<int>(3, 202));
  EXPECT_EQ(site.waits, (std::vector<std::chrono::milliseconds>{5s, 20s}));
  EXPECT_TRUE(site.file.empty());
  ASSERT_TRUE(site.manifest.is<picojson::object>());
  const auto& manifest = site.manifest;
  EXPECT_EQ(manifest.get("audience").to_str(), "public");
  EXPECT_EQ(manifest.get("minor").get<double>(), 4);
  EXPECT_EQ(manifest.get("shareReplay").serialize(), "[true,true]");
  EXPECT_EQ(manifest.get("declarations").serialize(),
            "[\"" + Hex(w.declaration[0].digest.data(), 32) + "\",\"" +
                Hex(w.declaration[1].digest.data(), 32) + "\"]");

  // The guest's vote finds the host's: it checks it and uploads the file with both.
  site.posts.clear();
  site.statuses.clear();
  site.waits.clear();
  report = Archive::Publish(Frozen(w, p, 1), t);
  EXPECT_EQ(report.outcome, Archive::Outcome::Archived) << report.why;
  EXPECT_EQ(site.posts, (std::vector<std::string>{votes, REPLAYS}));
  EXPECT_EQ(site.statuses, (std::vector<int>{200, 201}));
  EXPECT_TRUE(site.waits.empty());
  ASSERT_FALSE(site.file.empty());

  // The host again, identical: the same file, a duplicate, and archived for it too.
  site.posts.clear();
  site.statuses.clear();
  const std::vector<u8> first = site.file;
  report = Archive::Publish(Frozen(w, p, 0), t);
  EXPECT_EQ(report.outcome, Archive::Outcome::Archived) << report.why;
  EXPECT_EQ(site.statuses, (std::vector<int>{200, 200}));
  EXPECT_EQ(site.file, first);

  // What a watcher checks: both signatures, the canonical file and the policy.
  const omc_archive policy = Policy(w);
  EXPECT_EQ(omc_archive_verify(&policy, p.receipts[0].data(), p.receipts[0].size(), site.file.data(),
                               site.file.size(), site.signatures),
            0);
  EXPECT_FALSE(Archive::Snapshot(nullptr));
  const Archive::Record file(omc_record_load(site.file.data(), site.file.size()));
  ASSERT_TRUE(file);
  EXPECT_STREQ(omc_record_get(file.get(), "build"), "shared");
  EXPECT_EQ(omc_record_get(file.get(), "other-build"), nullptr);
  EXPECT_EQ(omc_record_get(file.get(), "no_pause"), nullptr);
}

// The kit's retries: a 5xx or no answer is tried again after 300 ms, then 1.2 s.
TEST(OmcArchive, RetriesAsTheKitDoes)
{
  const World w;
  const Played p = Play(w);
  Site site;
  site.issuer = w.IssuerJson();
  site.transient = {503, 0};
  const auto report = Archive::Publish(Frozen(w, p, 0), site.Transport());
  EXPECT_EQ(report.outcome, Archive::Outcome::Pending);
  EXPECT_EQ(site.statuses, (std::vector<int>{503, 0, 202, 202, 202}));
  EXPECT_EQ(site.waits, (std::vector<std::chrono::milliseconds>{300ms, 1200ms, 5s, 20s}));
}

// A vote the site has no receipt for yet (404) goes again as a pending vote does: the kit's three
// tries, then after 5 s and 20 s. Only a last round that still gets 404 has failed: FAILED, after
// about 25 s, and nothing uploaded.
TEST(OmcArchive, AVoteStill404AfterEveryRoundFails)
{
  const World w;
  const Played p = Play(w);
  const std::string votes = std::string(REPLAYS) + "/votes";
  Site site;
  site.issuer = w.IssuerJson();
  site.transient = std::vector<int>(9, 404);
  const auto report = Archive::Publish(Frozen(w, p, 0), site.Transport());
  EXPECT_EQ(report.outcome, Archive::Outcome::Failed) << report.why;
  EXPECT_EQ(report.why, "the replays service never had this match's receipt");
  EXPECT_EQ(site.posts, std::vector<std::string>(9, votes));
  EXPECT_EQ(site.statuses, std::vector<int>(9, 404));
  EXPECT_EQ(site.waits, (std::vector<std::chrono::milliseconds>{300ms, 1200ms, 5s, 300ms, 1200ms,
                                                                 20s, 300ms, 1200ms}));
  EXPECT_TRUE(site.file.empty());
  EXPECT_FALSE(site.votes[0].has_value());

  // A 404 that clears within the kit's tries, or by a later round: the vote stands, pending.
  Site late;
  late.issuer = w.IssuerJson();
  late.transient = {404, 404};
  EXPECT_EQ(Archive::Publish(Frozen(w, p, 0), late.Transport()).outcome, Archive::Outcome::Pending);
  EXPECT_EQ(late.statuses, (std::vector<int>{404, 404, 202, 202, 202}));
  EXPECT_EQ(late.waits, (std::vector<std::chrono::milliseconds>{300ms, 1200ms, 5s, 20s}));
  Site later;
  later.issuer = w.IssuerJson();
  later.transient = std::vector<int>(4, 404);
  EXPECT_EQ(Archive::Publish(Frozen(w, p, 0), later.Transport()).outcome, Archive::Outcome::Pending);
  EXPECT_EQ(later.statuses, (std::vector<int>{404, 404, 404, 404, 202, 202}));
  EXPECT_EQ(later.waits, (std::vector<std::chrono::milliseconds>{300ms, 1200ms, 5s, 300ms, 20s}));
  EXPECT_TRUE(later.votes[0].has_value());
}

// The site stores the match's receipt 4 s after the match. Each copy's first votes find none (404),
// past the kit's two quick retries (1.5 s), and go again at 5 s: the replay is archived.
TEST(OmcArchive, AVoteBeforeTheSiteHasTheReceiptIsRetriedAndArchived)
{
  const World w;
  const Played p = Play(w);
  const std::string votes = std::string(REPLAYS) + "/votes";
  Site site;
  site.issuer = w.IssuerJson();
  site.receipt_at = 4s;
  // The guest's copy: its vote stands at 5 s and waits on the host's.
  auto report = Archive::Publish(Frozen(w, p, 1), site.Transport());
  EXPECT_EQ(report.outcome, Archive::Outcome::Pending) << report.why;
  EXPECT_EQ(site.statuses, (std::vector<int>{404, 404, 404, 202, 202}));
  EXPECT_EQ(site.waits, (std::vector<std::chrono::milliseconds>{300ms, 1200ms, 5s, 20s}));
  ASSERT_TRUE(site.votes[1].has_value());

  // The host's, from the match's end too: 404 until 4 s, then at 5 s its vote finds the guest's and
  // the file goes up.
  site.posts.clear();
  site.statuses.clear();
  site.waits.clear();
  report = Archive::Publish(Frozen(w, p, 0), site.Transport());
  EXPECT_EQ(report.outcome, Archive::Outcome::Archived) << report.why;
  EXPECT_EQ(site.posts, (std::vector<std::string>{votes, votes, votes, votes, REPLAYS}));
  EXPECT_EQ(site.statuses, (std::vector<int>{404, 404, 404, 200, 201}));
  EXPECT_EQ(site.waits, (std::vector<std::chrono::milliseconds>{300ms, 1200ms, 5s}));
  EXPECT_FALSE(site.file.empty());
}

// The other player's token says its mode keeps replays private: nothing is sent, not even a vote.
// (This copy's own flag is always 1: the site applies its own listing's shareReplay.)
TEST(OmcArchive, SkipsWhenTheOtherPlayerOptsOut)
{
  World w;
  w.declaration[1].share = false;
  const Played p = Play(w);
  ASSERT_TRUE(p.theirs[0].has_value());
  EXPECT_FALSE(p.theirs[0]->share);
  Site site;
  site.issuer = w.IssuerJson();
  const auto report = Archive::Publish(Frozen(w, p, 0), site.Transport());
  EXPECT_EQ(report.outcome, Archive::Outcome::Skipped);
  EXPECT_EQ(report.why, "the other player's mode keeps its replays private");
  EXPECT_TRUE(site.gets.empty());
  EXPECT_TRUE(site.posts.empty());

  // A player whose game sends no declaration hasn't said: that is no permission either.
  World quiet;
  quiet.sends_token[1] = false;
  const Played q = Play(quiet);
  EXPECT_FALSE(q.theirs[0].has_value());
  EXPECT_EQ(Archive::Publish(Frozen(quiet, q, 0), site.Transport()).outcome,
            Archive::Outcome::Skipped);
  EXPECT_TRUE(site.gets.empty());
  EXPECT_TRUE(site.posts.empty());
}

// A desync's void, a result that never came, or a match no queue made: never archived.
TEST(OmcArchive, SkipsAVoidAndAPrivateMatch)
{
  const World w;
  const Played void_match = Play(w, true);
  omc_receipt r{};
  ASSERT_EQ(omc_receipt_read(&r, void_match.receipts[0].data(), void_match.receipts[0].size()), 0);
  EXPECT_EQ(r.kind, OMC_VOID);
  Site site;
  site.issuer = w.IssuerJson();
  EXPECT_EQ(Archive::Publish(Frozen(w, void_match, 0), site.Transport()).outcome,
            Archive::Outcome::Skipped);

  const Played p = Play(w);
  Archive::Match unverified = Frozen(w, p, 0);
  unverified.verified = false;
  EXPECT_EQ(Archive::Publish(unverified, site.Transport()).outcome, Archive::Outcome::Skipped);
  Archive::Match code = Frozen(w, p, 0);
  code.public_queue = false;
  EXPECT_EQ(Archive::Publish(code, site.Transport()).outcome, Archive::Outcome::Skipped);
  EXPECT_TRUE(site.gets.empty());
  EXPECT_TRUE(site.posts.empty());
}

// The issuer decides: no replays listed, or a ticket some other key signed, and nothing is posted.
TEST(OmcArchive, SkipsWithoutTheIssuersReplays)
{
  const World w;
  const Played p = Play(w);
  Site site;
  site.issuer = w.IssuerJson(false);
  EXPECT_EQ(Archive::Publish(Frozen(w, p, 0), site.Transport()).outcome, Archive::Outcome::Skipped);
  omc_key other{};
  ASSERT_EQ(omc_key_new(&other), 0);
  site.issuer = w.IssuerJson(true, &other);
  EXPECT_EQ(Archive::Publish(Frozen(w, p, 0), site.Transport()).outcome, Archive::Outcome::Skipped);
  site.issuer.clear();
  EXPECT_EQ(Archive::Publish(Frozen(w, p, 0), site.Transport()).outcome, Archive::Outcome::Failed);
  EXPECT_EQ(site.gets.size(), 3u);
  EXPECT_TRUE(site.posts.empty());
}

// The issuer's document lists the ticket's key id, but not the key that signed it: the id alone
// never makes a ticket the issuer's. Skipped on the ticket's signature (omc_ticket_check), with
// nothing posted.
TEST(OmcArchive, SkipsATicketTheListedKeyDidntSign)
{
  // The ticket's id, with another key's bytes.
  const World w;
  const Played p = Play(w);
  omc_key other{};
  ASSERT_EQ(omc_key_new(&other), 0);
  Site site;
  site.issuer = w.IssuerJson(true, &other, {}, &w.key_id);
  auto report = Archive::Publish(Frozen(w, p, 0), site.Transport());
  EXPECT_EQ(report.outcome, Archive::Outcome::Skipped);
  EXPECT_EQ(report.why, "the ticket is not the issuer's");
  EXPECT_EQ(site.gets.size(), 1u);
  EXPECT_TRUE(site.posts.empty());

  // A ticket another key signed that names the issuer's key id, in the issuer's own document.
  const World forged("1v1", true);
  const Played f = Play(forged);
  omc_receipt r{};
  ASSERT_EQ(omc_receipt_read(&r, f.receipts[0].data(), f.receipts[0].size()), 0);
  ASSERT_NE(r.ticket, nullptr);
  omc_ticket t{};
  ASSERT_EQ(omc_ticket_read(&t, r.ticket, r.ticket_len), 0);
  EXPECT_TRUE(std::ranges::equal(t.key_id, forged.key_id));
  Site real;
  real.issuer = forged.IssuerJson();
  report = Archive::Publish(Frozen(forged, f, 0), real.Transport());
  EXPECT_EQ(report.outcome, Archive::Outcome::Skipped);
  EXPECT_EQ(report.why, "the ticket is not the issuer's");
  EXPECT_EQ(real.gets.size(), 1u);
  EXPECT_TRUE(real.posts.empty());
}

// A ticket past its not_after, beyond 900 s for this machine's clock, is never archived: not even
// the issuer is asked.
TEST(OmcArchive, SkipsAnExpiredTicket)
{
  const World w;
  const Played p = Play(w);
  Site site;
  site.issuer = w.IssuerJson();
  site.clock = w.not_after + 901;
  const auto report = Archive::Publish(Frozen(w, p, 0), site.Transport());
  EXPECT_EQ(report.outcome, Archive::Outcome::Skipped);
  EXPECT_EQ(report.why, "the ticket expired");
  EXPECT_TRUE(site.gets.empty());
  EXPECT_TRUE(site.posts.empty());

  // Within the allowance it goes on, to the votes.
  for (const u64 now : {w.not_after + 900, w.not_after, w.not_after - 3600})
  {
    Site in_time;
    in_time.issuer = w.IssuerJson();
    in_time.clock = now;
    EXPECT_EQ(Archive::Publish(Frozen(w, p, 0), in_time.Transport()).outcome,
              Archive::Outcome::Pending)
        << now;
    EXPECT_EQ(in_time.posts.size(), 3u);
  }
}

// The issuer withdrew the key that signed the ticket, by its id or by the key: nothing is posted.
TEST(OmcArchive, SkipsATicketWhoseKeyIsWithdrawn)
{
  const World w;
  const Played p = Play(w);
  std::string key = Hex(w.issuer.id, 32);
  for (char& c : key)
    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  for (const std::string& entry : {Hex(w.key_id.data(), 8), key})
  {
    Site site;
    site.issuer = w.IssuerJson(true, nullptr, {"not a key", entry});
    const auto report = Archive::Publish(Frozen(w, p, 0), site.Transport());
    EXPECT_EQ(report.outcome, Archive::Outcome::Skipped) << entry;
    EXPECT_EQ(report.why, "the ticket's key is withdrawn");
    EXPECT_EQ(site.gets.size(), 1u);
    EXPECT_TRUE(site.posts.empty());
  }
  // Another key withdrawn: this ticket's still counts.
  omc_key other{};
  ASSERT_EQ(omc_key_new(&other), 0);
  Site site;
  site.issuer = w.IssuerJson(true, nullptr, {Hex(other.id, 32)});
  EXPECT_EQ(Archive::Publish(Frozen(w, p, 0), site.Transport()).outcome, Archive::Outcome::Pending);
}

// A Find match's seats each carry rooms' signed ticket from the go (Signing::WithTicket, as
// YouGameMatch's MatchMe does): libomc binds the identical bytes into both receipts (field 4, by
// the match part's hash), so the archive has its issuer and goes on to the votes.
TEST(OmcArchive, TheGoTicketOnBothSeatsBindsBothReceipts)
{
  World w;
  std::array<std::shared_ptr<const omc_identity>, 2> carried;
  for (int i = 0; i < 2; ++i)
  {
    omc_identity bare = w.id[i];
    bare.ticket = nullptr;
    bare.ticket_len = 0;
    carried[i] = Signing::WithTicket(bare, w.ticket);
    ASSERT_TRUE(carried[i]);
    w.id[i] = *carried[i];
  }
  const Played p = Play(w);
  std::array<omc_receipt, 2> r{};
  for (int i = 0; i < 2; ++i)
  {
    ASSERT_EQ(omc_receipt_read(&r[i], p.receipts[i].data(), p.receipts[i].size()), 0);
    EXPECT_EQ(r[i].kind, OMC_COMPLETE);
    ASSERT_NE(r[i].ticket, nullptr);
    EXPECT_EQ(std::vector<u8>(static_cast<const u8*>(r[i].ticket),
                              static_cast<const u8*>(r[i].ticket) + r[i].ticket_len),
              w.ticket);
  }
  EXPECT_EQ(Hex(r[0].match, 16), Hex(r[1].match, 16));
  EXPECT_EQ(Hex(r[0].id, 32), Hex(r[1].id, 32));
  EXPECT_EQ(p.receipts[0], p.receipts[1]);
  for (int i = 0; i < 2; ++i)
  {
    Site site;
    site.issuer = w.IssuerJson();
    EXPECT_FALSE(Archive::Check(Frozen(w, p, i)));
    const auto report = Archive::Publish(Frozen(w, p, i), site.Transport());
    EXPECT_EQ(report.outcome, Archive::Outcome::Pending) << report.why;
    EXPECT_EQ(site.posts.size(), 3u);
  }
}

// Only one seat got the go's ticket (the other's go wasn't its accepted proposal's): the match
// plays and completes, its receipts name no ticket, and the archive skips it.
TEST(OmcArchive, AOneSidedTicketPlaysAndSkipsTheArchive)
{
  World w;
  w.id[1].ticket = nullptr;
  w.id[1].ticket_len = 0;
  const Played p = Play(w);
  for (int i = 0; i < 2; ++i)
  {
    omc_receipt r{};
    ASSERT_EQ(omc_receipt_read(&r, p.receipts[i].data(), p.receipts[i].size()), 0);
    EXPECT_EQ(r.kind, OMC_COMPLETE);
    EXPECT_EQ(r.ticket, nullptr);
    Site site;
    site.issuer = w.IssuerJson();
    const auto report = Archive::Publish(Frozen(w, p, i), site.Transport());
    EXPECT_EQ(report.outcome, Archive::Outcome::Skipped);
    EXPECT_EQ(report.why, "no matchmaker ticket names the issuer");
    EXPECT_TRUE(site.gets.empty());
  }
}

// Rooms signs one mode while the match plays another ("unranked" against "1v1", until rooms signs
// the gameplay mode): the match completes with the ticket bound, and the archive only skips it.
TEST(OmcArchive, ATicketOfAnotherModeOnlySkipsTheArchive)
{
  const World w("unranked");
  const Played p = Play(w);
  omc_receipt r{};
  ASSERT_EQ(omc_receipt_read(&r, p.receipts[0].data(), p.receipts[0].size()), 0);
  EXPECT_EQ(r.kind, OMC_COMPLETE);
  EXPECT_NE(r.ticket, nullptr);
  EXPECT_STREQ(r.mode, "1v1");
  Site site;
  site.issuer = w.IssuerJson();
  const auto report = Archive::Publish(Frozen(w, p, 0), site.Transport());
  EXPECT_EQ(report.outcome, Archive::Outcome::Skipped);
  EXPECT_EQ(report.why, "the ticket's mode is not the match's");
  EXPECT_TRUE(site.gets.empty());
  EXPECT_TRUE(site.posts.empty());
}

// A HELLO token with a tag this build doesn't know (a later version) is ignored: the other player
// declared nothing that can be read, so the match is skipped without a request.
TEST(OmcArchive, SkipsAPeerTokenOfAnUnknownVersion)
{
  World w;
  std::vector<u8> later{0x02};
  const auto& d = w.declaration[1];
  later.insert(later.end(), d.digest.begin(), d.digest.end());
  later.insert(later.end(), {1, 0, 0, 0, 0});
  w.raw_token[1] = later;
  const Played p = Play(w);
  ASSERT_TRUE(p.theirs[1].has_value());  // the guest read the host's version 1 token
  EXPECT_FALSE(p.theirs[0].has_value());
  Site site;
  site.issuer = w.IssuerJson();
  const auto report = Archive::Publish(Frozen(w, p, 0), site.Transport());
  EXPECT_EQ(report.outcome, Archive::Outcome::Skipped);
  EXPECT_EQ(report.why, "the other player sent no seat declaration");
  EXPECT_TRUE(site.gets.empty());
  EXPECT_TRUE(site.posts.empty());
}

// The rooms seat path's declaration: SHA-256 of ["pool-seat-declaration-1", g, m, k,
// l.compatibility] as compact JSON. rooms pool-host.ts:112-113 and native rooms.cpp:377-384 aren't in
// this checkout (Externals/yougame is native v0.1.8), so these vectors come from the spec through an
// independent serializer: Python's json.dumps(separators=(",", ":"), ensure_ascii=False), UTF-8.
TEST(OmcArchive, SeatDeclarationVectors)
{
  EXPECT_EQ(Archive::SeatDeclarationBytes("project-plus", "unranked", 2, "omc-0:pplus"),
            R"(["pool-seat-declaration-1","project-plus","unranked",2,"omc-0:pplus"])");
  const auto plain = Archive::SeatDeclaration("project-plus", "unranked", 2, "omc-0:pplus");
  EXPECT_EQ(Hex(plain.digest.data(), 32),
            "faa613770edfa7c278f1d13ef20561a2a22e33797cc8feee286e5052bc0ab8ca");
  EXPECT_TRUE(plain.share);  // this copy never vetoes

  // Escaped as JSON.stringify does: a quote, a backslash, the short escapes, other control
  // characters as u00xx; UTF-8 (here an e with an acute accent) as it is.
  const std::string odd = "omc-0:\xc3\xa9\n\t\b\f\x01";
  EXPECT_EQ(Archive::SeatDeclarationBytes("a\"b\\c", "unranked", 2, odd),
            "[\"pool-seat-declaration-1\",\"a\\\"b\\\\c\",\"unranked\",2,\"omc-0:\xc3\xa9"
            "\\n\\t\\b\\f\\u0001\"]");
  EXPECT_EQ(Hex(Archive::SeatDeclaration("a\"b\\c", "unranked", 2, odd).digest.data(), 32),
            "1f08687e9ca756461328529d8098c1793581129fbbb99096fead77eb29da19a0");
  EXPECT_EQ(Archive::SeatDeclarationBytes("g", "m", 9007199254740991u, ""),
            R"(["pool-seat-declaration-1","g","m",9007199254740991,""])");
}

// The declaration from the app's mpTicket answer: the signed claims' g, m, k and l.compatibility.
TEST(OmcArchive, SeatDeclarationFromTheFindTicket)
{
  // {"p":"u-alice","g":"project-plus","m":"unranked","q":"casual","k":2,"exp":2000000000,
  //  "l":{"version":1,"minPlayers":2,"maxLocalPlayers":1,"compatibility":"omc-0:pplus"}}, encoded by
  // Python's base64.urlsafe_b64encode, padding dropped; a dummy signature.
  const std::string ticket =
      "eyJwIjoidS1hbGljZSIsImciOiJwcm9qZWN0LXBsdXMiLCJtIjoidW5yYW5rZWQiLCJxIjoiY2FzdWFsIiwiayI6Miwi"
      "ZXhwIjoyMDAwMDAwMDAwLCJsIjp7InZlcnNpb24iOjEsIm1pblBsYXllcnMiOjIsIm1heExvY2FsUGxheWVycyI6MSwi"
      "Y29tcGF0aWJpbGl0eSI6Im9tYy0wOnBwbHVzIn19.c2lnbmF0dXJl";
  const auto want = Archive::SeatDeclaration("project-plus", "unranked", 2, "omc-0:pplus");
  EXPECT_EQ(Archive::FromMpTicket(ticket), want);
  EXPECT_EQ(Archive::FromMpTicket(R"({"ticket":")" + ticket + R"(","server":"rooms"})"), want);
  EXPECT_EQ(Archive::FromMpTicket(R"({"result":{"ticket":")" + ticket + R"("}})"), want);
  EXPECT_EQ(Archive::FromMpTicket(" " + ticket + "\r\n"), want);
  ASSERT_TRUE(Archive::FromMpTicket(ticket).has_value());
  EXPECT_TRUE(Archive::FromMpTicket(ticket)->share);

  // The claims as they are: m as the ticket says, k as a number.
  const auto with = [](const std::string& claims) {
    return Archive::FromMpTicket(B64Url(claims) + ".c2ln");
  };
  const std::string lobby = R"("l":{"compatibility":"omc-0:pplus"})";
  EXPECT_EQ(with(R"({"g":"project-plus","m":"unranked","k":2,)" + lobby + "}"), want);
  EXPECT_EQ(with(R"({"g":"project-plus","m":"ranked","k":2,)" + lobby + "}"),
            Archive::SeatDeclaration("project-plus", "ranked", 2, "omc-0:pplus"));
  for (const std::string& bad : std::vector<std::string>{
           R"({"g":"project-plus","m":"unranked","k":2})",
           R"({"g":"project-plus","m":"unranked","k":2,"l":{}})",
           R"({"g":"project-plus","m":"unranked","k":2,"l":{"compatibility":7}})",
           R"({"g":"project-plus","m":"unranked","k":2,"l":"omc-0:pplus"})",
           R"({"g":"project-plus","m":"unranked","k":"2",)" + lobby + "}",
           R"({"g":"project-plus","m":"unranked","k":2.5,)" + lobby + "}",
           R"({"g":"project-plus","m":"unranked","k":0,)" + lobby + "}",
           R"({"g":"project-plus","m":"unranked","k":-2,)" + lobby + "}",
           R"({"g":7,"m":"unranked","k":2,)" + lobby + "}",
           R"({"g":"project-plus","k":2,)" + lobby + "}",
           "[1]",
           "{"})
  {
    EXPECT_FALSE(with(bad)) << bad;
  }
  const size_t dot = ticket.find('.');
  for (const std::string& bad : std::vector<std::string>{
           "", "no dot", ticket.substr(0, dot), ticket.substr(dot), ticket + ".x",
           ticket.substr(0, dot + 1), "+" + ticket, "=" + ticket, R"({"server":"rooms"})",
           R"({"ticket":7})", R"({"result":{"room":"x"}})"})
  {
    EXPECT_FALSE(Archive::FromMpTicket(bad)) << bad;
  }
}

TEST(OmcArchive, Tokens)
{
  const Archive::Declaration plain = Seat();
  Archive::Declaration off = Seat();
  off.share = false;

  // Version 1: 0x01, the digest, then the flag.
  const auto token = Archive::Token(off);
  ASSERT_EQ(token.size(), 34u);
  EXPECT_EQ(token[0], 0x01);
  EXPECT_EQ(Hex(token.data() + 1, 32), Hex(off.digest.data(), 32));
  EXPECT_EQ(token[33], 0);
  EXPECT_EQ(Archive::Token(plain)[33], 1);
  EXPECT_EQ(Archive::FromToken(token), off);
  EXPECT_EQ(Archive::FromToken(Archive::Token(plain)), plain);
  // Another tag, whatever follows it, is a version this build doesn't read.
  for (const u8 tag : std::array<u8, 5>{0x00, 0x02, 0x7f, 0xff, 'o'})
  {
    auto later = token;
    later[0] = tag;
    EXPECT_FALSE(Archive::FromToken(later)) << int{tag};
    later.push_back(0);
    EXPECT_FALSE(Archive::FromToken(later)) << int{tag};
  }
  // The round-1 "omcd" layout is no version.
  std::vector<u8> omcd{'o', 'm', 'c', 'd'};
  omcd.insert(omcd.end(), off.digest.begin(), off.digest.end());
  omcd.push_back(1);
  EXPECT_FALSE(Archive::FromToken(omcd));
  // Version 1 of the wrong size or flag.
  auto bad = token;
  bad.back() = 2;
  EXPECT_FALSE(Archive::FromToken(bad));
  bad = token;
  bad.push_back(0);
  EXPECT_FALSE(Archive::FromToken(bad));
  bad = token;
  bad.pop_back();
  EXPECT_FALSE(Archive::FromToken(bad));
  EXPECT_FALSE(Archive::FromToken(std::vector<u8>{0x01}));
  EXPECT_FALSE(Archive::FromToken({}));
}

TEST(OmcArchive, IssuerDocument)
{
  // staging's, as published: replays, an OMC0 pool up to 0.4.
  const auto staging = Archive::ReadIssuer(
      R"({"results":"https://staging.yougame.co/api/results","keys":[{"id":"4b92603c6e9e9800",)"
      R"("key":"5d5021a2ae4fcaf24d244604d5db140bae828d3b57af7215b66ce47774ec56cf"}],"withdrawn":[],)"
      R"("matchmaker":"https://staging.yougame.co/api/omc","version":{"major":1,"minor":0},)"
      R"("pools":[{"id":0,"major":0,"minMinor":0,"minor":4,"newest":true}],)"
      R"("replays":"https://staging.yougame.co/api/omc/replays"})");
  ASSERT_TRUE(staging.has_value());
  EXPECT_EQ(staging->replays, "https://staging.yougame.co/api/omc/replays");
  EXPECT_EQ(staging->minor, 4);
  ASSERT_EQ(staging->keys.size(), 1u);
  EXPECT_EQ(Hex(staging->keys[0].id.data(), 8), "4b92603c6e9e9800");
  EXPECT_TRUE(staging->withdrawn.empty());

  // Withdrawn keys by id, or by the key (its id: the first 8 bytes of its SHA-256), either case.
  const auto withdrawn = Archive::ReadIssuer(
      R"({"withdrawn":["4B92603C6E9E9800","5d5021a2ae4fcaf24d244604d5db140bae828d3b57af7215b66ce47774ec56cf",)"
      R"("0011223344556677",7,{"id":"8899aabbccddeeff"},"zz92603c6e9e9800","00112233"]})");
  ASSERT_TRUE(withdrawn.has_value());
  ASSERT_EQ(withdrawn->withdrawn.size(), 3u);
  EXPECT_EQ(Hex(withdrawn->withdrawn[0].data(), 8), "4b92603c6e9e9800");
  EXPECT_EQ(Hex(withdrawn->withdrawn[1].data(), 8), "4b92603c6e9e9800");
  EXPECT_EQ(Hex(withdrawn->withdrawn[2].data(), 8), "0011223344556677");

  EXPECT_EQ(Archive::ReadIssuer(R"({"pools":[{"major":0,"minor":2}]})")->minor, 2);
  EXPECT_EQ(Archive::ReadIssuer(R"({"pools":[{"major":0,"minor":9}]})")->minor, 4);
  EXPECT_EQ(Archive::ReadIssuer(R"({"pools":[{"major":0,"minor":0}]})")->minor, 0);
  EXPECT_EQ(Archive::ReadIssuer(R"({"pools":[{"major":0,"minMinor":5,"minor":6}]})")->minor, 0);
  EXPECT_EQ(Archive::ReadIssuer(R"({"pools":[{"major":1,"minor":3}]})")->minor, 0);
  EXPECT_EQ(Archive::ReadIssuer(R"({"replays":"http://x.test/r"})")->replays, "");
  EXPECT_EQ(Archive::ReadIssuer(R"({"replays":"https://x.test/r?a=1"})")->replays, "");
  EXPECT_EQ(Archive::ReadIssuer("{}")->replays, "");
  EXPECT_FALSE(Archive::ReadIssuer("not json"));

  EXPECT_EQ(Archive::IssuerUrl("staging.yougame.co"),
            "https://staging.yougame.co/.well-known/omc/issuer.json");
  EXPECT_EQ(Archive::IssuerUrl("localhost:8443"), "https://localhost:8443/.well-known/omc/issuer.json");
  for (const char* bad : {"", "a.test/x", "user@a.test", "a.test:", "a.test:x", "A.test", ".a.test",
                          "a test", "a.test?x"})
    EXPECT_EQ(Archive::IssuerUrl(bad), "") << bad;
}

// The setup a replay publishes holds only the profile's names: never free text.
// A setup's task order holds the game's own tasks and a stage's parts as the builds write them:
// any other name, list or count is text a host put there, and unsafe.
TEST(OmcArchive, SetupTaskOrderIsTheGamesOwn)
{
  for (const char* name : {"task_order.0.gfScnRoot", "task_order.70.StOperatorRule",
                           "task_order.12.muWifiInterfaceTask", "task_order.3.grVilageUFO",
                           "task_order.3.grBattleFieldAshiba01#2", "task_order.9.stVillage",
                           "task_order.9.ykNormal", "task_order.5.ftManager#32"})
    EXPECT_TRUE(Archive::SafeSetup(BppSetup(name))) << name;
  for (const char* name :
       {"task_order.0.VisitMySite", "task_order.0.gfScnRoot2", "task_order.0.grbattleField",
        "task_order.0.gr", "task_order.0.grA_B", "task_order.0.ftmanager",
        "task_order.0.grThisNameIsLongerThanAnyStagesPart", "task_order.71.ftManager",
        "task_order.01.ftManager", "task_order.0.ftManager#1", "task_order.0.ftManager#02",
        "task_order.0.ftManager#33", "task_order.0.", "task_order.0"})
    EXPECT_FALSE(Archive::SafeSetup(BppSetup(name))) << name;

  // At most 64 names of a stage's parts.
  std::vector<std::string> parts;
  for (int i = 0; i < 64; ++i)
    parts.push_back("task_order.1.grPart" + std::to_string(i));
  EXPECT_TRUE(Archive::SafeSetup(BppSetupWith(parts)));
  parts.push_back("task_order.1.grPart64");
  EXPECT_FALSE(Archive::SafeSetup(BppSetupWith(parts)));

  // At most 384 tasks: BppSetup lists 3.
  std::vector<std::string> tasks;
  for (int list = 0; list < 71 && tasks.size() < 382; ++list)
    for (int nth = 1; nth <= 32 && tasks.size() < 382; ++nth)
      tasks.push_back("task_order." + std::to_string(list) + ".Camera" +
                      (nth > 1 ? "#" + std::to_string(nth) : std::string()));
  const std::string last = tasks.back();
  tasks.pop_back();
  EXPECT_TRUE(Archive::SafeSetup(BppSetupWith(tasks)));
  tasks.push_back(last);
  EXPECT_FALSE(Archive::SafeSetup(BppSetupWith(tasks)));

  // In a match's record: skipped, and nothing is asked or posted.
  const World w;
  const Played p = Play(w, false, "task_order.0.VisitMySite");
  Site site;
  site.issuer = w.IssuerJson();
  const auto report = Archive::Publish(Frozen(w, p, 0), site.Transport());
  EXPECT_EQ(report.outcome, Archive::Outcome::Skipped);
  EXPECT_EQ(report.why, "the setup holds a name no build writes");
  EXPECT_TRUE(site.gets.empty());
  EXPECT_TRUE(site.posts.empty());
  // The same match with the game's own names: on to the votes.
  const Played fair = Play(w, false, "task_order.9.stVillage");
  Site votes;
  votes.issuer = w.IssuerJson();
  EXPECT_EQ(Archive::Publish(Frozen(w, fair, 0), votes.Transport()).outcome,
            Archive::Outcome::Pending);
}

TEST(OmcArchive, SetupIsRecognizedOnlyWithTheProfilesNames)
{
  const auto setup = BppSetup();
  EXPECT_TRUE(Archive::SafeSetup(setup));
  EXPECT_FALSE(Archive::SafeSetup(BppSetup("player_name.Alice")));
  EXPECT_FALSE(Archive::SafeSetup(BppSetup("task_order.13.a path")));
  EXPECT_FALSE(Archive::SafeSetup(BppSetup("task_order.x.ftManager")));
  EXPECT_TRUE(Archive::SafeSetup(BppSetup("task_order.5.aiMgr#3")));
  auto longer = setup;
  longer.push_back(0);
  EXPECT_FALSE(Archive::SafeSetup(longer));
  EXPECT_FALSE(Archive::SafeSetup({}));
  // A Code Menu line the profile doesn't have.
  const auto s = std::make_unique<omc_bpp0_setup>();
  ASSERT_EQ(omc_bpp0_setup_decode(s.get(), setup.data(), setup.size()), 0);
  std::snprintf(s->code_menu[0].name, sizeof s->code_menu[0].name, "%s", "Hello from me:  ");
  std::vector<u8> renamed(OMC_BPP0_MAX_SETUP);
  renamed.resize(omc_bpp0_setup_encode(s.get(), renamed.data(), renamed.size()));
  ASSERT_FALSE(renamed.empty());
  EXPECT_FALSE(Archive::SafeSetup(renamed));
}
