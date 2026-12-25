// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// the vendored core builds only: see HersHooks.h. Each hook follows her HLE_Misc.cpp at the vendored
// release (Externals/BrawlOnlineCore/PIN.txt) with her GekkoNet and whole-machine branches removed.

#include "Core/Orca/BrawlOnline/HersHooks.h"

#include <array>
#include <atomic>

#include "BrawlOnline/Online/GameAlive.h"
#include "BrawlOnline/Rollback/GameplayRollback.h"
#include "BrawlOnline/Rollback/GameplaySession.h"
#include "Common/Logging/Log.h"
#include "Core/Core.h"
#include "Core/Orca/BrawlOnline/BoMode.h"
#include "Core/PowerPC/Gekko.h"
#include "Core/PowerPC/Interpreter/Interpreter.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"

namespace Orca::BoMode::Hers
{
namespace
{
constexpr u32 LOOP_TOP = 0x800171B4;
constexpr u32 LOOP_TOP_WORD = 0x3B200001;  // li r25,1
constexpr u32 LOOP_END = 0x80017508;
constexpr u32 LOOP_END_WORD = 0x4BFFFCAC;  // b 0x800171b4

constexpr u32 WAVE_ALLOC_CALL = 0x801C9BFC;
constexpr u32 WAVE_ALLOC = 0x801CB8AC;
constexpr u32 SEQ_ALLOC_CALL = 0x801C9AAC;
constexpr u32 SEQ_ALLOC = 0x801CB13C;
constexpr u32 STRM_ALLOC_CALL = 0x801C9B54;
constexpr u32 STRM_ALLOC = 0x801CB4F4;
constexpr u32 SETUP_SOUND_ATTACH = 0x801C9C70;
constexpr u32 SOUND_STOP = 0x801BC684;
constexpr u32 SOUND_STOP_WORD = 0x9421FFD0;  // stwu r1,-48(r1)

// `bl target` at `at`.
constexpr u32 Bl(u32 at, u32 target)
{
  return 0x48000001u | ((target - at) & 0x03FFFFFCu);
}
static_assert(Bl(WAVE_ALLOC_CALL, WAVE_ALLOC) == 0x48001CB1);
static_assert((0x48000000u | ((LOOP_TOP - LOOP_END) & 0x03FFFFFCu)) == LOOP_END_WORD);

// Brawl's main.dol is in RAM (not a launcher, not a boot before the game is loaded).
bool BrawlInRam(const Core::CPUThreadGuard& guard)
{
  return PowerPC::MMU::HostRead<u32>(guard, FRAME_END) == FRAME_END_WORD;
}

std::atomic<bool> s_mismatch_logged{false};

// A Replace hook's instruction is not the one it expects: run the word that is there, as the CPU
// would have. Logged once when Brawl itself is in RAM (another region or a mod's code there).
void RunWordAt(const Core::CPUThreadGuard& guard, u32 address, u32 expected)
{
  auto& system = guard.GetSystem();
  auto& ppc = system.GetPPCState();
  const u32 word = PowerPC::MMU::HostRead<u32>(guard, address);
  if (BrawlInRam(guard) && !s_mismatch_logged.exchange(true))
  {
    ERROR_LOG_FMT(BRAWLBACK,
                  "BO mode (hers-full): {:08x} holds {:08x}, not {:08x}: this Brawl is not the one "
                  "her hooks were written for; the gameplay session's hook there stays out",
                  address, word, expected);
  }
  ppc.npc = address + 4;
  Interpreter::RunInterpreterOp(system.GetInterpreter(), UGeckoInstruction{word});
}

bool WordIs(const Core::CPUThreadGuard& guard, u32 address, u32 expected)
{
  return PowerPC::MMU::HostRead<u32>(guard, address) == expected;
}

void SoundAlloc(const Core::CPUThreadGuard& guard, u32 call_addr, u32 target_addr)
{
  if (!WordIs(guard, call_addr, Bl(call_addr, target_addr)))
    return RunWordAt(guard, call_addr, Bl(call_addr, target_addr));
  auto& ppc = guard.GetSystem().GetPPCState();
  // r8 is the sound id at all three call sites, r28 the game's SoundHandle.
  const auto decision = Gprb::Session::OnSoundAlloc(guard, ppc.gpr[8], ppc.gpr[28]);
  if (decision.action == Gprb::Session::SoundAllocAction::Reattach)
  {
    ppc.gpr[24] = decision.sound;
    ppc.npc = SETUP_SOUND_ATTACH;
    return;
  }
  if (decision.action == Gprb::Session::SoundAllocAction::NoChannel)
  {
    ppc.gpr[3] = 0;
    ppc.npc = call_addr + 4;
    return;
  }
  LR(ppc) = call_addr + 4;
  ppc.npc = target_addr;
}
}  // namespace

void LoopTop(const Core::CPUThreadGuard& guard)
{
  if (!WordIs(guard, LOOP_TOP, LOOP_TOP_WORD))
    return RunWordAt(guard, LOOP_TOP, LOOP_TOP_WORD);
  auto& system = guard.GetSystem();
  auto& ppc = system.GetPPCState();
  ::Online::GameAlive::Beat();
  if (!Gprb::Session::IsRunning())
    Gprb::CpuTraceOnLoopTop(system);
  Gprb::PadsOnLoopTop(system);
  Gprb::PadsWatchdog(guard);
  if (Gprb::Session::OnLoopTop(guard))
    return;
  // The replaced instruction: li r25,1.
  ppc.gpr[25] = 1;
  ppc.npc = LOOP_TOP + 4;
}

void LoopEnd(const Core::CPUThreadGuard& guard)
{
  if (!WordIs(guard, LOOP_END, LOOP_END_WORD))
    return RunWordAt(guard, LOOP_END, LOOP_END_WORD);
  if (Gprb::Session::OnLoopEnd(guard))
    return;
  guard.GetSystem().GetPPCState().npc = LOOP_TOP;
}

void PadRead(const Core::CPUThreadGuard& guard)
{
  if (BrawlInRam(guard))
    Gprb::PadsOnPadRead();
}

void PadThreadLoop(const Core::CPUThreadGuard& guard)
{
  if (BrawlInRam(guard))
    Gprb::PadsOnPadThreadUpdated(guard.GetSystem());
}

void PacingElapsed(const Core::CPUThreadGuard& guard)
{
  if (Gprb::Session::DrivesLoop())
    guard.GetSystem().GetPPCState().gpr[20] = 1;
}

void PacingSteps(const Core::CPUThreadGuard& guard)
{
  if (!Gprb::Session::DrivesLoop())
    return;
  auto& ppc = guard.GetSystem().GetPPCState();
  ppc.gpr[20] = 1;
  const u32 app = ppc.gpr[23];
  const u16 rate = PowerPC::MMU::HostRead<u16>(guard, app + 0xF8);
  // accumulator - rate * 1 == 0: exactly one gameProc call, the accumulator back to the rate.
  PowerPC::MMU::HostWrite<u32>(guard, rate, app + 0xFC);
}

void RngTrace(const Core::CPUThreadGuard& guard)
{
  if (!Gprb::Session::IsRunning())
    return;
  auto& ppc = guard.GetSystem().GetPPCState();
  const u32 self = ppc.gpr[3];
  const u32 state = PowerPC::MMU::HostRead<u32>(guard, self + 4);  // +0 is the vtable
  std::array<u32, 8> callers{ppc.spr[SPR_LR]};
  u32 sp = ppc.gpr[1];
  for (size_t i = 1; i < callers.size(); ++i)
  {
    if (!PowerPC::MMU::HostIsRAMAddress(guard, sp))
      break;
    sp = PowerPC::MMU::HostRead<u32>(guard, sp);
    if (!PowerPC::MMU::HostIsRAMAddress(guard, sp + 4))
      break;
    callers[i] = PowerPC::MMU::HostRead<u32>(guard, sp + 4);
  }
  Gprb::Session::OnRngCall(self, callers, state);
}

void WaveSoundAlloc(const Core::CPUThreadGuard& guard)
{
  SoundAlloc(guard, WAVE_ALLOC_CALL, WAVE_ALLOC);
}

void SeqSoundAlloc(const Core::CPUThreadGuard& guard)
{
  SoundAlloc(guard, SEQ_ALLOC_CALL, SEQ_ALLOC);
}

void StrmSoundAlloc(const Core::CPUThreadGuard& guard)
{
  SoundAlloc(guard, STRM_ALLOC_CALL, STRM_ALLOC);
}

void SoundAttach(const Core::CPUThreadGuard& guard)
{
  if (!BrawlInRam(guard))
    return;
  const auto& ppc = guard.GetSystem().GetPPCState();
  Gprb::Session::OnSoundAttached(guard, ppc.gpr[28], ppc.gpr[24], ppc.gpr[29]);
}

void SoundStop(const Core::CPUThreadGuard& guard)
{
  if (!WordIs(guard, SOUND_STOP, SOUND_STOP_WORD))
    return RunWordAt(guard, SOUND_STOP, SOUND_STOP_WORD);
  auto& ppc = guard.GetSystem().GetPPCState();
  if (Gprb::Session::OnSoundStop(guard, ppc.gpr[3]))
  {
    ppc.npc = LR(ppc);
    return;
  }
  // The replaced instruction, stwu r1,-48(r1), then on with the function.
  PowerPC::MMU::HostWrite<u32>(guard, ppc.gpr[1], ppc.gpr[1] - 48);
  ppc.gpr[1] -= 48;
  ppc.npc = SOUND_STOP + 4;
}

void StageCreate(const Core::CPUThreadGuard& guard)
{
  if (BrawlInRam(guard))
    Gprb::Session::OnStageCreate(guard);
}

void StageFile(const Core::CPUThreadGuard& guard)
{
  if (BrawlInRam(guard))
    Gprb::Session::OnStageFileLoad(guard);
}

bool SessionFrameEnd(const Core::CPUThreadGuard& guard)
{
  return BrawlInRam(guard) && Gprb::Session::OnFrameEnd(guard);
}

bool ResimulationPass()
{
  return Gprb::Session::IsResimulationPass();
}

void AfterFrameEnd(const Core::CPUThreadGuard& guard)
{
  auto& system = guard.GetSystem();
  Gprb::FrameTraceOnFrameEnd(system, system.GetPPCState().gpr[24], false);
  Gprb::CpuTraceOnFrameEnd(system);
}
}  // namespace Orca::BoMode::Hers
