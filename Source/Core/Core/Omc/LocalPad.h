// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// This player's controller, and a controller reading as the game's own pad structure. The
// conversion is ported from Brawl Online's core.

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <utility>

#include "Common/CommonTypes.h"
#include "InputCommon/GCPadStatus.h"

namespace ControllerEmu
{
class ControlGroup;
}

namespace Omc
{
// OMC_BPP0_PAD_BYTES: this header is also for code without libomc.
inline constexpr std::size_t PAD_BYTES = 64;

// This run plays contract matches (an OMC_* variable, or the YouGame app started this native build:
// ArmedByBuild) and the player's own serial ports are set to the GameCube adapter. The session's ports
// are always standard controllers, so the adapter is read here.
bool WantsAdapter();

// Only while picking for a new search. CPU thread, between SI reads and the next menu frame.
// Start belongs to the online menu. A tap of B still lifts a placed token in the game.
class FighterInput
{
public:
  void Enable(bool enabled)
  {
    if (enabled != m_enabled)
    {
      m_enabled = enabled;
      m_before = BUTTONS;  // Ignore a press carried over from the previous page.
      m_pressed = 0;
      m_lifting = false;
      m_held = 0;
    }
  }
  bool Enabled() const { return m_enabled; }
  // B is picking the fighter up again.
  bool Lifting() const { return m_lifting; }
  void Placed(bool placed) { m_placed = placed; }
  GCPadStatus Read(GCPadStatus pad)
  {
    if (m_enabled)
    {
      const u16 fresh = pad.button & BUTTONS & ~m_before;
      if (!(pad.button & PAD_BUTTON_B))
      {
        m_lifting = false;
        m_held = 0;
      }
      else if (fresh & PAD_BUTTON_B)
      {
        m_lifting = m_placed;
        if (!m_lifting)
          m_pressed |= PAD_BUTTON_B;
      }
      if (!(pad.button & PAD_BUTTON_B))
        m_pressed |= fresh & PAD_BUTTON_START;
      m_before = pad.button;
      pad.button &= ~PAD_BUTTON_START;
      if (!m_lifting || !m_placed)
      {
        pad.button &= ~PAD_BUTTON_B;
        pad.analogB = 0;
      }
    }
    return pad;
  }
  u16 Take()
  {
    // Count menu frames, not controller polls. Holding through the lift still goes back.
    if (m_lifting && !m_placed && ++m_held >= 30)
      m_pressed |= PAD_BUTTON_B;
    const u16 pressed = m_pressed;
    m_pressed = 0;
    return pressed;
  }

private:
  static constexpr u16 BUTTONS = PAD_BUTTON_START | PAD_BUTTON_B;
  bool m_enabled = false;
  bool m_placed = false;
  bool m_lifting = false;
  u32 m_held = 0;
  u16 m_before = BUTTONS;
  u16 m_pressed = 0;
};

inline FighterInput g_fighter_input;

// B on the character select with the other player there. The press that picks the fighter up again
// does only that: until B is let go the game sees no more of it, so leaving takes another press,
// held as the game wants it. BACK lies right above the first fighters: there the hand stops at the
// top row, and goes on once the stick has pushed against that edge for a moment. Everything else,
// START too, passes. CPU thread.
class LiftPress
{
public:
  static constexpr u32 PUSH_FRAMES = 30;

  // Each menu frame. `out`: the token isn't in the hand. `lying`: nor flying there.
  // `under_back`: the hand is at that edge.
  void Frame(bool on, bool out = false, bool lying = false, bool under_back = false)
  {
    if (on && !m_on)
      m_spent = m_down;  // Still down from the screen before.
    m_on = on;
    m_out = out;
    m_lying = lying;
    m_edge = on && under_back;
    m_push = m_edge && m_pushing ? std::min(m_push + 1, PUSH_FRAMES) : 0;
  }
  bool On() const { return m_on; }
  GCPadStatus Read(GCPadStatus pad)
  {
    const bool down = (pad.button & PAD_BUTTON_B) != 0;
    if (!down)
      m_lifting = m_spent = false;
    else if (!std::exchange(m_down, true))
      m_lifting = m_out;
    m_down = down;
    m_spent |= m_lifting && !m_lying;
    if (m_on && m_spent)
    {
      pad.button &= ~PAD_BUTTON_B;
      pad.analogB = 0;
    }
    constexpr u8 CENTER = GCPadStatus::MAIN_STICK_CENTER_Y, PUSH = CENTER + 40;
    m_pushing = pad.stickY >= PUSH;
    if (m_edge && m_push < PUSH_FRAMES)
      pad.stickY = std::min(pad.stickY, CENTER);
    return pad;
  }

private:
  bool m_on = false, m_out = false, m_lying = false;
  bool m_edge = false, m_pushing = false;
  u32 m_push = 0;
  bool m_down = false, m_lifting = false, m_spent = false;
};

inline LiftPress g_lift_press;

class Peers;

// Assign in physical order once. A disconnected channel stays reserved until
// the attempt ends, including when a different channel becomes available.
class AdapterSeats
{
public:
  int Channel(int seat, unsigned connected);

private:
  std::array<int, 2> m_channels{-1, -1};
};

// CPU-thread scope from mesh admission through the last gameplay read.
class MeshPads final
{
public:
  explicit MeshPads(const Peers& peers);
  ~MeshPads();
  MeshPads(const MeshPads&) = delete;
  MeshPads& operator=(const MeshPads&) = delete;

private:
  int m_previous;
};

// Reads only the A and B bindings for the join panel (PAD_BUTTON_A, PAD_BUTTON_B), even while the
// game sees a neutral controller: UX/DialogInput.h MappedButtons.
// Start pauses and resumes a record the player watches. Each press counts once, and one already
// held as the record begins doesn't count.
class StartPress
{
public:
  bool Fresh(u16 buttons)
  {
    const bool down = (buttons & PAD_BUTTON_START) != 0;
    return !std::exchange(m_down, down) && down;
  }

private:
  bool m_down = true;
};
u16 MappedMenuButtons(const ControllerEmu::ControlGroup& buttons);
// MappedMenuButtons' A alone.
bool MappedConfirm(const ControllerEmu::ControlGroup& buttons);

// Menus: the app's controller or the adapter's, or nullopt for Dolphin's own mapping. `scripted`
// (a test harness's pad) stands in for every controller while the join panel is open. Whichever it
// reads reaches an open screen as its keys (UX/DialogInput.h), as ReadLocalPad's and
// WatchMenuCombo's reads do.
std::optional<GCPadStatus> MenuPad(std::optional<GCPadStatus> scripted = std::nullopt);

// While a match stands still and nothing reads the controller: Z and Start held for a second count
// as Escape, as they do in MenuPad. CPU thread only.
void WatchMenuCombo();

// This player has something to play with, the keyboard included. Wii Remotes don't count: a match's
// ports are GameCube controllers. Any thread.
bool HasController();

// Where a frame read's pad came from. Only the app's stream and the adapter change between frames on their own
// threads; Dolphin's own devices change only when this read polls them (UpdateInput, CPU thread).
enum class PadSource
{
  None,     // a test's script
  App,      // the YouGame app's controllers
  Adapter,  // a GameCube adapter
  Dolphin,  // Dolphin's own mapping (keyboard, controllers through ControllerInterface)
};

// Call once per frame, from the CPU thread. `source` (may be null) says where the pad came from.
// BO also needs the physical adapter channel to match raw samples to this frame's calibration.
GCPadStatus ReadLocalPad(PadSource* source = nullptr, int* channel = nullptr, int seat = 0);

#ifdef ORCA_BRAWL_ONLINE
// Sample only the device used by the last frame, without advancing shortcuts or consuming an origin.
std::optional<GCPadStatus> SampleBoPad(PadSource source, int channel);
#endif

// That source's newest raw pad now, without what a screen holds back from the game (UX/DialogInput.h),
// with no side effects and no polling: the app stream and the adapter under their own locks. Nothing for
// None and Dolphin (nothing new arrives there between frame reads). Any thread: the input-suggestion sampler's.
std::optional<GCPadStatus> PeekPad(PadSource source);

// `layout`: the port's button layout (omc_bpp0_setup::pad_layout).
std::array<u8, PAD_BYTES> GamePad(const GCPadStatus& status, std::span<const u8, 12> layout);
}  // namespace Omc
