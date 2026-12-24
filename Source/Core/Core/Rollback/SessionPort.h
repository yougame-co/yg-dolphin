// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// The emulator side of an Orca rollback session: implements Orca::Net::Game on the snapshot ring.

#pragma once

#include <array>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/CoreTiming.h"
#include "Core/Rollback/CatchUp.h"
#include "Core/Orca/Session/Session.h"
#include "Core/Rollback/RegionRing.h"
#include "Core/Rollback/Rollback.h"
#include "Core/Rollback/SessionClock.h"
#include "InputCommon/GCPadStatus.h"

namespace Core
{
class System;
}

namespace Orca
{
struct Profile;
namespace Audio
{
struct Nw4rTable;
}
}

namespace Rollback
{
namespace OnlineMatch
{
class StallBudget;
}
struct EarlyDecision;
// Create and destroy only on the CPU thread at a frame boundary, or after emulation stops: SI
// polls read the active port's pads, and the destructor resets the ring and the NAND journal.
class RingPort final : public Orca::Net::Game
{
public:
  // `max_rollback` is the session's Config::max_rollback. `unthrottled` is for tests.
  RingPort(Core::System& system, int max_rollback, bool unthrottled = false,
           std::optional<SessionClock> clock = std::nullopt);
  // Offline probe only. A replay supplies its own pads, so this port never becomes Active().
  RingPort(Core::System& system, std::unique_ptr<RegionRing> replay_ring,
           const Orca::Audio::Nw4rTable* nw4r = nullptr);
  // Call once after I/O settles, before the session's first save. Any miss keeps Whole.
  void TryBeginRegionMode(const Orca::Profile& profile, std::string_view region_id,
                          const RegionRing::Ranges& extra_excludes = {});
  bool RegionMode() const { return m_region != nullptr; }
  bool HasRegionFrame(int frame) const;
  // OMC keeps one confirmed Whole snapshot independent of Region's undo log.
  // Returns RAM bytes copied, or nullopt if device serialization failed.
  std::optional<std::size_t> SaveRecoveryPoint(bool fail_state_for_test = false);
  void EndRegionMode();
  bool RecoverWhole();
  void DropRegionTrackingForTest();
  void BeginSoundPass(int frame);
  void FinishRegionAudio();
  ~RingPort() override;
  RingPort(const RingPort&) = delete;
  RingPort& operator=(const RingPort&) = delete;

  bool Save(int frame) override;
  void RequestPortableSave(int frame) { m_portable_frame = frame; }
  u64 BeginExport(int frame, MachineImage* image) const { return m_ring.BeginExport(frame, image); }
  bool Load(int frame) override;
  void SetPads(int frame, const Orca::Net::Pads& pads) override;
  void SetResimulating(bool resimulating) override;
  void SetRerunFollows(bool follows) override;
  std::optional<u64> SnapshotChecksum(int frame) override;
  std::vector<u16> BlockMap(int frame) const override;
  std::string HostCpu() const override;
  void ResetPacing() override;
  // OMC1 owns all drift compensation, including after a rollback.
  void UseExternalPacing() { m_external_pacing = true; }
  void StretchPacing(std::chrono::microseconds per_frame, int frames) override;
  // Time sync v2 (Omc/TimeSync2.h): its trim (at most 1% shorter) applies even on a frame already late, so
  // a PC that is late now and then still gains on a peer ahead of it in the frames after; and CatchUp keeps
  // at most `keep_ms` of a re-run's lateness on its slow repayment. Off (false): as before.
  void SetTimeSync2(bool on, double keep_ms);
  // Time sync v2: the next first run starts a whole frame earlier, without its wait, if it is on schedule.
  // On a frame already late the skip is dropped: this PC is already running as fast as it can, and an
  // earlier target would only be caught up later, in a burst.
  void SkipWait() { m_skip_pending = true; }
  int SkipsApplied() const { return m_skips_applied; }
  int SkipsDropped() const { return m_skips_dropped; }
  // Tests: the virtual schedule's next due time (microseconds), with a SessionClock.
  std::optional<double> VirtualDueUs() const { return m_virtual_due_us; }
  double SaveMs() const override { return m_save_ms; }

  // What port `port` (0-3) reports this frame. The local pad also comes from the session, so both
  // machines see the same bytes.
  GCPadStatus Pad(int port) const { return m_pads[port]; }

  // Drop-in: a joining player replays the host's frames at full speed, without rendering or sound,
  // until it catches up. Pacing restarts when it does.
  void SetCatchingUp(bool catching_up);
  bool CatchingUp() const { return m_catching_up; }
  // True during a rollback re-run. Rollback::IsResimulating() also covers catch-up.
  bool Resimulating() const { return m_resimulating; }
  // Drop-in: loads the host's keyframe as the state at the start of `frame`. Call from the
  // frame-boundary hook, like Load.
  bool LoadImage(MachineImage image, int frame);

  // The port of the running session, or null.
  static RingPort* Active();

private:
  Core::System& m_system;
  // Holds the newest max_rollback + 2 saves. That is enough: the session stalls once it is
  // max_rollback frames past the confirmed one, so any frame it loads or checksums has at most
  // max_rollback newer saves. This also holds with sparse snapshots (Config::snapshot_every).
  SnapshotRing m_ring;
  std::unique_ptr<RegionRing> m_region;
  void BeginRegionAudio(const Orca::Audio::Nw4rTable* nw4r);
  bool m_dedupe = false;
  bool m_pause_audio = false;
  s64 m_ticks_at_load = 0;
  int m_portable_frame = -1;
  // The block maps of the newest checksummed frames. The snapshot itself is gone by the time a
  // peer's checksum shows a desync, so each map is made with its checksum.
  std::map<int, std::vector<u16>> m_block_maps;
  // Smoothed wall time of one Save; 0 until measured. Saves that allocate are skipped.
  double m_save_ms = 0;
  std::array<GCPadStatus, Orca::Net::MAX_SEATS> m_pads;
  bool m_unthrottled;
  // The test schedule is independent of CoreTiming's host-time reference. Never sleep on it.
  const std::optional<SessionClock> m_clock;
  std::optional<double> m_virtual_due_us;
  bool m_resimulating = false;
  bool m_catching_up = false;
  // The frame saved since the emulator last ran, since a stalled boundary asks to save it again.
  int m_saved_since_run = -1;
  // The throttle reference from before a rollback load, restored when the re-run ends.
  std::optional<std::pair<s64, TimePoint>> m_reference_before_load;
  // StretchPacing: moved onto the throttle reference as each of the next m_stretch_frames frames
  // starts its first run.
  std::chrono::microseconds m_stretch_per_frame{};
  int m_stretch_frames = 0;
  bool m_stretch_always = false;
  // SkipWait: pending until the next first run; applied only on schedule.
  bool m_skip_pending = false;
  int m_skips_applied = 0, m_skips_dropped = 0;
  // A re-run's lateness, taken back over the next frames (CatchUp.h).
  bool m_external_pacing = false;
  Rollback::CatchUp m_catch_up;

public:
  const Rollback::CatchUp& CatchUpLog() const { return m_catch_up; }
};

// Rollbacks in a frame's spare time, with CoreTiming::SetEarlyPoll. Next-gen dual core only.
bool CanRollBackEarly(Core::System& system);
// At a boundary reached before its frame is due: waits until then. True if a rollback fits in before
// that: run it, then ask again at the next boundary. `wrong_frames` reads the packets that are in and
// returns how many frames have to run again.
// With a sample callback, a deep correction can span the deadline. CoreTiming invokes it
// once on the emulation thread if the re-runs are still running when input is due.
bool EarlyRollbackDue(Core::System& system, const std::function<int()>& wrong_frames,
                      const std::function<void()>& sample = {}, EarlyDecision* decision = nullptr);

// Runs one session frame boundary: reports the completed frame and the local pad, then loops on
// stalls (sleeping `stall_wait`) and time-sync waits (sleeping one frame) until the session moves
// on or `stopping()` returns true.
//
// Returns Run or Rollback (after a Rollback the state is the start of step.frame), or Ended (see
// Session::Error). Holding longer than `give_up_after` (zero = never) also returns Ended and sets
// *gave_up, unless `hold_silence(now)` says the room is still holding the peer.
// `sample_local` is called once, and again after each wait so the next frame uses a fresh
// pad; stall retries reuse the first sample. `waited`, if given, gets the time spent waiting (from
// the first stall or time-sync step to the last call), which is not this machine's work.
// The optional budget observes actual stalls and room recovery through the same polling path.
Orca::Net::Step StepSession(Orca::Net::Session& session, Orca::Net::Game& game, int completed_frame,
                            const std::function<Orca::Net::Pad()>& sample_local,
                            const std::function<bool()>& stopping,
                            std::chrono::microseconds stall_wait,
                            std::chrono::milliseconds give_up_after = {}, bool* gave_up = nullptr,
                            std::chrono::nanoseconds* waited = nullptr,
                            const std::function<bool(std::chrono::steady_clock::time_point)>&
                                hold_silence = {},
                            OnlineMatch::StallBudget* stall_budget = nullptr,
                            const std::function<bool(std::chrono::steady_clock::time_point)>&
                                room_recovering = {});
// Samples each local seat once; stall retries reuse all samples, waits refresh all of them.
Orca::Net::Step StepSession(Orca::Net::Session& session, Orca::Net::Game& game, int completed_frame,
                            const std::function<Orca::Net::Pad(int)>& sample_local,
                            const std::function<bool()>& stopping,
                            std::chrono::microseconds stall_wait,
                            std::chrono::milliseconds give_up_after = {}, bool* gave_up = nullptr,
                            std::chrono::nanoseconds* waited = nullptr,
                            const std::function<bool(std::chrono::steady_clock::time_point)>&
                                hold_silence = {},
                            OnlineMatch::StallBudget* stall_budget = nullptr,
                            const std::function<bool(std::chrono::steady_clock::time_point)>&
                                room_recovering = {});
}  // namespace Rollback
