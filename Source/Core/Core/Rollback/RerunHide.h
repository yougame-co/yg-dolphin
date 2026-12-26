// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Brawl's re-run passes that nobody sees skip the game's own drawing.
//
// Brawl copies a frame's picture to the screen at the start of the next frame's drawing, so the
// picture of a rollback re-run that another re-run follows is only ever copied by a re-run, and
// never shown. In such a pass the scene root's layers (stage, fighters, items, tags: gfSceneRoot
// +0x399 + 0x18 * layer, bit 0x80, which inserts, calculates and draws the layer's models) and the
// shadow pass (+0x464, bit 0x40) are switched off with the game's own bits, so the emulated CPU
// skips building that drawing and the emulated GPU gets none of it. The layers' effects (bit 0x20)
// still draw: nw4r::ef frees dead effects as it draws them. Hidden passes also make no copies of
// the EFB into gfCopyEFBMgr textures (+0x4F8 + 2 * layer: {on, slot}; slot -1 for none), which the
// next frame draws (Pokemon Stadium 2's screen): the texture keeps the last drawn pass's picture.
// The last re-run draws as before.
//
// What a hidden pass changes besides the drawing: the heaps the drawing uses and the emulated clock
// (fewer GPU commands: the next boundary comes ~1,400 ticks sooner), so RAM as a whole differs from
// a pass that drew, from then on. Gameplay does not: omc's L1 checkpoints of an offline replay are
// byte-identical with and without hidden passes (k = 2, 3, 4). So it is on by default only where
// the sides compare gameplay (omc's Live, the harness), and off in Orca::Net sessions, whose
// checksums cover all of RAM (YG_RERUN_HIDE=1 forces it there, for measurements).
//
// The bits are put back at the start of the next frame boundary (every frame runs one, in a session
// or not), before any snapshot is saved or loaded, so no snapshot holds them cleared; a bit the game
// changed itself in the pass keeps the game's value.
//
// Brawl Online does the same in her sessions (GameplaySession's ResimHide; her snapshots and checks
// cover gameplay regions only). YG_RERUN_HIDE=0 turns it off (A/B runs).

#pragma once

#include <array>

#include "Common/CommonTypes.h"

namespace Core
{
class System;
}

namespace Rollback::RerunHide
{
// Guest memory as the hide reads and writes it: Dolphin's, or a test's buffer.
class Memory
{
public:
  virtual ~Memory() = default;
  // [address, address + size) is guest RAM.
  virtual bool Valid(u32 address, u32 size) const = 0;
  virtual u8 Read8(u32 address) const = 0;
  virtual u32 Read32(u32 address) const = 0;
  virtual void Write8(u32 address, u8 value) = 0;
};

inline constexpr u32 SCENE_ROOT = 0x8059FF80;  // g_gfSceneRoot (.sbss)
inline constexpr u32 LAYER_FLAGS = 0x399;
inline constexpr u32 LAYER_STRIDE = 0x18;
inline constexpr int LAYERS = 9;
inline constexpr u8 LAYER_DRAW = 0x80;
inline constexpr u32 ROOT_SHADOW = 0x464;
inline constexpr u8 SHADOW_ON = 0x40;
inline constexpr u32 LAYER_COPY = 0x4F8;  // per layer {u8 on, s8 gfCopyEFBMgr slot}
inline constexpr u8 NO_COPY = 0xFF;

// What one hidden pass cleared, to put back.
class Hider
{
public:
  // Clears the bits for one pass. False (nothing written) when the scene root is not in RAM.
  bool Hide(Memory& memory);
  // Puts back what Hide cleared, unless the game wrote that byte since.
  void Restore(Memory& memory);
  int Pending() const { return m_count; }
  u64 Passes() const { return m_passes; }

private:
  struct Cleared
  {
    u32 address = 0;
    u8 before = 0;
    u8 written = 0;
  };
  std::array<Cleared, 2 * LAYERS + 1> m_cleared{};
  int m_count = 0;
  u64 m_passes = 0;
};

// The pass about to run is a rollback re-run and another re-run follows it, so its picture is
// never shown. Set by whatever drives the re-runs (Orca::Net's session through RingPort, omc's
// Live, the harness) before the boundary that starts that pass ends; CPU thread.
void SetRerunFollows(bool follows);
bool RerunFollows();

// On for a Brawl-disc profile unless YG_RERUN_HIDE=0.
bool Enabled();
// YG_RERUN_HIDE=1: also in sessions whose checksums cover all of RAM (Orca::Net), which a hidden
// pass changes; their two sides then report a desync, so only for measurements.
bool ForcedOn();

// Rollback::OnFrameBoundary: Restore first thing, before any save or load; Apply last, once the
// pass that runs next is known. Apply hides that pass if it is a re-run another re-run follows;
// true when it did.
void OnBoundaryStart(Core::System& system);
bool OnBoundaryEnd(Core::System& system, bool rerun);
u64 HiddenPasses();

// The BO backend's sessions (Orca/BrawlOnline/ProtoHooks): her protocol compares her SessionHealth
// CRC32 of gameplay regions, and her client hides the same passes (ResimHide), so a BO match hides
// them whatever the profile, unless YG_RERUN_HIDE=0. Its loop top drives the hide: BoBoundaryStart
// before the boundary's save or load, BoBoundaryEnd once the next pass is known (a re-run another
// re-run follows). While a BO session is on, OnBoundaryStart/End (Orca's own boundary) stand aside,
// so one pass is never hidden twice.
void SetBoSession(bool on);
void BoBoundaryStart(Core::System& system);
bool BoBoundaryEnd(Core::System& system, bool rerun, bool follows);
// Whether the pass that ran last (the one the current boundary ends) was hidden.
bool LastPassHidden();
}  // namespace Rollback::RerunHide
