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
#include "Core/Orca/UX/DialogInput.h"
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
std::optional<GCPadStatus> AdapterPeek(int* channel)
{
  if (!ReadsAdapter())
    return std::nullopt;
  for (int chan = 0; chan < SerialInterface::MAX_SI_CHANNELS; ++chan)
  {
    const auto rest = GCAdapter::Origin(chan);
    if (!rest)
      continue;
    *channel = chan;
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

namespace Dialog = Orca::UX::DialogInput;

// An open screen takes the player's controller as its keys (UX/DialogInput.h): whichever of these
// the game reads, a script's, the app's, the adapter's or Dolphin's own (its gamepads and the
// player's A and B; the keyboard's arrows already arrive through TextEntry). Returns the buttons the
// game must not see. `adapter_channel`: the adapter's, when `adapter` is set.
u16 FeedScreens(const std::optional<GCPadStatus>& scripted,
                const std::optional<GCPadStatus>& from_app,
                const std::optional<GCPadStatus>& adapter, int adapter_channel, bool here)
{
  if (scripted)
    return Dialog::Sample(Dialog::Source::Script, 0, *scripted, here);
  if (from_app)
    return Dialog::Sample(Dialog::Source::App, 0, *from_app, here);
  if (adapter)
    return Dialog::Sample(Dialog::Source::Adapter, adapter_channel, *adapter, here);
  if (!Dialog::Wanted(Dialog::Source::Standard, 0))
    return 0;
  return Dialog::Sample(Dialog::Source::Standard, 0, Dialog::StandardPad(0), here);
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
  return Dialog::InFront();
}
}  // namespace

u16 MappedMenuButtons(const ControllerEmu::ControlGroup& buttons)
{
  return Dialog::MappedButtons(buttons);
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
  static u16 s_held = 0;
  const bool open = Orca::UX::TextEntry::PadCaptured();
  const bool here = scripted || InFront();  // a script presses whatever window is in front
  const auto from_app = scripted ? scripted : Orca::UX::LatestPad();
  int channel = 0;
  const auto adapter = from_app ? std::nullopt : AdapterPad(&channel);
  const u16 screen_hidden = FeedScreens(scripted, from_app, adapter, channel, here);

  auto seen = Orca::Events::LocalPad(0, false);
  if (!seen && adapter)
    seen = Orca::UX::FilterLocalPad(*adapter, false, ControlReference::GetInputGate());
  // What was down when the panel closed isn't the game's until it is let go. Port 1's mapping reads
  // neutral until the input gate opens again, a field after the panel closes.
  const GCPadStatus now = from_app ? *from_app : adapter ? *adapter : Pad::GetStatus(0);
  if (open)
    s_held = Dialog::EVERY_BUTTON | Orca::UX::PadKeys::STICK;
  else if (from_app || adapter || ControlReference::GetInputGate())
    s_held &= Orca::UX::PadKeys::Down(now);
  const u16 pressed = here ? static_cast<u16>(now.button & ~(s_held | screen_hidden)) : 0;
  const MenuCombo::Step combo = NextCombo(pressed);
  const u16 hidden = static_cast<u16>(screen_hidden | s_held | combo.hidden);
  if (!seen && (hidden || combo.pressed))
    seen = Pad::GetStatus(0);
  if (seen)
  {
    *seen = Dialog::ForGame(*seen, hidden);
    seen->button |= combo.pressed;
  }
  return seen;
}

void WatchMenuCombo()
{
  const auto from_app = Orca::UX::LatestPad();
  int channel = 0;
  const auto adapter = from_app ? std::nullopt : AdapterPad(&channel);
  if (!from_app && !adapter)
  {
    // The game, which opens and closes the gate as it runs, stands still.
    Core::UpdateInputGate(!Config::Get(Config::MAIN_INPUT_BACKGROUND_INPUT),
                          Config::Get(Config::MAIN_LOCK_CURSOR));
    g_controller_interface.SetCurrentInputChannel(ciface::InputChannel::SerialInterface);
    g_controller_interface.UpdateInput();
  }
  // Nothing else reads the controller while the match stands still: the join panel opened over the
  // wait takes its presses from here (UX/DialogInput.h).
  const bool here = InFront();
  FeedScreens(std::nullopt, from_app, adapter, channel, here);
  const GCPadStatus now = from_app ? *from_app : adapter ? *adapter : Pad::GetStatus(0);
  NextCombo(here ? now.button : 0);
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
  // An open screen (the join panel over a match) takes each of them as its keys, and the match gets
  // it neutral meanwhile (UX/DialogInput.h). The app's does both in UX/ControllerSource.h.
  if (const auto from_app = Orca::Events::LocalPad(seat, true))
  {
    from = PadSource::App;
    return filter(*from_app);
  }
  int adapter_channel = 0;
  if (const auto pad = AdapterPad(&adapter_channel, seat))
  {
    from = PadSource::Adapter;
    if (channel)
      *channel = adapter_channel;
    return filter(Dialog::Filter(Dialog::Source::Adapter, adapter_channel, *pad, InFront()));
  }
  from = PadSource::Dolphin;
  g_controller_interface.SetCurrentInputChannel(ciface::InputChannel::SerialInterface);
  g_controller_interface.UpdateInput();
  u16 hidden = 0;
  if (Dialog::Wanted(Dialog::Source::Standard, seat))
  {
    hidden = Dialog::Sample(Dialog::Source::Standard, seat, Dialog::StandardPad(seat), InFront());
  }
  return filter(Dialog::ForGame(Pad::GetStatus(seat), hidden));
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
  // The frame read holds something back: nothing to say between frames.
  if (source == PadSource::Adapter ? Dialog::Hidden(Dialog::Source::Adapter, channel) :
                                     Dialog::Hidden(Dialog::Source::Standard, 0))
  {
    return {};
  }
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
  int index = 0;
  std::optional<GCPadStatus> pad;
  if (source == PadSource::App)
    pad = Orca::UX::PeekLocalPad(0);
  else if (source == PadSource::Adapter)
    pad = AdapterPeek(&index);
  if (!pad)
    return std::nullopt;
  // What a screen holds back from the frame's read is held back here too.
  const auto from = source == PadSource::App ? Dialog::Source::App : Dialog::Source::Adapter;
  return Dialog::ForGame(*pad, Dialog::Hidden(from, index));
}
}  // namespace Omc
