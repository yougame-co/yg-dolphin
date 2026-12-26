// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/HW/HW.h"

#include "Common/ChunkFile.h"

#include "Core/Config/MainSettings.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/AddressSpace.h"
#include "Core/HW/AudioInterface.h"
#include "Core/HW/CPU.h"
#include "Core/HW/DSP.h"
#include "Core/HW/DVD/DVDInterface.h"
#include "Core/HW/EXI/EXI.h"
#include "Core/HW/GPFifo.h"
#include "Core/HW/HSP/HSP.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/MemoryInterface.h"
#include "Core/HW/ProcessorInterface.h"
#include "Core/HW/SI/SI.h"
#include "Core/HW/SystemTimers.h"
#include "Core/HW/VideoInterface.h"
#include "Core/HW/WII_IPC.h"
#include "Core/IOS/IOS.h"
#include "Core/Rollback/Diag.h"
#ifdef ORCA_BRAWL_ONLINE
#include "Core/Orca/BrawlOnline/BoMode.h"
#endif
#include "Core/State.h"
#include "Core/System.h"

namespace HW
{
void Init(Core::System& system, const Sram* override_sram)
{
  system.GetCoreTiming().Init();
  system.GetSystemTimers().PreInit();

  State::Init(system);

  // Init the whole Hardware
  system.GetAudioInterface().Init();
  system.GetVideoInterface().Init();
  system.GetSerialInterface().Init();
  system.GetProcessorInterface().Init();
  system.GetExpansionInterface().Init(override_sram);  // Needs to be initialized before Memory
  system.GetHSP().Init();
  system.GetMemory().Init();  // Needs to be initialized before AddressSpace
  AddressSpace::Init();
  system.GetMemoryInterface().Init();
  system.GetDSP().Init(Config::Get(Config::MAIN_DSP_HLE));
  system.GetDVDInterface().Init();
  system.GetGPFifo().Init();
  system.GetCPU().Init(Config::Get(Config::MAIN_CPU_CORE));
  system.GetSystemTimers().Init();

  if (system.IsWii())
  {
    system.GetWiiIPC().Init();
    IOS::HLE::Init(system);  // Depends on Memory
  }

  system.GetMemory().InitMMIO(system);
#ifdef ORCA_BRAWL_ONLINE
  // BO mode: a new boot for the Brawl Online core's game bridge.
  Orca::BoMode::OnHardwareInit();
#endif
}

void Shutdown(Core::System& system)
{
  // IOS should always be shut down regardless of IsWii because it can be running in GC mode (MIOS).
  IOS::HLE::Shutdown(system);  // Depends on Memory
  system.GetWiiIPC().Shutdown();

  system.GetSystemTimers().Shutdown();
  system.GetCPU().Shutdown();
  system.GetDVDInterface().Shutdown();
  system.GetDSP().Shutdown();
  system.GetMemoryInterface().Shutdown();
  AddressSpace::Shutdown();
  system.GetMemory().Shutdown();
  system.GetHSP().Shutdown();
  system.GetExpansionInterface().Shutdown();
  system.GetSerialInterface().Shutdown();
  system.GetAudioInterface().Shutdown();

  State::Shutdown();
  system.GetCoreTiming().Shutdown();
}

void DoState(Core::System& system, PointerWrap& p)
{
  system.GetMemory().DoState(p);
  p.DoMarker("Memory");
  Rollback::Diag::SaveLap(Rollback::Diag::SavePhase::Memory);
  system.GetMemoryInterface().DoState(p);
  p.DoMarker("MemoryInterface");
  Rollback::Diag::SaveLap(Rollback::Diag::SavePhase::MI);
  system.GetVideoInterface().DoState(p);
  p.DoMarker("VideoInterface");
  Rollback::Diag::SaveLap(Rollback::Diag::SavePhase::VI);
  system.GetSerialInterface().DoState(p);
  p.DoMarker("SerialInterface");
  Rollback::Diag::SaveLap(Rollback::Diag::SavePhase::SI);
  system.GetProcessorInterface().DoState(p);
  p.DoMarker("ProcessorInterface");
  Rollback::Diag::SaveLap(Rollback::Diag::SavePhase::PI);
  system.GetDSP().DoState(p);
  p.DoMarker("DSP");
  Rollback::Diag::SaveLap(Rollback::Diag::SavePhase::DSP);
  system.GetDVDInterface().DoState(p);
  p.DoMarker("DVDInterface");
  Rollback::Diag::SaveLap(Rollback::Diag::SavePhase::DVD);
  system.GetGPFifo().DoState(p);
  p.DoMarker("GPFifo");
  Rollback::Diag::SaveLap(Rollback::Diag::SavePhase::GPFifo);
  system.GetExpansionInterface().DoState(p);
  p.DoMarker("ExpansionInterface");
  Rollback::Diag::SaveLap(Rollback::Diag::SavePhase::EXI);
  system.GetAudioInterface().DoState(p);
  p.DoMarker("AudioInterface");
  Rollback::Diag::SaveLap(Rollback::Diag::SavePhase::AI);
  system.GetHSP().DoState(p);
  p.DoMarker("HSP");
  Rollback::Diag::SaveLap(Rollback::Diag::SavePhase::HSP);

  if (system.IsWii())
  {
    system.GetWiiIPC().DoState(p);
    p.DoMarker("IOS");
    Rollback::Diag::SaveLap(Rollback::Diag::SavePhase::WiiIPC);
    system.GetIOS()->DoState(p);
    p.DoMarker("IOS::HLE");
    Rollback::Diag::SaveLap(Rollback::Diag::SavePhase::IOS);
  }

  p.DoMarker("WIIHW");
}
}  // namespace HW
