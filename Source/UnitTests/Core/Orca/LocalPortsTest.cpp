// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>

#include <fmt/format.h>
#include <gtest/gtest.h>

#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/ScopeGuard.h"
#include "Core/Config/MainSettings.h"
#include "Core/ConfigManager.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/EXI/EXI_DeviceIPL.h"
#include "Core/HW/SystemTimers.h"
#include "Core/IOS/ES/Formats.h"
#include "Core/Orca/Bridge.h"
#include "Core/Orca/Bundle.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Session/Events.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/Status.h"
#include "Core/Orca/UX/ControllerSource.h"
#include "Core/Orca/UX/Controllers.h"
#include "Core/Orca/UX/LocalPorts.h"
#include "Core/Orca/UX/UX.h"
#include "Core/Rollback/LinkSession.h"
#include "Core/System.h"
#include "Core/WiiRoot.h"
#include "DiscIO/Enums.h"
#include "DolphinNoGUI/Embed.h"
#include "UICommon/UICommon.h"

namespace
{
using namespace Orca::UX;
using LocalPorts::Holder;
using LocalPorts::PortMap;

void SetEnv(const char* name, const std::string& value)
{
#ifdef _WIN32
  _putenv_s(name, value.c_str());
#else
  if (value.empty())
    unsetenv(name);
  else
    setenv(name, value.c_str(), 1);
#endif
}

// One yg-pads pad: `slot`, buttons `b` (XInput bits: 0x1000 = A), optional remote id.
std::string PadJson(int slot, int b = 0, const char* remote_id = nullptr, int lx = 0)
{
  std::string pad = fmt::format(R"({{"slot":{},"b":{},"lx":{},"ly":0,"rx":0,"ry":0,"lt":0,"rt":0)",
                                slot, b, lx);
  if (remote_id)
    pad += fmt::format(R"(,"id":"{}","remote":true)", remote_id);
  else
    pad += fmt::format(R"(,"id":"local{}")", slot);
  return pad + "}";
}

std::string PadsLine(std::initializer_list<std::string> pads, int seq = 1)
{
  std::string line = fmt::format(R"(yg-pads {{"seq":{},"t":0,"pads":[)", seq);
  bool first = true;
  for (const std::string& pad : pads)
  {
    line += (first ? "" : ",") + pad;
    first = false;
  }
  return line + "]}";
}

Snapshot Line(std::initializer_list<std::string> pads, int seq = 1)
{
  const std::string line = PadsLine(pads, seq);
  auto snapshot = ParsePadsLine(line);
  EXPECT_TRUE(snapshot) << line;
  return snapshot ? *snapshot : Snapshot{};
}

constexpr int A = 0x1000;

bool Pressed(const std::optional<GCPadStatus>& pad, u16 button)
{
  return pad && (pad->button & button) != 0;
}

std::string ReadAll(std::FILE* file)
{
  std::rewind(file);
  std::string text;
  char buffer[512];
  while (std::fgets(buffer, sizeof(buffer), file))
    text += buffer;
  return text;
}

class OrcaLocalPortsEmbed : public testing::Test
{
protected:
  void SetUp() override
  {
    SetEnv("YOUGAME_STDIO", "1");
    SetEnv("ORCA_SESSION", "0");
    SetEnv("OMC_POOL", "");
    char app[] = "orca", embed[] = "--embed", parent[] = "--parent", handle[] = "42";
    std::vector<char*> argv{app, embed, parent, handle};
    std::string error;
    const auto options = Embed::TakeArguments(&argv, &error);
    ASSERT_TRUE(options) << error;
    ASSERT_TRUE(options->enabled);
    ASSERT_FALSE(options->from_environment);
    m_options = *options;
    Orca::Bridge::SetWriter(+[](const std::string&) {});
    LocalPorts::ResetForTests();
  }

  void TearDown() override
  {
    Orca::Status::SetAppCaps("");
    Orca::Bridge::SetWriter(nullptr);
    Orca::Events::SetLocalPadSource({});
    StopControllerStream();
    LocalPorts::ResetForTests();
    SetEnv("OMC_POOL", m_pool);
    SetEnv("ORCA_SESSION", m_session);
    SetEnv("YOUGAME_STDIO", m_stdio);
  }

  const std::string m_pool = Orca::GetEnv("OMC_POOL");
  const std::string m_session = Orca::GetEnv("ORCA_SESSION");
  const std::string m_stdio = Orca::GetEnv("YOUGAME_STDIO");
  Embed::Options m_options;
  AppPadOrder m_order;
};
// SharedPads: friends at one computer, each with a controller, in the game's own modes.
struct Table
{
  Snapshot s{.session = "table", .sent_at = 1, .received_at = 1, .owned = true, .held = true};
  SharedPads pads;

  static StandardPad Pad(int index, std::optional<int> seat)
  {
    StandardPad pad;
    pad.index = index;
    pad.seat = seat;
    return pad;
  }
  static AdapterPort Port(int port, int seat)
  {
    AdapterPort out;
    out.port = port;
    out.connected = true;
    out.seat = seat;
    return out;
  }
  // A on the standard pad or adapter port, down and up again.
  void Press(int index)
  {
    for (const bool down : {true, false})
    {
      std::ranges::find(s.pads, index, &StandardPad::index)->pressed[0] = down;
      pads.Observe(s);
    }
  }
  void PressAdapter(int port)
  {
    for (const u16 buttons : {u16{1}, u16{0}})
    {
      std::ranges::find(s.ports, port, &AdapterPort::port)->buttons = buttons;
      pads.Observe(s);
    }
  }
  // The device on each port: "pad 1", "adapter 0" or "-".
  std::string Seats() const
  {
    std::string out;
    for (const auto& choice : pads.Read(s, 0))
    {
      out += out.empty() ? "" : ", ";
      if (!choice)
        out += "-";
      else
        out += fmt::format("{} {}", choice->source == PadSource::Adapter ? "adapter" : "pad",
                           choice->index);
    }
    return out;
  }
};

TEST(OrcaSharedPads, ReadyNeedsTwoRealActiveControllersAndStableSlots)
{
  Table t;
  t.s.pads = {Table::Pad(3, std::nullopt), Table::Pad(0, 1), Table::Pad(1, std::nullopt)};
  t.s.pads.back().id = "virtual";
  t.Press(0);
  t.Press(1);
  EXPECT_FALSE(LocalTeamPads::Pin(t.pads, t.s, 0));
  t.Press(3);
  const auto pair = LocalTeamPads::Pin(t.pads, t.s, 0);
  ASSERT_TRUE(pair);
  EXPECT_EQ(pair->Read(t.s, 0, 0).index, 3);
  EXPECT_EQ(pair->Read(t.s, 0, 1).index, 0);
  t.s.held = false;
  EXPECT_FALSE(LocalTeamPads::Pin(t.pads, t.s, 0));
  t.s.stable_pads = true;
  EXPECT_FALSE(LocalTeamPads::Pin(t.pads, t.s, 251));
  EXPECT_TRUE(pair->Read(t.s, 251, 0).neutral);
  EXPECT_TRUE(LocalTeamPads::Pin(t.pads, t.s, 0));
}

TEST(OrcaSharedPads, LocalTeamPinsPhysicalAdapterPortsThroughUnplugAndReassignment)
{
  Table t;
  t.s.ports = {Table::Port(3, 0), Table::Port(1, 1)};
  t.PressAdapter(1);
  t.PressAdapter(3);
  auto pair = LocalTeamPads::Pin(t.pads, t.s, 0);
  ASSERT_TRUE(pair);
  t.s.ports[0].connected = false;
  t.s.ports[1].seat = 0;
  t.s.ports.push_back(Table::Port(0, 1));
  t.PressAdapter(0);
  EXPECT_TRUE(pair->Read(t.s, 0, 0).neutral);
  EXPECT_EQ(pair->Read(t.s, 0, 1).index, 1);
  t.s.ports[0].connected = true;
  EXPECT_FALSE(pair->Read(t.s, 0, 0).neutral);
  EXPECT_EQ(pair->Read(t.s, 0, 0).index, 3);
}

TEST(OrcaSharedPads, OnePlayerKeepsTheWholeChoice)
{
  Table t;
  t.s.pads = {Table::Pad(0, 0), Table::Pad(1, 1)};
  t.pads.Observe(t.s);
  EXPECT_FALSE(t.pads.Shared());
  // The second one lies on the table.
  for (int i = 0; i < 3; ++i)
    t.Press(0);
  EXPECT_FALSE(t.pads.Shared());
  EXPECT_EQ(t.pads.Ports(), 0);
  EXPECT_EQ(t.Seats(), "-, -, -, -");
}

TEST(OrcaSharedPads, TwoAndFourControllers)
{
  Table t;
  t.s.pads = {Table::Pad(0, 0), Table::Pad(1, 1), Table::Pad(2, 2), Table::Pad(3, 3)};
  // Whoever presses first, the app's seats say who is player 1.
  t.Press(1);
  EXPECT_FALSE(t.pads.Shared());
  t.Press(0);
  ASSERT_TRUE(t.pads.Shared());
  EXPECT_EQ(t.pads.Ports(), 0b0011);
  EXPECT_EQ(t.Seats(), "pad 0, pad 1, -, -");
  t.Press(3);
  EXPECT_EQ(t.pads.Ports(), 0b1011);
  t.Press(2);
  EXPECT_EQ(t.pads.Ports(), 0b1111);
  EXPECT_EQ(t.Seats(), "pad 0, pad 1, pad 2, pad 3");
  // Each port reads its own controller.
  t.s.pads[2].pressed[0] = true;
  const auto read = t.pads.Read(t.s, 0);
  for (int port = 0; port < 4; ++port)
    EXPECT_EQ((read[port]->pad.button & PAD_BUTTON_A) != 0, port == 2) << "port " << port;
}

TEST(OrcaSharedPads, TheKeyboardIsNeverPlayerOneBesideAController)
{
  Table t;
  t.s.pads = {Table::Pad(0, 0), Table::Pad(1, 1)};
  t.s.pads[0].id = "virtual";
  t.Press(0);
  t.Press(1);
  EXPECT_EQ(t.Seats(), "pad 1, pad 0, -, -");
}

TEST(OrcaSharedPads, OneAdapterWithTwo)
{
  Table t;
  t.s.ports = {Table::Port(0, 0), Table::Port(1, 1)};
  t.PressAdapter(0);
  t.PressAdapter(1);
  EXPECT_EQ(t.Seats(), "adapter 0, adapter 1, -, -");
  // Beside a pad: the seats decide again.
  Table mixed;
  mixed.s.ports = {Table::Port(2, 1), Table::Port(3, 2)};
  mixed.s.pads = {Table::Pad(0, 0)};
  mixed.PressAdapter(2);
  mixed.PressAdapter(3);
  // Player 1 is never missing: the lowest seat pressed so far.
  EXPECT_EQ(mixed.Seats(), "adapter 2, -, adapter 3, -");
  mixed.Press(0);
  EXPECT_EQ(mixed.Seats(), "adapter 2, pad 0, adapter 3, -");
}

TEST(OrcaSharedPads, SeatChangeSwapsOnceWithoutAPress)
{
  Table t;
  t.s.pads = {Table::Pad(0, std::nullopt), Table::Pad(1, std::nullopt), Table::Pad(2, 2)};
  t.Press(0);
  t.Press(1);
  t.s.pads[1].seat = 0;
  t.pads.Observe(t.s);
  EXPECT_EQ(t.Seats(), "pad 1, pad 0, -, -");
  // Removing an assignment or changing an idle pad's seat cannot undo the swap.
  t.s.pads[1].seat.reset();
  t.s.pads[2].seat = 0;
  t.pads.Observe(t.s);
  EXPECT_EQ(t.Seats(), "pad 1, pad 0, -, -");
  t.s.pads[1].seat = 3;
  t.pads.Observe(t.s);
  EXPECT_EQ(t.Seats(), "pad 0, -, -, pad 1");
  EXPECT_EQ(t.pads.Ports(), 0b1001);
}

TEST(OrcaSharedPads, AdapterResetIsNotASeatChoice)
{
  Table t;
  t.s.ports = {Table::Port(0, 1), Table::Port(1, 0)};
  t.PressAdapter(0);
  t.PressAdapter(1);
  // The helper restores the physical numbers as one controller leaves and returns.
  t.s.ports[1].connected = false;
  t.s.ports[0].seat = 0;
  t.pads.Observe(t.s);
  EXPECT_EQ(t.Seats(), "adapter 1, adapter 0, -, -");
  t.s.ports[1] = Table::Port(1, 1);
  t.pads.Observe(t.s);
  EXPECT_EQ(t.Seats(), "adapter 1, adapter 0, -, -");
  // Now the player changes a seat, with the same two controllers present.
  t.s.ports[0].seat = 2;
  t.pads.Observe(t.s);
  EXPECT_EQ(t.Seats(), "adapter 1, -, adapter 0, -");
}

TEST(OrcaSharedPads, NewAdapterSocketReplacesMissingController)
{
  Table t;
  t.s.ports = {Table::Port(0, 0), Table::Port(1, 1)};
  t.PressAdapter(0);
  t.PressAdapter(1);
  t.s.ports[1] = Table::Port(2, 2);
  t.pads.Observe(t.s);
  EXPECT_EQ(t.Seats(), "adapter 0, adapter 1, -, -");
  t.PressAdapter(2);
  EXPECT_EQ(t.Seats(), "adapter 0, adapter 2, -, -");
  EXPECT_EQ(t.pads.Ports(), 0b0011);
  // The old socket is now idle, even though it was pressed earlier.
  t.s.ports.push_back(Table::Port(1, 1));
  t.pads.Observe(t.s);
  EXPECT_EQ(t.Seats(), "adapter 0, adapter 2, -, -");
}

TEST(OrcaSharedPads, BothReturnInReverseOrder)
{
  Table t;
  t.s.pads = {Table::Pad(0, 0), Table::Pad(1, 1)};
  t.Press(0);
  t.Press(1);
  // Same indices: both keep their ports regardless of return order.
  t.s.pads.clear();
  t.pads.Observe(t.s);
  t.s.pads.push_back(Table::Pad(1, 1));
  t.Press(1);
  t.s.pads.push_back(Table::Pad(0, 0));
  t.Press(0);
  EXPECT_EQ(t.Seats(), "pad 0, pad 1, -, -");
  t.s.pads.clear();
  t.pads.Observe(t.s);
  // New indices. The second player comes back first and keeps the matching seat.
  t.s.pads.push_back(Table::Pad(2, 1));
  t.Press(2);
  EXPECT_EQ(t.Seats(), "pad 0, pad 2, -, -");
  t.s.pads.push_back(Table::Pad(3, 3));
  t.Press(3);
  EXPECT_EQ(t.Seats(), "pad 3, pad 2, -, -");
  // Neither seat matches this time. Take the lowest missing port first.
  t.s.pads.clear();
  t.pads.Observe(t.s);
  t.s.pads = {Table::Pad(0, 2), Table::Pad(1, 3)};
  t.Press(1);
  EXPECT_EQ(t.Seats(), "pad 1, pad 2, -, -");
  t.Press(0);
  EXPECT_EQ(t.Seats(), "pad 1, pad 0, -, -");
}

TEST(OrcaSharedPads, SeatChangeWhileFirstControllerIsUnplugged)
{
  Table t;
  t.s.ports = {Table::Port(0, 0), Table::Port(1, 1)};
  t.PressAdapter(0);
  t.PressAdapter(1);
  t.s.ports[0].connected = false;
  t.pads.Observe(t.s);
  t.s.ports[1].seat = 0;
  t.pads.Observe(t.s);
  EXPECT_EQ(t.Seats(), "adapter 1, adapter 0, -, -");
  const auto read = t.pads.Read(t.s, 0);
  ASSERT_TRUE(read[0] && read[1]);
  EXPECT_FALSE(read[0]->neutral);
  EXPECT_TRUE(read[1]->neutral);
  t.s.ports[0].connected = true;
  t.PressAdapter(0);
  EXPECT_EQ(t.Seats(), "adapter 1, adapter 0, -, -");
}

TEST(OrcaSharedPads, FourPlayersRotateSeatsTogether)
{
  Table t;
  t.s.pads = {Table::Pad(0, 0), Table::Pad(1, 1), Table::Pad(2, 2), Table::Pad(3, 3)};
  for (int i = 0; i < 4; ++i)
    t.Press(i);
  for (int i = 0; i < 4; ++i)
    t.s.pads[i].seat = (i + 1) % 4;
  t.pads.Observe(t.s);
  EXPECT_EQ(t.Seats(), "pad 3, pad 0, pad 1, pad 2");
  EXPECT_EQ(t.pads.Ports(), 0b1111);
}

TEST(OrcaSharedPads, KeyboardCannotInheritPlayerOne)
{
  Table t;
  t.s.pads = {Table::Pad(0, 0), Table::Pad(1, 1), Table::Pad(2, 2)};
  t.s.pads[1].id = "virtual";
  t.Press(0);
  t.Press(1);
  t.Press(2);
  t.s.pads[0].seat = 1;
  t.pads.Observe(t.s);
  EXPECT_EQ(t.Seats(), "pad 2, pad 0, pad 1, -");
}

TEST(OrcaSharedPads, PluggedInLaterAndUnplugged)
{
  Table t;
  t.s.pads = {Table::Pad(0, 0)};
  t.Press(0);
  t.s.pads.push_back(Table::Pad(1, 1));
  t.pads.Observe(t.s);
  EXPECT_FALSE(t.pads.Shared());
  t.Press(1);
  EXPECT_EQ(t.Seats(), "pad 0, pad 1, -, -");
  // Out: its port stays in the game and does nothing, and nobody else changes ports.
  t.s.pads.erase(t.s.pads.begin());
  t.Press(1);
  EXPECT_EQ(t.Seats(), "pad 0, pad 1, -, -");
  auto read = t.pads.Read(t.s, 0);
  ASSERT_TRUE(read[0] && read[1]);
  EXPECT_TRUE(read[0]->neutral);
  EXPECT_FALSE(read[1]->neutral);
  // Back in: the same port. A new one without a seat goes to the first free port.
  t.s.pads.push_back(Table::Pad(0, 0));
  t.s.pads.push_back(Table::Pad(7, std::nullopt));
  t.Press(0);
  t.Press(7);
  EXPECT_EQ(t.Seats(), "pad 0, pad 1, pad 7, -");
  // A fifth controller finds no place.
  t.s.pads.push_back(Table::Pad(8, std::nullopt));
  t.s.pads.push_back(Table::Pad(9, std::nullopt));
  t.Press(8);
  t.Press(9);
  EXPECT_EQ(t.Seats(), "pad 0, pad 1, pad 7, pad 8");
  // A stalled app is neutral on every port.
  t.s.held = false;
  for (const auto& choice : t.pads.Read(t.s, 251))
    EXPECT_TRUE(choice && choice->neutral);
}
}  // namespace

// A friend's pad is marked "remote" and needs a plain id; one local and one remote pad may share a
// slot (the map refuses the remote one), never two of a kind. Locals sort before remotes.
TEST(OrcaLocalPorts, ParsesRemotePads)
{
  const auto both = ParsePadsLine(
      fmt::format(R"(yg-pads {{"seq":3,"t":0,"pads":[{},{},{}]}})", PadJson(1, 0, "u_7:pad-1.a"),
                  PadJson(1), PadJson(0)));
  ASSERT_TRUE(both);
  ASSERT_EQ(both->pads.size(), 3u);
  EXPECT_EQ(both->pads[0].index, 0);
  EXPECT_FALSE(both->pads[0].remote);
  EXPECT_EQ(both->pads[1].index, 1);
  EXPECT_FALSE(both->pads[1].remote);
  EXPECT_EQ(both->pads[2].index, 1);
  EXPECT_TRUE(both->pads[2].remote);
  EXPECT_EQ(both->pads[2].id, "u_7:pad-1.a");

  const auto parse = [](const std::string& pads) {
    return ParsePadsLine(fmt::format(R"(yg-pads {{"seq":1,"t":0,"pads":[{}]}})", pads));
  };
  // Two remote pads (or two local ones) on one slot: malformed, as before.
  EXPECT_FALSE(parse(PadJson(2, 0, "a") + "," + PadJson(2, 0, "b")));
  EXPECT_FALSE(parse(PadJson(2) + "," + PadJson(2)));
  // A remote pad's id: present, 1-64 plain characters, never cut.
  EXPECT_FALSE(parse(R"({"slot":0,"b":0,"lx":0,"ly":0,"rx":0,"ry":0,"lt":0,"rt":0,"remote":true})"));
  EXPECT_FALSE(parse(PadJson(0, 0, "has space")));
  EXPECT_FALSE(parse(PadJson(0, 0, "")));
  EXPECT_FALSE(parse(PadJson(0, 0, std::string(65, 'x').c_str())));
  EXPECT_TRUE(parse(PadJson(0, 0, std::string(64, 'x').c_str())));
  EXPECT_FALSE(parse(R"({"slot":0,"b":0,"lx":0,"ly":0,"rx":0,"ry":0,"lt":0,"rt":0,"remote":1})"));
  // "remote":false is a local pad, as is one without the field.
  const auto local = parse(
      R"({"slot":0,"b":0,"lx":0,"ly":0,"rx":0,"ry":0,"lt":0,"rt":0,"id":"x y","remote":false})");
  ASSERT_TRUE(local);
  EXPECT_FALSE(local->pads[0].remote);
}

// A remote pad never leads the player's own pads.
TEST(OrcaLocalPorts, RemotePadsNeverLeadThePlayersPads)
{
  AppPadOrder order;
  auto first = Line({PadJson(0), PadJson(1, 0, "friend")}, 1);
  order.Arrange(&first);
  auto pressed = Line({PadJson(0), PadJson(1, A, "friend")}, 2);
  order.Arrange(&pressed);
  ASSERT_EQ(pressed.pads.size(), 2u);
  EXPECT_FALSE(pressed.pads[0].remote);
  EXPECT_TRUE(pressed.pads[1].remote);
}

// Each pad's slot is its port; ports nobody took have no pad yet.
TEST(OrcaLocalPorts, SlotIsThePort)
{
  PortMap map;
  EXPECT_FALSE(map.Read(0, 0));
  EXPECT_EQ(map.SeatsLine(0), "orca seats 1=none 2=none 3=none 4=none");
  EXPECT_TRUE(map.Accept(Line({PadJson(0), PadJson(1, A), PadJson(2, A, "u1", 32767)}), 10).empty());
  EXPECT_FALSE(Pressed(map.Read(0, 10), PAD_BUTTON_A));
  EXPECT_TRUE(Pressed(map.Read(1, 10), PAD_BUTTON_A));
  bool remote = false;
  const auto friend_pad = map.Read(2, 10, &remote);
  ASSERT_TRUE(friend_pad);
  EXPECT_TRUE(remote);
  EXPECT_TRUE(friend_pad->isConnected);
  EXPECT_TRUE(Pressed(friend_pad, PAD_BUTTON_A));
  EXPECT_EQ(friend_pad->stickX, 255);
  EXPECT_FALSE(map.Read(3, 10));
  EXPECT_EQ(map.SeatsLine(10), "orca seats 1=local:0 2=local:1 3=remote:u1 4=none");
  EXPECT_EQ(map.HolderAt(2, 10), (Holder{Holder::Kind::Remote, 0, "u1"}));
  // A remote pad on P1 when the owner's pad is elsewhere: slot 0 is port 1, whoever holds it.
  PortMap other;
  other.Accept(Line({PadJson(0, A, "first"), PadJson(3)}), 0);
  EXPECT_EQ(other.SeatsLine(0), "orca seats 1=remote:first 2=none 3=none 4=local:0");
}

// A remote pad on a slot a local pad holds drives nothing and is reported once; it is reported
// again after it moved away and came back. A local pad keeps its slot through its missing grace.
TEST(OrcaLocalPorts, RefusesARemotePadOnALocalSlot)
{
  PortMap map;
  auto refused = map.Accept(Line({PadJson(0), PadJson(0, A, "intruder")}), 0);
  ASSERT_EQ(refused.size(), 1u);
  EXPECT_EQ(refused[0], "1 remote:intruder");
  EXPECT_FALSE(Pressed(map.Read(0, 0), PAD_BUTTON_A));
  EXPECT_EQ(map.SeatsLine(0), "orca seats 1=local:0 2=none 3=none 4=none");
  // The same collision on the next line: already reported.
  EXPECT_TRUE(map.Accept(Line({PadJson(0), PadJson(0, A, "intruder")}), 5).empty());
  // It moves to a free slot and plays there; nothing moves on port 1.
  EXPECT_TRUE(map.Accept(Line({PadJson(0), PadJson(3, A, "intruder")}), 10).empty());
  EXPECT_TRUE(Pressed(map.Read(3, 10), PAD_BUTTON_A));
  EXPECT_EQ(map.SeatsLine(10), "orca seats 1=local:0 2=none 3=none 4=remote:intruder");
  refused = map.Accept(Line({PadJson(0), PadJson(0, A, "intruder")}), 20);
  ASSERT_EQ(refused.size(), 1u);
  EXPECT_EQ(refused[0], "1 remote:intruder");
  // The local pad leaves: its slot stays its own for the grace, then the friend may take it.
  refused = map.Accept(Line({PadJson(0, A, "intruder")}), 100);
  EXPECT_TRUE(refused.empty());  // still the same standing refusal
  EXPECT_FALSE(Pressed(map.Read(0, 200), PAD_BUTTON_A));
  EXPECT_EQ(map.SeatsLine(200), "orca seats 1=local:0 2=none 3=none 4=remote:intruder");
  EXPECT_TRUE(map.Accept(Line({PadJson(0, A, "intruder")}), 1100).empty());
  EXPECT_TRUE(Pressed(map.Read(0, 1100), PAD_BUTTON_A));
  EXPECT_EQ(map.SeatsLine(1100), "orca seats 1=remote:intruder 2=none 3=none 4=none");
  // A local pad plugged into that slot takes it back at once.
  refused = map.Accept(Line({PadJson(0), PadJson(0, A, "intruder")}), 1200);
  ASSERT_EQ(refused.size(), 1u);
  EXPECT_FALSE(Pressed(map.Read(0, 1200), PAD_BUTTON_A));
}

// Before anybody listens (the app hasn't agreed yet), nothing is reported, and a refusal still
// standing is reported with the first line after.
TEST(OrcaLocalPorts, ReportsAStandingRefusalOnceHeard)
{
  PortMap map;
  EXPECT_TRUE(map.Accept(Line({PadJson(1), PadJson(1, 0, "f")}), 0, false).empty());
  const auto refused = map.Accept(Line({PadJson(1), PadJson(1, 0, "f")}), 5, true);
  ASSERT_EQ(refused.size(), 1u);
  EXPECT_EQ(refused[0], "2 remote:f");
}

// A pad gone from the lines keeps its last state for MISSING_MS, then its port is neutral but
// still connected. Nothing moves to fill it, and a pad back on that slot takes it again.
TEST(OrcaLocalPorts, MissingPadGoesNeutralWithoutReshuffle)
{
  PortMap map;
  map.Accept(Line({PadJson(0), PadJson(1, A, "f1"), PadJson(2, A)}), 0);
  EXPECT_EQ(map.SeatsLine(0), "orca seats 1=local:0 2=remote:f1 3=local:1 4=none");
  // The friend's pad and the owner's first pad leave at 100 ms.
  map.Accept(Line({PadJson(2, A)}), 100);
  EXPECT_TRUE(Pressed(map.Read(1, 1099), PAD_BUTTON_A));
  EXPECT_EQ(map.SeatsLine(1099), "orca seats 1=local:0 2=remote:f1 3=local:1 4=none");
  const auto neutral = map.Read(1, 1100);
  ASSERT_TRUE(neutral);
  EXPECT_TRUE(neutral->isConnected);
  EXPECT_EQ(neutral->button, 0);
  EXPECT_EQ(neutral->stickX, 0x80);  // GCPadStatus::MAIN_STICK_CENTER_X
  ASSERT_TRUE(map.Read(0, 1100));
  EXPECT_TRUE(map.Read(0, 1100)->isConnected);
  // The pad on slot 2 stays on port 3 (it is the owner's only pad now, still numbered at the
  // next line).
  EXPECT_TRUE(Pressed(map.Read(2, 1100), PAD_BUTTON_A));
  EXPECT_EQ(map.SeatsLine(1100), "orca seats 1=none 2=none 3=local:1 4=none");
  map.Accept(Line({PadJson(2, A)}), 1150);
  EXPECT_EQ(map.SeatsLine(1150), "orca seats 1=none 2=none 3=local:0 4=none");
  // Lines that don't change a pad don't come: one held since its last line never times out.
  EXPECT_TRUE(Pressed(map.Read(2, 60000), PAD_BUTTON_A));
  // The friend comes back on the same slot, port 2 again.
  map.Accept(Line({PadJson(1, 0, "f1"), PadJson(2, A)}), 61000);
  EXPECT_FALSE(Pressed(map.Read(1, 61000), PAD_BUTTON_A));
  EXPECT_EQ(map.SeatsLine(61000), "orca seats 1=none 2=remote:f1 3=local:0 4=none");
  // A different friend on a slot whose holder is in its grace takes it at once (only a local pad
  // keeps a slot through its grace).
  map.Accept(Line({PadJson(2, A)}), 62000);
  map.Accept(Line({PadJson(1, A, "f2"), PadJson(2, A)}), 62100);
  EXPECT_EQ(map.SeatsLine(62100), "orca seats 1=none 2=remote:f2 3=local:0 4=none");
}

// The seats line is reported when it changes, including when a grace ends with no line.
TEST(OrcaLocalPorts, SeatsReportOnChange)
{
  PortMap map;
  EXPECT_EQ(map.TakeSeatsChange(0), "orca seats 1=none 2=none 3=none 4=none");
  EXPECT_FALSE(map.TakeSeatsChange(1));
  map.Accept(Line({PadJson(0), PadJson(1, 0, "f")}), 10);
  EXPECT_EQ(map.TakeSeatsChange(10), "orca seats 1=local:0 2=remote:f 3=none 4=none");
  // A button press changes no seat.
  map.Accept(Line({PadJson(0, A), PadJson(1, 0, "f")}), 20);
  EXPECT_FALSE(map.TakeSeatsChange(20));
  map.Accept(Line({PadJson(0, A)}), 30);
  EXPECT_FALSE(map.TakeSeatsChange(500));
  EXPECT_EQ(map.TakeSeatsChange(1030), "orca seats 1=local:0 2=none 3=none 4=none");
  EXPECT_FALSE(map.TakeSeatsChange(2000));
}

// The cap: only an offline embedded run with no session (on the app's stdio bridge) offers it,
// last, and then it speaks the protocol. A session never offers it. Agreed, the SI reads each
// port by slot and the seats line goes out.
TEST(OrcaLocalPorts, OfferedOnlyOfflineWithoutASession)
{
  const auto old_session = Orca::GetEnv("ORCA_SESSION");
  const auto old_stdio = Orca::GetEnv("YOUGAME_STDIO");
  std::FILE* out = std::tmpfile();
  ASSERT_NE(out, nullptr);
  Common::ScopeGuard restore([&] {
    Orca::Status::SetAppCaps("");
    Orca::Status::SetOutput(nullptr);
    Orca::Status::SetShortcutsAvailable(false);
    Orca::Status::SetMenuClickAvailable(false);
    Orca::Bridge::SetWriter(nullptr);
    Orca::Bridge::ResetForTests();
    SetEnv("ORCA_SESSION", old_session);
    SetEnv("YOUGAME_STDIO", old_stdio);
    LocalPorts::ResetForTests();
    std::fclose(out);
  });
  Orca::Status::SetOutput(out);
  Orca::Status::SetShortcutsAvailable(false);
  Orca::Status::SetMenuClickAvailable(false);
  LocalPorts::ResetForTests();

  // Not under the app: nothing changes.
  SetEnv("ORCA_SESSION", "");
  SetEnv("YOUGAME_STDIO", "");
  EXPECT_FALSE(LocalPorts::Offered());
  EXPECT_EQ(Orca::Status::OfferedCaps().find(Orca::Status::LOCALPORTS_CAP), std::string::npos);
  // The app's bridge, but nothing reads stdin or carries the protocol (not embedded): never.
  SetEnv("YOUGAME_STDIO", "1");
  Orca::Bridge::ResetForTests();
  EXPECT_FALSE(LocalPorts::Offered());
  EXPECT_EQ(Orca::Status::OfferedCaps().find(Orca::Status::LOCALPORTS_CAP), std::string::npos);
  // Embedded on it (MainNoGUI sets the writer before the boot).
  Orca::Bridge::SetWriter(+[](const std::string&) {});
  // A session under the app: never.
  SetEnv("ORCA_SESSION", "1");
  EXPECT_FALSE(LocalPorts::Offered());
  EXPECT_EQ(Orca::Status::OfferedCaps().find(Orca::Status::LOCALPORTS_CAP), std::string::npos);
  // No session under the app: only this run's words, "localports" last but for the live feed's
  // newest word.
  SetEnv("ORCA_SESSION", "");
  EXPECT_TRUE(LocalPorts::Offered());
  EXPECT_EQ(Orca::Status::OfferedCaps(), "broadcast localports broadcast-opts");
  Orca::Status::SetShortcutsAvailable(true);
  Orca::Status::SetMenuClickAvailable(true);
  EXPECT_EQ(Orca::Status::OfferedCaps(),
            "broadcast shortcuts menuclick localports broadcast-opts");

  // Offered but not agreed: the SI keeps Dolphin's own input.
  EXPECT_FALSE(LocalPorts::Active());
  LocalPorts::Accept(Line({PadJson(0, A), PadJson(1, A, "f")}));
  EXPECT_FALSE(LocalPorts::Pad(0));
  EXPECT_FALSE(LocalPorts::Pad(1));
  EXPECT_EQ(ReadAll(out), "");

  Orca::Status::SetAppCaps("broadcast localports");
  EXPECT_TRUE(LocalPorts::Active());
  // A remote pad needs no window focus.
  EXPECT_TRUE(Pressed(LocalPorts::Pad(1), PAD_BUTTON_A));
  // Port 1 (slot 0, the owner's) and its seats line.
  EXPECT_TRUE(Pressed(LocalPorts::Pad(0), PAD_BUTTON_A));
  // A port nobody took: no controller.
  const auto empty = LocalPorts::Pad(3);
  ASSERT_TRUE(empty);
  EXPECT_FALSE(empty->isConnected);
  // The friend's pad moves onto the owner's slot: refused and reported.
  LocalPorts::Accept(Line({PadJson(0), PadJson(0, A, "f")}, 2));
  EXPECT_FALSE(Pressed(LocalPorts::Pad(0), PAD_BUTTON_A));
  // The first read after the app agreed says the seats; the friend's port 2 is in its grace.
  EXPECT_EQ(ReadAll(out), "orca seats 1=local:0 2=remote:f 3=none 4=none\n"
                          "orca localports refused 1 remote:f\n");
  // Out of an embedded run's reach again: the SI reads Dolphin's own input.
  Orca::Status::SetAppCaps("broadcast");
  EXPECT_FALSE(LocalPorts::Active());
  EXPECT_FALSE(LocalPorts::Pad(1));
}

TEST(OrcaLocalPorts, RefusesIncompatibleBackends)
{
  using LocalPorts::Conflicts;
  EXPECT_FALSE(Conflicts({}));
  EXPECT_TRUE(Conflicts({.netplay = true}));
  EXPECT_TRUE(Conflicts({.rollback = true}));
  EXPECT_TRUE(Conflicts({.mesh_or_direct = true}));
  EXPECT_TRUE(Conflicts({.pool = true}));
  EXPECT_TRUE(Conflicts({.replay = true}));
  EXPECT_TRUE(Conflicts({.bo = true}));
}

TEST_F(OrcaLocalPortsEmbed, SelectsPlayProfileBeforeCapsWithoutOpeningARoom)
{
  using Orca::BootProfile;
  const auto profile = Orca::GetEnv("ORCA_PROFILE");
  const auto dir = Orca::GetEnv("ORCA_MOD_DIR");
  Common::ScopeGuard restore([&] {
    SetEnv("ORCA_PROFILE", profile);
    SetEnv("ORCA_MOD_DIR", dir);
  });
  Orca::Mod::ResetResolvedBundle();
  SetEnv("ORCA_MOD_DIR", "");
  SetEnv("ORCA_PROFILE", "PPLUS321");
  ASSERT_TRUE(LocalPorts::Offered());
  ASSERT_FALSE(LocalPorts::Active());
  EXPECT_FALSE(Orca::SessionActive());
  EXPECT_FALSE(Orca::Online::Enabled());
  EXPECT_EQ(Orca::LauncherProfileName(), "PPLUS321");
  EXPECT_EQ(Orca::SelectBootProfile(true, ""), BootProfile::Launcher);
  EXPECT_EQ(Orca::SelectBootProfile(false, "RSBE01"), BootProfile::Disc);
  EXPECT_EQ(Orca::SelectBootProfile(false, "UNKN00"), BootProfile::None);
  SetEnv("ORCA_MOD_DIR", "synthetic-tree");
  EXPECT_EQ(Orca::SelectBootProfile(true, ""), BootProfile::Mod);
  SetEnv("ORCA_MOD_DIR", "");
  SetEnv("ORCA_PROFILE", "");
  EXPECT_EQ(Orca::SelectBootProfile(true, ""), BootProfile::None);

  // Ordinary Play remains a session. Even a missing profile must go through validation.
  SetEnv("ORCA_SESSION", "1");
  EXPECT_FALSE(LocalPorts::Offered());
  EXPECT_TRUE(Orca::Online::Enabled());
  EXPECT_EQ(Orca::SelectBootProfile(true, ""), BootProfile::Launcher);
  EXPECT_EQ(Orca::SelectBootProfile(false, "UNKN00"), BootProfile::Disc);

  SetEnv("ORCA_SESSION", "0");
  SetEnv("ORCA_PROFILE", "PPLUS321");
  Orca::Bridge::SetWriter(nullptr);
  EXPECT_EQ(Orca::SelectBootProfile(true, ""), BootProfile::None);
}

TEST_F(OrcaLocalPortsEmbed, DirectOmcLaunchOwnsTheReadyBridge)
{
  SetEnv("ORCA_SESSION", "1");
  ASSERT_TRUE(Orca::Bridge::Ready());
  ASSERT_TRUE(Orca::Online::Enabled());
  for (const char* option : {"OMC_HOST", "OMC_JOIN"})
  {
    SCOPED_TRACE(option);
    const auto previous = Orca::GetEnv(option);
    Common::ScopeGuard restore([&] { SetEnv(option, previous); });
    SetEnv(option, "127.0.0.1:12345");
    EXPECT_FALSE(Orca::Online::Enabled());
  }
  EXPECT_TRUE(Orca::Online::Enabled());
}

TEST_F(OrcaLocalPortsEmbed, OnlySessionsIsolateThePlayersSave)
{
  const auto dir = File::CreateTempDir();
  ASSERT_FALSE(dir.empty());
  UICommon::SetUserDirectory(dir);
  auto& system = Core::System::GetInstance();
  const auto previous = Orca::ActiveProfile() ? std::optional{*Orca::ActiveProfile()} : std::nullopt;
  Config::Init();
  Core::DeclareAsCPUThread();
  Common::ScopeGuard restore([&] {
    Orca::SetActiveProfile(previous);
    SetEnv("ORCA_SESSION", "0");
    Core::UpdateWantDeterminism(system);
    Core::UndeclareAsCPUThread();
    Config::Shutdown();
    File::DeleteDirRecursively(dir);
  });
  const std::string save = "title/00010000/52534245/data/progress";
  const auto player = File::GetUserPath(D_WIIROOT_IDX) + save;
  for (const std::string game : {"RSBE01", "PPLUS321", "pack", ""})
  {
    SCOPED_TRACE(game);
    Orca::Profile profile;
    profile.game_id = game;
    if (game == "pack")
      profile.mod.emplace();
    Orca::SetActiveProfile(game.empty() ? std::nullopt : std::optional{profile});
    if (File::Exists(player))
      ASSERT_TRUE(File::Delete(player));
    for (const bool session : {false, false, true})
    {
      SetEnv("ORCA_SESSION", session ? "1" : "0");
      Core::UpdateWantDeterminism(system, true);
      Core::InitializeWiiRoot(Core::WantsTemporaryWiiRoot(system));
      Common::ScopeGuard stop([] { Core::ShutdownWiiRoot(); });
      EXPECT_EQ(Core::WiiRootIsTemporary(), session);
      const auto live = File::GetUserPath(D_SESSION_WIIROOT_IDX) + save;
      std::string old;
      if (File::Exists(player))
      {
        ASSERT_TRUE(File::ReadFileToString(player, old));
        if (!session)
        {
          std::string current;
          ASSERT_TRUE(File::ReadFileToString(live, current));
          EXPECT_EQ(current, old);
        }
      }
      ASSERT_TRUE(File::CreateFullPath(live));
      const std::string progress = old + "level";
      ASSERT_TRUE(File::WriteStringToFile(live, progress));
      // Observe the configured NAND before shutdown. A killed process cannot copy anything back.
      std::string stored;
      EXPECT_TRUE(File::ReadFileToString(player, stored));
      EXPECT_EQ(stored, session ? old : progress);
    }
  }
}

TEST_F(OrcaLocalPortsEmbed, ProfiledOfflineBootUsesPinnedIPLClock)
{
  using ExpansionInterface::CEXIIPL;
  ASSERT_TRUE(LocalPorts::Offered());
  ASSERT_FALSE(Orca::SessionActive());

  auto& system = Core::System::GetInstance();
  auto& timing = system.GetCoreTiming();
  std::optional<Orca::Profile> previous;
  if (const auto* active = Orca::ActiveProfile())
    previous = *active;
  Config::Init();
  Orca::Profile profile;
  profile.game_id = "RSBE01";
  Config::AddLayer(Orca::GenerateConfigLoader(profile));
  Orca::SetActiveProfile(profile);
  Core::DeclareAsCPUThread();
  Core::UpdateWantDeterminism(system, true);
  timing.Init();
  Common::ScopeGuard restore([&] {
    timing.Shutdown();
    Orca::SetActiveProfile(std::move(previous));
    Core::UpdateWantDeterminism(system);
    Core::UndeclareAsCPUThread();
    Config::Shutdown();
  });

  ASSERT_TRUE(Core::WantsDeterminism());
  ASSERT_TRUE(Config::Get(Config::MAIN_CUSTOM_RTC_ENABLE));
  const u32 pinned = Config::Get(Config::MAIN_CUSTOM_RTC_VALUE);
  ASSERT_EQ(pinned, 1735689600u);
  EXPECT_EQ(CEXIIPL::GetEmulatedTime(system, CEXIIPL::UNIX_EPOCH), pinned);
  timing.GetGlobals().global_timer = system.GetSystemTimers().GetTicksPerSecond();
  EXPECT_EQ(CEXIIPL::GetEmulatedTime(system, CEXIIPL::GC_EPOCH), pinned + 1 - CEXIIPL::GC_EPOCH);
}

TEST_F(OrcaLocalPortsEmbed, LeavesOtherLaunchesAlone)
{
  for (const char* key : {"OMC_POOL", "OMC_MESH", "OMC_HOST", "OMC_REPLAY", "ORCA_REPLAY_SOURCE"})
  {
    SCOPED_TRACE(key);
    const auto old = Orca::GetEnv(key);
    Common::ScopeGuard restore([&] { SetEnv(key, old); });
    SetEnv(key, "omc-0:test");
    EXPECT_FALSE(LocalPorts::Offered());
    EXPECT_FALSE(Orca::CanBootProfile());
    EXPECT_EQ(Orca::Status::OfferedCaps().find("localports"), std::string::npos);
  }
  ASSERT_FALSE(Rollback::LinkSession::Active());
  Rollback::LinkSession::Arm({});
  Common::ScopeGuard stop([] { Rollback::LinkSession::Stop(""); });
  EXPECT_FALSE(LocalPorts::Offered());
  EXPECT_FALSE(Orca::CanBootProfile());
}

TEST_F(OrcaLocalPortsEmbed, RoutesLocalAndRemotePadsBySlot)
{
  std::FILE* out = std::tmpfile();
  ASSERT_NE(out, nullptr);
  Common::ScopeGuard restore([&] {
    Orca::Status::SetOutput(nullptr);
    std::fclose(out);
  });
  Orca::Status::SetOutput(out);
  Orca::Status::SetAppCaps("broadcast localports broadcast-opts");
  ASSERT_TRUE(LocalPorts::Active());
  const auto line = PadsLine({PadJson(0, A), PadJson(1, A, "friend")});
  ASSERT_TRUE(Embed::TakePadsLine(line, m_options.from_environment, m_order));
  EXPECT_EQ(ReadAll(out), "orca seats 1=local:0 2=remote:friend 3=none 4=none\n");
  EXPECT_TRUE(Pressed(LocalPorts::Pad(0), PAD_BUTTON_A));
  EXPECT_TRUE(Pressed(LocalPorts::Pad(1), PAD_BUTTON_A));
}

TEST_F(OrcaLocalPortsEmbed, LeavesSessionPadsToYouGame)
{
  SetEnv("ORCA_SESSION", "1");
  EXPECT_FALSE(Embed::TakePadsLine(PadsLine({PadJson(0, A)}), m_options.from_environment, m_order));
  EXPECT_FALSE(LatestPad());
}

TEST_F(OrcaLocalPortsEmbed, KeepsSnapshotWhileCapsArePending)
{
  ASSERT_FALSE(LocalPorts::Active());
  const auto line = PadsLine({PadJson(1, A, "friend")});
  ASSERT_TRUE(Embed::TakePadsLine(line, m_options.from_environment, m_order));
  EXPECT_FALSE(LocalPorts::Pad(1));
  Orca::Status::SetAppCaps("localports");
  EXPECT_TRUE(Pressed(LocalPorts::Pad(1), PAD_BUTTON_A));
}

TEST_F(OrcaLocalPortsEmbed, LeavesHostedPoolPadsToYouGame)
{
  SetEnv("OMC_POOL", "omc-0:test");
  EXPECT_FALSE(Embed::TakePadsLine(PadsLine({PadJson(0, A)}), m_options.from_environment, m_order));
  EXPECT_FALSE(LatestPad());
}

TEST_F(OrcaLocalPortsEmbed, ProcessPriorityInEveryStdinMode)
{
  using namespace Orca::Status;
  Common::ScopeGuard reset([] {
    SetProcessPriorityAvailable(false);
    SetShortcutsAvailable(false);
    SetMenuClickAvailable(false);
  });
  SetProcessPriorityAvailable(true);
  SetShortcutsAvailable(true);
  SetMenuClickAvailable(true);
  EXPECT_EQ(OfferedCaps(),
            "broadcast shortcuts menuclick localports broadcast-opts process-priority");
  PrintCaps();
  SetEnv("ORCA_SESSION", "1");
  EXPECT_TRUE(OfferedCaps().ends_with(" process-priority"));
  SetEnv("ORCA_SESSION", "0");
  Orca::Bridge::SetWriter(nullptr);
  EXPECT_EQ(OfferedCaps(), "process-priority");
}

TEST_F(OrcaLocalPortsEmbed, OfflineMenuHookNeedsNoProfileAndExcludesSessions)
{
  auto& system = Core::System::GetInstance();
  const auto dir = File::CreateTempDir();
  ASSERT_FALSE(dir.empty());
  UICommon::SetUserDirectory(dir);
  Config::Init();
  SConfig::Init();
  Common::ScopeGuard cleanup([&] {
    SConfig::Shutdown();
    Config::Shutdown();
    File::DeleteDirRecursively(dir);
  });

  ASSERT_FALSE(Orca::ActiveProfile());
  ASSERT_TRUE(LocalPorts::Offered());
  EXPECT_FALSE(WatchOfflineMenus(system));  // No known scene addresses yet.

  // Supply only the running game's ID and revision, without a launcher profile.
  using IOS::ES::TMDHeader;
  std::vector<u8> metadata(sizeof(TMDHeader));
  std::memcpy(metadata.data() + offsetof(TMDHeader, title_id) + 4, "RSBE", 4);
  std::memcpy(metadata.data() + offsetof(TMDHeader, group_id), "01", 2);
  metadata[offsetof(TMDHeader, title_version) + 1] = 2;
  SConfig::GetInstance().SetRunningGameMetadata(IOS::ES::TMDReader(std::move(metadata)),
                                               DiscIO::Platform::WiiWAD);
  EXPECT_TRUE(WatchOfflineMenus(system));
  SetEnv("ORCA_SESSION", "1");
  EXPECT_FALSE(WatchOfflineMenus(system));
  SetEnv("ORCA_SESSION", "0");
  Orca::Bridge::SetWriter(nullptr);
  ASSERT_FALSE(LocalPorts::Offered());
  EXPECT_TRUE(WatchOfflineMenus(system));
}
