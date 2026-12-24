// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/UX/DialogInput.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <imgui.h>

#include "Common/Config/Config.h"
#include "Common/ScopeGuard.h"
#include "Core/Config/MainSettings.h"
#include "Core/HW/GCPad.h"
#include "Core/HW/GCPadEmu.h"
#include "Core/Host.h"
#ifdef ORCA_BRAWL_ONLINE
#include "Core/Orca/BrawlOnline/BoUi.h"
#endif
#include "Core/Orca/UX/Controllers.h"
#include "Core/Orca/UX/PadKeys.h"
#include "Core/Orca/UX/TextEntry.h"
#include "InputCommon/ControlReference/ControlReference.h"
#include "InputCommon/ControllerEmu/Control/Control.h"
#include "InputCommon/ControllerEmu/ControlGroup/ControlGroup.h"
#include "InputCommon/ControllerEmu/ControllerEmu.h"
#include "InputCommon/ControllerInterface/ControllerInterface.h"
#include "InputCommon/LocalInput.h"

namespace Orca::UX::DialogInput
{
namespace
{
// One controller's keys. A handful at most: a source and a seat, channel or port each.
struct Slot
{
  Source source;
  int index;
  PadKeys keys;
};
std::mutex s_lock;
std::vector<Slot> s_slots;  // guarded by s_lock

// Under s_lock.
Slot* Find(Source source, int index)
{
  const auto it = std::ranges::find_if(
      s_slots, [&](const Slot& slot) { return slot.source == source && slot.index == index; });
  return it == s_slots.end() ? nullptr : &*it;
}

// Under s_lock.
PadKeys& KeysOf(Source source, int index)
{
  if (Slot* slot = Find(source, index))
    return slot->keys;
  return s_slots.emplace_back(Slot{source, index, PadKeys{}}).keys;
}

static_assert(EVERY_BUTTON == PadKeys::ALL_BUTTONS);
static_assert((PadKeys::STICK & (EVERY_BUTTON | PAD_USE_ORIGIN | PAD_GET_ORIGIN | PAD_ERR_STATUS)) ==
              0);

using Device = ciface::Core::Device;
using Binding = std::pair<const Device*, const Device::Input*>;

bool IsGamepad(const Device& device)
{
  constexpr std::string_view SOURCES[] = {"SDL", "XInput", "WGInput"};
  return std::ranges::find(SOURCES, device.GetSource()) != std::end(SOURCES);
}

// Every gamepad ControllerInterface names in the standard layout, as one pad.
GCPadStatus Gamepads(const ciface::Core::DeviceContainer& devices, const std::vector<Binding>& mapped)
{
  constexpr std::pair<std::string_view, u16> BUTTONS[] = {
      {"Button A", PAD_BUTTON_A},  {"Button X", PAD_BUTTON_B},   {"Button B", PAD_BUTTON_B},
      {"Pad N", PAD_BUTTON_UP},    {"Pad S", PAD_BUTTON_DOWN},   {"Pad W", PAD_BUTTON_LEFT},
      {"Pad E", PAD_BUTTON_RIGHT},
  };
  GCPadStatus pad = NeutralPad();
  double x = 0, y = 0;
  for (const auto& device : devices.GetAllDevices())
  {
    if (!IsGamepad(*device))
      continue;
    // On a Nintendo layout the east button can be mapped to GC A. Never also send B for it.
    const bool bound = std::ranges::find(mapped, device.get(), &Binding::first) != mapped.end();
    for (const auto& [name, button] : BUTTONS)
    {
      if (bound && (button == PAD_BUTTON_A || button == PAD_BUTTON_B))
        continue;
      const auto* const input = device->FindInput(name);
      // Keep directional navigation unless that direction itself is bound to a button.
      if (input && std::ranges::find(mapped, input, &Binding::second) == mapped.end() &&
          input->GetState() > 0.5)
        pad.button |= button;
    }
    const auto axis = [&](std::string_view name) {
      const auto* const input = device->FindInput(name);
      return input ? std::clamp(static_cast<double>(input->GetState()), 0.0, 1.0) : 0.0;
    };
    // The stick pushed furthest, whichever pad it is on.
    const double dx = axis("Left X+") - axis("Left X-");
    const double dy = axis("Left Y+") - axis("Left Y-");
    if (std::abs(dx) > std::abs(x))
      x = dx;
    if (std::abs(dy) > std::abs(y))
      y = dy;
  }
  const auto stick = [](int centre, double value) {
    return static_cast<u8>(std::clamp<long>(std::lround(centre + value * 127), 0, 255));
  };
  pad.stickX = stick(GCPadStatus::MAIN_STICK_CENTER_X, x);
  pad.stickY = stick(GCPadStatus::MAIN_STICK_CENTER_Y, y);
  return pad;
}

u16 SamplePad(Source source, int index, const GCPadStatus& pad, bool send, bool return_down)
{
  // Read once: a screen closing between here and the caller's use still hides what it pressed.
  const bool captured = TextEntry::PadCaptured();
#ifdef ORCA_BRAWL_ONLINE
  // Brawl Online's chat box holds the keyboard as a text box, not a screen with items: a pad's A
  // would send what is typed. It gets no pad keys, as UX/ControllerSource.h has it for the app's.
  if (captured && BoMode::ChatHoldsKeyboard())
    send = false;
#endif
  PadKeys::Step step;
  u16 down = pad.button;
  {
    std::lock_guard lock(s_lock);
    PadKeys& keys = KeysOf(source, index);
    down |= keys.Buttons();
    step = keys.Next(pad, captured);
  }
  if (send)
  {
    for (const TextEntry::Key key : step.keys)
    {
      if (key != TextEntry::Key::Enter || !return_down)
        TextEntry::PressFromPad(key, step.released, step.from_centre);
    }
  }
  // After the new presses, which are judged by what was down before them.
  if (down & PAD_BUTTON_A)
    TextEntry::HeldOnPad(TextEntry::Key::Enter);
  if (down & PAD_BUTTON_B)
    TextEntry::HeldOnPad(TextEntry::Key::Escape);
  return captured ? EVERY_BUTTON : step.hidden;
}
}  // namespace

u16 Sample(Source source, int index, const GCPadStatus& pad, bool send)
{
  return SamplePad(source, index, pad, send, false);
}

u16 Sample(Source source, int index, const StandardInput& input, bool send)
{
  return SamplePad(source, index, input.pad, send, input.return_down);
}

GCPadStatus ForGame(GCPadStatus pad, u16 hidden)
{
  if ((hidden & EVERY_BUTTON) == EVERY_BUTTON)
  {
    const bool connected = pad.isConnected;
    pad = NeutralPad();
    pad.isConnected = connected;
    return pad;
  }
  pad.button &= static_cast<u16>(~hidden);
  if (hidden & PadKeys::STICK)
  {
    pad.stickX = GCPadStatus::MAIN_STICK_CENTER_X;
    pad.stickY = GCPadStatus::MAIN_STICK_CENTER_Y;
  }
  return pad;
}

GCPadStatus Filter(Source source, int index, GCPadStatus pad, bool send)
{
  return ForGame(pad, Sample(source, index, pad, send));
}

u16 Hidden(Source source, int index)
{
  if (TextEntry::PadCaptured())
    return EVERY_BUTTON;
  std::lock_guard lock(s_lock);
  const Slot* const slot = Find(source, index);
  return slot ? slot->keys.Hidden() : 0;
}

bool Wanted(Source source, int index)
{
  if (TextEntry::PadCaptured())
    return true;
  std::lock_guard lock(s_lock);
  const Slot* const slot = Find(source, index);
  return slot && (slot->keys.Open() || slot->keys.Hidden() != 0);
}

bool InFront()
{
  return Host_RendererHasFocus() || InputCommon::VirtualPadOnly() ||
         Config::Get(Config::MAIN_INPUT_BACKGROUND_INPUT);
}

namespace
{
struct Mapping
{
  std::vector<Binding> bindings;
  u16 pressed = 0;
  bool return_down = false;
};

Mapping ReadMapping(const ControllerEmu::ControlGroup& buttons, bool allow_keyboard)
{
  const auto lock = ControllerEmu::EmulatedController::GetStateLock();
  // TextEntry closes the thread-local gate for emulated devices. Restore it before any game read.
  const bool gate = ControlReference::GetInputGate();
  const Common::ScopeGuard restore([gate] { ControlReference::SetInputGate(gate); });
  ControlReference::SetInputGate(true);
  Mapping mapping;
  for (const auto& c : buttons.controls)
  {
    // Even while typing, respect a gamepad's layout. Never turn typed letters into actions.
    bool gamepad_only = c->control_ref->BoundCount() != 0;
    c->control_ref->VisitInputs([&](const Device& device, const Device::Input& input) {
      mapping.bindings.emplace_back(&device, &input);
      if (!allow_keyboard && !IsGamepad(device))
        gamepad_only = false;
      if (allow_keyboard && c->name == GCPad::A_BUTTON && input.GetShortcutKey() == "Enter" &&
          input.GetState() > 0.5)
        mapping.return_down = true;
    });
    if (!allow_keyboard && !gamepad_only)
      continue;
    // A confirms and B cancels, as on a gamepad: a keyboard player's GameCube B (Z by default)
    // must cancel a search too, not only Escape (quality-lead's .37q walk, 12-15).
    if (c->name == GCPad::A_BUTTON && c->template GetState<bool>())
      mapping.pressed |= PAD_BUTTON_A;
    else if (c->name == GCPad::B_BUTTON && c->template GetState<bool>())
      mapping.pressed |= PAD_BUTTON_B;
  }
  return mapping;
}
}  // namespace

u16 MappedButtons(const ControllerEmu::ControlGroup& buttons)
{
  return ReadMapping(buttons, true).pressed;
}

StandardInput StandardPad(int port, const ControllerEmu::ControlGroup* buttons,
                          const ciface::Core::DeviceContainer& devices, bool allow_keyboard)
{
  const Mapping mapping = buttons ? ReadMapping(*buttons, allow_keyboard) : Mapping{};
  GCPadStatus pad = port == 0 ? Gamepads(devices, mapping.bindings) : NeutralPad();
  pad.button |= mapping.pressed;
  return {pad, mapping.return_down};
}

StandardInput StandardPad(int port)
{
  // The mapping may be the keyboard: its letters type into a field, and it presses nothing for
  // another window.
  const ControllerEmu::ControlGroup* buttons = nullptr;
  if (port >= 0 && port < 4 && Pad::IsInitialized())
    buttons = Pad::GetGroup(port, PadGroup::Buttons);
  return StandardPad(port, buttons, g_controller_interface,
                     Host_RendererHasFocus() && !TextEntry::Typing());
}

Pointer PointerOn(float x0, float y0, float x1, float y1)
{
  if (!ImGui::GetCurrentContext() || !ImGui::IsMouseHoveringRect(ImVec2(x0, y0), ImVec2(x1, y1)))
    return Pointer::None;
  if (ImGui::IsMouseClicked(ImGuiMouseButton_Left))
    return Pointer::Click;
  const ImGuiIO& io = ImGui::GetIO();
  if (ImGui::IsMousePosValid() && (io.MouseDelta.x != 0 || io.MouseDelta.y != 0))
    return Pointer::Hover;
  return Pointer::None;
}

void ResetForTest()
{
  std::lock_guard lock(s_lock);
  s_slots.clear();
  TextEntry::ForgetPressesForTest();
}
}  // namespace Orca::UX::DialogInput
