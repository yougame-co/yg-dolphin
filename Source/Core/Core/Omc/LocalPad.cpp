// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/LocalPad.h"

#ifdef ORCA_BRAWL_ONLINE
#include "Core/Orca/BrawlOnline/ProtoHooks.h"
#endif

#include <algorithm>
#include <cstdlib>
#include <string_view>
#include <utility>

#include "Common/Config/Config.h"
#include "Common/ScopeGuard.h"
#include "Core/Config/MainSettings.h"
#include "Core/Core.h"
#include "Core/HW/GCPad.h"
#include "Core/HW/GCPadEmu.h"
#include "Core/HW/SI/SI.h"
#include "Core/HW/SI/SI_Device.h"
#include "Core/Host.h"
#include "Core/Omc/JoinPanel.h"
#include "Core/Omc/MenuCombo.h"
#include "Core/Omc/Peers.h"
#include "Core/Omc/YouGameMatch.h"
#include "Core/Orca/Session/Events.h"
#include "Core/Orca/UX/ControllerSource.h"
#include "Core/Orca/UX/OrbCombo.h"
#include "Core/Orca/UX/PadKeys.h"
#include "Core/Orca/UX/TextEntry.h"
#include "Core/Rollback/Harness.h"
#include "InputCommon/ControlReference/ControlReference.h"
#include "InputCommon/ControllerEmu/Control/Control.h"
#include "InputCommon/ControllerEmu/ControlGroup/ControlGroup.h"
#include "InputCommon/ControllerEmu/ControllerEmu.h"
#include "InputCommon/ControllerInterface/ControllerInterface.h"
#include "InputCommon/GCAdapter.h"
#include "InputCommon/GCPadStatus.h"
#ifdef ORCA_BRAWL_ONLINE
#include "InputCommon/InputConfig.h"
#endif
#include "InputCommon/LocalInput.h"
#include "omc/brawl_pplus0.h"
#include "omc/udp.h"

namespace Omc
{
static_assert(PAD_BYTES == OMC_BPP0_PAD_BYTES);

int AdapterSeats::Channel(int seat, unsigned connected)
{
  if (seat < 0 || seat >= static_cast<int>(m_channels.size()))
    return -1;
  for (int& assigned : m_channels)
  {
    if (assigned >= 0)
      continue;
    for (int i = 0; i < SerialInterface::MAX_SI_CHANNELS; ++i)
    {
      if ((connected & (1u << i)) && std::ranges::find(m_channels, i) == m_channels.end())
      {
        assigned = i;
        break;
      }
    }
  }
  return m_channels[seat];
}

namespace
{
// CPU thread only. Other modes keep their original first-connected selection.
std::optional<AdapterSeats> s_mesh_adapter;

bool ReadsAdapter()
{
  static const bool wanted = WantsAdapter();
  return wanted;
}

// A plugged-in controller by seat, relative to its state at rest: the game's port is a standard
// controller, whose rest is exactly centered.
std::optional<GCPadStatus> AdapterPad(int* channel = nullptr, int seat = 0)
{
  if (!ReadsAdapter())
    return std::nullopt;
  int first = 0;
  if (s_mesh_adapter)
  {
    unsigned connected = 0;
    for (int i = 0; i < SerialInterface::MAX_SI_CHANNELS; ++i)
      if (GCAdapter::Origin(i))
        connected |= 1u << i;
    first = s_mesh_adapter->Channel(seat, connected);
    if (first < 0)
      return std::nullopt;
  }
  for (int chan = first; chan < SerialInterface::MAX_SI_CHANNELS; ++chan)
  {
    const auto rest = GCAdapter::Origin(chan);
    if (!rest && s_mesh_adapter)
      return GCPadStatus{.isConnected = false};
    if (!rest || (!s_mesh_adapter && seat-- > 0))
      continue;
    if (channel)
      *channel = chan;
    GCPadStatus pad = GCAdapter::Input(chan);
    const auto shift = [](u8 value, u8 at_rest, int center) {
      return static_cast<u8>(std::clamp(int{value} - int{at_rest} + center, 0, 255));
    };
    pad.button &= static_cast<u16>(~PAD_GET_ORIGIN);
    pad.stickX = shift(pad.stickX, rest->stickX, GCPadStatus::MAIN_STICK_CENTER_X);
    pad.stickY = shift(pad.stickY, rest->stickY, GCPadStatus::MAIN_STICK_CENTER_Y);
    pad.substickX = shift(pad.substickX, rest->substickX, GCPadStatus::C_STICK_CENTER_X);
    pad.substickY = shift(pad.substickY, rest->substickY, GCPadStatus::C_STICK_CENTER_Y);
    pad.triggerLeft = shift(pad.triggerLeft, rest->triggerLeft, 0);
    pad.triggerRight = shift(pad.triggerRight, rest->triggerRight, 0);
    return pad;
  }
  return std::nullopt;
}

// AdapterPad's centering, from a peek: the same pad, without taking a new connection's origin.
std::optional<GCPadStatus> AdapterPeek()
{
  if (!ReadsAdapter())
    return std::nullopt;
  for (int chan = 0; chan < SerialInterface::MAX_SI_CHANNELS; ++chan)
  {
    const auto rest = GCAdapter::Origin(chan);
    if (!rest)
      continue;
    GCPadStatus pad = GCAdapter::PeekInput(chan);
    const auto shift = [](u8 value, u8 at_rest, int center) {
      return static_cast<u8>(std::clamp(int{value} - int{at_rest} + center, 0, 255));
    };
    pad.button &= static_cast<u16>(~PAD_GET_ORIGIN);
    pad.stickX = shift(pad.stickX, rest->stickX, GCPadStatus::MAIN_STICK_CENTER_X);
    pad.stickY = shift(pad.stickY, rest->stickY, GCPadStatus::MAIN_STICK_CENTER_Y);
    pad.substickX = shift(pad.substickX, rest->substickX, GCPadStatus::C_STICK_CENTER_X);
    pad.substickY = shift(pad.substickY, rest->substickY, GCPadStatus::C_STICK_CENTER_Y);
    pad.triggerLeft = shift(pad.triggerLeft, rest->triggerLeft, 0);
    pad.triggerRight = shift(pad.triggerRight, rest->triggerRight, 0);
    return pad;
  }
  return std::nullopt;
}

GCPadStatus Centered()
{
  GCPadStatus pad{};
  pad.stickX = GCPadStatus::MAIN_STICK_CENTER_X;
  pad.stickY = GCPadStatus::MAIN_STICK_CENTER_Y;
  return pad;
}

// SDL navigation, plus the player's own confirm binding. Keyboard arrows already arrive through
// TextEntry and mustn't move the focus twice.
GCPadStatus Gamepads(bool open)
{
  constexpr std::pair<std::string_view, u16> BUTTONS[] = {
      {"Button S", PAD_BUTTON_A},   {"Button W", PAD_BUTTON_B},     {"Button E", PAD_BUTTON_B},
      {"Pad N", PAD_BUTTON_UP},     {"Pad S", PAD_BUTTON_DOWN},     {"Pad W", PAD_BUTTON_LEFT},
      {"Pad E", PAD_BUTTON_RIGHT},  {"Left Y+", PAD_BUTTON_UP},     {"Left Y-", PAD_BUTTON_DOWN},
      {"Left X-", PAD_BUTTON_LEFT}, {"Left X+", PAD_BUTTON_RIGHT},
  };
  GCPadStatus pad = Centered();
  if (open && Host_RendererHasFocus() && JoinPanel::WantsMappedA() && Pad::IsInitialized())
    pad.button |= MappedMenuButtons(*Pad::GetGroup(0, PadGroup::Buttons));
  for (const auto& device : g_controller_interface.GetAllDevices())
  {
    if (device->GetSource() != "SDL")
      continue;
    for (const auto& [name, button] : BUTTONS)
    {
      const auto* const input = device->FindInput(name);
      if (input && input->GetState() > 0.5)
        pad.button |= button;
    }
  }
  return pad;
}

// CPU thread only.
MenuCombo s_combo;

MenuCombo::Step NextCombo(u16 buttons)
{
  const MenuCombo::Step step = s_combo.Next(buttons, omc_now_us());
  if (step.open)
    JoinPanel::Reopen();
  return step;
}

bool InFront()
{
  return Host_RendererHasFocus() || InputCommon::VirtualPadOnly() ||
         Config::Get(Config::MAIN_INPUT_BACKGROUND_INPUT);
}
}  // namespace

u16 MappedMenuButtons(const ControllerEmu::ControlGroup& buttons)
{
  const auto lock = ControllerEmu::EmulatedController::GetStateLock();
  // TextEntry closes the thread-local gate for emulated devices. Restore it before any game read.
  const bool gate = ControlReference::GetInputGate();
  const Common::ScopeGuard restore([gate] { ControlReference::SetInputGate(gate); });
  ControlReference::SetInputGate(true);
  u16 pressed = 0;
  for (const auto& c : buttons.controls)
  {
    // A confirms and B cancels, as on a gamepad: a keyboard player's GameCube B (Z by default)
    // must cancel a search too, not only Escape (quality-lead's .37q walk, 12-15).
    if (c->name == GCPad::A_BUTTON && c->template GetState<bool>())
      pressed |= PAD_BUTTON_A;
    else if (c->name == GCPad::B_BUTTON && c->template GetState<bool>())
      pressed |= PAD_BUTTON_B;
  }
  return pressed;
}

bool MappedConfirm(const ControllerEmu::ControlGroup& buttons)
{
  return (MappedMenuButtons(buttons) & PAD_BUTTON_A) != 0;
}

MeshPads::MeshPads(const Peers& peers) : m_previous(Orca::UX::LocalPadCount())
{
  s_mesh_adapter.emplace();
  Orca::UX::SetLocalPadCount(static_cast<int>(std::ranges::distance(peers.LocalSeats())));
}

MeshPads::~MeshPads()
{
  s_mesh_adapter.reset();
  Orca::UX::SetLocalPadCount(m_previous);
}

bool WantsAdapter()
{
  const auto set = [](const char* name) {
    const char* value = std::getenv(name);
    return value && *value;
  };
  // A build that declares the pool starts with none of these (ArmedByBuild): a
  // player whose port is set to the adapter plays with it there too.
  const bool bo =
#ifdef ORCA_BRAWL_ONLINE
      Orca::BoProto::Hooks::Selected();
#else
      false;
#endif
  if (!bo && !set("OMC_MENU") && !set("OMC_HOST") && !set("OMC_JOIN") && !set("OMC_SECRET") &&
      !set("OMC_MESH") && !YouGame::ArmedByBuild())
    return false;
  for (int chan = 0; chan < SerialInterface::MAX_SI_CHANNELS; ++chan)
  {
    if (Config::GetBase(Config::GetInfoForSIDevice(chan)) == SerialInterface::SIDEVICE_WIIU_ADAPTER)
      return true;
  }
  return false;
}

std::optional<GCPadStatus> MenuPad(std::optional<GCPadStatus> scripted)
{
  // An open panel takes the controller as its keys, unless the player is in another window.
  static Orca::UX::PadKeys s_keys;
  static u16 s_held = 0;
  const bool open = Orca::UX::TextEntry::PadCaptured();
  const bool here = scripted || InFront();  // a script presses whatever window is in front
  const auto from_app = scripted ? scripted : Orca::UX::LatestPad();
  const auto adapter = from_app ? std::nullopt : AdapterPad();
  const Orca::UX::PadKeys::Step step = s_keys.Next(
      !here ? Centered() : from_app ? *from_app : adapter ? *adapter : Gamepads(open), open);
  for (const Orca::UX::TextEntry::Key key : step.keys)
    Orca::UX::TextEntry::PressFromPad(key, step.released);

  auto seen = Orca::Events::LocalPad(0, false);
  if (!seen && adapter)
    seen = Orca::UX::FilterLocalPad(*adapter, false, ControlReference::GetInputGate());
  // What was down when the panel closed isn't the game's until it is let go. Port 1's mapping reads
  // neutral until the input gate opens again, a field after the panel closes.
  const GCPadStatus now = from_app ? *from_app : adapter ? *adapter : Pad::GetStatus(0);
  if (open)
    s_held = 0x1f7f;  // every button
  else if (from_app || adapter || ControlReference::GetInputGate())
    s_held &= now.button;
  const u16 pressed = here ? static_cast<u16>(now.button & ~s_held) : 0;
  const MenuCombo::Step combo = NextCombo(pressed);
  const u16 hidden = static_cast<u16>(step.hidden | s_held | combo.hidden);
  if (!seen && (hidden || combo.pressed))
    seen = Pad::GetStatus(0);
  if (seen)
    seen->button = static_cast<u16>((seen->button & ~hidden) | combo.pressed);
  return seen;
}

void WatchMenuCombo()
{
  const auto from_app = Orca::UX::LatestPad();
  const auto adapter = from_app ? std::nullopt : AdapterPad();
  if (!from_app && !adapter)
  {
    // The game, which opens and closes the gate as it runs, stands still.
    Core::UpdateInputGate(!Config::Get(Config::MAIN_INPUT_BACKGROUND_INPUT),
                          Config::Get(Config::MAIN_LOCK_CURSOR));
    g_controller_interface.SetCurrentInputChannel(ciface::InputChannel::SerialInterface);
    g_controller_interface.UpdateInput();
  }
  const GCPadStatus now = from_app ? *from_app : adapter ? *adapter : Pad::GetStatus(0);
  NextCombo(InFront() ? now.button : 0);
}

bool HasController()
{
  // Only what is plugged in: GCAdapter::Input would take a new controller's first reading.
  if (Orca::UX::LatestPad())
    return true;
  for (int chan = 0; ReadsAdapter() && chan < SerialInterface::MAX_SI_CHANNELS; ++chan)
  {
    if (GCAdapter::Origin(chan))
      return true;
  }
  // Dolphin's own port, with a keyboard or a controller.
  const auto lock = ControllerEmu::EmulatedController::GetStateLock();
  return std::ranges::any_of(
      Pad::GetGroup(0, PadGroup::Buttons)->controls,
      [](const auto& control) { return control->control_ref->BoundCount() > 0; });
}

GCPadStatus ReadLocalPad(PadSource* source, int* channel, int seat)
{
  PadSource unused;
  PadSource& from = source ? *source : unused;
  from = PadSource::None;
  if (channel)
    *channel = 0;
  if (const auto scripted = Rollback::Harness::InputOverride(seat))
    return *scripted;
  const bool live = ControlReference::GetInputGate();
  // The app's controllers first, then Dolphin's own.
  const auto filter = [seat, live](GCPadStatus pad) {
    if (!seat)
      return Orca::UX::FilterLocalPad(pad, true, live);
    static Orca::UX::OrbCombo co_seat;
    return Orca::UX::FilterCoSeatPad(pad, co_seat, true, live);
  };
  if (const auto from_app = Orca::Events::LocalPad(seat, true))
  {
    from = PadSource::App;
    return filter(*from_app);
  }
  if (const auto pad = AdapterPad(channel, seat))
  {
    from = PadSource::Adapter;
    return filter(*pad);
  }
  from = PadSource::Dolphin;
  g_controller_interface.SetCurrentInputChannel(ciface::InputChannel::SerialInterface);
  g_controller_interface.UpdateInput();
  return filter(Pad::GetStatus(seat));
}

#ifdef ORCA_BRAWL_ONLINE
std::optional<GCPadStatus> SampleBoPad(PadSource source, int channel)
{
  if (source == PadSource::None || Orca::UX::TextEntry::PadCaptured())
    return {};
  Core::UpdateInputGate(!Config::Get(Config::MAIN_INPUT_BACKGROUND_INPUT),
                        Config::Get(Config::MAIN_LOCK_CURSOR));
  if (!ControlReference::GetInputGate() && !InputCommon::VirtualPadOnly())
    return {};
  if (source == PadSource::App)
    return PeekPad(source);
  if (source == PadSource::Adapter)
  {
    // PeekPad returns centered axes. BO applies the frame's origin itself, so read raw axes here.
    const auto pad = GCAdapter::PeekInput(channel);
    if ((pad.button & PAD_GET_ORIGIN) || !GCAdapter::DeviceConnected(channel))
      return {};
    return pad;
  }
  if (!g_controller_interface.IsInit() || !Pad::IsInitialized())
    return {};
  g_controller_interface.SetCurrentInputChannel(ciface::InputChannel::Suggestions);
  g_controller_interface.UpdateInput();
  // GetStatus also services the BO menu on the CPU thread. Read just the
  // mapping here, under GCPad's state lock, with the sampler's own channel.
  return static_cast<GCPad*>(Pad::GetConfig()->GetController(channel))->GetInput();
}
#endif

std::array<u8, PAD_BYTES> GamePad(const GCPadStatus& status, std::span<const u8, 12> layout)
{
  constexpr u16 STANDARD_BUTTONS = 0x1F7F;
  constexpr u8 LIGHT_PRESS = 45, SHIELD = 3;

  std::array<u8, PAD_BYTES> pad{};
  if (!status.isConnected)
  {
    pad[0x38] = 0xFF;
    return pad;
  }
  const u16 buttons = status.button & STANDARD_BUTTONS;
  pad[2] = static_cast<u8>(buttons >> 8);
  pad[3] = static_cast<u8>(buttons);
  pad[0x30] = static_cast<u8>(status.stickX - 128);
  pad[0x31] = static_cast<u8>(status.stickY - 128);
  pad[0x32] = static_cast<u8>(status.substickX - 128);
  pad[0x33] = static_cast<u8>(status.substickY - 128);
  pad[0x34] = status.triggerLeft;
  pad[0x35] = status.triggerRight;
  // Project+: a light press of a trigger that is not shield is a press of its button.
  if (layout[0] != SHIELD && pad[0x34] >= LIGHT_PRESS)
    pad[3] |= PAD_TRIGGER_L;
  if (layout[1] != SHIELD && pad[0x35] >= LIGHT_PRESS)
    pad[3] |= PAD_TRIGGER_R;
  pad[6] = pad[2];
  pad[7] = pad[3];
  return pad;
}
std::optional<GCPadStatus> PeekPad(PadSource source)
{
  if (source == PadSource::App)
    return Orca::UX::PeekLocalPad(0);
  if (source == PadSource::Adapter)
    return AdapterPeek();
  return std::nullopt;
}
}  // namespace Omc
