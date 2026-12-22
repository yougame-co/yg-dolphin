// Optional SI hook for forks with Dolphin's CurrentRun configuration layer.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <chrono>
#include <optional>

#include "Common/Config/Config.h"
#include "Core/Config/MainSettings.h"
#include "Core/HW/SI/SI_Device.h"
#include "InputCommon/GCAdapter.h"
#include "OmcKit.h"
#include "OmcKitFind.h"

namespace OmcKit
{
namespace detail
{
uint8_t RemoteSeatMask();
}

// Call first in SerialInterfaceManager::UpdateDevices. An empty Wii U adapter
// slot is never polled. Start the swap at search time, before the pick screen.
inline void LeasePorts(uint8_t mask, std::chrono::steady_clock::time_point now)
{
  using namespace SerialInterface;
  constexpr auto layer = Config::LayerType::CurrentRun;
  struct Lease
  {
    std::optional<SIDevices> previous;
    std::chrono::steady_clock::time_point last;
  };
  static std::optional<Lease> leases[4];
  for (int port = 0; port < 4; ++port)
  {
    auto& lease = leases[port];
    if (!lease && !(mask & (1u << port)))
      continue;
    const auto& info = Config::GetInfoForSIDevice(port);
    const SIDevices device = Config::Get(info);
    if (lease && (Config::GetActiveLayerForConfig(info) != layer || device != SIDEVICE_GC_CONTROLLER))
      lease.reset();  // the run ended or someone changed the device
    if (mask & (1u << port))
    {
      if (lease)
      {
        lease->last = now;
        continue;
      }
      if (device != SIDEVICE_NONE &&
          (device != SIDEVICE_WIIU_ADAPTER || GCAdapter::DeviceConnected(port)))
        continue;
      lease = Lease{Config::GetLayer(layer)->Get<SIDevices>(info.GetLocation()), now};
      Config::SetCurrent(info, SIDEVICE_GC_CONTROLLER);
    }
    else if (lease && (mask || now - lease->last >= std::chrono::seconds(3)))
    {
      if (lease->previous)
        Config::SetCurrent(info, *lease->previous);
      else
        Config::DeleteKey(layer, info);
      lease.reset();
    }
  }
}
inline void SeatPorts(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now())
{
  LeasePorts(detail::RemoteSeatMask(), now);
}
inline void SeatPortsIfAttached()
{
  if (Attached())
    SeatPorts();
}
}  // namespace OmcKit
