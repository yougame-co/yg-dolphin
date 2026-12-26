// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Four machines start a match over lines that lose packets, each with its own delay: HELLO, the
// picks, SETUP, BARRIER, ACCEPT, READY and GO, then the first frames. Every message has to come
// again until each of the others has it. A machine that goes silent ends the start for the rest.
// ORCA_START_LOSS_GAMES=3000 for a measurement.

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <vector>

#include <fmt/format.h>
#include <gtest/gtest.h>

#include "Core/Omc/MatchState.h"
#include "Core/Omc/MeshSession.h"
#include "RosterVectors.h"
#include "TeamFixture.h"
#include "omc/hash.h"
#include "omc/mesh.h"

namespace Omc::Test
{
namespace
{
constexpr u64 MS = 1000, FRAME_US = 16683;
constexpr u32 FIRST = 120, PLAYED = 135;
constexpr u8 FOUR = 4;
// Where a packet of OMC1 has its type and, for one of a control message, the piece's number.
constexpr size_t TYPE_AT = 5, FROM_AT = 24, PIECE_AT = 26;
constexpr u8 FIRST_LOOSE_TYPE = 32;  // inputs, SYNC, LEAVE: sent anew all the time or never again

// When a machine of the four falls silent.
enum class Silent
{
  Never,
  FromTheStart,
  Connected,
  Accepted,
};

omc_key Key(u8 value)
{
  std::array<u8, 32> seed;
  seed.fill(value);
  omc_key key{};
  omc_key_load(&key, seed.data());
  return key;
}

struct Packet
{
  u64 at;
  std::vector<u8> data;
};

struct Game;
struct Machine
{
  Game* game = nullptr;
  u8 id = 0;
  std::unique_ptr<MeshSession> session;
  std::vector<Packet> inbox;
  std::set<std::pair<u8, u32>> sent;  // pieces of control messages, by receiver
  u64 propose_at = 0, load_at = 0, ready_at = 0, readied_at = 0, started_at = 0, void_at = 0;
  u32 frame = FIRST, fed = FIRST;
  int starts = 0;
  bool silent = false, rejected = false;
};

struct Game
{
  Game(double loss_, u32 seed, bool repeats_) : loss(loss_), repeats(repeats_), rng(seed)
  {
    // 10 to 70 ms one way, each pair of machines its own.
    for (u8 a = 0; a < FOUR; ++a)
    {
      for (u8 b = 0; b < a; ++b)
        delay[a][b] = delay[b][a] = 10 * MS + rng() % (60 * MS);
    }
  }
  ~Game()
  {
    closing = true;
    for (auto& m : machines)
      m.session.reset();
  }

  u64 Soon(u64 most) { return now + rng() % most; }

  static void Send(void* ctx, u8 to, const void* packet, size_t len)
  {
    auto& m = *static_cast<Machine*>(ctx);
    auto& game = *m.game;
    if (game.closing || m.silent)
      return;
    const auto* p = static_cast<const u8*>(packet);
    if (p[TYPE_AT] < FIRST_LOOSE_TYPE && !m.sent.emplace(to, Common::swap32(p + PIECE_AT)).second &&
        !game.repeats)
      return;
    if (std::uniform_real_distribution<double>(0, 1)(game.rng) < game.loss)
      return;
    // Out of order counts as lost too: a piece is only taken after the one before it.
    const u64 at = game.now + game.delay[m.id][to] + (game.repeats ? game.rng() % (4 * MS) : 0);
    game.machines[to].inbox.push_back({at, {p, p + len}});
  }

  static size_t Read(void* ctx, u8* from, u8* path, void* data, size_t cap)
  {
    auto& m = *static_cast<Machine*>(ctx);
    const auto next = std::ranges::min_element(m.inbox, {}, &Packet::at);
    if (next == m.inbox.end() || next->at > m.game->now || next->data.size() > cap)
      return 0;
    const size_t size = next->data.size();
    std::memcpy(data, next->data.data(), size);
    *from = next->data[FROM_AT];
    *path = OMC_PATH_DIRECT;
    m.inbox.erase(next);
    return size;
  }

  void Open()
  {
    static const auto ticket = ReadReceipt("4x1", "TICKET ");
    ASSERT_FALSE(ticket.empty());
    const auto issuer = Key(90);
    const auto lineup = Peers::Parse(Field(ticket, 7), Field(ticket, 8), 0);
    ASSERT_TRUE(lineup && lineup->PeerCount() == FOUR);
    for (u8 id = 0; id < FOUR; ++id)
    {
      auto& m = machines[id];
      m.game = this;
      m.id = id;
      omc_config_v4 c{};
      c.struct_size = sizeof c;
      c.local_peer = id;
      c.roster = lineup->Roster();
      c.ticket = ticket.data();
      c.ticket_len = ticket.size();
      c.unix_time = 1800000000;
      c.profile = "ports-test@1";
      c.mode = "teams";
      c.frame_us = FRAME_US;
      c.hash_every = 5;
      c.first_frame = FIRST;
      c.max_prediction = 8;
      c.engine_release = "expected";
      std::copy_n(issuer.id, 32, c.issuer);
      omc_sha256("4x1", 3, c.commit_digest);
      omc_sha256(c.mode, std::strlen(c.mode), c.fingerprint);
      omc_pair_v4 pairs[FOUR - 1]{};
      c.pairs = pairs;
      for (u8 i = 0; i < FOUR; ++i)
      {
        if (i == id)
          continue;
        auto& pair = pairs[c.n_pairs++];
        pair.peer_id = i;
        std::memset(pair.pair_secret, 16 * std::min(i, id) + std::max(i, id), 32);
      }
      omc_identity me{};
      me.session = Key(40 + id);
      std::memset(me.nonce, 60 + id, 16);
      for (const auto& row : lineup->PortsOf(id))
      {
        const auto player = Key(10 + row.port);
        ASSERT_EQ(omc_seat_sign(&me.seats[me.n_seats++], &player, c.profile, me.session.id,
                                row.local_seat, c.unix_time + 3600), 0);
      }
      c.me = &me;
      omc_callbacks_v4 link{};
      link.struct_size = sizeof link;
      link.ctx = &m;
      link.send = Send;
      link.read = Read;
      const MeshDeclaration declared{c.mode, "expected", 4, 3, 2, 1u};
      m.session = MeshSession::Open(c, link, declared, [](const Peers& peers) {
        return LiveResults(peers, "room23", 7, [](ResultBytes) {}, [](std::string_view) {});
      });
      ASSERT_TRUE(m.session);
    }
  }

  static MatchState State(u32 frame, const u8* pads)
  {
    MatchState state;
    state.count = FOUR;
    state.base.game_frame = frame;
    for (u8 i = 0; i < FOUR; ++i)
    {
      auto& fighter = state.Fighter(i);
      fighter.found = 1;
      fighter.instance = i;
      fighter.stocks = 4;
      fighter.damage = pads ? pads[i * OMC_BPP0_PAD_BYTES] : 0;
    }
    return state;
  }

  void Step(Machine& m)
  {
    auto& session = *m.session;
    auto* s = session.Handle();
    if (m.propose_at && now >= m.propose_at)
    {
      m.propose_at = 0;
      ASSERT_TRUE(session.Propose(Proposal(session.Lineup(), m.id)));
    }
    if (m.load_at && now >= m.load_at)
    {
      m.load_at = 0;
      const auto barrier = Loaded(session.Setup());
      ASSERT_EQ(omc_barrier_v4(s, barrier.data(), barrier.size()), 0);
      m.ready_at = Soon(50 * MS) + 1;
    }
    if (m.ready_at && now >= m.ready_at)
    {
      m.ready_at = 0;
      m.readied_at = now;
      ASSERT_EQ(omc_ready_v4(s, State(FIRST - 1, nullptr).Hash()), 0);
    }
    // One row a frame, also when the last one still waits for the others.
    if (m.starts && m.fed <= m.frame && m.frame <= PLAYED)
    {
      for (const auto& row : session.Lineup().LocalSeats())
      {
        std::array<u8, OMC_BPP0_PAD_BYTES> pad{};
        pad[0] = static_cast<u8>(m.fed + row.port);
        EXPECT_EQ(omc_add_input_v4(s, row.port, pad.data(), pad.size()), 0);
      }
      ++m.fed;
    }
    for (const auto& e : session.Update(now))
    {
      switch (e.type)
      {
      case OMC_CONNECTED:
        m.silent |= silent == Silent::Connected && m.id == FOUR - 1;
        m.propose_at = Soon(500 * MS) + 1;
        break;
      case OMC_SETUP:
        // The host loads first. The others load with its BARRIER.
        if (m.id)
          ASSERT_EQ(omc_accept_v4(s), 0);
        else
          m.load_at = Soon(200 * MS) + 1;
        m.silent |= silent == Silent::Accepted && m.id == FOUR - 1;
        break;
      case OMC_BARRIER:
        m.ready_at = Soon(400 * MS) + 1;
        break;
      case OMC_START:
        ++m.starts;
        m.started_at = now;
        break;
      case OMC_LOAD:
        m.frame = e.frame;
        break;
      case OMC_ADVANCE:
        ASSERT_EQ(e.frame, m.frame++);
        if (e.frame % 5 == 0)
          ASSERT_EQ(omc_add_hash_v4(s, e.frame, State(e.frame, e.data).Hash()), 0);
        omc_frame_done_v4(s, e.frame);
        break;
      case OMC_REJECTED:
        m.rejected = true;
        [[fallthrough]];
      case OMC_VOID_ALL_V4:
        m.void_at = now;
        break;
      default:
        break;
      }
    }
    omc_take_pacing_us_at_v4(s, now);
  }

  bool Plays(const Machine& m) const
  {
    return m.starts == 1 && m.session->Status().stats.confirmed >= PLAYED - 5;
  }

  // Until every machine plays, or each of those still there has ended the start. Empty: all well.
  std::string Play(u64 limit)
  {
    Open();
    if (testing::Test::HasFatalFailure())
      return "not opened";
    if (silent == Silent::FromTheStart)
      machines[FOUR - 1].silent = true;
    std::array<u64, FOUR> next;
    for (auto& at : next)
      at = 1 + rng() % FRAME_US;
    while (now < limit)
    {
      const auto turn = std::ranges::min_element(next);
      now = *turn;
      *turn += FRAME_US;
      auto& m = machines[turn - next.begin()];
      if (m.silent || m.void_at)
        continue;
      Step(m);
      if (testing::Test::HasFatalFailure())
        return "a call failed";
      if (std::ranges::all_of(machines, [&](const Machine& each) {
            return silent == Silent::Never ? Plays(each) : each.silent || each.void_at != 0;
          }))
        return {};
      if (silent == Silent::Never && m.void_at)
        break;
    }
    std::string text = fmt::format("at {} ms:", now / MS);
    for (const auto& m : machines)
    {
      text += fmt::format(" P{} {}{}", m.id + 1,
                          m.rejected ? "refused" : m.void_at ? "void" : m.starts ? "started" : "waits",
                          m.starts ? fmt::format(" (frame {})", m.frame) : "");
    }
    return text;
  }

  double loss;
  bool repeats;
  Silent silent = Silent::Never;
  std::mt19937 rng;
  u64 now = 1;
  bool closing = false;
  std::array<std::array<u64, FOUR>, FOUR> delay{};
  std::array<Machine, FOUR> machines;
};

unsigned Games()
{
  const char* asked = std::getenv("ORCA_START_LOSS_GAMES");
  return asked ? static_cast<unsigned>(std::strtoul(asked, nullptr, 10)) : 100;
}

class OmcMeshStartLoss : public testing::TestWithParam<int>
{
};
}  // namespace

TEST_P(OmcMeshStartLoss, EveryGameStartsOnAllFourMachines)
{
  const unsigned games = Games();
  unsigned bad = 0;
  std::vector<u64> waits;  // the last READY to the last START
  for (u32 seed = 0; seed < games; ++seed)
  {
    Game game(GetParam() / 1000.0, seed, true);
    const std::string hung = game.Play(30'000 * MS);
    ASSERT_FALSE(HasFatalFailure()) << "game " << seed;
    if (!hung.empty())
    {
      if (++bad <= 10)
        ADD_FAILURE() << "game " << seed << ", " << hung;
      continue;
    }
    waits.push_back(std::ranges::max_element(game.machines, {}, &Machine::started_at)->started_at -
                    std::ranges::max_element(game.machines, {}, &Machine::readied_at)->readied_at);
  }
  EXPECT_EQ(bad, 0u);
  ASSERT_FALSE(waits.empty());
  std::ranges::sort(waits);
  fmt::print("MESH-START-LOSS {:.1f}%: {} games, {} bad, last READY to last START ms median {} "
             "p99 {} worst {}\n",
             GetParam() / 10.0, games, bad, waits[waits.size() / 2] / MS,
             waits[(waits.size() - 1) * 99 / 100] / MS, waits.back() / MS);
}

INSTANTIATE_TEST_SUITE_P(Lines, OmcMeshStartLoss, testing::Values(0, 15, 50));

// Whether the test above can see it: with each message sent only once, some starts hang.
TEST(OmcMeshStart, WithoutRepeatsALossHangsIt)
{
  unsigned hung = 0;
  for (u32 seed = 0; seed < 60; ++seed)
  {
    Game game(0.05, seed, false);
    hung += !game.Play(10'000 * MS).empty();
    ASSERT_FALSE(HasFatalFailure());
  }
  EXPECT_GT(hung, 0u);
  Game clean(0, 1, false);
  EXPECT_EQ(clean.Play(10'000 * MS), "");
}

TEST(OmcMeshStart, AMachineThatFallsSilentEndsItForTheOthers)
{
  // Never heard at all: a minute to appear. Heard before: seven seconds.
  for (const auto& [when, least, most] : {std::tuple{Silent::FromTheStart, 59'000 * MS, 63'000 * MS},
                                          std::tuple{Silent::Connected, 6'900 * MS, 9'000 * MS},
                                          std::tuple{Silent::Accepted, 6'900 * MS, 10'000 * MS}})
  {
    for (const double loss : {0., 0.05})
    {
      SCOPED_TRACE(fmt::format("silent {}, loss {}", static_cast<int>(when), loss));
      Game game(loss, 7, true);
      game.silent = when;
      EXPECT_EQ(game.Play(200'000 * MS), "");
      ASSERT_FALSE(HasFatalFailure());
      for (u8 id = 0; id < FOUR - 1; ++id)
      {
        EXPECT_EQ(game.machines[id].starts, 0);
        EXPECT_FALSE(game.machines[id].rejected);
        EXPECT_GE(game.machines[id].void_at, least);
        EXPECT_LE(game.machines[id].void_at, most);
      }
    }
  }
}
}  // namespace Omc::Test
