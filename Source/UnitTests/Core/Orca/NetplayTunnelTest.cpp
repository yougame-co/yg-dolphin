// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <future>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "Core/Orca/NetplayTunnel.h"
#include "NetplayTestUI.h"

namespace Orca::Netplay
{
namespace
{
// Only the room hop is simulated. Both drivers use their actual tunnels, including
// the hold while the game stops, and Dolphin does the handshakes and roster updates.
struct Room
{
  int seat;
  Room* other;
  std::mutex mutex;
  std::vector<std::pair<int, std::string>> inbox;
  std::atomic<unsigned> received{0};

  void SendNetplay(int to, std::string_view data)
  {
    ASSERT_EQ(to, other->seat);
    std::lock_guard lock(other->mutex);
    other->inbox.emplace_back(seat, data);
  }

  auto TakeNetplay()
  {
    std::lock_guard lock(mutex);
    received += static_cast<unsigned>(inbox.size());
    return std::exchange(inbox, {});
  }

  bool NetplayDirect(int) const { return false; }
};

TEST_F(OrcaNetplayInProcess, FriendJoinsWhilePlayingLeavesAndReturns)
{
  const auto local = NetPlay::NetTraversalConfig::InProcess();
  NetPlay::NetPlayServer server(0, false, &host_ui, local);
  ASSERT_TRUE(server.is_connected);
  NetPlay::NetPlayClient host("", server.GetPort(), &host_ui, "Host", local);
  ASSERT_TRUE(host.IsConnected());

  auto home = std::make_shared<Room>();
  auto away = std::make_shared<Room>();
  home->seat = 0;
  away->seat = 2;
  home->other = away.get();
  away->other = home.get();
  Tunnel host_tunnel(home, true, server.GetPort(), -1);
  ASSERT_TRUE(host_tunnel.Ok());
  u16 port = 0;
  for (u32 round = 0; round < 2; ++round)
  {
    host_tunnel.HoldNewSeats(true);
    Tunnel joiner(away, false, 0, home->seat);
    ASSERT_TRUE(joiner.Ok());
    const auto before = home->received.load();
    auto connecting = std::async(std::launch::async, [&] {
      return std::make_unique<NetPlay::NetPlayClient>("", joiner.StandInPort(), &friend_ui,
                                                      "Friend", local);
    });
    ASSERT_TRUE(Until([&] { return home->received > before; }));
    EXPECT_EQ(connecting.wait_for(std::chrono::milliseconds(30)), std::future_status::timeout);
    EXPECT_EQ(host.GetPlayers().size(), 1u);
    host_tunnel.HoldNewSeats(false);
    auto guest = connecting.get();
    ASSERT_TRUE(guest->IsConnected());
    ASSERT_TRUE(Until([&] {
      return host.GetPlayers().size() == 2 && guest->GetPlayers().size() == 2;
    }));

    const auto seats = host_tunnel.Seats();
    ASSERT_EQ(seats.size(), 1u);
    const auto& [seat, proxy, last] = seats.front();
    EXPECT_EQ(seat, away->seat);
    EXPECT_NE(proxy, 0);
    EXPECT_GT(last.time_since_epoch().count(), 0);
    if (round)
      EXPECT_EQ(proxy, port);
    port = proxy;
    server.AdjustPadBufferSize(7 + round);
    EXPECT_TRUE(Until([&] { return friend_ui.buffer == 7 + round; }));
    guest.reset();
    ASSERT_TRUE(Until([&] { return host.GetPlayers().size() == 1; }));
  }
}
}  // namespace
}  // namespace Orca::Netplay
