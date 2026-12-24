// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <chrono>
#include <future>
#include <string_view>
#include <thread>

#include <enet_inprocess.h>
#include <gtest/gtest.h>

#include "Common/ENet.h"
#include "Core/Config/NetplaySettings.h"
#include "Core/NetPlayCommon.h"

namespace
{
using namespace std::chrono_literals;
using namespace std::string_view_literals;

class OrcaNetplayChannel : public testing::Test
{
protected:
  void SetUp() override
  {
    ASSERT_EQ(enet_initialize(), 0);
    host.reset(ENetInProcess::CreateHost(0, 1, 1));
    ASSERT_NE(host, nullptr);
    sender = ENetInProcess::CreateSocket(&source);
    ASSERT_NE(sender, ENET_SOCKET_NULL);
  }

  void TearDown() override
  {
    if (sender != ENET_SOCKET_NULL)
      enet_socket_destroy(sender);
    host.reset();
    enet_deinitialize();
  }

  Common::ENet::ENetHostPtr host;
  ENetAddress source{};
  ENetSocket sender = ENET_SOCKET_NULL;
};

ENetBuffer Buffer(void* data, size_t size)
{
  ENetBuffer buffer{};
  buffer.data = data;
  buffer.dataLength = size;
  return buffer;
}

TEST_F(OrcaNetplayChannel, DatagramOrderBoundariesAndSenders)
{
  char data[] = "ab\0cd";
  ENetBuffer parts[]{Buffer(data, 2), Buffer(data + 2, 3)};
  EXPECT_EQ(enet_socket_send(sender, &host->address, parts, 2), 5);
  EXPECT_EQ(enet_socket_send(host->socket, &host->address, parts, 1), 2);
  data[0] = 'x';

  char bytes[10]{};
  ENetBuffer out[]{Buffer(bytes, 1), Buffer(bytes + 1, 9)};
  ENetAddress from{};
  ASSERT_EQ(enet_socket_receive(host->socket, &from, out, 2), 5);
  EXPECT_EQ(std::string_view(bytes, 5), "ab\0cd"sv);
  EXPECT_EQ(from.host, source.host);
  EXPECT_EQ(from.port, source.port);
  EXPECT_NE(from.port, host->address.port);
  ASSERT_EQ(enet_socket_receive(host->socket, &from, out, 2), 2);
  EXPECT_EQ(std::string_view(bytes, 2), "ab"sv);
  EXPECT_EQ(from.port, host->address.port);
  EXPECT_EQ(enet_socket_receive(host->socket, &from, out, 2), 0);
}

TEST_F(OrcaNetplayChannel, ShortReceiveDropsRemainder)
{
  char data[] = "abc";
  auto packet = Buffer(data, 3);
  auto one = Buffer(data, 1);
  ASSERT_EQ(enet_socket_send(sender, &host->address, &packet, 1), 3);
  EXPECT_EQ(enet_socket_receive(host->socket, nullptr, &one, 1), -2);
  EXPECT_EQ(enet_socket_receive(host->socket, nullptr, &packet, 1), 0);
}

TEST_F(OrcaNetplayChannel, WaitTimesOutAndWakeupInterruptsService)
{
  enet_uint32 condition = ENET_SOCKET_WAIT_RECEIVE;
  auto start = std::chrono::steady_clock::now();
  EXPECT_EQ(enet_socket_wait(host->socket, &condition, 20), 0);
  EXPECT_EQ(condition, enet_uint32(ENET_SOCKET_WAIT_NONE));
  EXPECT_GE(std::chrono::steady_clock::now() - start, 15ms);

  host->intercept = Common::ENet::InterceptCallback;
  ENetEvent event{};
  auto waiting = std::async(std::launch::async,
                            [&] { return enet_host_service(host.get(), &event, 3000); });
  EXPECT_EQ(waiting.wait_for(10ms), std::future_status::timeout);
  start = std::chrono::steady_clock::now();
  Common::ENet::WakeupThread(host.get());
  EXPECT_EQ(waiting.get(), 1);
  EXPECT_LT(std::chrono::steady_clock::now() - start, 250ms);
  EXPECT_EQ(static_cast<int>(event.type), Common::ENet::SKIPPABLE_EVENT);
}

TEST_F(OrcaNetplayChannel, FullQueueDropsDataButWakesServiceBeforeDraining)
{
  std::array<char, 4096> data{};
  auto buffer = Buffer(data.data(), data.size());
  for (int i = 0; i < 1024; ++i)
    ASSERT_EQ(enet_socket_send(sender, &host->address, &buffer, 1), 4096);
  auto extra = Buffer(data.data(), 1);
  EXPECT_EQ(enet_socket_send(sender, &host->address, &extra, 1), 1);

  host->intercept = Common::ENet::InterceptCallback;
  Common::ENet::WakeupThread(host.get());
  Common::ENet::WakeupThread(host.get());
  auto waiting = std::async(std::launch::async, [&] {
    enet_uint32 condition = ENET_SOCKET_WAIT_RECEIVE;
    EXPECT_EQ(enet_socket_wait(host->socket, &condition, 3000), 0);
    EXPECT_EQ(condition, enet_uint32(ENET_SOCKET_WAIT_RECEIVE));
    ENetEvent event{};
    EXPECT_EQ(enet_host_service(host.get(), &event, 3000), 1);
    EXPECT_EQ(static_cast<int>(event.type), Common::ENet::SKIPPABLE_EVENT);
  });
  EXPECT_EQ(waiting.wait_for(250ms), std::future_status::ready);
  waiting.get();
  EXPECT_EQ(host->receivedAddress.port, host->address.port);

  // Both wakes coalesced. All 4 MiB are intact and the ordinary extra byte was dropped.
  for (int i = 0; i < 1024; ++i)
    ASSERT_EQ(enet_socket_receive(host->socket, nullptr, &buffer, 1), 4096);
  EXPECT_EQ(enet_socket_receive(host->socket, nullptr, &buffer, 1), 0);
  EXPECT_EQ(enet_socket_send(sender, &host->address, &extra, 1), 1);
  EXPECT_EQ(enet_socket_receive(host->socket, nullptr, &buffer, 1), 1);
}

TEST_F(OrcaNetplayChannel, CloseWakesWaiterAndRebindStartsEmpty)
{
  const auto old = host->socket;
  const auto port = host->address.port;
  EXPECT_EQ(ENetInProcess::CreateHost(port, 1, 1), nullptr);
  auto waiting = std::async(std::launch::async, [old] {
    enet_uint32 condition = ENET_SOCKET_WAIT_RECEIVE;
    return enet_socket_wait(old, &condition, 3000);
  });
  EXPECT_EQ(waiting.wait_for(20ms), std::future_status::timeout);
  host.reset();
  EXPECT_EQ(waiting.wait_for(250ms), std::future_status::ready);
  EXPECT_EQ(waiting.get(), -1);
  for (int run = 0; run < 2; ++run)
  {
    host.reset(ENetInProcess::CreateHost(port, 1, 1));
    ASSERT_NE(host, nullptr);
    enet_uint32 condition = ENET_SOCKET_WAIT_RECEIVE;
    EXPECT_EQ(enet_socket_wait(host->socket, &condition, 0), 0);
    EXPECT_EQ(condition, enet_uint32(ENET_SOCKET_WAIT_NONE));
    Common::ENet::WakeupThread(host.get());
    condition = ENET_SOCKET_WAIT_RECEIVE;
    EXPECT_EQ(enet_socket_wait(host->socket, &condition, 0), 0);
    EXPECT_EQ(condition, enet_uint32(ENET_SOCKET_WAIT_RECEIVE));
    host.reset();
  }
}

TEST_F(OrcaNetplayChannel, ConfigResetCannotEnableQoSForVirtualPorts)
{
  // Only query the policy. No OS socket or QoS session is needed.
  constexpr ENetSocket native = 0;
  Config::Init();
  Config::SetCurrent(Config::NETPLAY_ENABLE_QOS, false);
  EXPECT_FALSE(NetPlay::ShouldUseQoS(native));
  Config::ClearCurrentRunLayer();
  Config::RemoveLayer(Config::LayerType::Netplay);
  EXPECT_TRUE(NetPlay::ShouldUseQoS(native));
  EXPECT_FALSE(NetPlay::ShouldUseQoS(host->socket));
  EXPECT_FALSE(NetPlay::ShouldUseQoS(sender));
  Config::Shutdown();
}

TEST_F(OrcaNetplayChannel, RealSocketsRemainIndependent)
{
  const auto local = ENetInProcess::Address(0);
  Common::ENet::ENetHostPtr real(enet_host_create(&local, 1, 1, 0, 0));
  ASSERT_NE(real, nullptr);
  ASSERT_NE(real->address.port, 0);
  Common::ENet::ENetHostPtr same_port(ENetInProcess::CreateHost(real->address.port, 1, 1));
  ASSERT_NE(same_port, nullptr);
  real->intercept = Common::ENet::InterceptCallback;
  Common::ENet::WakeupThread(real.get());
  ENetEvent event{};
  EXPECT_EQ(enet_host_service(real.get(), &event, 1000), 1);
  EXPECT_EQ(static_cast<int>(event.type), Common::ENet::SKIPPABLE_EVENT);
  enet_uint32 condition = ENET_SOCKET_WAIT_RECEIVE;
  EXPECT_EQ(enet_socket_wait(same_port->socket, &condition, 0), 0);
  EXPECT_EQ(condition, enet_uint32(ENET_SOCKET_WAIT_NONE));
}
}  // namespace
