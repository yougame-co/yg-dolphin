// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/MeshSession.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <random>
#include <deque>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "Core/Omc/Guest.h"
#include "Core/Omc/LocalPad.h"
#include "Core/Omc/Match.h"
#include "Core/Omc/MatchState.h"
#include "Core/System.h"
#include "Core/Orca/UX/ControllerSource.h"
#include "RosterVectors.h"
#include "TeamFixture.h"
#include "omc/hash.h"
#include "omc/mesh.h"

namespace Omc::Test
{
namespace
{
// Public deterministic test material from the OMC1 vector specification.
omc_key Key(u8 value)
{
  std::array<u8, 32> seed;
  seed.fill(value);
  omc_key key{};
  omc_key_load(&key, seed.data());
  return key;
}

struct Machine
{
  Machine* all = nullptr;
  u8 id = 0;
  std::deque<std::vector<u8>> inbox;
  std::unique_ptr<MeshSession> session;
  u32 frame = 120;
  int starts = 0, results = 0, voids = 0, desyncs = 0, loads = 0;
  bool delay = false, hold_signature = false;
  u64 completed = 0;
  std::vector<u8> retry, receipt;
  std::vector<std::string> signals;
  int submissions = 0;

  static void Send(void* ctx, u8 to, const void* packet, size_t len)
  {
    auto& m = *static_cast<Machine*>(ctx);
    const auto* p = static_cast<const u8*>(packet);
    // Withhold two independent streams to the host until different frames.
    if (m.delay && !to && p[5] == 32 && m.frame < 124u + 2u * m.id)
      return;
    // Delay the first signature until after a retransmission has completed
    // the session. An exact duplicate datagram would fail replay protection.
    if (m.hold_signature && !to && p[5] == 11 && m.all[to].retry.empty())
    {
      m.all[to].retry.assign(p, p + len);
      return;
    }
    m.all[to].inbox.emplace_back(p, p + len);
  }

  static size_t Read(void* ctx, u8* from, u8* path, void* data, size_t cap)
  {
    auto& inbox = static_cast<Machine*>(ctx)->inbox;
    if (inbox.empty() || inbox.front().size() > cap)
      return 0;
    auto packet = std::move(inbox.front());
    inbox.pop_front();
    *from = packet[24];
    *path = OMC_PATH_DIRECT;
    std::memcpy(data, packet.data(), packet.size());
    return packet.size();
  }
};

enum class Scenario
{
  Play,
  Loopback,
  Linger,
  Late,
  Desync,
  TooMany,
  Forged,
  WrongRelease,
  OneSeat,
  WrongSeats,
  TooSmall,
  TooLarge
};

void Play(const char* name, Scenario scenario, std::vector<u8>* bridged = nullptr,
          std::unique_ptr<MeshSession>* local = nullptr, const std::function<void()>& bind = {})
{
  auto ticket = ReadReceipt(name, "TICKET ");
  ASSERT_FALSE(ticket.empty());
  const auto issuer = Key(90);
  if (scenario == Scenario::TooMany)
  {
    // Reissue 0101 as 0100, still balanced teams and a valid signature.
    int seat = 0;
    for (size_t i = 0; i < ticket.size(); i += 5 + Common::swap32(ticket.data() + i + 1))
    {
      auto* data = ticket.data() + i + 5;
      if (ticket[i] == 5 && ++seat == 4)
      {
        data[0] = 0;
        data[1] = 2;
      }
      if (ticket[i] == 7)
      {
        data[2] = 13;
        data[3] = 2;
        data[17] = 0;
        data[18] = 2;
      }
    }
    ASSERT_EQ(omc_sign(&issuer, "omc1 ticket", ticket.data(), ticket.size() - 69,
                       ticket.data() + ticket.size() - 64), 0);
  }
  if (scenario == Scenario::Forged)
    ticket.back() ^= 1;
  const auto lineup = Peers::Parse(Field(ticket, 7), Field(ticket, 8), 0);
  ASSERT_TRUE(lineup);
  const auto& r = lineup->Roster();
  const bool refused = scenario == Scenario::TooMany || scenario == Scenario::Forged ||
                       scenario == Scenario::WrongRelease || scenario == Scenario::OneSeat ||
                       scenario == Scenario::WrongSeats || scenario == Scenario::TooSmall ||
                       scenario == Scenario::TooLarge;
  std::array<Machine, 4> machines;
  auto group = std::span{machines.data(), r.n_peers};
  const u16 base = scenario == Scenario::Loopback ? 20000 + std::random_device{}() % 20000 : 0;
  for (u8 id = 0; id < group.size(); ++id)
  {
    auto& m = group[id];
    m.id = id;
    m.all = group.data();
    m.delay = scenario == Scenario::Late;
    m.hold_signature = scenario == Scenario::Linger;
    omc_config_v4 c{};
    c.struct_size = sizeof c;
    c.local_peer = id;
    c.roster = r;
    c.ticket = ticket.data();
    c.ticket_len = ticket.size();
    c.unix_time = 1800000000;
    c.profile = "ports-test@1";
    c.mode = r.n_ports == 3 ? "ffa" : "teams";
    c.frame_us = 16683;
    c.hash_every = 5;
    c.first_frame = 120;
    c.max_prediction = 8;
    std::copy_n(issuer.id, 32, c.issuer);
    omc_sha256(name, std::strlen(name), c.commit_digest);
    omc_sha256(c.mode, std::strlen(c.mode), c.fingerprint);
    omc_pair_v4 pairs[3]{};
    c.pairs = pairs;
    for (u8 i = 0; i < r.n_peers; ++i)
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
    link.send = Machine::Send;
    link.read = Machine::Read;
    if (scenario == Scenario::Loopback)
    {
      omc_route_v4 routes[OMC_MAX_PEERS]{};
      for (u8 peer = 0; peer < r.n_peers; ++peer)
      {
        routes[peer].n_direct = 1;
        auto& address = routes[peer].direct[0];
        std::snprintf(address, sizeof address, "127.0.0.1:%d", base + peer);
      }
      ASSERT_EQ(omc_udp_mesh_v4(&c, base + id, routes, 1, &link), 0);
    }
    if (scenario == Scenario::TooMany)
    {
      // A correctly signed, structurally valid library session. P+ must
      // separately enforce its own local-seat ceiling on both machines.
      auto generic = link;
      generic.check_pick = [](void*, const omc_roster_v4*, const omc_pick_v4*, int) { return 0; };
      generic.check_setup = [](void*, const omc_roster_v4*, const omc_pick_v4*, size_t,
                               const void*, size_t, const void*, size_t) { return 0; };
      c.input_schema = OMC_BPP0_INPUT_SCHEMA;
      c.input_bytes = OMC_BPP0_PAD_BYTES;
      c.picks_schema = "brawl-port-picks-v1";
      auto* raw = omc_session_new_v4(&c, &generic);
      ASSERT_NE(raw, nullptr);
      omc_session_free_v4(raw);
    }
    c.engine_release = scenario == Scenario::WrongRelease ? "wrong" : "expected";
    MeshDeclaration declared{c.mode, "expected", 4, 3, 2, static_cast<unsigned>(me.n_seats)};
    if (scenario == Scenario::OneSeat)
      declared.max_local = 1;
    if (scenario == Scenario::WrongSeats)
      declared.seats = 1;
    if (scenario == Scenario::TooSmall)
      declared.minimum = 4;
    if (scenario == Scenario::TooLarge)
      declared.k = 3;
    m.session = MeshSession::Open(c, link, declared, [&m, bridged](const Peers& peers) {
      if (bridged && !m.id)
        return MakeLiveResults(peers, "room23", 7);
      return LiveResults(peers, "room23", 7,
                         [&m](ResultBytes bytes) {
                           ++m.submissions;
                           m.receipt.assign(bytes.begin(), bytes.end());
                         },
                         [&m](std::string_view lines) { m.signals.emplace_back(lines); });
    });
    if (refused)
      EXPECT_FALSE(m.session);
    else
      ASSERT_TRUE(m.session);
  }
  if (refused)
    return;

  if (local)
  {
    *local = std::move(group.front().session);
    bind();
  }
  const auto session_for = [&](const Machine& m) {
    return !m.id && local ? local->get() : m.session.get();
  };
  const auto snapshot = [&](u32 frame, const u8* pads) {
    MatchState state;
    state.count = r.n_ports;
    state.base.game_frame = frame;
    for (u8 j = 0; j < r.n_ports; ++j)
    {
      auto& fighter = state.Fighter(j);
      fighter.found = 1;
      fighter.instance = j;
      fighter.stocks = 4 - j;
      fighter.damage = pads ? pads[j * OMC_BPP0_PAD_BYTES] : 0;
    }
    return state;
  };
  constexpr u32 last = 150;
  for (u64 now = 1; now < 5000000; now += 16683)
  {
    for (auto& m : group)
    {
      auto& session = *session_for(m);
      auto* s = session.Handle();
      const auto& peers = session.Lineup();
      if (m.starts && m.frame <= last && !m.voids)
      {
        for (const auto& row : peers.LocalSeats())
        {
          std::array<u8, OMC_BPP0_PAD_BYTES> pad{};
          pad[0] = static_cast<u8>(m.frame + row.port);
          EXPECT_EQ(omc_add_input_v4(s, row.port, pad.data(), pad.size()), 0);
        }
      }
      for (const auto& e : session.Update(now))
      {
        switch (e.type)
        {
        case OMC_CONNECTED:
          ASSERT_TRUE(session.Propose(Proposal(peers, m.id)));
          break;
        case OMC_SETUP:
          if (m.id)
          {
            ASSERT_EQ(omc_accept_v4(s), 0);
            break;
          }
          else
          {
            const auto barrier = Loaded(session.Setup());
            ASSERT_EQ(omc_barrier_v4(s, barrier.data(), barrier.size()), 0);
          }
          [[fallthrough]];
        case OMC_BARRIER:
          ASSERT_EQ(omc_ready_v4(s, snapshot(119, nullptr).Hash()), 0);
          break;
        case OMC_START:
          ++m.starts;
          for (u8 i = 0; i < r.n_peers; ++i)
            EXPECT_TRUE(session.Status().peers[i].ready);
          break;
        case OMC_LOAD:
          ++m.loads;
          m.frame = e.frame;
          break;
        case OMC_ADVANCE:
        {
          ASSERT_EQ(e.frame, m.frame++);
          ASSERT_EQ(e.len, r.n_ports * OMC_BPP0_PAD_BYTES);
          const auto state = snapshot(e.frame, e.data);
          u64 hash = state.Hash();
          if (scenario == Scenario::Desync && m.id == 2 && e.frame == 130)
            hash ^= 1;
          if (e.frame % 5 == 0)
            ASSERT_EQ(omc_add_hash_v4(s, e.frame, hash), 0);
          omc_frame_done_v4(s, e.frame);
          if (e.frame == last)
            ASSERT_TRUE(session.Finish(state, last, false));
          break;
        }
        case OMC_DESYNC:
          ++m.desyncs;
          break;
        case OMC_VOID_ALL_V4:
          ++m.voids;
          break;
        case OMC_RESULT:
          ++m.results;
          m.completed = now;
          break;
        case OMC_REJECTED:
          FAIL() << "admission error " << int(e.admission_error);
        }
      }
      omc_take_pacing_us_at_v4(s, now);
      EXPECT_EQ(omc_take_pacing_us_at_v4(s, now), 0);
    }
    if (std::ranges::all_of(group, [](const Machine& m) { return m.voids || m.results; }))
      break;
  }
  if (local)
    group.front().session = std::move(*local);
  if (scenario == Scenario::Linger)
  {
    auto& host = group[0];
    ASSERT_NE(host.completed, 0u);
    ASSERT_FALSE(host.retry.empty());
    auto& sender = group[host.retry[24]];
    sender.inbox.clear();
    host.inbox.push_back(host.retry);
    EXPECT_FALSE(host.session->LingerComplete(host.completed + 6'999'999));
    host.session->Update(host.completed + 6'999'999);
    ASSERT_FALSE(sender.inbox.empty());
    EXPECT_EQ(sender.inbox.back()[5], 33);  // SYNC with final control ACK
    EXPECT_TRUE(host.session->LingerComplete(host.completed + 7'000'000));
  }
  for (const auto& m : group)
  {
    SCOPED_TRACE(int(m.id));
    EXPECT_EQ(m.starts, 1);
    EXPECT_EQ(m.voids, scenario == Scenario::Desync ? 1 : 0);
    EXPECT_EQ(m.results, scenario == Scenario::Desync ? 0 : 1);
    if (scenario == Scenario::Desync)
    {
      EXPECT_EQ(m.desyncs, 1);
      if (!bridged || m.id)
      {
        ASSERT_EQ(m.signals.size(), 1u);
        EXPECT_EQ(m.signals.front(), VoidLines("desync", 130, "room23", 7));
      }
      EXPECT_EQ(m.submissions, 0);
      EXPECT_FALSE(m.session->Results().Verified());
      continue;
    }
    EXPECT_TRUE(m.signals.empty());
    ASSERT_NE(m.session->Results().Verified(), nullptr);
    size_t len = 0;
    const auto* bytes = static_cast<const u8*>(omc_session_receipt_v4(m.session->Handle(), &len));
    ASSERT_NE(bytes, nullptr);
    if (bridged && !m.id)
      bridged->assign(bytes, bytes + len);
    else
    {
      ASSERT_EQ(m.submissions, 1);
      EXPECT_EQ(m.receipt, bridged ? *bridged : group[0].receipt);
      EXPECT_TRUE(std::ranges::equal(m.receipt, std::span{bytes, len}));
    }
    omc_receipt_v4 verified{};
    verified.struct_size = sizeof verified;
    ASSERT_EQ(omc_receipt_read_v4(&verified, bytes, len, issuer.id), 0);
    EXPECT_EQ(verified.roster.n_peers, r.n_peers);
    EXPECT_EQ(verified.result.n_ports, r.n_ports);
    EXPECT_EQ(verified.result.final_frame, last);
    if (!m.id && scenario == Scenario::Late)
      EXPECT_GE(m.loads, 2);
    const auto status = m.session->Status();
    EXPECT_GT(status.stats.confirmed, last);
    for (u8 peer = 0; peer < r.n_peers; ++peer)
      if (peer != m.id)
        EXPECT_EQ(status.peers[peer].checks_equal, 7u);
    const auto* record = omc_session_record_v4(m.session->Handle());
    ASSERT_NE(record, nullptr);
    u8* saved = nullptr;
    size_t size = 0;
    ASSERT_EQ(omc_record_save(record, &saved, &size), 0);
    std::unique_ptr<omc_record, decltype(&omc_record_free)> replay(omc_record_load(saved, size),
                                                                 omc_record_free);
    omc_free(saved);
    ASSERT_TRUE(replay);
    ASSERT_TRUE(m.session->Results().WriteRecord(replay.get()));
    EXPECT_EQ(ReplayL1Slots(replay.get(), r.n_ports), r.n_ports);
    const auto* other = omc_session_record_v4(group[0].session->Handle());
    ASSERT_EQ(omc_record_hash_count(record), 7u);
    for (u32 i = 0; i < 7; ++i)
    {
      u32 frame, other_frame;
      u64 l1, other_l1;
      ASSERT_EQ(omc_record_hash_at(record, i, &frame, &l1), 0);
      ASSERT_EQ(omc_record_hash_at(other, i, &other_frame, &other_l1), 0);
      EXPECT_EQ(frame, other_frame);
      EXPECT_EQ(l1, other_l1);
      auto state = snapshot(frame, omc_record_input(record, frame));
      EXPECT_EQ(l1, state.Hash());
      if (state.count == 4)
      {
        ++state.Fighter(3).stocks;
        EXPECT_NE(l1, state.Hash());
      }
    }
    for (u32 f = 120; f <= last; ++f)
    {
      const auto* row = omc_record_input(record, f);
      ASSERT_NE(row, nullptr);
      for (u8 port = 0; port < r.n_ports; ++port)
        EXPECT_EQ(row[port * OMC_BPP0_PAD_BYTES], f + port);
    }
  }
}

TEST(OmcMesh, ProvisionalQuitWaitsForEachPeerAndCorrections)
{
  omc_status_v4 status{};
  status.roster.n_peers = 3;
  status.stats.frame = status.peers[0].next_input = 131;
  status.peers[1].next_input = status.peers[2].next_input = 130;
  QuitWait wait;
  EXPECT_EQ(wait.Check(status, 130, 1), QuitWait::State::Pending);
  status.peers[1].next_input = 131;
  status.peers[2].last_rx_us = 7'000'000;  // SYNC without the missing row
  EXPECT_EQ(wait.Check(status, 130, 7'000'000), QuitWait::State::Pending);
  EXPECT_EQ(wait.Check(status, 130, 7'000'001), QuitWait::State::Timeout);
  wait = {};  // a rollback withdrew the quit
  status.peers[2].next_input = 131;
  status.stats.wrong_frames = 1;
  EXPECT_EQ(wait.Check(status, 130, 8'000'000), QuitWait::State::Pending);
  status.stats.wrong_frames = 0;
  EXPECT_EQ(wait.Check(status, 130, 8'000'001), QuitWait::State::Confirmed);
}

TEST(OmcMesh, VoidDuringCountdownStopsGuest)
{
  struct Countdown final : Match
  {
    using Match::AbortAttempt;
    using Match::BeginCountdown;
    bool Prepare(Core::System&, const Guest&, u32) override { return false; }
    bool AtStart(Core::System&, const Guest&) override { return true; }
    void NextFrame(Core::System&, const Guest&) override { FAIL() << "guest ran after VOID"; }
    void Left() override {}
  };
  auto match = std::make_unique<Countdown>();
  match->BeginCountdown();
  ASSERT_TRUE(match->DrivesPacing());
  match->AbortAttempt();
  EXPECT_TRUE(match->Finished());
  EXPECT_FALSE(match->DrivesPacing());
  auto& system = Core::System::GetInstance();
  match->OnBoundary(system, Guest(system));
  EXPECT_FALSE(match->Running());
}

TEST(OmcMesh, AdapterDisconnectDoesNotMoveAnotherSeat)
{
  AdapterSeats seats;
  EXPECT_EQ(seats.Channel(1, 0b1010), 3);
  EXPECT_EQ(seats.Channel(0, 0b1010), 1);
  // Neither the surviving pad nor a newly connected pad can take seat zero.
  EXPECT_EQ(seats.Channel(0, 0b1001), 1);
  EXPECT_EQ(seats.Channel(1, 0b1001), 3);
  EXPECT_EQ(seats.Channel(0, 0b1011), 1);
  EXPECT_EQ(seats.Channel(1, 0b1011), 3);
  AdapterSeats next;
  EXPECT_EQ(next.Channel(0, 0b1000), 3);
  EXPECT_EQ(next.Channel(1, 0b1000), -1);
  EXPECT_EQ(next.Channel(1, 0b1001), 0);
}

TEST(OmcMesh, AppControllerSeatsFollowAdmission)
{
  const auto ticket = ReadReceipt("2+1+1", "TICKET ");
  for (u8 id = 0; id < 3; ++id)
  {
    const auto peers = Peers::Parse(Field(ticket, 7), Field(ticket, 8), id);
    ASSERT_TRUE(peers);
    const int before = Orca::UX::LocalPadCount();
    {
      MeshPads pads(*peers);
      EXPECT_EQ(Orca::UX::LocalPadCount(), id == 0 ? 2 : 1);
    }
    EXPECT_EQ(Orca::UX::LocalPadCount(), before);
  }
}

TEST(OmcMesh, AcksFinalRetryForSevenSeconds) { Play("2+2", Scenario::Linger); }
TEST(OmcMesh, ThreeMachinesVerifiedReceipt) { Play("2+1+1", Scenario::Play); }
TEST(OmcMesh, FourMachines) { Play("4x1", Scenario::Play); }
TEST(OmcMesh, TwoMachinesVerifiedReceipt)
{
  Play("2+1", Scenario::Play);
  Play("2+2", Scenario::Play);
}
TEST(OmcMesh, UdpLoopback)
{
  Play("2+1+1", Scenario::Loopback);
  Play("4x1", Scenario::Loopback);
}
TEST(OmcMesh, IndependentCorrections) { Play("2+1+1", Scenario::Late); }
TEST(OmcMesh, DesyncVoidsEveryone) { Play("4x1", Scenario::Desync); }
TEST(OmcMesh, UnanimousWrongReleaseIsRefused) { Play("2+1+1", Scenario::WrongRelease); }
TEST(OmcMesh, DeclarationLimitsAreCheckedBeforeSetup)
{
  Play("2+1+1", Scenario::OneSeat);
  Play("2+2", Scenario::WrongSeats);
  Play("2+1", Scenario::TooSmall);
  Play("2+2", Scenario::TooLarge);
}
TEST(OmcMesh, SignedAdmission)
{
  Play("2+2", Scenario::TooMany);
  Play("2+1+1", Scenario::Forged);
}

// Play's machines and links, peer zero's session handed to the test (MeshGroup).
class Group final : public MeshGroup
{
public:
  ~Group() override
  {
    // A session's destructor sends LEAVE to every peer (farewell1), so free every session while
    // all the inboxes still exist: std::array destroys machine 3's inbox before machine 2's session.
    for (auto& machine : m_machines)
      machine.session.reset();
  }

  bool Open(const char* name, int odd)
  {
    m_ticket = ReadReceipt(name, "TICKET ");
    if (m_ticket.empty())
      return false;
    const auto lineup = Peers::Parse(Field(m_ticket, 7), Field(m_ticket, 8), 0);
    if (!lineup)
      return false;
    const auto& r = lineup->Roster();
    const auto issuer = Key(90);
    m_count = r.n_peers;
    for (u8 id = 0; id < m_count; ++id)
    {
      auto& m = m_machines[id];
      m.id = id;
      m.all = m_machines.data();
      omc_config_v4 c{};
      c.struct_size = sizeof c;
      c.local_peer = id;
      c.roster = r;
      c.ticket = m_ticket.data();
      c.ticket_len = m_ticket.size();
      c.unix_time = 1800000000;
      c.profile = "ports-test@1";
      c.mode = r.n_ports == 3 ? "ffa" : "teams";
      c.frame_us = 16683;
      c.hash_every = 5;
      c.first_frame = 120;
      c.max_prediction = 8;
      c.engine_release = id == odd ? "odd" : "expected";
      std::copy_n(issuer.id, 32, c.issuer);
      omc_sha256(name, std::strlen(name), c.commit_digest);
      omc_sha256(c.mode, std::strlen(c.mode), c.fingerprint);
      omc_pair_v4 pairs[3]{};
      c.pairs = pairs;
      for (u8 i = 0; i < r.n_peers; ++i)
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
        if (omc_seat_sign(&me.seats[me.n_seats++], &player, c.profile, me.session.id,
                          row.local_seat, c.unix_time + 3600))
          return false;
      }
      c.me = &me;
      omc_callbacks_v4 link{};
      link.struct_size = sizeof link;
      link.ctx = &m;
      link.send = Machine::Send;
      link.read = Machine::Read;
      const MeshDeclaration declared{c.mode, c.engine_release, 4, 3, 2,
                                     static_cast<unsigned>(me.n_seats)};
      m.session = MeshSession::Open(c, link, declared, [](const Peers& peers) {
        return LiveResults(peers, "room23", 7, [](ResultBytes) {}, [](std::string_view) {});
      });
      if (!m.session)
        return false;
    }
    return true;
  }

  std::unique_ptr<MeshSession> TakeFirst() override { return std::move(m_machines[0].session); }

  bool Pump(u64 now) override
  {
    for (u8 id = 1; id < m_count; ++id)
    {
      for (const auto& e : m_machines[id].session->Update(now))
        m_connected[id] = m_connected[id] || e.type == OMC_CONNECTED;
    }
    return std::all_of(m_connected.begin() + 1, m_connected.begin() + m_count,
                       [](bool connected) { return connected; });
  }

  void Leave(u8 peer, u64 now) override { m_machines[peer].session->Leave(now); }

private:
  std::vector<u8> m_ticket;
  std::array<Machine, 4> m_machines;
  std::array<bool, 4> m_connected{};
  u8 m_count = 0;
};
}  // namespace

void PlaySwitchedMesh(std::unique_ptr<MeshSession>& seat, const std::function<void()>& bind)
{
  Play("4x1", Scenario::Play, nullptr, &seat, bind);
}

void PlayBridgedMesh(const char* lineup, bool desync, std::vector<u8>* expected)
{
  Play(lineup, desync ? Scenario::Desync : Scenario::Play, expected);
}

std::unique_ptr<MeshGroup> MakeMeshGroup(const char* lineup, int odd)
{
  auto group = std::make_unique<Group>();
  if (!group->Open(lineup, odd))
    return nullptr;
  return group;
}
}  // namespace Omc::Test
