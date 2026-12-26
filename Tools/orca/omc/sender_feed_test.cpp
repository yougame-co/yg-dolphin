// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// The players' sender against the watching reader, without a network or a game: two OMC0 sessions
// play a recorded match in real time, the host's CupLive sends it, a stand-in for Rooms wraps the
// packets the way its watchers get them and FollowFeed reads them.
//   sender_feed_test fox-marth.omr <folder>
// writes <folder>/ol<ten hex digits>.oml, the exact stream a watcher gets, for the caster test.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "Core/Omc/Archive.h"
#include "Core/Omc/CupLive.h"
#include "Core/Omc/Feed.h"
#include "Core/Omc/MatchSet.h"
#include "Core/Omc/OMC0/session.h"
#include "omc/brawl_pplus0.h"
#include "omc/hash.h"
#include "omc/identity.h"
#include "omc/live.h"
#include "omc/record.h"
#include "omc/ticket.h"

namespace
{
using Bytes = std::vector<u8>;
using Clock = std::chrono::steady_clock;

void Check(bool ok, const char* why)
{
  if (!ok)
  {
    std::fprintf(stderr, "FAIL: %s\n", why);
    std::exit(1);
  }
}

// Rooms, after the site's signature check: one header, then each packet once, in order.
struct Rooms
{
  std::mutex mutex;
  std::vector<Bytes> packets;
  std::vector<double> at;  // seconds after the first
  Clock::time_point began{}, closed{};
  int lose = 0;  // drop the answer to this many packets: the sender has to repeat them

  static int Post(void* context, const char* suffix, const u8* data, size_t size)
  {
    auto& r = *static_cast<Rooms*>(context);
    std::lock_guard lock(r.mutex);
    if (!*suffix)
    {
      if (std::string_view(reinterpret_cast<const char*>(data), size).find(R"("expires":0,)") !=
          std::string_view::npos)
        r.closed = Clock::now();
      return 200;
    }
    const Bytes packet(data, data + size);
    if (!r.packets.empty() && r.packets.back() == packet)
      return 200;  // the retry of one whose answer was lost
    if (r.packets.empty())
      r.began = Clock::now();
    r.packets.push_back(packet);
    r.at.push_back(std::chrono::duration<double>(Clock::now() - r.began).count());
    if (r.packets.size() % 7 == 0 && r.lose-- > 0)
      return 0;
    return 200;
  }

  Bytes Wire() const
  {
    constexpr std::string_view name = R"({"format":"file","name":"live.oml","first_frame":0})";
    Bytes out{'Y', 'G', 'R', 'S', 1, 0, 0, 0, static_cast<u8>(name.size()), 0, 0, 0};
    out.insert(out.end(), name.begin(), name.end());
    for (u32 seq = 0; seq < packets.size(); ++seq)
    {
      std::array<u8, 32> head{'Y', 'G', 'R', 'C'};
      const auto put = [&](size_t at, u32 v) {
        for (int i = 0; i < 4; ++i)
          head[at + i] = static_cast<u8>(v >> (8 * i));
      };
      put(4, seq), put(8, 1), put(20, static_cast<u32>(packets[seq].size()));
      out.insert(out.end(), head.begin(), head.end());
      out.insert(out.end(), packets[seq].begin(), packets[seq].end());
    }
    return out;
  }
};

struct Player
{
  int port = 0;
  Player* peer = nullptr;
  omc0_session* session = nullptr;
  const omc_record* match = nullptr;
  Rooms* rooms = nullptr;
  Omc::CupLive live;
  std::vector<Bytes> box;
  u32 first = 0, last = 0, quit_at = 0, given = 0;
  bool playing = false, over = false, result = false;
};

u64 HashAt(const omc_record* r, u32 frame)
{
  for (u32 i = 0; i < omc_record_hash_count(r); ++i)
  {
    u32 at;
    u64 l1;
    if (!omc_record_hash_at(r, i, &at, &l1) && at == frame)
      return l1;
  }
  return 0;
}

void Send(void* context, const void* data, size_t size)
{
  const auto* p = static_cast<const u8*>(data);
  static_cast<Player*>(context)->peer->box.emplace_back(p, p + size);
}

void Frame(Player* p, u64 now)
{
  for (const auto& packet : p->box)
    omc0_receive(p->session, packet.data(), packet.size(), now);
  p->box.clear();
  size_t size;
  const u8* setup = omc_record_setup(p->match, &size);
  if (p->playing && !p->over && p->first + p->given <= p->last)
  {
    const u8* row = omc_record_input(p->match, p->first + p->given);
    if (omc0_add_input(p->session, p->port, row + p->port * OMC_BPP0_PAD_BYTES) == 0)
      ++p->given;
  }
  int n = 0;
  for (const omc0_event* e = omc0_update(p->session, now, &n); n--; ++e)
  {
    u64 start;
    switch (e->type)
    {
    case OMC0_CONNECTED:
      if (!p->port)
        Check(!omc0_setup(p->session, setup, size, 1, 2), "setup");
      break;
    case OMC0_SETUP:
      if (p->port)
        break;
      Check(!omc0_barrier(p->session, setup, size), "barrier");
      [[fallthrough]];
    case OMC0_BARRIER:
      omc_record_start_l1(p->match, &start);
      Check(!omc0_ready(p->session, start), "ready");
      break;
    case OMC0_START:
    {
      Omc::MatchSet set;
      Check(set.Begin(Omc::OnlineMode::Cup, p->port,
                      R"({"id":"00112233445566778899aabbccddeeff","winsRequired":2,"bestOf":3,)"
                      R"("expires":5400000})",
                      0, R"({"games":[],"live":"https://yougame.co/api/omc/live"})"),
            "cup set");
      p->live.Start(p->session, static_cast<u8>(p->port), set, Rooms::Post, p->rooms);
      p->playing = true;
      break;
    }
    case OMC0_ADVANCE:
      if (e->frame % OMC_BPP0_EVERY == 0)
        omc0_add_hash(p->session, e->frame, HashAt(p->match, e->frame));
      if (e->frame == p->last)
      {
        omc_result r{};
        r.final_frame = p->last;
        r.final_l1 = 7;
        r.n_ports = 2;
        r.ports[0].placement = 1;
        r.ports[1].port = 1;
        r.ports[1].placement = 2;
        omc0_finish(p->session, &r);
      }
      break;
    case OMC0_RESULT:
      p->live.Finish(p->session);
      p->result = p->over = true;
      break;
    case OMC0_DESYNC:
    case OMC0_LEFT:
      p->live.Stop();
      p->over = true;
      break;
    default:
      break;
    }
  }
  p->live.Capture(p->session);
}

// Plays the record between two fresh sessions. `quit_after` frames, the guest leaves (0: never).
// Returns what the host's sender delivered.
void Play(const omc_record* match, Rooms (&rooms)[2], u32 quit_after)
{
  omc_key issuer, player[2], session[2];
  Check(!omc_key_new(&issuer), "key");
  omc_ticket ticket{};
  std::snprintf(ticket.matchmaker, sizeof ticket.matchmaker, "issuer.test");
  std::snprintf(ticket.profile, sizeof ticket.profile, "%s", OMC_BPP0_PROFILE);
  std::snprintf(ticket.mode, sizeof ticket.mode, "%s", OMC_BPP0_1V1);
  u8 digest[32];
  omc_sha256(issuer.id, 32, digest);
  std::memcpy(ticket.key_id, digest, sizeof ticket.key_id);
  std::memset(ticket.id, 0x77, sizeof ticket.id);
  ticket.fingerprint[0] = 1;
  ticket.n_seats = 2;
  ticket.seats[1].machine = 1;
  const u64 now_s = static_cast<u64>(std::time(nullptr));
  ticket.not_after = now_s + 600;
  for (int i = 0; i < 2; ++i)
  {
    Check(!omc_key_new(&player[i]) && !omc_key_new(&session[i]), "keys");
    std::memcpy(ticket.seats[i].player, player[i].id, 32);
  }
  Bytes signed_ticket(1024);
  signed_ticket.resize(
      omc_ticket_write(&ticket, &issuer, signed_ticket.data(), signed_ticket.size()));
  static const u8 fingerprint[32] = {1};
  Player side[2];
  omc_identity id[2]{};
  for (int i = 0; i < 2; ++i)
  {
    Check(!omc_identity_new(&id[i], &session[i]) &&
              !omc_seat_sign(&id[i].seats[0], &player[i], OMC_BPP0_PROFILE, session[i].id, 0,
                             now_s + 3600),
          "identity");
    id[i].n_seats = 1;
    id[i].ticket = signed_ticket.data();
    id[i].ticket_len = signed_ticket.size();
    Player& p = side[i];
    p.port = i;
    p.peer = &side[1 - i];
    p.match = match;
    p.rooms = &rooms[i];
    u32 frames;
    Check(!omc_record_inputs(match, &p.first, &frames, nullptr, nullptr, nullptr), "inputs");
    p.last = p.first + frames - 1;
    omc0_config c{};
    c.host = i == 0;
    c.secret = "sender feed test";
    c.secret_len = 16;
    c.profile = OMC_BPP0_PROFILE;
    c.build = "test";
    c.input_bytes = OMC_BPP0_PAD_BYTES;
    c.first_frame = OMC_BPP0_START_FRAME;
    c.hash_every = OMC_BPP0_EVERY;
    c.frame_us = 16683;
    c.delay = 0;  // the record's rows as they are, with no neutral frames in front
    c.max_prediction = 7;
    c.send = Send;
    c.ctx = &p;
    c.me = &id[i];
    c.unix_time = now_s;
    p.session = omc0_session_new(&c);
    Check(p.session, "session");
    omc0_offer_mode(p.session, OMC_BPP0_1V1, fingerprint);
  }
  const auto began = Clock::now();
  for (u64 frame = 0; !(side[0].over && side[1].over); ++frame)
  {
    Check(frame < side[0].last + 4000, "the match never ended");
    for (auto& p : side)
      Frame(&p, frame * 16683);
    if (quit_after && side[1].given == quit_after && !side[1].over)
    {
      side[1].live.Stop();
      side[1].over = true;
      omc0_leave(side[1].session, "quit");
    }
    std::this_thread::sleep_until(began + std::chrono::microseconds(16683 * static_cast<s64>(frame)));
  }
  Check(side[0].result == !quit_after, "result");
  for (auto& p : side)
    omc0_session_free(p.session);
}

Omc::FollowFeed::Prefix PrefixOf(const Rooms& rooms)
{
  Omc::FollowFeed::Prefix prefix;
  std::copy_n(rooms.packets[0].begin() + 4, prefix.size(), prefix.begin());
  return prefix;
}

// Everything the reader took is the record's, up to `rows`.
void Same(const Omc::FollowFeed& feed, const omc_record* match, u32 rows)
{
  u64 want, got;
  size_t want_size, got_size;
  const u8* want_setup = omc_record_setup(match, &want_size);
  Check(feed.Record(), "no record");
  const u8* got_setup = omc_record_setup(feed.Record(), &got_size);
  Check(got_size == want_size && !std::memcmp(got_setup, want_setup, got_size), "setup differs");
  Check(!omc_record_start_l1(match, &want) && !omc_record_start_l1(feed.Record(), &got) &&
            want == got,
        "start differs");
  Check(feed.Next() == OMC_BPP0_START_FRAME + rows, "wrong number of rows");
  for (u32 f = OMC_BPP0_START_FRAME; f < feed.Next(); ++f)
    Check(!std::memcmp(omc_record_input(match, f), omc_record_input(feed.Record(), f), 128),
          "a row differs");
}
}  // namespace

int main(int argc, char** argv)
{
  Check(argc == 3, "sender_feed_test fox-marth.omr <folder>");
  const std::unique_ptr<omc_record, decltype(&omc_record_free)> match(
      omc_record_load_file(argv[1]), omc_record_free);
  u32 first, frames;
  Check(match && !omc_record_inputs(match.get(), &first, &frames, nullptr, nullptr, nullptr),
        "record");

  // Two games of a set, and one the guest quits, side by side to save time. One answer in the first is lost on the way.
  Rooms games[3][2];
  games[0][0].lose = 1;
  Clock::time_point ended;
  std::thread first_game([&] {
    Play(match.get(), games[0], 0);
    ended = Clock::now();
  });
  std::thread second_game([&] { Play(match.get(), games[1], 0); });
  Play(match.get(), games[2], 400);
  first_game.join();
  second_game.join();
  Check(Omc::CupLive::Drain(), "a sender did not finish");
  for (auto& game : games)
    Check(game[1].packets.empty() && !game[0].packets.empty(), "only the host sends inputs");
  Check(games[0][0].closed - ended > std::chrono::seconds(4), "closed before viewers caught up");
  Check(PrefixOf(games[0][0]) != PrefixOf(games[1][0]), "two games share a feed");

  const Rooms& whole = games[0][0];
  const Bytes wire = whole.Wire();
  const auto prefix = PrefixOf(whole);
  // However the socket cuts it, and all at once as a late viewer gets it.
  for (size_t cut : {size_t{1}, size_t{37}, size_t{4093}, wire.size()})
  {
    Omc::FollowFeed feed(prefix);
    for (size_t i = 0; i < wire.size(); i += cut)
      Check(feed.Append(std::span(wire).subspan(i, std::min(cut, wire.size() - i))),
            feed.Error().c_str());
    Check(feed.End(), "end");
    Same(feed, match.get(), frames);
  }
  {
    Omc::FollowFeed feed(PrefixOf(games[1][0]));
    Check(feed.Append(games[1][0].Wire()) && feed.End(), "second game");
    Same(feed, match.get(), frames);
    Omc::FollowFeed other(prefix);
    Check(!other.Append(games[1][0].Wire()), "took another game's feed");
  }
  u32 quit_rows;
  {
    Omc::FollowFeed feed(PrefixOf(games[2][0]));
    Check(feed.Append(games[2][0].Wire()) && feed.End(), "a match without a result");
    quit_rows = feed.Next() - first;
    Check(quit_rows <= 400, "rows after the quit");
    Same(feed, match.get(), quit_rows);
  }
  // Every single damaged byte outside the signatures (the site checks those) is refused, and
  // nothing a damaged or cut stream says reads past its end (run under -fsanitize=address).
  size_t refused = 0, tried = 0, at = 12 + 51;
  const Bytes& start = whole.packets[0];
  // Three packets are enough: the third one's hash covers the end of the second.
  const Bytes few(wire.begin(), wire.begin() + at + 3 * 32 + start.size() +
                                    whole.packets[1].size() + whole.packets[2].size());
  for (size_t i = 0; i < at + 32 + start.size() + 32 + whole.packets[1].size(); i += i < 200 ? 1 : 23)
  {
    const size_t second = at + 32 + start.size();
    const size_t in = i < at + 32 ? i : i < second + 32 ? i - at - 32 : i - second - 32;
    const size_t size = i < second + 32 ? start.size() : whole.packets[1].size();
    if ((i >= at + 32 && i < second && in >= size - 64) || (i >= second + 32 && in >= size - 64))
      continue;
    // The chunk header's other fields are unused.
    const size_t chunk = i >= at && i < at + 32 ? i - at : i >= second && i < second + 32 ? i - second : 0;
    if (chunk >= 12 && !(chunk >= 20 && chunk < 24))
      continue;
    Bytes bad = few;
    bad[i] ^= 0x41;
    Omc::FollowFeed feed(prefix);
    ++tried;
    refused += !(feed.Append(bad) && feed.End());
  }
  std::printf("damaged bytes: %zu of %zu refused\n", refused, tried);
  Check(refused == tried, "a damaged feed was taken");
  for (size_t size = 0; size < wire.size(); size += 4999)
  {
    Omc::FollowFeed feed(prefix);
    Check(feed.Append(std::span(wire).first(size)), "a cut stream is not an error by itself");
    feed.End();
  }

  char name[16] = "ol";
  for (size_t i = 0; i < prefix.size(); ++i)
    std::snprintf(name + 2 + 2 * i, 3, "%02x", prefix[i]);
  std::ofstream out(std::string(argv[2]) + "/" + name + ".oml", std::ios::binary);
  out.write(reinterpret_cast<const char*>(wire.data()), wire.size());
  Check(out.flush().good(), "writing the feed");
  double gap = 0;
  for (size_t i = 2; i + 1 < whole.at.size(); ++i)
    gap = std::max(gap, whole.at[i] - whole.at[i - 1]);
  std::printf("PASS: %zu packets, %u rows, %zu bytes, longest gap %.2f s; quit after %u rows; %s.oml\n",
              whole.packets.size(), frames, wire.size(), gap, quit_rows, name);
}
