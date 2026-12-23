// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <thread>

#include <gtest/gtest.h>

#include "Common/Config/Config.h"
#include "Core/Boot/Boot.h"
#include "Core/Config/NetplaySettings.h"
#include "Core/NetPlayClient.h"
#include "Core/NetPlayServer.h"
#include "Core/Orca/Netplay.h"

namespace Orca::Netplay
{
class TestUI final : public NetPlay::NetPlayUI
{
public:
  explicit TestUI(bool host) : m_host(host) {}
  std::atomic<u32> buffer{0};

  void BootGame(const std::string&, std::unique_ptr<BootSessionData>) override {}
  void StopGame() override {}
  bool IsHosting() const override { return m_host; }
  void Update() override {}
  void AppendChat(const std::string& message) override { ADD_FAILURE() << message; }
  void OnMsgChangeGame(const NetPlay::SyncIdentifier&, const std::string&) override {}
  void OnMsgChangeGBARom(int, const NetPlay::GBAConfig&) override {}
  void OnMsgStartGame() override {}
  void OnMsgStopGame() override {}
  void OnMsgPowerButton() override {}
  void OnPlayerConnect(const std::string&) override {}
  void OnPlayerDisconnect(const std::string&) override {}
  void OnPadBufferChanged(u32 size) override { buffer = size; }
  void OnHostInputAuthorityChanged(bool) override {}
  void OnDesync(u32, const std::string&) override {}
  void OnConnectionLost() override { ADD_FAILURE() << "Connection lost"; }
  void OnConnectionError(const std::string& message) override { ADD_FAILURE() << message; }
  void OnTraversalError(Common::TraversalClient::FailureReason) override {}
  void OnTraversalStateChanged(Common::TraversalClient::State) override {}
  void OnGameStartAborted() override {}
  void OnGolferChanged(bool, const std::string&) override {}
  void OnTtlDetermined(u8) override {}
  bool IsRecording() override { return false; }
  std::shared_ptr<const UICommon::GameFile>
  FindGameFile(const NetPlay::SyncIdentifier&, NetPlay::SyncIdentifierComparison* found) override
  {
    if (found)
      *found = NetPlay::SyncIdentifierComparison::Unknown;
    return {};
  }
  std::string FindGBARomPath(const std::array<u8, 20>&, std::string_view, int) override
  {
    return {};
  }
  void ShowGameDigestDialog(const std::string&) override {}
  void SetGameDigestProgress(int, int) override {}
  void SetGameDigestResult(int, const std::string&) override {}
  void AbortGameDigest() override {}
  void OnIndexAdded(bool, std::string) override {}
  void OnIndexRefreshFailed(std::string) override {}
  void ShowChunkedProgressDialog(const std::string&, u64, std::span<const int>) override {}
  void HideChunkedProgressDialog() override {}
  void SetChunkedProgress(int, u64) override {}
  void SetHostWiiSyncData(std::vector<u64>, std::string) override {}

private:
  bool m_host;
};

class OrcaNetplayInProcess : public testing::Test
{
protected:
  void SetUp() override
  {
    // Active() caches the mode for the process. CTest runs these cases separately.
    if (!Active())
      GTEST_SKIP() << "Run this suite with ORCA_NETPLAY=1";
    Config::Init();
    Config::SetCurrent(Config::NETPLAY_ENABLE_QOS, true);
  }

  void TearDown() override
  {
    if (Active())
    {
      Config::Shutdown();
      enet_deinitialize();  // NetPlayServer initializes ENet.
    }
  }

  static bool Until(auto ready)
  {
    using namespace std::chrono_literals;
    const auto end = std::chrono::steady_clock::now() + 3s;
    while (!ready())
    {
      if (std::chrono::steady_clock::now() >= end)
        return false;
      std::this_thread::sleep_for(1ms);
    }
    return true;
  }

  TestUI host_ui{true};
  TestUI friend_ui{false};
};
}  // namespace Orca::Netplay
