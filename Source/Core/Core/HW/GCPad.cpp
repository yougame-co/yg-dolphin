// Copyright 2010 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/HW/GCPad.h"

#include "Common/Common.h"
#include "Core/HW/GCPadEmu.h"
#include "Core/Orca/UX/LocalPorts.h"
#ifdef ORCA_BRAWL_ONLINE
#include "Core/Core.h"
#include "Core/Orca/BrawlOnline/BoMode.h"
#include "Core/Orca/Session/Events.h"
#include "Core/Orca/UX/DialogInput.h"
#endif
#include "InputCommon/ControllerEmu/ControlGroup/ControlGroup.h"
#include "InputCommon/GCPadStatus.h"
#include "InputCommon/InputConfig.h"

namespace Pad
{
static InputConfig s_config("GCPadNew", _trans("Pad"), "GCPad", "Pad");
InputConfig* GetConfig()
{
  return &s_config;
}

void Shutdown()
{
  s_config.UnregisterHotplugCallback();

  s_config.ClearControllers();
}

void Initialize()
{
  if (s_config.ControllersNeedToBeCreated())
  {
    for (unsigned int i = 0; i < 4; ++i)
      s_config.CreateController<GCPad>(i);
  }

  s_config.RegisterHotplugCallback();

  // Load the saved controller config
  s_config.LoadConfig();
}

void LoadConfig()
{
  s_config.LoadConfig();
}

void GenerateDynamicInputTextures()
{
  s_config.GenerateControllerTextures();
}

bool IsInitialized()
{
  return !s_config.ControllersNeedToBeCreated();
}

GCPadStatus GetStatus(int pad_num)
{
  // Orca's local ports (cap "localports", Orca/UX/LocalPorts.h): the app's pads by slot, friends'
  // relayed pads included. Only in an offline embedded run whose app agreed; never in a session or
  // in netplay, which read their pads elsewhere.
  if (const auto from_app = Orca::UX::LocalPorts::Pad(pad_num))
    return *from_app;
#ifdef ORCA_BRAWL_ONLINE
  // BO mode is never an Orca session, so nothing else reads the controller the YouGame app sends
  // (UX/ControllerSource.h). It plays port 1, as in a session; with none, the player's own mapping
  // (GCPadNew.ini), which the app writes once at launch and a pad plugged in later never reaches.
  if (pad_num == 0 && Orca::BoMode::Enabled())
  {
    if (const auto from_app = Orca::Events::LocalPad(false))
      return *from_app;
    // The player's own controller reaches an Orca screen that holds the pads (the sign-in or the
    // opt-in) as its keys, as the app's does, and a button pressed there stays up for the game
    // until let go (UX/DialogInput.h). CPU thread, where the game polls.
    namespace Dialog = Orca::UX::DialogInput;
    if (Core::IsCPUThread() && Dialog::Wanted(Dialog::Source::Standard, 0))
    {
      const u16 hidden =
          Dialog::Sample(Dialog::Source::Standard, 0, Dialog::StandardPad(0), Dialog::InFront());
      return Dialog::ForGame(static_cast<GCPad*>(s_config.GetController(0))->GetInput(), hidden);
    }
  }
#endif
  return static_cast<GCPad*>(s_config.GetController(pad_num))->GetInput();
}

ControllerEmu::ControlGroup* GetGroup(int pad_num, PadGroup group)
{
  return static_cast<GCPad*>(s_config.GetController(pad_num))->GetGroup(group);
}

void Rumble(const int pad_num, const ControlState strength)
{
  static_cast<GCPad*>(s_config.GetController(pad_num))->SetOutput(strength);
}

void ResetRumble(const int pad_num)
{
  static_cast<GCPad*>(s_config.GetController(pad_num))->SetOutput(0.0);
}

bool GetMicButton(const int pad_num)
{
  return static_cast<GCPad*>(s_config.GetController(pad_num))->GetMicButton();
}
}  // namespace Pad
