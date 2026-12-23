// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BoProto/Suggest.h"

#include <future>
#include <gtest/gtest.h>

#ifdef BO_TEST_OMC_SAMPLER
#include "Common/Thread.h"
#include "Core/Omc/PadSampler.h"
void Common::SetCurrentThreadName(const char*)
{
}
#endif

namespace Orca::BoProto::Suggest
{
namespace
{
const Peer REMOTE{1, "127.0.0.1", 1234};

// Omc::PadSampler's push contract, with a manually advanced clock.
struct Script
{
  struct Snapshot
  {
    Pad bytes{};
    u8 size = 0;
    u64 at_us = 0;
  };
  using Clock = std::function<u64()>;
  struct Options
  {
    Clock clock;
    std::function<bool(std::span<const u8>, std::span<const u8>)> meaningful;
  };
  std::function<bool(Snapshot*)> read;
  std::function<void(const Snapshot&)> emit;
  Options options;
  std::optional<Pad> last;

  bool Running() const { return !!read; }
  void Stop() { read = {}; }
  void Reset() { last.reset(); }
  bool Start(decltype(read) r, decltype(emit) e, Options o)
  {
    read = std::move(r);
    emit = std::move(e);
    options = std::move(o);
    return true;
  }

  void Tick(u64 at_us)
  {
    Snapshot s;
    if (!read(&s))
      return;
    ASSERT_EQ(s.size, PAD_BYTES);
    s.at_us = at_us;
    if (!last || options.meaningful(*last, s.bytes))
    {
      last = s.bytes;
      emit(s);
    }
  }
};

struct Stream
{
  Script sampler;
  Sample sample{0, Source::Mapped, {}};
  std::vector<std::pair<int, Wire::Suggestion>> sent;
  Sender sender;

  explicit Stream(Rules rules = Rules::Cross)
      : sender([this](int slot, const auto& bytes) {
          const auto d = Wire::Decode(bytes);
          ASSERT_TRUE(d && std::holds_alternative<Wire::Suggestion>(*d));
          sent.emplace_back(slot, std::get<Wire::Suggestion>(*d));
        }, rules)
  {
    sender.SetContext({0});
    sender.SetPeer(REMOTE, true);
    EXPECT_TRUE(sender.Start(sampler, [this] { return sample; }));
  }

  void Tick(u64 at, int x, u16 buttons = 0)
  {
    sample.status.stickX = static_cast<u8>(128 + x);
    sample.status.button = buttons;
    sampler.Tick(at);
  }
};

TEST(BoProtoSuggest, HostDecodeMatchesGameCubeLayout)
{
  PadContext context{1, Source::Adapter, {240, 20, 128, 130, 10, 20}, PAD_TRIGGER_L, true};
  Sample sample{1, Source::Adapter, {}};
  auto& st = sample.status;
  st.button = PAD_BUTTON_A | PAD_BUTTON_START | PAD_USE_ORIGIN | PAD_BUTTON_DOWN;
  st.stickX = 0;
  st.stickY = 255;
  st.triggerLeft = 55;
  st.triggerRight = 80;
  Pad expected{};
  expected[2] = expected[6] = 1;
  expected[3] = expected[7] = 0x44;
  expected[0x30] = 128;
  expected[0x31] = 127;
  expected[0x33] = 254;
  expected[0x34] = 45;
  expected[0x35] = 60;
  EXPECT_EQ(DecodePad(sample, context), expected);
  sample.source = Source::Mapped;
  EXPECT_FALSE(DecodePad(sample, context));
  sample.source = Source::Adapter;
  st.isConnected = false;
  EXPECT_FALSE(DecodePad(sample, context));
}

TEST(BoProtoSuggest, MapCrossingsAndJudge)
{
  Pad a{}, b{};
  a[0x30] = 27;
  b[0x30] = 28;
  EXPECT_TRUE(Meaningful(a, b));
  a[0x31] = b[0x31] = 110;  // both X coordinates below 28 after radial cap
  EXPECT_FALSE(Meaningful(a, b));
  a = b = {};
  a[0x31] = -64;
  b[0x31] = -65;
  EXPECT_TRUE(Meaningful(a, b));
  a = b = {};
  a[0x32] = a[0x33] = 35;
  b[0x32] = b[0x33] = 36;
  EXPECT_TRUE(Meaningful(a, b));
  a[0x32] = 50;
  b[0x32] = 51;
  EXPECT_TRUE(Meaningful(a, b));
  a = b = {};
  a[0x35] = 44;
  b[0x35] = 45;
  EXPECT_TRUE(Meaningful(a, b));
  EXPECT_EQ(WorseCost(a, b, a), 1u);
  a[2] = 1;
  EXPECT_EQ(WorseCost(a, b, a), 3u);
  EXPECT_EQ(WorseCost(a, b, {}), 0u);  // fixing A outweighs analog error
}

TEST(BoProtoSuggest, ChannelPeersAndTiming)
{
  Stream s;
  s.Tick(1, 28);  // not anchored yet
  s.sender.NoteLocalInput(2, 1000, {});
  s.sender.SetPeer(REMOTE, false);
  s.Tick(1050, 28);
  s.sender.SetPeer(REMOTE, true);
  s.sender.SetPeer({0, "local", 1234, {}, {}, true}, true);
  s.sender.SetPeer({2, "other", 1234}, true, false);
  s.sender.SetPeer({3, "left", 1234}, true, true, true);
  s.sample.channel = 1;
  s.Tick(1100, 28);
  s.sample.channel = 0;
  s.sample.source = Source::Adapter;
  s.Tick(1200, 28);
  s.sample.source = Source::Mapped;
  s.Tick(1300, 0, PAD_ERR_STATUS);
  s.Tick(1000, 28);
  EXPECT_TRUE(s.sent.empty());
  s.Tick(1400, 27);
  s.Tick(1500, 28);
  s.Tick(1600, 29);
  s.Tick(17683, 30);
  s.sender.SetPeer({2, "other", 1234}, true);
  s.Tick(17684, 30, PAD_BUTTON_A);
  s.Tick(34367, 0);
  ASSERT_EQ(s.sent.size(), 4u);
  EXPECT_EQ(s.sent[0].first, 1);
  EXPECT_EQ(s.sent[0].second.seq, 0u);
  EXPECT_EQ(s.sent[0].second.pad[0x30], 28);
  EXPECT_EQ(s.sent[1].second.frame, 3);
  EXPECT_EQ(s.sent[2].second.frame, 4);
  EXPECT_EQ(s.sent[2].second.seq, 2u);
  EXPECT_EQ(s.sent[3].first, 2);
  EXPECT_EQ(s.sent[3].second.seq, 2u);
  auto stats = s.sender.Stats();
  EXPECT_EQ(stats.crossings, 3u);
  EXPECT_EQ(stats.sent, 3u);
  EXPECT_EQ(stats.held_back, 2u);
  EXPECT_EQ(stats.too_late, 1u);
  EXPECT_EQ(stats.undecoded, 1u);
}

TEST(BoProtoSuggest, NewRealInputReplacesFilterBaselineUnlessSuggestionIsNewer)
{
  Stream s;
  s.sender.NoteLocalInput(4, 0, {});
  s.Tick(17000, 28);
  s.sender.NoteLocalInput(5, 16683, {});
  s.Tick(18000, 28);
  ASSERT_EQ(s.sent.size(), 1u);
  s.sender.NoteLocalInput(6, 33366, {});
  s.Tick(34000, 28);
  ASSERT_EQ(s.sent.size(), 2u);
  EXPECT_EQ(s.sent.back().second.frame, 7);
  s.sender.NoteLocalInput(7, 50000, s.sent.back().second.pad, 0.5);
  s.sender.NoteLocalInput(7, 50005, {});
  s.Tick(80000, 0);
  EXPECT_EQ(s.sent.back().second.frame, 8);
  EXPECT_EQ(s.sender.Stats().local_changes, 1u);
}

TEST(BoProtoSuggest, FollowAndAllRetryAnUnchangedSample)
{
  Stream s(Rules::Follow);
  s.sender.NoteLocalInput(0, 0, {});
  s.Tick(100, 1);
  s.Tick(500, 28);
  s.Tick(2499, 29);
  s.Tick(2500, 29);
  s.Tick(17000, 28);
  EXPECT_EQ(s.sender.Stats().crossings, 1u);
  EXPECT_EQ(s.sender.Stats().held_back, 3u);
  EXPECT_EQ(s.sender.Stats().follow_ups, 1u);
  Stream all(Rules::All);
  all.sender.NoteLocalInput(10, 0, {});
  for (int i = 1; i <= 4; ++i)
    all.Tick(i * 100, i);
  all.Tick(500, 4, PAD_BUTTON_B);
  all.Tick(600, 5, PAD_BUTTON_B);
  all.Tick(17000, 5, PAD_BUTTON_B);
  EXPECT_EQ(all.sender.Stats().sent, 5u);
  EXPECT_EQ(all.sender.Stats().held_back, 2u);
  EXPECT_EQ(all.sent.back().second.frame, 12);
}

TEST(BoProtoSuggest, RejectMalformedAndPreserveSignedWire)
{
  auto bytes = Wire::Encode(Wire::Suggestion{-2, 0xfedcba98, {}});
  ASSERT_EQ(bytes.size(), 74u);
  EXPECT_EQ(Wire::Bytes(bytes.begin(), bytes.begin() + 10),
            (Wire::Bytes{'S', 1, 254, 255, 255, 255, 152, 186, 220, 254}));
  for (size_t n = 0; n < bytes.size(); ++n)
    EXPECT_FALSE(Wire::Decode(std::span(bytes).first(n)));
  bytes.push_back(0);
  EXPECT_FALSE(Wire::Decode(bytes));
  bytes.pop_back();
  bytes[1] = 2;
  EXPECT_FALSE(Wire::Decode(bytes));
}

TEST(BoProtoSuggest, ReorderStaleAndRealInputPrecedence)
{
  Receiver r;
  Pad a{}, b{};
  a[2] = 1;
  b[2] = 2;
  EXPECT_FALSE(r.Receive({-1, 1, a}));
  EXPECT_FALSE(r.Receive({64, 1, a}));
  EXPECT_TRUE(r.Receive({63, 1, b}));
  EXPECT_TRUE(r.Receive({2, 8, b}));
  EXPECT_TRUE(r.Receive({1, 9, a}));
  EXPECT_FALSE(r.Receive({2, 9, b}));
  EXPECT_FALSE(r.PredictionFor(0));
  r.NoteRemoteInput(0, {});
  auto p = r.PredictionFor(1);
  ASSERT_EQ(p, a);
  EXPECT_EQ(r.PredictionFor(2, false), a);  // latest seq wins across frames
  r.NoteRemoteInput(1, a, &*p);
  EXPECT_FALSE(r.Receive({1, 10, b}));
  p = r.PredictionFor(2);
  ASSERT_EQ(p, b);
  EXPECT_TRUE(r.Receive({2, 11, a}));  // late change doesn't rewrite the stored prediction
  r.NoteRemoteInput(2, a, &*p);
  EXPECT_FALSE(r.PredictionFor(3));
  EXPECT_EQ(r.Stats().received, 4u);
  EXPECT_EQ(r.Stats().stale, 3u);
  EXPECT_EQ(r.Stats().changed, 2u);
  EXPECT_EQ(r.Stats().checked, 2u);
  EXPECT_EQ(r.Stats().helped, 1u);
  EXPECT_EQ(r.Stats().hurt, 1u);
  EXPECT_EQ(r.Stats().worse, 0u);
}

TEST(BoProtoSuggest, CapacityMarkerAndPeerIsolation)
{
  Receiver a, b(false);
  Pad gone{};
  gone[0x39] = 'G';
  gone[0x3a] = 'O';
  gone[0x3b] = 'N';
  ASSERT_TRUE(a.Receive({0, 0, gone}));
  EXPECT_EQ(a.PredictionFor(0), Pad{});
  EXPECT_FALSE(b.PredictionFor(0));
  ASSERT_TRUE(b.Receive({0, 0, gone}));
  EXPECT_EQ(b.PredictionFor(0), gone);
  for (u32 i = 1; i <= 8; ++i)
    EXPECT_TRUE(a.Receive({static_cast<int>(i), i, Pad{1}}));
  EXPECT_FALSE(a.PredictionFor(0));
  EXPECT_EQ(a.PredictionFor(1), Pad{1});
}

TEST(BoProtoSuggest, RepeatedBadGuessesAreIgnoredUntilRematch)
{
  Receiver r;
  r.NoteRemoteInput(0, {});
  Pad wrong{};
  wrong[2] = 1;
  for (int i = 1; i <= 6; ++i)
  {
    ASSERT_TRUE(r.Receive({i, static_cast<u32>(i), wrong}));
    r.NoteRemoteInput(i, {});
  }
  EXPECT_EQ(r.Stats().worse, 6u);
  EXPECT_EQ(r.Stats().ignored, 1u);
  EXPECT_FALSE(r.Receive({7, 7, wrong}));
  EXPECT_FALSE(r.PredictionFor(7));
}

#ifdef BO_TEST_OMC_SAMPLER
TEST(BoProtoSuggest, SharedPadSamplerStartsEmitsAndJoins)
{
  Omc::PadSampler sampler;
  std::promise<Wire::SuggestionBytes> sent;
  auto result = sent.get_future();
  {
    Sender sender([&](int, const auto& bytes) { sent.set_value(bytes); });
    sender.SetContext({0});
    sender.SetPeer(REMOTE, true);
    sender.NoteLocalInput(6, 1000, {});
    ASSERT_TRUE(sender.Start(sampler, [] {
      Sample s{0, Source::Mapped, {}};
      s.status.button = PAD_BUTTON_A;
      return s;
    }, [] { return 2000u; }));
    ASSERT_EQ(result.wait_for(std::chrono::seconds(2)), std::future_status::ready);
  }
  EXPECT_FALSE(sampler.Running());
  Pad a{};
  a[2] = a[6] = 1;
  EXPECT_EQ(result.get(), Wire::EncodeSuggestion({7, 0, a}));
}
#endif
}  // namespace
}  // namespace Orca::BoProto::Suggest
