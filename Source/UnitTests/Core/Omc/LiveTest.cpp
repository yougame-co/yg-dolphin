// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include "TeamFixture.h"
#include "Common/Config/Config.h"
#include "Core/ConfigManager.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/Rollback.h"
#include "UICommon/UICommon.h"

// As in StandaloneRecords, supply the implementation here to drive the real CPU hooks with
// local test transports, without starting a finder or loading a disc.
#include "Core/Omc/Live.cpp"

namespace Omc
{
namespace
{
using namespace std::chrono_literals;

class LiveTest : public testing::Test
{
public:
  static void PrepareHosted()
  {
    auto* active = s_live.load();
    ASSERT_NE(active, nullptr);
    if (active->m_wait_bridge)
    {
      auto& system = Core::System::GetInstance();
      active->Idle(system, Guest(system), false);
    }
    ASSERT_FALSE(active->m_wait_bridge);
    ASSERT_TRUE(active->m_pool);
    // The finder and CPU must see the same synthetic card.
    active->m_reading = std::async(std::launch::deferred, [] {
      return std::optional<Fingerprint>(Fingerprint{});
    });
  }

  static std::string PumpHosted()
  {
    auto* active = s_live.load();
    active->Menu(Core::System::GetInstance(), false);
    return active->m_retry_room;
  }

  static void DropFingerprint()
  {
    auto* active = s_live.load();
    ASSERT_NE(active, nullptr);
    active->m_fingerprint.reset();
    active->m_reading = std::async(std::launch::deferred, [] {
      return std::optional<Fingerprint>();
    });
  }

protected:
  Core::System& system = Core::System::GetInstance();
  const bool was_wii = system.IsWii();
  std::string dir;
  std::unique_ptr<Live> live;
  Live* previous = nullptr;
  std::string reason;

  void Boot()
  {
    system.GetMemory().Init();
    system.GetCPU().Init(PowerPC::CPUCore::Interpreter);
    system.GetCoreTiming().Init();
  }

  void Shutdown()
  {
    Match::OnEmulationStop();
    system.GetCoreTiming().Shutdown();
    system.GetCPU().Shutdown();
    system.GetMemory().Shutdown();
  }

  void SetUp() override
  {
    dir = File::CreateTempDir();
    ASSERT_FALSE(dir.empty());
    UICommon::SetUserDirectory(dir);
    Config::Init();
    SConfig::Init();
    Core::DeclareAsCPUThread();
    system.SetIsWii(true);
    Boot();
    live = std::make_unique<Live>();
    previous = s_live.exchange(live.get());
  }

  void TearDown() override
  {
    Shutdown();
    s_live = previous;
    live.reset();
    system.SetIsWii(was_wii);
    Core::UndeclareAsCPUThread();
    SConfig::Shutdown();
    Config::Shutdown();
    File::DeleteDirRecursively(dir);
  }

  omc0_config ConfigForPeer(bool host)
  {
    omc0_config c{};
    c.host = host;
    c.secret = "local fixture";
    c.secret_len = 13;
    c.profile = "test@0";
    c.build = "test";
    c.name = "fixture";
    c.input_bytes = OMC_BPP0_PAD_BYTES;
    c.hash_every = 60;
    c.frame_us = FRAME_US;
    c.max_prediction = MAX_PREDICTION;
    c.ctx = this;
    c.send = [](void* ctx, const void* data, size_t size) {
      const auto* p = static_cast<const char*>(data);
      if (size >= 32 && p[5] == 34)
        static_cast<LiveTest*>(ctx)->reason.assign(p + 24, size - 32);
    };
    return c;
  }

  void Open()
  {
    live->m_host = false;
    auto c = ConfigForPeer(false);
    live->m_session.reset(omc0_session_new(&c));
    ASSERT_TRUE(live->m_session);
    live->m_udp.reset(omc0_udp_open(0));
    ASSERT_TRUE(live->m_udp);
    live->m_offered = true;
    live->m_restart = false;
  }

  void RunBatch(bool rollback)
  {
    if (!live->m_session)
      Open();
    live->m_port = std::make_unique<Rollback::RingPort>(system, MAX_PREDICTION, false);
    live->BeginCountdown();
    std::array<u8, 4 * OMC_BPP0_PAD_BYTES> inputs{42};
    omc0_event advance{};
    advance.type = OMC0_ADVANCE;
    advance.inputs = inputs.data();
    advance.frame = 1;
    advance.rolling_back = rollback;
    live->m_events.push_back(advance);
    if (rollback)
      live->m_events.push_back(advance);
    live->OnBoundary(system, Guest(system));
    ASSERT_TRUE(live->Running());
    EXPECT_EQ(live->m_ran, 1u);
    EXPECT_EQ(live->m_pads[0][0], 42);
    EXPECT_EQ(Rollback::IsResimulating(), rollback);
    if (rollback)
    {
      ASSERT_FALSE(live->m_events.empty());
      live->m_recovery.next = 1;
      live->m_recovery.pads.emplace_back();
      LoadWait::SetWaitedTicks(99);
    }
  }

  void CheckReset()
  {
    EXPECT_TRUE(live->Waiting());
    EXPECT_TRUE(live->Offline());
    EXPECT_FALSE(live->Finished());
    EXPECT_TRUE(live->m_events.empty());
    EXPECT_FALSE(live->m_ran);
    EXPECT_FALSE(live->m_recovery.next);
    EXPECT_TRUE(live->m_recovery.pads.empty());
    EXPECT_FALSE(live->m_port);
    EXPECT_FALSE(Rollback::RingPort::Active());
    EXPECT_FALSE(Rollback::IsResimulating());
    EXPECT_FALSE(Rollback::RerunHide::RerunFollows());
    EXPECT_EQ(LoadWait::WaitedTicks(), 0);
  }

  void PauseDuringLoad(bool stop)
  {
    Open();
    auto& cpu = system.GetCPU();
    ASSERT_TRUE(cpu.IsStepping());
    std::atomic<bool> resume = false;
    std::thread confirmation([&] {
      std::this_thread::sleep_for(25ms);
      if (stop)
        cpu.Stop();
      else
      {
        resume = true;
        cpu.SetStepping(false);
      }
    });
    const bool loaded = live->WaitFor(system, [&] { return resume.load(); });
    if (!loaded)
      live->GiveUp("interrupted test barrier");
    confirmation.join();
    EXPECT_EQ(loaded, !stop);
    EXPECT_TRUE(reason.empty());
    EXPECT_FALSE(live->m_closed);
    EXPECT_TRUE(live->m_session);
    if (!stop)
      RunBatch(false);
    Match::OnEmulationStop();
    EXPECT_EQ(reason, "quit");
  }

  void EarlyHost(bool threaded, bool valid)
  {
    UdpPtr guest(omc0_udp_open(0));
    ASSERT_TRUE(guest);
    int port = 49000;
    while (!live->m_udp && port < 49100)
      live->m_udp.reset(omc0_udp_open(static_cast<u16>(++port)));
    ASSERT_TRUE(live->m_udp);
    const std::string address = "127.0.0.1:" + std::to_string(port);
    const char* dest = address.c_str();
    ASSERT_EQ(omc0_udp_peers(guest.get(), &dest, 1), 0);
    auto h = ConfigForPeer(true);
    h.ctx = live.get();
    h.send = Live::SendPacket;
    live->m_session.reset(omc0_session_new(&h));
    ASSERT_TRUE(live->m_session);
    if (threaded)
      live->m_arrivals.Start(live->m_udp.get());
    auto g = ConfigForPeer(false);
    g.send = omc0_udp_send;
    g.ctx = guest.get();
    std::unique_ptr<omc0_session, Deleter<omc0_session_free>> peer(omc0_session_new(&g));
    ASSERT_TRUE(peer);
    int n = 0;
    const u64 now = omc0_now_us();
    const u8 junk[40]{};
    omc0_udp_send(guest.get(), junk, sizeof(junk));
    if (valid)
      omc0_update(peer.get(), now, &n);
    // Host has never called update or offered a fingerprint.
    Match::OnEmulationStop();
    omc0_udp_poll(guest.get(), peer.get(), 100000);
    const auto* events = omc0_update(peer.get(), now + 200000, &n);
    if (!valid)
      EXPECT_EQ(n, 0);
    else
    {
      ASSERT_EQ(n, 1);
      EXPECT_EQ(events[0].type, OMC0_LEFT);
      EXPECT_STREQ(events[0].text, "quit");
    }
  }
};

using OmcLive = LiveTest;

TEST_F(OmcLive, StopDuringRollbackThenBootAndAdvance)
{
  RunBatch(true);
  Shutdown();
  CheckReset();
  Boot();
  RunBatch(false);
}

TEST_F(OmcLive, CancelStopResumesLoad)
{
  PauseDuringLoad(false);
}

TEST_F(OmcLive, ConfirmStopDuringLoad)
{
  PauseDuringLoad(true);
}

TEST_F(OmcLive, FingerprintingHostFindsQueuedGuest)
{
  EarlyHost(true, true);
  EarlyHost(false, true);
  EarlyHost(true, false);
}
}  // namespace

void Test::PrepareHostedLive()
{
  LiveTest::PrepareHosted();
}

std::string Test::PumpHostedLive()
{
  return LiveTest::PumpHosted();
}

void Test::DropHostedFingerprint()
{
  LiveTest::DropFingerprint();
}
}  // namespace Omc
