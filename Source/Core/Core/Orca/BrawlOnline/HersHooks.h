// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// the vendored core builds only (ORCA_BO_SERVERS=the vendored core): the Brawl hooks the Brawl Online core's
// "gameplay" rollback session (Gprb::Session, the one stock Brawl Online clients play) needs, as
// her Dolphin tree installs them (her Core/HLE/HLE_Misc.cpp and HLE.cpp). Her GekkoNet netplay and
// whole-machine (Brawl Mods) branches are left out: Orca runs neither, so in her tree those
// branches never run beside a gameplay session either. Her resimulation shortcuts are off there
// (kResimulationShortcuts = false), so the hooks that only carried them (the DVD, GX, VI and frame
// buffer waits, the render dispatch, the pad read skip) are not installed at all.
//
// FRAME_END stays BoMode's hook (BoMode::FrameEnd), which gives the session the frame end first.
// Every Replace hook here checks the instruction it replaces: until Brawl's main.dol is in RAM (a
// launcher boots first) it runs whatever word is there instead, as BoMode::FrameEnd does.
// Bump this list when bo-core-revendor.sh says her loop hooks changed.

#pragma once

#include "Common/CommonTypes.h"

namespace Core
{
class CPUThreadGuard;
}

namespace Orca::BoMode::Hers
{
struct FixedHook
{
  u32 address;
  const char* name;
};

// Installed beside BoMode's FRAME_END hook (HLE.cpp PatchFixedFunctions). Names match HLE.cpp's
// os_patches entries.
inline constexpr FixedHook HOOKS[] = {
    {0x800171B4, "BoHersLoopTop"},       // li r25,1: top of gfApplication::mainLoop's pass
    {0x80017508, "BoHersLoopEnd"},       // b 0x800171b4: end of the pass
    {0x80029468, "BoHersPadRead"},       // after `bl updateLowGC` in updateLow (gf_pad.o)
    {0x8002BA84, "BoHersPadThreadLoop"}, // pad thread loop, after updateLow
    {0x800172D0, "BoHersPacingElapsed"}, // mainLoop: before consumeFrameCounter(r20)
    {0x8001730C, "BoHersPacingSteps"},   // mainLoop: before the logic-step accumulator update
    {0x8003FAC4, "BoHersRngTrace"},      // mtRand::generate entry
    {0x801C9BFC, "BoHersWaveSoundAlloc"},  // bl detail_AllocWaveSound
    {0x801C9AAC, "BoHersSeqSoundAlloc"},   // bl detail_AllocSeqSound
    {0x801C9B54, "BoHersStrmSoundAlloc"},  // bl detail_AllocStrmSound
    {0x801C9C70, "BoHersSoundAttach"},   // detail_SetupSound's success path
    {0x801BC684, "BoHersSoundStop"},     // BasicSound::Stop: stwu r1,-48(r1)
    {0x809435F0, "BoHersStageCreate"},   // __ct__7stMelee (sora_melee)
    {0x80949C20, "BoHersStageFile"},     // sora_melee's stage file load
};

void LoopTop(const Core::CPUThreadGuard& guard);
void LoopEnd(const Core::CPUThreadGuard& guard);
void PadRead(const Core::CPUThreadGuard& guard);
void PadThreadLoop(const Core::CPUThreadGuard& guard);
void PacingElapsed(const Core::CPUThreadGuard& guard);
void PacingSteps(const Core::CPUThreadGuard& guard);
void RngTrace(const Core::CPUThreadGuard& guard);
void WaveSoundAlloc(const Core::CPUThreadGuard& guard);
void SeqSoundAlloc(const Core::CPUThreadGuard& guard);
void StrmSoundAlloc(const Core::CPUThreadGuard& guard);
void SoundAttach(const Core::CPUThreadGuard& guard);
void SoundStop(const Core::CPUThreadGuard& guard);
void StageCreate(const Core::CPUThreadGuard& guard);
void StageFile(const Core::CPUThreadGuard& guard);

// BoMode::FrameEnd's first call: true when the gameplay session took the frame end (it set npc).
bool SessionFrameEnd(const Core::CPUThreadGuard& guard);
// True while the gameplay session re-runs frames after a rollback.
bool ResimulationPass();
// BoMode::FrameEnd's last call, after the replaced store: the session's per-frame traces.
void AfterFrameEnd(const Core::CPUThreadGuard& guard);
}  // namespace Orca::BoMode::Hers
