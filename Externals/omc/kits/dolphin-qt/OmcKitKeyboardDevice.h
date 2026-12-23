// Windows keyboard and mouse for the embedded Qt game window.
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "DolphinQt/Host.h"
#include "InputCommon/ControllerInterface/CoreDevice.h"
#include "InputCommon/ControllerInterface/DInput/DInput8.h"
#include "OmcKitKeyboard.h"

namespace OmcKitQt::detail
{
// A combined DirectInput device may be absent (mouse creation failed), or
// present but unable to read keys delivered to the embedded window. Keep one
// device under the original name so all of Dolphin's bindings still apply.
class EmbedKeyboard final : public ciface::Core::Device
{
  class ControlInput final : public Input
  {
  public:
    ControlInput(std::string name, Input* native, const std::atomic<bool>* down)
        : m_name(std::move(name)), m_native(native), m_down(down) {}
    std::string GetName() const override { return m_name; }
    bool IsDetectable() const override { return !m_native || m_native->IsDetectable(); }
    bool IsHidden() const override { return m_native && m_native->IsHidden(); }
    bool IsMatchingName(std::string_view name) const override
    {
      return m_native ? m_native->IsMatchingName(name) : name == m_name;
    }
    ControlState GetState() const override
    {
      if (!m_down)
        return m_native->GetState();  // mouse
      const bool pressed = m_down->load(std::memory_order_relaxed) ||
                           (m_native && m_native->GetState() != 0);
      return pressed && Host::GetInstance()->GetRenderFocus();
    }

  private:
    const std::string m_name;
    Input* const m_native;
    const std::atomic<bool>* const m_down;
  };

public:
  explicit EmbedKeyboard(std::shared_ptr<Device> native) : m_native(std::move(native))
  {
    static constexpr struct
    {
      unsigned char scan;
      const char* name;
    } keys[] = {
#include "InputCommon/ControllerInterface/DInput/NamedKeys.h"
    };
    for (const auto& [scan, name] : keys)
      AddInput(new ControlInput(name, m_native ? m_native->FindInput(name) : nullptr,
                                &keys_down.Key(scan)));
    AddCombinedInput("Alt", {"LMENU", "RMENU"});
    AddCombinedInput("Shift", {"LSHIFT", "RSHIFT"});
    AddCombinedInput("Ctrl", {"LCONTROL", "RCONTROL"});
    if (m_native)
    {
      // The mouse shares the device. Keep its buttons, axes and cursor.
      for (auto* input : m_native->Inputs())
        if (!FindInput(input->GetName()))
          AddInput(new ControlInput(input->GetName(), input, nullptr));
    }
  }

  ciface::Core::DeviceRemoval UpdateInput() override
  {
    return m_native ? m_native->UpdateInput() : ciface::Core::DeviceRemoval::Keep;
  }
  std::string GetName() const override { return "Keyboard Mouse"; }
  std::string GetSource() const override { return "DInput"; }
  bool IsVirtualDevice() const override { return true; }
  // Forks with in-game text chat use this optional method to suppress shortcuts.
  bool IsKeyboardAndMouse() const { return true; }
  int GetSortPriority() const override { return DEFAULT_DEVICE_SORT_PRIORITY; }
  bool HasNativeDevice() const { return m_native != nullptr; }

  Keyboard keys_down;

private:
  const std::shared_ptr<Device> m_native;
};

// Register once per ControllerInterface population. Holding the population
// lock defers device-change callbacks until port bindings can resolve ID 0.
template <typename Interface>
void EnsureKeyboard(Interface& devices, std::weak_ptr<EmbedKeyboard>& installed,
                    bool simulate_missing = false)
{
  const ciface::Core::DeviceQualifier keyboard{"DInput", 0, "Keyboard Mouse"};
  if (!devices.IsInit())
    return;
  if (auto current = installed.lock(); current && current == devices.FindDevice(keyboard))
    return;
  devices.PlatformPopulateDevices([&] {
    auto native = devices.FindDevice(keyboard);
    auto device = std::make_shared<EmbedKeyboard>(simulate_missing ? nullptr : native);
    if (native)
      devices.RemoveDevice([&](const auto* d) { return d == native.get(); });
    if (devices.AddDevice(device))
      installed = device;
    else if (native)
      devices.AddDevice(native);
  });
}
}  // namespace OmcKitQt::detail
