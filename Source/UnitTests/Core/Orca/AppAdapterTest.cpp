// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#include <picojson.h>

#include "Common/Config/Config.h"
#include "Common/ScopeGuard.h"
#include "Core/Config/MainSettings.h"
#include "Core/HW/SI/SI_Device.h"
#include "Core/Omc/LocalPad.h"
#ifdef ORCA_BRAWL_ONLINE
#include "Core/Orca/BrawlOnline/BoMode.h"
#include "Core/Orca/BrawlOnline/ProtoHooks.h"
#endif
#include "Core/Orca/Session/Events.h"
#include "Core/Orca/UX/AppAdapter.h"
#include "InputCommon/GCAdapter.h"
#include "InputCommon/GCPadStatus.h"

#include "../../../../Externals/yougame/yougame_dolphin_adapter.h"

namespace
{
using Orca::UX::AppAdapter::Take;
using Orca::UX::AppAdapter::Turn;

picojson::object Push(const std::string& json)
{
  picojson::value value;
  EXPECT_EQ(picojson::parse(value, json), "");
  return value.get<picojson::object>();
}

TEST(OrcaAppAdapter, DirectLaunchScansTheMirrorWithoutOpeningUSB)
{
  using GCAdapter::Access;
  EXPECT_EQ(GCAdapter::SelectAccess(true, true, false), Access::MirrorOnly);
  EXPECT_EQ(GCAdapter::SelectAccess(false, true, false), Access::USB);
  EXPECT_EQ(GCAdapter::SelectAccess(true, false, false), Access::Disabled);
  EXPECT_EQ(GCAdapter::SelectAccess(true, false, true), Access::USB);
}

TEST(OrcaAppAdapter, OneOfTheTwoPlays)
{
  Turn turn;
  // Nothing there, then a controller on the adapter.
  EXPECT_FALSE(turn.Next(std::nullopt, std::nullopt, false));
  EXPECT_TRUE(turn.Next(0, std::nullopt, false));
  // Another controller at rest changes nothing. Its press takes over, the adapter's takes back.
  EXPECT_TRUE(turn.Next(0, 0, false));
  EXPECT_FALSE(turn.Next(0, PAD_BUTTON_A, false));
  EXPECT_TRUE(turn.AppChosen());
  EXPECT_FALSE(turn.Next(0, 0, false));
  EXPECT_TRUE(turn.Next(PAD_BUTTON_B, 0, false));
  EXPECT_FALSE(turn.AppChosen());
}

TEST(OrcaAppAdapter, AButtonThatStaysDownCannotHoldOn)
{
  Turn turn;
  EXPECT_FALSE(turn.Next(0, PAD_BUTTON_X, false));
  EXPECT_TRUE(turn.Next(PAD_BUTTON_A, PAD_BUTTON_X, false));
  EXPECT_TRUE(turn.Next(0, PAD_BUTTON_X, false));
}

TEST(OrcaAppAdapter, LosingTheOtherControllerReturnsTheAdapterOutsideAMatch)
{
  Turn turn;
  EXPECT_FALSE(turn.Next(0, PAD_BUTTON_A, false));
  EXPECT_FALSE(turn.Next(0, std::nullopt, true));
  EXPECT_TRUE(turn.Next(0, std::nullopt, false));
}

TEST(OrcaAppAdapter, NothingChangesHandsInAMatch)
{
  Turn turn;
  EXPECT_TRUE(turn.Next(0, 0, false));
  EXPECT_TRUE(turn.Next(0, PAD_BUTTON_A, true));
  EXPECT_FALSE(turn.AppChosen());
  // Still held when the match ends: not a new press.
  EXPECT_TRUE(turn.Next(0, PAD_BUTTON_A, false));
  // Pulled out and back in again.
  EXPECT_FALSE(turn.Next(std::nullopt, 0, true));
  EXPECT_TRUE(turn.Next(0, 0, true));
}

TEST(OrcaAppAdapter, PortsStayInAMatchAndComeBackAfterIt)
{
  using namespace std::chrono_literals;
  constexpr int STANDARD = 6, NONE = 0, ADAPTER = 12;
  std::array<int, 4> ports{STANDARD, NONE, NONE, NONE};
  const auto get = [&](int port) { return ports[port]; };
  const auto set = [&](int port, int device) { ports[port] = device; };
  const std::array<int, 4> all{ADAPTER, ADAPTER, ADAPTER, ADAPTER};
  const auto before = ports;
  YouGameAdapter::Ports taken;
  const auto t = std::chrono::steady_clock::time_point{} + 1h;
  // Plugged in during a match: not before its end.
  taken.Update(true, true, ADAPTER, get, set, t);
  EXPECT_EQ(ports, before);
  taken.Update(true, false, ADAPTER, get, set, t + 1s);
  EXPECT_EQ(ports, all);
  // Pulled out during the next one.
  taken.Update(false, true, ADAPTER, get, set, t + 60s);
  EXPECT_EQ(ports, all);
  taken.Update(false, false, ADAPTER, get, set, t + 61s);
  EXPECT_EQ(ports, before);
}

#if defined(ORCA_BRAWL_ONLINE) && !defined(_WIN32)
TEST(OrcaAppAdapter, ScannerSeesFreshButtonsWhileCalibrationIsPending)
{
  std::array<u8, 37> data{};
  data[0] = 0x21;
  const auto send = [&] {
    GCAdapter::ProcessPayloadForTest(data.data(), data.size(), std::chrono::steady_clock::now());
  };
  send();
  EXPECT_FALSE(GCAdapter::ConnectedButtons());
  data[28] = 0x14;
  data[31] = data[32] = data[33] = data[34] = 128;
  send();
  data[29] = 1;
  send();
  EXPECT_EQ(GCAdapter::ConnectedButtons(), PAD_BUTTON_A);
  ASSERT_TRUE(GCAdapter::Origin(3));
  EXPECT_TRUE(GCAdapter::Origin(3)->button & PAD_GET_ORIGIN);
  data[28] = 0;
  send();
  EXPECT_FALSE(GCAdapter::ConnectedButtons());
}

// A match in Brawl Online's protocol reads its own local pad (Omc::ReadLocalPad), not the ports.
TEST(OrcaAppAdapter, TheMatchReadsTheOneThatPlays)
{
  const char* old = std::getenv("YOUGAME_STDIO");
  const std::string previous = old ? old : "";
  const Common::ScopeGuard restore([&] {
    if (previous.empty())
      unsetenv("YOUGAME_STDIO");
    else
      setenv("YOUGAME_STDIO", previous.c_str(), 1);
  });
  setenv("YOUGAME_STDIO", "1", 1);
  Config::Init();
  Orca::BoProto::Hooks::SetSelectedForTests(true);
  Orca::Events::SetLocalPadSource([](int, bool) {
    GCPadStatus pad;
    pad.button = PAD_BUTTON_A;
    return std::optional<GCPadStatus>(pad);
  });
  const auto& port = Config::GetInfoForSIDevice(0);
  const auto send = [](bool connected) {
    std::array<u8, 37> data{};
    data[0] = 0x21;
    if (connected)
    {
      data[19] = 0x14;  // port 3
      data[22] = data[23] = data[24] = data[25] = 128;
    }
    GCAdapter::ProcessPayloadForTest(data.data(), data.size(), std::chrono::steady_clock::now());
  };
  send(true);
  Omc::PadSource source = Omc::PadSource::None;
  int channel = -1;
  // The app's own controllers play: the adapter doesn't have the ports.
  Config::SetCurrent(port, SerialInterface::SIDEVICE_GC_CONTROLLER);
  Omc::PadBinding app_match;
  Omc::ReadLocalPad(&source, &channel, &app_match);
  EXPECT_EQ(source, Omc::PadSource::App);
  // The adapter has them, in this run's layer only.
  Config::SetCurrent(port, SerialInterface::SIDEVICE_WIIU_ADAPTER);
  Omc::ReadLocalPad(&source, &channel);
  EXPECT_EQ(source, Omc::PadSource::Adapter);
  EXPECT_EQ(channel, 2);
  Omc::ReadLocalPad(&source, &channel, &app_match);
  EXPECT_EQ(source, Omc::PadSource::App);
  // The barrier binds port 3. Neither a lower port nor a config change can take over.
  Omc::PadBinding match;
  Omc::ReadLocalPad(&source, &channel, &match);
  EXPECT_EQ(match.channel, 2);
  Config::SetCurrent(port, SerialInterface::SIDEVICE_GC_CONTROLLER);
  std::array<u8, 37> other{};
  other[0] = 0x21;
  other[1] = 0x14;
  other[2] = 1;
  other[4] = other[5] = other[6] = other[7] = 128;
  GCAdapter::ProcessPayloadForTest(other.data(), other.size(), std::chrono::steady_clock::now());
  EXPECT_EQ(Omc::ReadLocalPad(&source, &channel, &match).button, 0);
  EXPECT_EQ(channel, 2);
  EXPECT_EQ(source, Omc::PadSource::Adapter);
  send(true);
  Omc::ReadLocalPad(&source, &channel, &match);
  EXPECT_EQ(channel, 2);
  EXPECT_EQ(source, Omc::PadSource::Adapter);
  Config::SetCurrent(port, SerialInterface::SIDEVICE_WIIU_ADAPTER);
  // Pulled out: at rest, and the app's held A doesn't come through instead.
  send(false);
  const GCPadStatus gone = Omc::ReadLocalPad(&source, &channel);
  EXPECT_EQ(source, Omc::PadSource::Adapter);
  EXPECT_EQ(gone.button, 0);
  EXPECT_TRUE(gone.isConnected);
  EXPECT_EQ(gone.stickX, static_cast<u8>(GCPadStatus::MAIN_STICK_CENTER_X));

  for (int index = 0; index < 4; ++index)
  {
    std::array<u8, 37> report{};
    report[0] = 0x21;
    const int start = 1 + index * 9;
    report[start] = 0x14;
    report[start + 1] = 2;
    std::fill_n(&report[start + 3], 4, 128);
    GCAdapter::ProcessPayloadForTest(report.data(), report.size(), std::chrono::steady_clock::now());
    EXPECT_EQ(Omc::ReadLocalPad(&source, &channel).button, PAD_BUTTON_B);
    EXPECT_EQ(channel, index);
    EXPECT_EQ(source, Omc::PadSource::Adapter);
    send(false);
  }
  Orca::Events::SetLocalPadSource({});
  Orca::BoProto::Hooks::SetSelectedForTests(std::nullopt);
  Config::Shutdown();
}

TEST(OrcaAppAdapter, MatchHoldsOnlyThePortsPresentAtTheBarrier)
{
  using namespace YouGameAdapter;
  const auto old = s_own_match.load();
  SetOwnMatch(Orca::BoMode::InMatch);
  const auto connected = [](int port) { return port == 2; };
  LookForMatch(connected);
  for (int port = 0; port < 4; ++port)
    EXPECT_EQ(PortConnected(port, connected(port)), connected(port));
  Orca::BoProto::Hooks::SetInMatchForTests();
  EXPECT_TRUE(PortConnected(2, false));  // unplug before the next scan
  EXPECT_FALSE(PortConnected(1, true));
  LookForMatch([](int port) { return port == 1; });
  EXPECT_TRUE(PortHeld(2));
  EXPECT_FALSE(PortHeld(1));
  EXPECT_TRUE(PortConnected(2, true));
  Orca::BoProto::Hooks::Stop();
  LookForMatch(connected);
  EXPECT_FALSE(PortHeld(2));
  EXPECT_FALSE(PortConnected(2, false));
  EXPECT_TRUE(PortConnected(1, true));
  PortConnected(1, false);
  SetOwnMatch(old);
}

TEST(OrcaAppAdapter, AMatchIsKnownOnEveryThread)
{
  EXPECT_FALSE(Orca::BoMode::InMatch());
  Orca::BoProto::Hooks::SetInMatchForTests();
  bool seen = false;
  std::thread([&] { seen = Orca::BoMode::InMatch(); }).join();
  EXPECT_TRUE(seen);
  Orca::BoProto::Hooks::Stop();
  EXPECT_FALSE(Orca::BoMode::InMatch());
}
#endif

TEST(OrcaAppAdapter, RefusesWhatIsNoSection)
{
  for (const char* json : {R"({"type":"pads"})", R"({"type":"pads","handle":0})",
                           R"({"type":"pads","handle":1.5})", R"({"type":"pads","handle":"7"})",
                           R"({"type":"pads","posix":{"version":2,"fd":6,"size":80}})",
                           R"({"type":"pads","posix":{"version":1,"fd":1,"size":80}})",
                           R"({"type":"pads","posix":{"version":1,"fd":6,"size":81}})",
                           R"({"type":"pads","posix":{"version":1,"fd":65000,"size":80}})"})
  {
    EXPECT_FALSE(Take(Push(json))) << json;
  }
}

#ifndef _WIN32
// The app's side: the section it writes, and the read-only descriptor the game gets.
class AppSection
{
public:
  explicit AppSection(int size = 80)
  {
    char path[] = "/tmp/orca-adapter-XXXXXX";
    const int writer = mkstemp(path);
    EXPECT_GE(writer, 0);
    EXPECT_EQ(ftruncate(writer, size), 0);
    map = static_cast<unsigned char*>(
        mmap(nullptr, 80, PROT_READ | PROT_WRITE, MAP_SHARED, writer, 0));
    fd = open(path, O_RDONLY);
    close(writer);
    unlink(path);
    std::memcpy(map, "YGPM", 4);
    Set(4, 1);
  }
  ~AppSection()
  {
    munmap(map, 80);
    close(fd);
  }
  void Set(int at, uint32_t value) { std::memcpy(map + at, &value, 4); }
  void Write(bool connected, unsigned char stick)
  {
    map[28] = connected;
    map[29] = 0x21;
    map[30] = 0x10;
    map[33] = stick;
    Set(12, ++reports);
    Set(8, seq += 2);
  }
  std::string Line() const
  {
    return R"({"type":"pads","posix":{"version":1,"size":80,"fd":)" + std::to_string(fd) + "}}";
  }
  unsigned char* map = nullptr;
  int fd = -1;
  uint32_t reports = 0;
  uint32_t seq = 0;
};

TEST(OrcaAppAdapter, ReadsTheAppsReports)
{
  const char* old = std::getenv("YOUGAME_STDIO");
  const std::string previous = old ? old : "";
  const Common::ScopeGuard restore([&] {
    if (previous.empty())
      unsetenv("YOUGAME_STDIO");
    else
      setenv("YOUGAME_STDIO", previous.c_str(), 1);
  });
  setenv("YOUGAME_STDIO", "1", 1);
  const char* session = std::getenv("ORCA_SESSION");
  const std::string old_session = session ? session : "";
  const Common::ScopeGuard restore_session([&] {
    if (!old_session.empty())
      setenv("ORCA_SESSION", old_session.c_str(), 1);
  });
  unsetenv("ORCA_SESSION");
  std::array<unsigned char, YouGameAdapter::REPORT_SIZE> report{};
  uint64_t reports = 0;
  AppSection app;
  // Before the app's word: the game would open the adapter itself.
  EXPECT_EQ(YouGameAdapter::Latest(report.data(), &reports), -1);

  AppSection bad;
  bad.map[0] = 'X';
  const int before = fcntl(bad.fd, F_GETFD);
  EXPECT_FALSE(Take(Push(bad.Line())));
  EXPECT_EQ(fcntl(bad.fd, F_GETFD), before);
  AppSection wrong_size(81);
  EXPECT_FALSE(Take(Push(wrong_size.Line())));
  EXPECT_EQ(YouGameAdapter::Latest(report.data(), &reports), -1);

  const auto* calls = YouGameAdapter::s_calls.load();
  const Common::ScopeGuard restore_calls([&] { YouGameAdapter::s_calls.store(calls); });
  ASSERT_TRUE(Take(Push(app.Line())));
  // The app has it, with nothing plugged in.
  EXPECT_EQ(YouGameAdapter::Latest(report.data(), &reports), 0);
  EXPECT_EQ(YouGameAdapter::WhoReads(), YouGameAdapter::Reader::App);
  app.Write(true, 200);
  EXPECT_EQ(YouGameAdapter::Latest(report.data(), &reports), 1);
  EXPECT_EQ(report[0], 0x21);
  EXPECT_EQ(report[4], 200);
  EXPECT_EQ(reports, 1u);
  // The same line again changes nothing.
  EXPECT_TRUE(Take(Push(app.Line())));
  EXPECT_EQ(YouGameAdapter::Latest(report.data(), &reports), 1);
  EXPECT_EQ(reports, 1u);
  // Being written: nothing is taken from it.
  app.Set(8, app.seq + 1);
  EXPECT_EQ(YouGameAdapter::Latest(report.data(), &reports), 0);
  app.Set(8, app.seq);
  // Pulled out, and the app still looks after it.
  app.Write(false, 0);
  EXPECT_EQ(YouGameAdapter::Latest(report.data(), &reports), 0);
  EXPECT_EQ(YouGameAdapter::WhoReads(), YouGameAdapter::Reader::App);
  app.Write(true, 90);
  EXPECT_EQ(YouGameAdapter::Latest(report.data(), &reports), 1);
  EXPECT_EQ(report[4], 90);
  // The helper stopped writing.
  std::this_thread::sleep_for(std::chrono::milliseconds(600));
  EXPECT_EQ(YouGameAdapter::Latest(report.data(), &reports), 0);
}
#endif
}  // namespace
