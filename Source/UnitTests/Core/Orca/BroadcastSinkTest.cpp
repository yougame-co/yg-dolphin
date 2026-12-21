// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "AudioCommon/AudioCommon.h"
#include "AudioCommon/Mixer.h"
#include "Common/BroadcastRing.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/ScopeGuard.h"
#include "Core/BroadcastSink.h"
#include "Core/Config/MainSettings.h"
#include "Core/Orca/BroadcastTrace.h"
#include "Core/Orca/FrameLog.h"
#include "Core/System.h"

using namespace std::chrono_literals;

namespace
{
void SetEnv(const char* name, const char* value)
{
#ifdef _WIN32
  _putenv_s(name, value);
#else
  setenv(name, value, 1);
#endif
}

class SinkFixture
{
public:
  SinkFixture()
  {
    SetEnv("ORCA_REPLAY_SOURCE", "fixture.ygr");
    SetEnv("ORCA_SESSION", "1");
    m_dir = File::CreateTempDir();
    EXPECT_FALSE(m_dir.empty());
    m_path = m_dir + "/sink.bin";
    std::vector<u32> memory(Broadcast::SIZE / 4);
    Broadcast::Initialize(memory);
    File::IOFile file(m_path, "wb");
    EXPECT_TRUE(file.WriteArray(memory.data(), memory.size()));
    EXPECT_TRUE(file.Close());
    SetEnv("ORCA_BROADCAST_SINK", m_path.c_str());
    Config::Init();
  }
  ~SinkFixture()
  {
    Broadcast::StopReplay();
    Broadcast::SetSilentAudio(false);
    Config::Shutdown();
    File::DeleteDirRecursively(m_dir);
  }
  std::vector<u32> Read()
  {
    std::vector<u32> memory(Broadcast::SIZE / 4);
    // The sink keeps the ring mapped read-write; on Windows only a sharing reader may open it.
    File::IOFile file(m_path, "rb", File::SharedAccess::ReadWrite);
    EXPECT_TRUE(file.ReadArray(memory.data(), memory.size()));
    return memory;
  }
  u32 LoadAt(size_t offset)
  {
    auto memory = Read();
    return Broadcast::Load(memory, offset);
  }
  void InitNull()
  {
    Config::SetCurrent(Config::MAIN_AUDIO_BACKEND, std::string(BACKEND_NULLSOUND));
    AudioCommon::InitSoundStream(Core::System::GetInstance());
    EXPECT_EQ(Core::System::GetInstance().GetSoundStream()->GetMixer()->GetSampleRate(), 0u);
  }

private:
  std::string m_dir;
  std::string m_path;
};

void CheckSilentClock(bool sink_first)
{
  SinkFixture fixture;
  if (sink_first)
  {
    Broadcast::StartReplay();
    EXPECT_FALSE(Broadcast::SilentAudioRunning());
  }
  fixture.InitNull();
  const Common::ScopeGuard shutdown([] {
    AudioCommon::ShutdownSoundStream(Core::System::GetInstance());
  });
  const auto start = std::chrono::steady_clock::now();
  if (!sink_first)
    Broadcast::StartReplay();
  ASSERT_TRUE(Broadcast::Active());
  ASSERT_TRUE(Broadcast::SilentAudioRunning());
  std::this_thread::sleep_for(1s);
  Broadcast::StopReplay();
  const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  EXPECT_FALSE(Broadcast::SilentAudioRunning());
  auto memory = fixture.Read();
  const u32 count = Broadcast::Load(memory, 68);
  EXPECT_NEAR(count / elapsed, 100.0, 10.0);
  ASSERT_GE(count, 2u);
  EXPECT_EQ(Broadcast::Load(memory, 80), 2u);
  u64 previous = 0;
  for (u32 ticket = count > Broadcast::AUDIO_SLOTS ? count - Broadcast::AUDIO_SLOTS + 1 : 1;
       ticket <= count; ++ticket)
  {
    Broadcast::Packet packet;
    ASSERT_TRUE(Broadcast::Read(memory, true, ticket, &packet));
    EXPECT_EQ(packet.bytes.size(), Broadcast::AUDIO_BYTES);
    EXPECT_TRUE(std::all_of(packet.bytes.begin(), packet.bytes.end(), [](u8 b) { return b == 0; }));
    if (previous)
      EXPECT_EQ(packet.timestamp - previous, 10000u);
    previous = packet.timestamp;
  }
  std::this_thread::sleep_for(30ms);
  memory = fixture.Read();
  EXPECT_EQ(Broadcast::Load(memory, 68), count);
}

void CheckMixerCallbacks()
{
  SinkFixture fixture;
  Broadcast::StartReplay();
  EXPECT_TRUE(Broadcast::Active());
  EXPECT_FALSE(Broadcast::SilentAudioRunning());
  // A Mixer is several MB: on the heap, since Windows test threads have a 1 MB stack.
  const auto mixer = std::make_unique<Mixer>(Broadcast::RATE);
  std::array<s16, Broadcast::AUDIO_FRAMES * Broadcast::CHANNELS> samples{};
  EXPECT_EQ(mixer->Mix(samples.data(), Broadcast::AUDIO_FRAMES), Broadcast::AUDIO_FRAMES);
  auto memory = fixture.Read();
  EXPECT_EQ(Broadcast::Load(memory, 68), 1u);
  // A final mixed callback retains its sample bytes; no silent producer adds packets.
  samples.fill(1234);
  Broadcast::Audio(samples.data(), Broadcast::AUDIO_FRAMES, Broadcast::RATE);
  std::this_thread::sleep_for(40ms);
  Broadcast::StopReplay();
  memory = fixture.Read();
  EXPECT_EQ(Broadcast::Load(memory, 68), 2u);
  Broadcast::Packet packet;
  EXPECT_TRUE(Broadcast::Read(memory, true, 2, &packet));
  const auto* bytes = reinterpret_cast<const u8*>(samples.data());
  EXPECT_EQ(packet.bytes, std::vector<u8>(bytes, bytes + sizeof(samples)));
}

void CheckNoSink()
{
  SinkFixture fixture;
  SetEnv("ORCA_BROADCAST_SINK", "");
  fixture.InitNull();
  Broadcast::StartReplay();
  EXPECT_FALSE(Broadcast::Active());
  EXPECT_FALSE(Broadcast::SilentAudioRunning());
  AudioCommon::ShutdownSoundStream(Core::System::GetInstance());
  auto memory = fixture.Read();
  EXPECT_EQ(Broadcast::Load(memory, 68), 0u);
}

// A live session: no replay source, the app switches the feed with stdin "broadcast on|off".
void CheckLiveOnOff()
{
  SinkFixture fixture;
  SetEnv("ORCA_REPLAY_SOURCE", "");
  // Replay start never opens the sink outside product playback.
  Broadcast::StartReplay();
  EXPECT_FALSE(Broadcast::Active());
  EXPECT_EQ(fixture.LoadAt(80), 0u);
  EXPECT_EQ(Broadcast::StopLive(), Broadcast::LiveResult::Off);
  EXPECT_EQ(fixture.LoadAt(80), 0u);
  const auto mixer = std::make_unique<Mixer>(Broadcast::RATE);
  std::array<s16, Broadcast::AUDIO_FRAMES * Broadcast::CHANNELS> samples{};
  for (int round = 1; round <= 2; ++round)
  {
    SCOPED_TRACE(round);
    EXPECT_EQ(Broadcast::StartLive(), Broadcast::LiveResult::On);
    EXPECT_TRUE(Broadcast::Active());
    // A second "on" is answered the same and changes nothing.
    EXPECT_EQ(Broadcast::StartLive(), Broadcast::LiveResult::On);
    EXPECT_EQ(fixture.LoadAt(80), 1u);
    EXPECT_EQ(mixer->Mix(samples.data(), Broadcast::AUDIO_FRAMES), Broadcast::AUDIO_FRAMES);
    EXPECT_EQ(fixture.LoadAt(68), static_cast<u32>(round));
    EXPECT_EQ(Broadcast::StopLive(), Broadcast::LiveResult::Off);
    EXPECT_FALSE(Broadcast::Active());
    EXPECT_EQ(fixture.LoadAt(80), 2u);
    // Off: the mixer writes nothing.
    std::this_thread::sleep_for(300ms);
    EXPECT_EQ(mixer->Mix(samples.data(), Broadcast::AUDIO_FRAMES), Broadcast::AUDIO_FRAMES);
    EXPECT_EQ(fixture.LoadAt(68), static_cast<u32>(round));
  }
}

void CheckLiveNullMixer(bool sink_first)
{
  SinkFixture fixture;
  SetEnv("ORCA_REPLAY_SOURCE", "");
  auto& system = Core::System::GetInstance();
  Config::SetCurrent(Config::MAIN_AUDIO_MUTED, true);
  if (sink_first)
    ASSERT_EQ(Broadcast::StartLive(), Broadcast::LiveResult::On);
  fixture.InitNull();
  Common::ScopeGuard shutdown([&] { AudioCommon::ShutdownSoundStream(system); });
  auto* mixer = system.GetSoundStream()->GetMixer();
  EXPECT_FALSE(Broadcast::LiveNullMixerRunning());
  EXPECT_FALSE(Broadcast::SilentAudioRunning());
  AudioCommon::PostInitSoundStream(system);
  if (!sink_first)
  {
    EXPECT_FALSE(Broadcast::LiveNullMixerRunning());
    EXPECT_EQ(mixer->GetSampleRate(), 0u);
    EXPECT_EQ(fixture.LoadAt(68), 0u);
  }

  u32 last = 0;
  for (int round = 0; round < 2; ++round)
  {
    ASSERT_EQ(Broadcast::StartLive(), Broadcast::LiveResult::On);
    ASSERT_TRUE(Broadcast::LiveNullMixerRunning());
    EXPECT_FALSE(Broadcast::SilentAudioRunning());
    EXPECT_EQ(mixer->GetSampleRate(), Broadcast::RATE);
    // Nonzero big-endian game audio. Muting the host must not mute the broadcast.
    std::array<s16, 2048 * Broadcast::CHANNELS> input;
    input.fill(0x2020);
    mixer->PushSamples(input.data(), input.size() / Broadcast::CHANNELS);
    std::this_thread::sleep_for(100ms);
    if (round == 0)
    {
      EXPECT_EQ(Broadcast::StopLive(), Broadcast::LiveResult::Off);
      EXPECT_EQ(mixer->GetSampleRate(), 0u);
    }
    else
    {
      // Audio shutdown must join the worker even if the feed outlives the stream.
      shutdown.Exit();
      EXPECT_TRUE(Broadcast::Active());
    }
    EXPECT_FALSE(Broadcast::LiveNullMixerRunning());
    EXPECT_FALSE(Broadcast::SilentAudioRunning());
    auto memory = fixture.Read();
    const u32 count = Broadcast::Load(memory, 68);
    ASSERT_GT(count, last + 1);
    bool audible = false;
    u64 previous = 0;
    for (u32 ticket = last + 1; ticket <= count; ++ticket)
    {
      Broadcast::Packet packet;
      ASSERT_TRUE(Broadcast::Read(memory, true, ticket, &packet));
      audible |= std::ranges::any_of(packet.bytes, [](u8 byte) { return byte != 0; });
      if (previous)
        EXPECT_EQ(packet.timestamp - previous, 10000u);
      previous = packet.timestamp;
    }
    EXPECT_TRUE(audible);
    std::this_thread::sleep_for(30ms);
    EXPECT_EQ(fixture.LoadAt(68), count);
    last = count;
  }
  EXPECT_EQ(Broadcast::StopLive(), Broadcast::LiveResult::Off);
}

void CheckLiveWithoutSink()
{
  SinkFixture fixture;
  SetEnv("ORCA_REPLAY_SOURCE", "");
  SetEnv("ORCA_BROADCAST_SINK", "");
  EXPECT_EQ(Broadcast::StartLive(), Broadcast::LiveResult::NoSink);
  EXPECT_FALSE(Broadcast::Active());
  SetEnv("ORCA_BROADCAST_SINK", "missing-broadcast-file.bin");
  EXPECT_EQ(Broadcast::StartLive(), Broadcast::LiveResult::Failed);
  EXPECT_FALSE(Broadcast::Active());
  EXPECT_EQ(fixture.LoadAt(80), 0u);
}

// Product playback owns the sink: the live words neither start nor stop it.
void CheckLiveInsideReplay()
{
  SinkFixture fixture;
  EXPECT_EQ(Broadcast::StartLive(), Broadcast::LiveResult::Replay);
  EXPECT_FALSE(Broadcast::Active());
  Broadcast::StartReplay();
  EXPECT_TRUE(Broadcast::Active());
  EXPECT_EQ(Broadcast::StopLive(), Broadcast::LiveResult::Replay);
  EXPECT_TRUE(Broadcast::Active());
  Broadcast::StopReplay();
}

void CheckAudioShutdown()
{
  SinkFixture fixture;
  fixture.InitNull();
  Broadcast::StartReplay();
  EXPECT_TRUE(Broadcast::SilentAudioRunning());
  std::this_thread::sleep_for(40ms);
  AudioCommon::ShutdownSoundStream(Core::System::GetInstance());
  EXPECT_TRUE(Broadcast::Active());
  EXPECT_FALSE(Broadcast::SilentAudioRunning());
  auto memory = fixture.Read();
  const u32 count = Broadcast::Load(memory, 68);
  EXPECT_GT(count, 0u);
  std::this_thread::sleep_for(30ms);
  memory = fixture.Read();
  EXPECT_EQ(Broadcast::Load(memory, 68), count);
  Broadcast::StopReplay();
}
// `broadcast on <w>x<h> <fps>` (cap "broadcast-opts"): the feed takes the size at once, and a
// running feed switches; the capture's frame lands in the ring with its size. A bare "on" is
// 1280x720 at 30 again.
void CheckLiveOptions()
{
  SinkFixture fixture;
  SetEnv("ORCA_REPLAY_SOURCE", "");
  using Broadcast::LiveOptions;
  using Broadcast::LiveResult;
  EXPECT_EQ(Broadcast::CurrentOptions(), LiveOptions{});
  EXPECT_EQ(Broadcast::StartLive({960, 540, 60}), LiveResult::On);
  EXPECT_TRUE(Broadcast::Active());
  EXPECT_EQ(Broadcast::CurrentOptions(), (LiveOptions{960, 540, 60}));
  std::vector<u8> frame(960 * 4 * 540, 0x33);
  EXPECT_TRUE(Broadcast::Video(frame.data(), 960 * 4, 960, 540, 5));
  auto memory = fixture.Read();
  EXPECT_EQ(Broadcast::Load(memory, 64), 1u);
  Broadcast::Packet packet;
  ASSERT_TRUE(Broadcast::Read(memory, false, 1, &packet));
  EXPECT_EQ(packet.width, 960u);
  EXPECT_EQ(packet.height, 540u);
  EXPECT_EQ(packet.bytes[539 * Broadcast::VIDEO_ROW + 959 * 4], 0x33);
  EXPECT_EQ(packet.bytes[539 * Broadcast::VIDEO_ROW + 960 * 4], 0);
  EXPECT_EQ(Broadcast::StartLive({640, 480, 30}), LiveResult::On);
  EXPECT_EQ(Broadcast::CurrentOptions(), (LiveOptions{640, 480, 30}));
  EXPECT_EQ(Broadcast::StopLive(), LiveResult::Off);
  EXPECT_EQ(Broadcast::LiveAnswer(), "orca broadcast off");
  // The first answer uses the game's aspect even when the requested frame is wider.
  Broadcast::SetDisplayAspect(4.0f / 3);
  EXPECT_EQ(Broadcast::StartLive({640, 360, 60}), LiveResult::On);
  EXPECT_EQ(Broadcast::CurrentOptions(), (LiveOptions{640, 360, 60}));
  EXPECT_EQ(Broadcast::LiveAnswer(), "orca broadcast on aspect=1.333");
  EXPECT_TRUE(Broadcast::Video(frame.data(), 960 * 4, 640, 360, 6));
  memory = fixture.Read();
  ASSERT_TRUE(Broadcast::Read(memory, false, 2, &packet));
  EXPECT_EQ(packet.width, 640u);
  EXPECT_EQ(packet.height, 360u);
  Broadcast::SetDisplayAspect(16.0f / 9);
  EXPECT_EQ(Broadcast::LiveAnswer(), "orca broadcast on aspect=1.778");
  Broadcast::SetDisplayAspect(1.5476f);
  EXPECT_EQ(Broadcast::StartLive(), LiveResult::On);
  EXPECT_EQ(Broadcast::LiveAnswer(), "orca broadcast on aspect=1.548");
  Broadcast::SetDisplayAspect(std::numeric_limits<float>::quiet_NaN());
  EXPECT_EQ(Broadcast::LiveAnswer(), "orca broadcast on aspect=1.778");
  EXPECT_EQ(Broadcast::CurrentOptions(), LiveOptions{});
  EXPECT_EQ(Broadcast::StopLive(), LiveResult::Off);
  EXPECT_FALSE(Broadcast::Video(frame.data(), 960 * 4, 960, 540, 6));
  // A word the feed refuses changes nothing.
  SetEnv("ORCA_BROADCAST_SINK", "");
  EXPECT_EQ(Broadcast::StartLive({960, 540, 60}), LiveResult::NoSink);
  EXPECT_EQ(Broadcast::CurrentOptions(), LiveOptions{});
}

void CheckOfflineCost()
{
  SinkFixture fixture;
  SetEnv("ORCA_REPLAY_SOURCE", "");
  SetEnv("ORCA_SESSION", "");
  SetEnv("ORCA_TEST_FRAMELOG", "");
  SetEnv("ORCA_TEST_PERF", "1");
  Orca::FrameLog::Start();
  EXPECT_FALSE(Orca::FrameLog::On());
  EXPECT_EQ(Broadcast::StartLive({960, 540, 60}), Broadcast::LiveResult::On);
  Orca::BroadcastTrace::Record({.id = Orca::BroadcastTrace::NextId(), .submitted = true});
  EXPECT_EQ(Broadcast::StartLive({960, 540, 60}), Broadcast::LiveResult::On);
  Orca::BroadcastTrace::Record({.id = Orca::BroadcastTrace::NextId(), .drops = 2});
  EXPECT_EQ(Broadcast::StopLive(), Broadcast::LiveResult::Off);
  Orca::FrameLog::Stop();
}

// A product replay's feed keeps 1280x720 at 30: the live words never reach it.
void CheckLiveOptionsInsideReplay()
{
  SinkFixture fixture;
  EXPECT_EQ(Broadcast::StartLive({640, 480, 60}), Broadcast::LiveResult::Replay);
  EXPECT_EQ(Broadcast::CurrentOptions(), Broadcast::LiveOptions{});
}
}  // namespace

// Sink setup is intentionally once per process, like a product replay. Isolate each lifetime.
TEST(BroadcastSinkDeathTest, NullBackendBeforeSinkProducesPacedSilence)
{
  ASSERT_EXIT({ CheckSilentClock(false); std::_Exit(::testing::Test::HasFailure() ? 1 : 0); },
              ::testing::ExitedWithCode(0), "");
}

TEST(BroadcastSinkDeathTest, NullBackendAfterSinkProducesPacedSilence)
{
  ASSERT_EXIT({ CheckSilentClock(true); std::_Exit(::testing::Test::HasFailure() ? 1 : 0); },
              ::testing::ExitedWithCode(0), "");
}

TEST(BroadcastSinkDeathTest, MixerCallbacksKeepTheirExistingAudioProducer)
{
  ASSERT_EXIT({ CheckMixerCallbacks(); std::_Exit(::testing::Test::HasFailure() ? 1 : 0); },
              ::testing::ExitedWithCode(0), "");
}

TEST(BroadcastSinkDeathTest, NoSinkNeverStartsAClock)
{
  ASSERT_EXIT({ CheckNoSink(); std::_Exit(::testing::Test::HasFailure() ? 1 : 0); },
              ::testing::ExitedWithCode(0), "");
}

TEST(BroadcastSinkDeathTest, LiveFeedSwitchesOnAndOffWithoutReopening)
{
  ASSERT_EXIT({ CheckLiveOnOff(); std::_Exit(::testing::Test::HasFailure() ? 1 : 0); },
              ::testing::ExitedWithCode(0), "");
}

TEST(BroadcastSinkDeathTest, LiveNullMixerOnlyPullsWhileBroadcasting)
{
  ASSERT_EXIT({ CheckLiveNullMixer(false); std::_Exit(::testing::Test::HasFailure() ? 1 : 0); },
              ::testing::ExitedWithCode(0), "");
}

TEST(BroadcastSinkDeathTest, LiveFeedBeforeNullMixerAlsoGetsGameAudio)
{
  ASSERT_EXIT({ CheckLiveNullMixer(true); std::_Exit(::testing::Test::HasFailure() ? 1 : 0); },
              ::testing::ExitedWithCode(0), "");
}

TEST(BroadcastSinkDeathTest, LiveFeedNeedsAnOpenableSink)
{
  ASSERT_EXIT({ CheckLiveWithoutSink(); std::_Exit(::testing::Test::HasFailure() ? 1 : 0); },
              ::testing::ExitedWithCode(0), "");
}

TEST(BroadcastSinkDeathTest, LiveWordsLeaveAReplaysSinkAlone)
{
  ASSERT_EXIT({ CheckLiveInsideReplay(); std::_Exit(::testing::Test::HasFailure() ? 1 : 0); },
              ::testing::ExitedWithCode(0), "");
}

TEST(BroadcastSinkDeathTest, AudioShutdownJoinsClockBeforeSinkStops)
{
  ASSERT_EXIT({ CheckAudioShutdown(); std::_Exit(::testing::Test::HasFailure() ? 1 : 0); },
              ::testing::ExitedWithCode(0), "");
}

TEST(BroadcastSinkDeathTest, LiveOptionsSwitchTheFeed)
{
  ASSERT_EXIT({ CheckLiveOptions(); std::_Exit(::testing::Test::HasFailure() ? 1 : 0); },
              ::testing::ExitedWithCode(0), "");
}

TEST(BroadcastSinkDeathTest, PerfLogsLiveCostWithoutSessionOrCsv)
{
  ASSERT_EXIT({ CheckOfflineCost(); std::_Exit(::testing::Test::HasFailure() ? 1 : 0); },
              ::testing::ExitedWithCode(0),
              "orca: broadcast cost 960x540@60 .*captures=1 dropped=2 ready=0 frames=2");
}

TEST(BroadcastSinkDeathTest, LiveOptionsLeaveAReplayAlone)
{
  ASSERT_EXIT(
      {
        CheckLiveOptionsInsideReplay();
        std::_Exit(::testing::Test::HasFailure() ? 1 : 0);
      },
      ::testing::ExitedWithCode(0), "");
}

// The words after `broadcast on`: none, or exactly one of four sizes and 30 or 60.
TEST(BroadcastSink, ParsesLiveOptions)
{
  using Broadcast::LiveOptions;
  using Broadcast::ParseLiveOptions;
  EXPECT_EQ(LiveOptions{}, (LiveOptions{1280, 720, 30}));
  EXPECT_EQ(ParseLiveOptions(""), LiveOptions{});
  EXPECT_EQ(ParseLiveOptions(" \t "), LiveOptions{});
  EXPECT_EQ(ParseLiveOptions("1280x720 30"), LiveOptions{});
  EXPECT_EQ(ParseLiveOptions("1280x720 60"), (LiveOptions{1280, 720, 60}));
  EXPECT_EQ(ParseLiveOptions("960x540 30"), (LiveOptions{960, 540, 30}));
  EXPECT_EQ(ParseLiveOptions("960x540 60"), (LiveOptions{960, 540, 60}));
  EXPECT_EQ(ParseLiveOptions("640x360 30"), (LiveOptions{640, 360, 30}));
  EXPECT_EQ(ParseLiveOptions("640x360 60"), (LiveOptions{640, 360, 60}));
  EXPECT_EQ(ParseLiveOptions("640x480 30"), (LiveOptions{640, 480, 30}));
  EXPECT_EQ(ParseLiveOptions(" 640x480\t 60 "), (LiveOptions{640, 480, 60}));
  for (const char* bad :
       {"960x540", "60", "960x540 60 60", "1920x1080 60", "960x540 45", "960x540 0",
        "960X540 30", "0960x540 30", "960x540 030", "960x540 +60", "960 540 60", "960x540x 30",
        "640x361 30", "on", "off", "960x540,30", "960x540 60fps", "60 960x540", "1280x720 30 x"})
  {
    EXPECT_FALSE(ParseLiveOptions(bad)) << bad;
  }
}
