// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Orca as the Brawl Online core's engine. Outside the core's own gameplay session (which Orca never
// runs: Orca's rollback is its own), the core asks its engine only who it is, where the plugin's
// mailbox is, and the emulated time: those are real. The rest drives that session's hooks, pacing
// and snapshots, which Orca does not have; each is inert and says so once in the log.

#include "Core/Orca/BrawlOnline/OrcaEngine.h"

#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "BrawlOnline/Engine.h"
#include "Common/Logging/Log.h"
#include "Common/Version.h"
#include "Core/CoreTiming.h"
#include "Core/HW/CPU.h"
#include "Core/HW/SystemTimers.h"
#include "Core/HW/VideoInterface.h"
#include "Core/Rollback/Rollback.h"
#include "Core/System.h"

namespace Orca::BoMode
{
namespace
{
// A call only the core's gameplay session makes: logged the first time.
void Unsupported(std::string_view what)
{
  static std::mutex mutex;
  static std::set<std::string_view> logged;
  std::lock_guard lock(mutex);
  if (logged.insert(what).second)
  {
    ERROR_LOG_FMT(BRAWLBACK,
                  "Orca engine: {} is the core's gameplay session's, which Orca does not run; "
                  "ignored",
                  what);
  }
}

class OrcaEngine final : public ::BrawlOnline::Engine
{
public:
  ::BrawlOnline::EngineIdentity Identity() const override
  {
    return {"orca", Common::GetScmDescStr()};
  }

  // ---- The core's gameplay session's hooks: not Orca's ----
  void ContinueFrame() override { Unsupported("ContinueFrame"); }
  void SkipFrame() override { Unsupported("SkipFrame"); }
  void BackToLoopTop() override { Unsupported("BackToLoopTop"); }
  void FinishFrameEnd() override { Unsupported("FinishFrameEnd"); }
  void CallFromLoopTop(u32, std::initializer_list<u32>) override
  {
    Unsupported("CallFromLoopTop");
  }
  u32 Gpr(int) const override
  {
    Unsupported("Gpr");
    return 0;
  }
  void SaveGuestRegs(::BrawlOnline::GuestRegs*) const override { Unsupported("SaveGuestRegs"); }
  void RestoreGuestRegs(const ::BrawlOnline::GuestRegs&) override
  {
    Unsupported("RestoreGuestRegs");
  }

  bool CpuRunning() const override
  {
    return Core::System::GetInstance().GetCPU().GetState() == CPU::State::Running;
  }

  // ---- Emulated time ----
  u64 GetTicks() const override { return Timing().GetTicks(); }
  u32 GetTicksPerSecond() const override
  {
    return Core::System::GetInstance().GetSystemTimers().GetTicksPerSecond();
  }
  u32 GetTicksPerField() const override
  {
    return Core::System::GetInstance().GetVideoInterface().GetTicksPerField();
  }
  u64 GetFakeTimeBase() const override
  {
    return Core::System::GetInstance().GetSystemTimers().GetFakeTimeBase();
  }
  // Orca's own re-run of frames after a rollback.
  bool IsRollbackResimulating() const override { return Rollback::IsResimulating(); }

  // ---- The core's gameplay session's pacing: not Orca's ----
  void SetRollbackResimulating(bool) override { Unsupported("SetRollbackResimulating"); }
  void SetRollbackLoadWait(bool) override { Unsupported("SetRollbackLoadWait"); }
  void SetRollbackAudioWaits(bool) override { Unsupported("SetRollbackAudioWaits"); }
  void AddRollbackAudioPause(s64) override { Unsupported("AddRollbackAudioPause"); }
  void SetRollbackSpeedAdjustment(double) override { Unsupported("SetRollbackSpeedAdjustment"); }
  void AdvanceThrottle(DT) override { Unsupported("AdvanceThrottle"); }
  void SetPresentPacing(bool) override { Unsupported("SetPresentPacing"); }
  void SetPacedSleepLead(PacedSleepLead) override { Unsupported("SetPacedSleepLead"); }
  void BeginRollbackBurst() override { Unsupported("BeginRollbackBurst"); }
  DT TakeMaxBehindSchedule() override
  {
    Unsupported("TakeMaxBehindSchedule");
    return DT::zero();
  }
  std::optional<TimePoint> ScheduledHostTime() override
  {
    Unsupported("ScheduledHostTime");
    return std::nullopt;
  }

  // Orca's throttle, as it is.
  void ResetThrottleToNow() override { Timing().ResetThrottleToNow(); }
  void SleepUntil(TimePoint time_point) override { Timing().SleepUntil(time_point); }

  // ---- The core's gameplay session's snapshots: not Orca's ----
  void BeginRegionMode(const Ranges&, const Ranges&) override { Unsupported("BeginRegionMode"); }
  void EndRegionMode() override { Unsupported("EndRegionMode"); }
  void ToggleFrameSave() override { Unsupported("ToggleFrameSave"); }
  void SaveFrame(s64) override { Unsupported("SaveFrame"); }
  bool LoadFrame(int) override
  {
    Unsupported("LoadFrame");
    return false;
  }
  int SlotsBackForTag(s64) const override
  {
    Unsupported("SlotsBackForTag");
    return 0;
  }
  int RingCount() const override
  {
    Unsupported("RingCount");
    return 0;
  }
  std::vector<std::pair<std::string, double>> SnapshotStats() const override
  {
    Unsupported("SnapshotStats");
    return {};
  }
  std::vector<std::pair<u32, u64>> PartialGranuleSkips() const override
  {
    Unsupported("PartialGranuleSkips");
    return {};
  }

  // ---- The plugin's mailbox, as the game bridge found it ----
  // Kept only: Orca's snapshots still cover it, which is right in a session (nothing services the
  // mailbox then, so it is the same on every machine).
  std::optional<PhysRange> MailboxRegion() const override
  {
    std::lock_guard lock(m_mailbox_mutex);
    return m_mailbox;
  }
  void SetMailboxRegion(u32 virt_addr, u32 size_bytes) override
  {
    std::lock_guard lock(m_mailbox_mutex);
    if (size_bytes == 0)
    {
      m_mailbox.reset();
      return;
    }
    const u32 phys = virt_addr & 0x1FFFFFFF;
    m_mailbox = PhysRange{phys, phys + size_bytes};
  }

private:
  static CoreTiming::CoreTimingManager& Timing()
  {
    return Core::System::GetInstance().GetCoreTiming();
  }

  mutable std::mutex m_mailbox_mutex;
  std::optional<PhysRange> m_mailbox;
};

OrcaEngine s_engine;
// At program load: the core's online code may ask for its engine before any game boots.
[[maybe_unused]] const bool s_registered = (::BrawlOnline::SetEngine(&s_engine), true);
}  // namespace

void RegisterEngine()
{
  ::BrawlOnline::SetEngine(&s_engine);
}
}  // namespace Orca::BoMode
