// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/LinkSession.h"

#include <algorithm>
#include <atomic>
#include <functional>
#include <mutex>
#include <optional>
#include <utility>

#include "Common/Logging/Log.h"
#include "Core/Core.h"
#include "Core/HW/CPU.h"
#include "Core/Rollback/SessionPort.h"
#include "Core/System.h"

namespace Rollback::LinkSession
{
namespace
{
// Armed setups wait here until the first boundary of the session boot (any thread writes it).
std::mutex s_mutex;
std::optional<Setup> s_armed;
std::optional<std::string> s_stop_reason;
std::atomic<bool> s_active{false};
std::atomic<bool> s_running{false};

// The running session: CPU thread only.
struct Run
{
  Setup setup;
  std::unique_ptr<RingPort> port;
  std::unique_ptr<Orca::Net::Session> session;
  // The frame the next boundary completes (-1 before the first frame runs).
  int completed = -1;
};
std::optional<Run> s_run;
Orca::Net::Stats s_last_stats;

bool Stopping(Core::System& system)
{
  return Core::GetState(system) == Core::State::Stopping ||
         system.GetCPU().GetState() != CPU::State::Running;
}

void End(const std::string& reason)
{
  if (!s_run)
    return;
  Run run = std::move(*s_run);
  s_run.reset();
  s_last_stats = run.session->GetStats();
  run.session.reset();
  run.port.reset();
  {
    std::lock_guard lock(s_mutex);
    s_running.store(false);
    // A setup armed while this session ran starts at a later boundary.
    s_active.store(s_armed.has_value());
  }
  NOTICE_LOG_FMT(ROLLBACK,
                 "Link session ended: {} ({} rollbacks, {} re-run frames, {} stalls, {} checksums "
                 "matched, confirmed frame {})",
                 reason, s_last_stats.rollbacks, s_last_stats.resimulated_frames,
                 s_last_stats.stalls, s_last_stats.checksums_matched, s_last_stats.confirmed_frame);
  if (run.setup.on_end)
    run.setup.on_end(reason);
}

// The embedder's frame hook, after a step that runs `frame` (as OnlineMatch's ConfirmResults
// counts final frames: the running frame, at most one past the confirmed one).
void NotifyFrame(const Core::CPUThreadGuard& guard, const Run& run, int frame)
{
  if (!run.setup.on_frame)
    return;
  const int final_frame = std::min(frame, run.session->ConfirmedFrame() + 1);
  run.setup.on_frame(guard, frame, final_frame, run.session->Resimulating());
}
}  // namespace

void Arm(Setup setup)
{
  std::lock_guard lock(s_mutex);
  s_armed = std::move(setup);
  // A Stop meant for a running session still ends that one.
  if (!s_running.load())
    s_stop_reason.reset();
  s_active.store(true);
}

void Stop(std::string reason)
{
  std::optional<Setup> dropped;
  {
    std::lock_guard lock(s_mutex);
    if (s_running.load())
    {
      s_stop_reason = std::move(reason);
    }
    else if (s_armed)
    {
      dropped = std::move(s_armed);
      s_armed.reset();
      s_active.store(false);
    }
    // With nothing armed or running there is nothing to stop.
  }
  if (dropped && dropped->on_end)
    dropped->on_end("");
}

bool Active()
{
  return s_active.load();
}

bool Running()
{
  return s_running.load();
}

std::optional<int> OnBoundary(const Core::CPUThreadGuard& guard,
                              const std::function<Orca::Net::Pad(int)>& sample_local)
{
  Core::System& system = guard.GetSystem();
  bool started_now = false;
  if (!s_run)
  {
    std::lock_guard lock(s_mutex);
    if (!s_armed)
      return std::nullopt;
    Run run;
    run.setup = std::move(*s_armed);
    s_armed.reset();
    if (!run.setup.transport)
    {
      s_active.store(false);
      return std::nullopt;
    }
    const Orca::Net::Config& config = run.setup.config;
    run.port = std::make_unique<RingPort>(system, config.max_rollback);
    run.session = std::make_unique<Orca::Net::Session>(config, *run.port, *run.setup.transport);
    s_run = std::move(run);
    s_running.store(true);
    started_now = true;
    const Orca::Net::Config& running = s_run->setup.config;
    NOTICE_LOG_FMT(ROLLBACK,
                   "Link session: {} seats, local seat {}, input delay {} (max {}), max rollback "
                   "{}, checksum every {}",
                   running.seats, running.local_seat, running.input_delay, running.max_delay,
                   running.max_rollback, running.checksum_every);
  }
  // Outside the lock: on_start may call Stop.
  if (started_now && s_run->setup.on_start)
    s_run->setup.on_start();

  std::optional<std::string> stop;
  {
    std::lock_guard lock(s_mutex);
    stop = std::exchange(s_stop_reason, std::nullopt);
  }
  if (stop)
  {
    End(*stop);
    return std::nullopt;
  }

  Run& run = *s_run;
  if (Stopping(system))
  {
    End("stopped");
    return std::nullopt;
  }
  const int local_seat = run.session->LocalSeat();
  bool gave_up = false;
  const Orca::Net::Step step = StepSession(
      *run.session, *run.port, run.completed,
      [&sample_local, local_seat] { return sample_local(local_seat); },
      [&system] { return Stopping(system); }, std::chrono::microseconds{1000},
      run.setup.give_up_after, &gave_up);
  switch (step.kind)
  {
  case Orca::Net::StepKind::Ended:
  {
    const std::string error = run.session->Error();
    End(gave_up        ? "the other player stopped answering" :
        error.empty()  ? "stopped while waiting" :
                         error);
    return std::nullopt;
  }
  case Orca::Net::StepKind::Rollback:
    run.completed = step.frame;
    // The state is the start of step.frame (RingPort loaded it in StepSession).
    NotifyFrame(guard, run, step.frame);
    return step.frame;
  default:
    run.completed = step.frame;
    if (step.kind == Orca::Net::StepKind::Run)
      NotifyFrame(guard, run, step.frame);
    return std::nullopt;
  }
}

void OnEmulationStop()
{
  End("stopped");
  std::lock_guard lock(s_mutex);
  s_stop_reason.reset();
}

Orca::Net::Stats Stats()
{
  return s_run && s_run->session ? s_run->session->GetStats() : s_last_stats;
}
}  // namespace Rollback::LinkSession
