// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Input suggestions (gap analysis §6, 12-16): the pad sampler's change filter, and libomc's optional
// SUGGEST message between two sessions over a link slower than the input delay.

#include <array>
#include <cstring>
#include <deque>
#include <functional>
#include <optional>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "Common/CommonTypes.h"
#include "Core/Omc/FrameInput.h"
#include "Core/Omc/PadSampler.h"
#include "Core/Omc/PeerWait.h"
#include "Core/Orca/Profile.h"
#include "Core/Rollback/EarlySplit.h"
#include "Core/Rollback/SessionClock.h"
#include "omc/record.h"
#include "Core/Omc/OMC0/session.h"

namespace
{
constexpr u32 FIRST = 100, EVERY = 10, LAST = 400;
constexpr int LINK = 2;   // ticks a packet takes: one more than the input delay, so each change arrives late
constexpr int CHANGE = 7;  // ticks between input changes
// A suggestion leaves as the pad changes, mid-frame, so it gets there sooner than the next frame's input packet.
constexpr int SUGGEST_LINK = 1;

int g_tick = 0;

struct Side
{
  omc0_session* s = nullptr;
  Side* peer = nullptr;
  int port = 0;
  bool over = false, desync = false;
  u64 state = 0;
  std::array<u64, 64> saved{};
  std::deque<std::pair<int, std::vector<u8>>> box;  // (arrival tick, packet)
  int lie = 0;  // added to the suggestions this side sends (a peer whose suggestions are wrong)
  std::function<bool(const omc0_event&)> cut_batch;
  bool stood = false;  // stood still last tick (the lead only updates when a frame runs)
};

void SendTo(void* ctx, const void* p, size_t n)
{
  Side* const to = static_cast<Side*>(ctx)->peer;
  to->box.emplace_back(g_tick + LINK,
                       std::vector<u8>(static_cast<const u8*>(p), static_cast<const u8*>(p) + n));
}

u8 InputAt(int port, int tick)
{
  return static_cast<u8>(1 + port * 10 + (tick / CHANGE) % 5);
}

void Receive(Side* d, u64 now)
{
  while (!d->box.empty() && d->box.front().first <= g_tick)
  {
    const auto& packet = d->box.front().second;
    const int theirs = omc0_receive(d->s, packet.data(), packet.size(), now);
    // A SUGGEST (type 36) only feeds predictions: it never says "this address is theirs", so a
    // captured one replayed from elsewhere can't move the peer's address (review of c436f54a43).
    if (packet.size() > 5 && packet[5] == 36)
    {
      EXPECT_EQ(theirs, 0);
      EXPECT_EQ(omc0_receive(d->s, packet.data(), packet.size(), now), 0);  // and a replay of it
    }
    d->box.pop_front();
  }
}

void Update(Side* d, u64 now, Omc::FrameInput* slot = nullptr,
            std::function<void()> deadline = {})
{
  static const u8 setup[8] = {0, 0, 0, 7, 0, 0, 0, 99};
  int n = 0;
  for (const omc0_event* e = omc0_update(d->s, now, &n); n--; ++e)
  {
    switch (e->type)
    {
    case OMC0_CONNECTED:
      if (d->port == 0)
        omc0_setup(d->s, setup, sizeof setup, 1, 2);
      break;
    case OMC0_SETUP:
      if (d->port != 0)
        break;
      omc0_barrier(d->s, e->data, e->len);
      [[fallthrough]];
    case OMC0_BARRIER:
      d->state = 7;
      omc0_ready(d->s, 7);
      break;
    case OMC0_SAVE:
      d->saved[e->frame % 64] = d->state;
      break;
    case OMC0_LOAD:
      d->state = d->saved[e->frame % 64];
      break;
    case OMC0_ADVANCE:
      if (slot)
        slot->Advance(e->rolling_back != 0);
      if (e->rolling_back && deadline)
        std::exchange(deadline, {})();
      d->state = d->state * 31 + e->inputs[0] + e->inputs[4] * 7;
      if (e->frame % EVERY == 0)
        omc0_add_hash(d->s, e->frame, d->state);
      if (d->cut_batch && d->cut_batch(*e))
        return;
      if (e->frame == LAST)
      {
        omc_result r{};
        r.final_frame = LAST;
        r.final_l1 = d->state;
        r.n_ports = 2;
        r.ports[0].placement = 1;
        r.ports[1].port = 1;
        r.ports[1].placement = 2;
        omc0_finish(d->s, &r);
      }
      break;
    case OMC0_DESYNC:
      d->desync = true;
      [[fallthrough]];
    case OMC0_RESULT:
    case OMC0_LEFT:
      d->over = true;
      break;
    default:
      break;
    }
  }
}

void Frame(Side* d, u64 now, u8 value = 0)
{
  Receive(d, now);
  const u8 input[4] = {value ? value : InputAt(d->port, g_tick), 0, 0, 0};
  if (!d->over)
    omc0_add_input(d->s, d->port, input);
  Update(d, now);
}

// Between frames: the pad changed, so a side that suggests sends what its next frame read will give.
void BetweenFrames(Side* d)
{
  // A liar suggests every frame, always wrong; an honest side only when its pad changes.
  if (d->over || (!d->lie && InputAt(d->port, g_tick + 1) == InputAt(d->port, g_tick)))
    return;
  const u8 next[4] = {static_cast<u8>(InputAt(d->port, g_tick + 1) + d->lie), 0, 0, 0};
  std::array<u8, 1200> packet;
  const std::size_t n = omc0_suggest_packet(d->s, d->port, next, packet.data(), packet.size());
  if (n)
  {
    auto& box = d->peer->box;
    auto at = box.begin();
    while (at != box.end() && at->first <= g_tick + SUGGEST_LINK)
      ++at;
    box.emplace(at, g_tick + SUGGEST_LINK,
                std::vector<u8>(packet.begin(), packet.begin() + static_cast<long>(n)));
  }
}

struct Outcome
{
  u64 state[2];
  u64 input_hash[2];
  bool desync = false, done = false;
  omc0_stats stats[2];
  omc0_suggest_stats sug[2];
  std::size_t first_packet[2];  // a SUGGEST packet's size, when one could be made (0 if not)
};

void Connect(Side& h, Side& g, int host_suggests, int guest_suggests, u8 window = 7, u8 delay = 1)
{
  static const u8 fp[32] = {1, 2, 3};
  g.port = 1;
  h.peer = &g, g.peer = &h;
  for (int i = 0; i < 2; ++i)
  {
    Side* const d = i ? &g : &h;
    omc0_config c{};
    c.host = i == 0;
    c.secret = "suggest test";
    c.secret_len = 12;
    c.profile = "test@0";
    c.build = "test";
    c.input_bytes = 4;
    c.first_frame = FIRST;
    c.hash_every = EVERY;
    c.frame_us = 16683;
    c.delay = delay;
    c.max_prediction = window;
    c.send = SendTo;
    c.ctx = d;
    c.suggest = i ? guest_suggests : host_suggests;
    d->s = omc0_session_new(&c);
    EXPECT_NE(d->s, nullptr);
    omc0_offer_mode(d->s, "1v1", fp);
  }
}

Outcome Play(int host_suggests, int guest_suggests, int guest_lies = 0)
{
  Side h, g;
  g.lie = guest_lies;
  Connect(h, g, host_suggests, guest_suggests);
  Outcome o{};
  u64 now = 0;
  for (g_tick = 0; g_tick < 2000 && !(h.over && g.over); ++g_tick, now += 16683)
  {
    // Live trims its pace from frames_ahead; here a side more than 3/4 of a frame ahead stands still a tick, so
    // both play in phase as they do in a match.
    for (Side* d : {&h, &g})
    {
      omc0_stats st{};
      omc0_get_stats(d->s, &st);
      d->stood = !d->stood && !d->over && st.frames_ahead > 0.75f;
      if (!d->stood)
        Frame(d, now);
    }
    BetweenFrames(&h);
    BetweenFrames(&g);
  }
  o.done = h.over && g.over;
  o.desync = h.desync || g.desync;
  for (int i = 0; i < 2; ++i)
  {
    Side* const d = i ? &g : &h;
    o.state[i] = d->state;
    o.input_hash[i] = omc_record_input_hash(omc0_session_record(d->s), LAST);
    omc0_get_stats(d->s, &o.stats[i]);
    omc0_get_suggest(d->s, &o.sug[i]);
    omc0_session_free(d->s);
  }
  return o;
}

// Zero delay and a changing input on every frame force corrections right through the set.
// The same inputs, played without a tape's prediction limit, must produce the same record.
TEST(OmcRecordedMatch, CorrectsGameSetThenConfirmsThroughLastCheckpoint)
{
  constexpr u32 set = 253;  // between checkpoints
  std::vector<u8> baseline;
  enum class Run
  {
    Normal,
    Recorded,
    SetOnCorrection,
  };
  for (const Run run : {Run::Normal, Run::Recorded, Run::SetOnCorrection})
  {
    Side host, guest;
    Connect(host, guest, 0, 0, 7, 0);
    int corrected_set = 0, later_corrections = 0, cuts = 0;
    for (Side* side : {&host, &guest})
    {
      side->cut_batch = [&, side](const omc0_event& e) {
        const auto window = omc0_get_input_window(side->s);
        if (e.frame == set && e.rolling_back)
          ++corrected_set;
        if (e.frame > set && e.rolling_back)
          ++later_corrections;
        if (run == Run::Normal)
        {
          EXPECT_EQ(window.prediction, 7u);
          return false;
        }
        // A speculative earlier set disappears on correction. Prediction must resume.
        if (e.frame == set - 50 && !e.rolling_back && window.next_remote <= e.frame)
          omc0_record_game_set(side->s, e.frame);
        if (e.frame == set - 10)
          EXPECT_EQ(window.prediction, 7u);
        if (e.frame == set && (run == Run::Recorded || window.next_remote > set))
        {
          if (omc0_record_game_set(side->s, set))
          {
            ++cuts;
            return true;
          }
        }
        if (e.frame > set && window.prediction == 0)
        {
          EXPECT_GT(window.next_remote, e.frame);
          EXPECT_FALSE(e.rolling_back);
        }
        if (e.frame > set && run == Run::Recorded)
          EXPECT_EQ(window.prediction, 0u);
        return false;
      };
    }
    for (g_tick = 0; g_tick < 3000 && !(host.over && guest.over); ++g_tick)
    {
      for (Side* side : {&host, &guest})
      {
        const u32 frame = omc0_get_input_window(side->s).frame;
        Frame(side, 16683ull * g_tick, static_cast<u8>(1 + frame % 251));
      }
    }
    EXPECT_TRUE(host.over && guest.over);
    EXPECT_FALSE(host.desync || guest.desync);
    EXPECT_GT(corrected_set, 0);
    if (run == Run::Normal)
      EXPECT_GT(later_corrections, 0);
    else if (run == Run::Recorded)
      EXPECT_EQ(later_corrections, 0);
    else
      EXPECT_GT(cuts, 0);
    for (Side* side : {&host, &guest})
    {
      omc0_stats stats{};
      omc0_get_stats(side->s, &stats);
      EXPECT_EQ(stats.checks_equal, (LAST - FIRST) / EVERY + 1);
      u8* data = nullptr;
      size_t size = 0;
      ASSERT_EQ(omc_record_save(omc0_session_record(side->s), &data, &size), 0);
      const std::vector<u8> replay(data, data + size);
      omc_free(data);
      if (baseline.empty())
        baseline = replay;
      else
        EXPECT_EQ(replay, baseline);
      omc0_session_free(side->s);
    }
  }
}

// The host starts two ticks ahead (the GO packet takes LINK ticks). With LINK ticks of
// input delay, each new guest pad corrects two frames. Only the host tries early updates.
TEST(OmcEarlySplit, DepthTwoPreservesInputsCheckpointsAndReplay)
{
  std::vector<u8> baseline;
  const bool configured = Orca::EarlySplit2();
  EXPECT_EQ(configured, Orca::GetEnv("ORCA_EARLY_SPLIT2") == "1");
  for (const bool split2 : {configured, !configured})
  {
    Side host, guest;
    Connect(host, guest, 0, 0, 7, LINK);
    Rollback::TickClock clock(60000, 1001);
    Omc::FrameInput slot;
    int splits = 0;
    for (g_tick = 1; g_tick < 2000 && !(host.over && guest.over); ++g_tick)
    {
      ASSERT_TRUE(clock.Commit(g_tick));
      const u64 now = clock.NowUs();
      Receive(&host, now);
      omc0_stats stats{};
      omc0_get_stats(host.s, &stats);
      int reads = 0;
      const auto read = [&] {
        EXPECT_EQ(++reads, 1);  // The corrected boundary must reuse a mid-replay sample.
        Omc::FrameInput::Sample sample;
        sample.pad.button = InputAt(0, g_tick);
        return sample;
      };
      if (stats.wrong_frames == 2 &&
          Rollback::FitsBefore(6, stats.wrong_frames, 4.5, true, split2) ==
              Rollback::EarlyAdmission::Split)
      {
        Update(&host, now, &slot, [&] { slot.Capture(read); });
        EXPECT_TRUE(slot.Pending());
        ++splits;
      }
      if (!host.over)
      {
        slot.Submit(host.s, 0, read, [](Omc::FrameInput::Sample sample) {
          return std::optional{Omc::FrameInput::Bytes{static_cast<u8>(sample.pad.button)}};
        });
      }
      Update(&host, now, &slot);
      Frame(&guest, now, static_cast<u8>(g_tick + 1));
    }
    EXPECT_TRUE(host.over && guest.over);
    EXPECT_FALSE(host.desync || guest.desync);
    if (split2)
    {
      RecordProperty("depth_two_splits", splits);
      EXPECT_GT(splits, 200);
    }
    else
      EXPECT_EQ(splits, 0);
    for (auto* side : {&host, &guest})
    {
      const auto* record = omc0_session_record(side->s);
      EXPECT_EQ(omc_record_hash_count(record), (LAST - FIRST) / EVERY + 1);
      u8* data = nullptr;
      size_t size = 0;
      ASSERT_EQ(omc_record_save(record, &data, &size), 0);
      const std::vector<u8> replay(data, data + size);
      omc_free(data);
      if (baseline.empty())
        baseline = replay;
      else
        EXPECT_EQ(replay, baseline);
      omc0_session_free(side->s);
    }
  }
}

// The same delayed loopback, with no more updates on the quitting side. Test both roles.
class OmcLeave : public testing::TestWithParam<bool>
{
protected:
  void SetUp() override
  {
    g_tick = 0;
    Connect(host, guest, 1, 1);
  }

  void TearDown() override
  {
    omc0_session_free(host.s);
    omc0_session_free(guest.s);
  }

  static u64 Now() { return 16683ull * g_tick; }
  Side& Quitter() { return GetParam() ? host : guest; }

  void ExpectQuit()
  {
    Side& peer = *Quitter().peer;
    const auto start = Now();
    omc0_leave(Quitter().s, "quit");
    while (Now() - start < 1'000'000)
    {
      Receive(&peer, Now());
      int n = 0;
      for (auto* e = omc0_update(peer.s, Now(), &n); n--; ++e)
      {
        if (e->type == OMC0_LEFT)
        {
          EXPECT_STREQ(e->text, "quit");
          return;
        }
      }
      ++g_tick;
    }
    FAIL() << "No LEAVE within one second";
  }

  // Hold at the given event instead of immediately advancing through setup as Frame does.
  void WaitForBoth(omc0_event_type event)
  {
    bool seen[2]{};
    for (int i = 0; i < 60 && !(seen[0] && seen[1]); ++i, ++g_tick)
    {
      for (auto* side : {&host, &guest})
      {
        Receive(side, Now());
        int n = 0;
        for (auto* e = omc0_update(side->s, Now(), &n); n--; ++e)
          if (e->type == event)
            seen[side->port] = true;
      }
    }
    ASSERT_TRUE(seen[0] && seen[1]);
  }

  Side host, guest;
};

TEST_P(OmcLeave, BeforeFirstUpdate)
{
  auto& from = Quitter();
  auto& to = *from.peer;
  omc0_leave(from.s, "quit");
  ASSERT_EQ(to.box.size(), 3u);
  auto packet = to.box.front().second;
  packet.back() ^= 1;
  EXPECT_EQ(omc0_receive(to.s, packet.data(), packet.size(), Now()), 0);
  packet.back() ^= 1;
  EXPECT_EQ(omc0_receive(to.s, packet.data(), packet.size(), Now()), 1);
  EXPECT_EQ(omc0_receive(to.s, packet.data(), packet.size(), Now()), 0);
  int n = 0;
  const auto* e = omc0_update(to.s, Now(), &n);
  ASSERT_EQ(n, 1);
  ASSERT_EQ(e->type, OMC0_LEFT);
  EXPECT_STREQ(e->text, "quit");
  EXPECT_TRUE(from.box.empty());  // No initial HELLO in response.
}

TEST_P(OmcLeave, DuringHello)
{
  int n = 0;
  omc0_update(Quitter().s, Now(), &n);
  ASSERT_FALSE(Quitter().peer->box.empty());
  const auto& hello = Quitter().peer->box.front().second;
  EXPECT_EQ(omc0_receive(Quitter().peer->s, hello.data(), hello.size(), Now()), 0);
  ExpectQuit();
}

TEST_P(OmcLeave, CharacterSelect)
{
  ASSERT_NO_FATAL_FAILURE(WaitForBoth(OMC0_CONNECTED));
  const u8 pick = 1;
  ASSERT_EQ(omc0_select(host.s, &pick, 1), 0);
  ASSERT_EQ(omc0_select(guest.s, &pick, 1), 0);
  ASSERT_NO_FATAL_FAILURE(WaitForBoth(OMC0_SELECT));
  ExpectQuit();
}

TEST_P(OmcLeave, Loading)
{
  ASSERT_NO_FATAL_FAILURE(WaitForBoth(OMC0_CONNECTED));
  const u8 setup[8]{7};
  ASSERT_EQ(omc0_setup(host.s, setup, sizeof setup, 1, 2), 0);
  ASSERT_NO_FATAL_FAILURE(WaitForBoth(OMC0_SETUP));
  ASSERT_EQ(omc0_accept(guest.s), 0);
  ExpectQuit();
}

TEST_P(OmcLeave, Playing)
{
  for (; g_tick < 60; ++g_tick)
  {
    Frame(&host, Now());
    Frame(&guest, Now());
  }
  for (auto* side : {&host, &guest})
  {
    omc0_stats stats{};
    omc0_get_stats(side->s, &stats);
    ASSERT_GT(stats.confirmed, FIRST);
    ASSERT_FALSE(side->over);
  }
  ExpectQuit();
}

INSTANTIATE_TEST_SUITE_P(Omc0, OmcLeave, testing::Bool());

// Leave the host six frames ahead without exhausting its prediction window. The
// 30th eligible update then waits for time sync, even with room for another guess.
class OmcSplitInput : public testing::Test
{
protected:
  void SetUp() override
  {
    Connect(host, guest, 1, 1, 10);
    for (g_tick = 0; g_tick < 100 && Stats().frame != FIRST + 29; ++g_tick)
    {
      Frame(&host, Now());
      if (Stats().frame <= FIRST || Stats().frame > FIRST + 6)
        Frame(&guest, Now(), static_cast<u8>(g_tick + 1));
    }
    ASSERT_EQ(Stats().frame, FIRST + 29);
    ASSERT_EQ(Stats().waits, 0u);
    Receive(&host, Now());
    ASSERT_GT(Stats().frames_ahead, 2);
    ASSERT_GE(Stats().wrong_frames, 3u);
    ASSERT_LT(Stats().frame, Stats().confirmed + 10);
    slot.PrepareSuggestions(host.s);
  }

  void TearDown() override
  {
    omc0_session_free(host.s);
    omc0_session_free(guest.s);
  }

  omc0_stats Stats() const
  {
    omc0_stats stats{};
    omc0_get_stats(host.s, &stats);
    return stats;
  }

  static u64 Now() { return 16683ull * g_tick; }

  Omc::FrameInput::Sample Read()
  {
    Omc::FrameInput::Sample sample;
    sample.pad.button = ++reads == 1 ? 99 : 0;
    return sample;
  }

  void EarlyUpdate(bool enabled)
  {
    const auto admission = Rollback::FitsBefore(6, Stats().wrong_frames, 4.5, enabled);
    if (admission == Rollback::EarlyAdmission::Split)
    {
      // The deadline falls in the first re-run, before the corrected boundary.
      Update(&host, Now(), &slot, [this] { slot.Capture([this] { return Read(); }); });
    }
  }

  void Submit()
  {
    slot.Submit(host.s, 0, [this] { return Read(); },
                [this](Omc::FrameInput::Sample sample) {
                  ++filters;
                  return std::optional{Omc::FrameInput::Bytes{static_cast<u8>(sample.pad.button)}};
                });
    Update(&host, Now(), &slot);
  }

  Side host, guest;
  Omc::FrameInput slot;
  int reads = 0, filters = 0;
};

// Observe actual session packets. A blocked update resends the old range synchronously, and
// the retry carrying the frozen sample extends that range without waiting for an ack.
TEST_F(OmcSplitInput, PeerWaitDistinguishesResendsFromFreshInput)
{
  Omc::PeerWait::Trace trace(Omc::PeerWait::Carrier::Direct);
  const auto before = omc0_get_input_window(host.s);
  EXPECT_EQ(before.frame, Stats().frame);
  EXPECT_EQ(before.next_remote, Stats().confirmed);
  EXPECT_EQ(before.prediction, 10u);
  slot.Capture([this] { return Read(); });
  trace.Sampled(1234);
  for (int attempt = 0; attempt < 2; ++attempt)
  {
    trace.BeforeUpdate(before.next_local);
    guest.box.clear();
    Submit();
    ASSERT_FALSE(guest.box.empty());
    const auto& bytes = guest.box.front().second;
    const auto packet = Omc::PeerWait::Describe(bytes);
    EXPECT_EQ(packet.first, before.acked);
    EXPECT_EQ(packet.first + packet.count, before.next_local + attempt);
    EXPECT_EQ(packet.ack, before.next_remote);
    EXPECT_EQ(packet.frame, before.frame + attempt);
    trace.Submitting(bytes.data(), bytes.size());
    const auto line = Omc::PeerWait::TakeLine();
    ASSERT_TRUE(line);
    EXPECT_EQ(line->find("sample_us=1234") != std::string::npos, attempt == 1);
  }
}

TEST_F(OmcSplitInput, DeadlinePressSurvivesRollbackAndTimeSyncWait)
{
  const auto frame = Stats().frame;
  const auto* record = omc0_session_record(host.s);
  u32 count = 0;
  ASSERT_EQ(omc_record_inputs(record, nullptr, &count, nullptr, nullptr, nullptr), 0);
  ASSERT_GT(count, 0u);
  const auto prefix = FIRST + count - 1;
  const auto history = omc_record_input_hash(record, prefix);
  const auto rollbacks = Stats().rollbacks;
  EarlyUpdate(true);
  EXPECT_EQ(Stats().rollbacks, rollbacks + 1);
  EXPECT_TRUE(slot.Pending());
  Submit();
  ASSERT_EQ(Stats().waits, 1u);
  EXPECT_EQ(Stats().frame, frame);
  EXPECT_TRUE(slot.Pending());
  Submit();
  EXPECT_EQ(Stats().frame, frame + 1);
  EXPECT_FALSE(slot.Pending());
  EXPECT_EQ(reads, 1);
  EXPECT_EQ(filters, 1);

  // Let the guest catch up. Both confirmed records must contain the short press
  // exactly once, at the sampled frame plus the one-frame input delay.
  for (int i = 0; i < 20; ++i)
  {
    ++g_tick;
    Frame(&guest, Now());
    if (i >= 5)
      Frame(&host, Now());
  }
  for (auto* side : {&host, &guest})
  {
    EXPECT_FALSE(side->desync);
    const auto* rec = omc0_session_record(side->s);
    EXPECT_EQ(omc_record_input_hash(rec, prefix), history);
    for (u32 f = frame; f <= frame + 2; ++f)
    {
      const u8* row = omc_record_input(rec, f);
      ASSERT_NE(row, nullptr);
      EXPECT_EQ(row[0] == 99, f == frame + 1);
    }
  }
}

TEST_F(OmcSplitInput, SuggestionsResumeOnlyForTheNextSlot)
{
  std::array<u8, 1200> packet{};
  const u8 change[4] = {42};
  const auto build = [&] { return slot.BuildSuggestion(0, change, packet); };
  ASSERT_GT(build(), 0u);
  const auto frame = Stats().frame;
  slot.Capture([this] { return Read(); });
  EXPECT_EQ(build(), 0u);
  Submit();
  ASSERT_EQ(Stats().waits, 1u);
  EXPECT_FALSE(slot.PrepareSuggestions(host.s));
  EXPECT_EQ(build(), 0u);
  Submit();
  EXPECT_TRUE(slot.PrepareSuggestions(host.s));  // reset the change filter once
  ASSERT_GT(build(), 0u);
  // SUGGEST starts with the target frame after its 24-byte header.
  const u32 target = u32{packet[24]} << 24 | u32{packet[25]} << 16 | u32{packet[26]} << 8 | packet[27];
  EXPECT_EQ(target, frame + 2);
  EXPECT_FALSE(slot.PrepareSuggestions(host.s));
}

TEST_F(OmcSplitInput, CancellationAndSpeculativeQuitDropTheSample)
{
  slot.Capture([this] { return Read(); });
  slot.Cancel(host.s);
  EXPECT_FALSE(slot.Pending());
  slot.Capture([this] { return Read(); });
  Submit();
  ASSERT_EQ(Stats().waits, 1u);
  const auto frame = Stats().frame;
  slot.Cancel(host.s);  // a speculative quit while the submitted sample is waiting
  EXPECT_FALSE(slot.Pending());
  Update(&host, Now(), &slot);
  EXPECT_EQ(Stats().frame, frame);  // no pending input left inside libomc either
  Submit();  // quit withdrawn
  EXPECT_EQ(reads, 3);
  EXPECT_EQ(Stats().frame, frame + 1);
}

TEST_F(OmcSplitInput, DisabledSplitReadsAgainOnRetry)
{
  EarlyUpdate(false);
  EXPECT_EQ(reads, 0);
  Submit();
  ASSERT_EQ(Stats().waits, 1u);
  Submit();
  EXPECT_EQ(reads, 2);
  EXPECT_EQ(filters, 2);
  EXPECT_EQ(Stats().frame, FIRST + 30);
}
}  // namespace

TEST(OmcSuggest, ChangeFilterPassesOnlyChanges)
{
  Omc::ChangeFilter f;
  const std::array<u8, 4> a{1, 2, 3, 4}, b{1, 2, 3, 5};
  EXPECT_TRUE(f.Feed(a));   // the first reading
  EXPECT_FALSE(f.Feed(a));  // the same again
  EXPECT_TRUE(f.Feed(b));
  EXPECT_FALSE(f.Feed(b));
  f.Reset();
  EXPECT_TRUE(f.Feed(b));  // a new match: passes again
}

TEST(OmcSuggest, ChangeFilterFollowsTheGamesMap)
{
  // A game that only cares about byte 0 and about byte 1 in zones of 64.
  Omc::ChangeFilter f([](std::span<const u8> before, std::span<const u8> after) {
    return before[0] != after[0] || before[1] / 64 != after[1] / 64;
  });
  EXPECT_TRUE(f.Feed(std::array<u8, 2>{0, 10}));
  EXPECT_FALSE(f.Feed(std::array<u8, 2>{0, 40}));  // same zone
  EXPECT_TRUE(f.Feed(std::array<u8, 2>{0, 70}));
  EXPECT_TRUE(f.Feed(std::array<u8, 2>{1, 70}));
}

// An older build offers nothing (no HELLO field 10): suggestions stay off on both sides, none is ever made,
// and the match plays as before.
TEST(OmcSuggest, OffWhenTheOtherSideDoesNotOfferThem)
{
  const Outcome o = Play(1, 0);
  ASSERT_TRUE(o.done);
  EXPECT_FALSE(o.desync);
  for (int i = 0; i < 2; ++i)
  {
    EXPECT_EQ(o.sug[i].negotiated, 0);
    EXPECT_EQ(o.sug[i].sent, 0u);
    EXPECT_EQ(o.sug[i].received, 0u);
    EXPECT_EQ(o.sug[i].used, 0u);
  }
}

// Over a link one frame slower than the delay, every input change rolls back without suggestions. With them the
// guess is right in time: fewer rollbacks, and the same match to the last bit (states and recorded inputs).
TEST(OmcSuggest, FewerRollbacksSameMatch)
{
  const Outcome off = Play(0, 0), on = Play(1, 1);
  ASSERT_TRUE(off.done && on.done);
  EXPECT_FALSE(off.desync || on.desync);
  EXPECT_GT(off.stats[0].rollbacks + off.stats[1].rollbacks, 0u);  // the link is slow enough to need them
  for (int i = 0; i < 2; ++i)
  {
    EXPECT_EQ(on.sug[i].negotiated, 1);
    EXPECT_GT(on.sug[i].sent, 0u);
    EXPECT_EQ(on.sug[i].hurt, 0u);
    EXPECT_LE(on.stats[i].rollbacks, off.stats[i].rollbacks) << "side " << i;
    if (off.stats[i].rollbacks > 0)  // the side that ran ahead and guessed
    {
      EXPECT_GT(on.sug[i].helped, 0u) << "side " << i;
      EXPECT_LT(on.stats[i].rollbacks, off.stats[i].rollbacks) << "side " << i;
    }
    // Confirmed inputs never change: the same states and the same recorded inputs.
    EXPECT_EQ(on.state[i], off.state[i]);
    EXPECT_EQ(on.input_hash[i], off.input_hash[i]);
  }
  EXPECT_EQ(on.state[0], on.state[1]);
}

// A peer whose suggestions are wrong: the judge stops following them, and the match is still the same.
TEST(OmcSuggest, JudgeSetsAsideWrongSuggestions)
{
  const Outcome off = Play(0, 0), lied = Play(1, 1, 3);
  ASSERT_TRUE(lied.done);
  EXPECT_FALSE(lied.desync);
  EXPECT_GT(lied.sug[0].hurt, 0u);       // the host followed the guest's wrong suggestions at first
  EXPECT_GT(lied.sug[0].judge_off, 0u);  // then set them aside
  EXPECT_EQ(lied.state[0], off.state[0]);
  EXPECT_EQ(lied.input_hash[0], off.input_hash[0]);
}
