// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <memory>
#include <optional>

#include "Common/Config/Config.h"
#include "Core/Config/MainSettings.h"
#include "Core/HW/SI/SI_Device.h"

namespace Omc
{
// A menu match borrows P3/P4 for one attempt. Restore the exact Netplay overrides,
// including absent keys, without changing the player's base layer or a newer boot.
class TeamPads
{
public:
  explicit TeamPads(const std::shared_ptr<Config::Layer>& layer) : m_layer(layer)
  {
    if (!layer || layer->GetLayer() != Config::LayerType::Netplay)
    {
      m_layer.reset();
      return;
    }
    bool changed = false;
    for (int port : {2, 3})
    {
      const auto& info = Config::GetInfoForSIDevice(port);
      m_saved[port - 2] = layer->Get<SerialInterface::SIDevices>(info.GetLocation());
      changed |= layer->Set(info, SerialInterface::SIDEVICE_GC_CONTROLLER);
    }
    if (changed)
      Config::OnConfigChanged();
  }

  TeamPads(const TeamPads&) = delete;
  TeamPads& operator=(const TeamPads&) = delete;
  bool Active() const { return !m_layer.expired(); }

  ~TeamPads()
  {
    const auto layer = m_layer.lock();
    if (!layer)
      return;
    bool changed = false;
    for (int port : {2, 3})
    {
      const auto& info = Config::GetInfoForSIDevice(port);
      const auto saved = m_saved[port - 2];
      if (layer->Get(info) == SerialInterface::SIDEVICE_GC_CONTROLLER)
        changed |= saved ? layer->Set(info, *saved) : layer->DeleteKey(info.GetLocation());
    }
    if (changed)
      Config::OnConfigChanged();
  }

private:
  std::weak_ptr<Config::Layer> m_layer;
  std::array<std::optional<SerialInterface::SIDevices>, 2> m_saved;
};
}  // namespace Omc
