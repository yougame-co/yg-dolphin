// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// A fixed-seat Orca session over a transport an embedder hands in: every player boots the same
// game at the same time and the session runs from the boot's first frame boundary, with no room, no
// drop-in and no keyframes. The embedder's own online code (a game's matchmaking, built into Orca)
// owns the connection; Orca owns the rollback.
//
// The embedder arms the session (Arm), then boots the game under an Orca session (Orca/Reboot.h,
// ORCA_SESSION=1 with a profile). The first frame boundary of that boot starts the session; every
// boundary after it steps it. When the session ends (the link drops, a desync, or the embedder's
// Stop), `on_end` is called once, on the CPU thread, with the reason.

#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "Core/Orca/Session/Session.h"

namespace Core
{
class CPUThreadGuard;
}

namespace Rollback::LinkSession
{
struct Setup
{
  Orca::Net::Config config;
  std::unique_ptr<Orca::Net::Transport> transport;
  // How long a stall waits for the other players before the session ends (zero: never).
  std::chrono::milliseconds give_up_after{10'000};
  // Called once on the CPU thread at the session's first boundary, once the boot has its profile
  // (for a check both sides make on the booted game). Optional.
  std::function<void()> on_start;
  // Called once when the session ends, on the CPU thread (or with "" when Stop drops it before
  // it started).
  std::function<void(const std::string& reason)> on_end;
  // Called on the CPU thread at each boundary that runs a frame (first runs and rollback re-runs),
  // with the state at the start of `frame`. The states at the start of frames through
  // `final_frame` are final (every input before them confirmed), so what was read from them is
  // the same on every machine; `resimulating` is a rollback's re-run. Read only: it must not write
  // emulated memory. Optional.
  std::function<void(const Core::CPUThreadGuard& guard, int frame, int final_frame,
                     bool resimulating)>
      on_frame;
};

// Any thread: the next session boot runs `setup`. Replaces an armed session that has not started;
// armed while a session runs, it starts at the first boundary after that one ends (the embedder
// boots again first, as for any session).
void Arm(Setup setup);
// Any thread: ends the running session at the next boundary, or drops an armed one that has not
// started. Does nothing when neither.
void Stop(std::string reason);
// A session is armed or running.
bool Active();
// The session is running (its first boundary has passed).
bool Running();

// CPU thread, from Rollback::OnFrameBoundary, while Active(): starts or steps the session.
// `sample_local(seat)` reads the local player's pad for the next frame. Returns the frame a
// rollback rewound to, if any.
std::optional<int> OnBoundary(const Core::CPUThreadGuard& guard,
                              const std::function<Orca::Net::Pad(int)>& sample_local);
// CPU thread, after the run loop has left (Core.cpp): ends a running session ("stopped") while
// snapshot tracking is still on, so the ring is released cleanly.
void OnEmulationStop();

// CPU thread only (the running session is CPU-thread state): its stats, or the last session's.
Orca::Net::Stats Stats();
}  // namespace Rollback::LinkSession
