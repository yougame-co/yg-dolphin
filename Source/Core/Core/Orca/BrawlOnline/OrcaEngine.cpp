// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Orca as the Brawl Online core's engine. For Brawl Online's own servers (the vendored core), the core's
// gameplay session runs on Orca as on a stock client: its loop-control calls, region-mode snapshots
// (Rollback/RegionRing.h), the session's deterministic GPU thread (FifoManager::
// SetRollbackSessionDeterminism, FlushGpuAtLoopTop) and its time sync (speed factor, throttle
// advance) are real. During the session CoreTiming paces the loop top or the first poll after a
// shown XFB copy. VideoCommon presents the finished picture on that schedule, and a
// rollback's time comes out of the next frame's slack. The loop top waits for file and sound
// loads unthrottled. Once the session enables audio waits, the DMA holds during those loads
// and for the fields the session re-runs.

#include "Core/Orca/BrawlOnline/OrcaEngine.h"

#include <algorithm>
#include <chrono>
#include <iterator>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "BrawlOnline/Engine.h"
#include "Common/Logging/Log.h"
#include "Core/Config/GraphicsSettings.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/CPU.h"
#include "Core/HW/SystemTimers.h"
#include "Core/HW/VideoInterface.h"
#include "Core/Orca/BoProto/Mm.h"
#include "Core/Orca/BrawlOnline/BoMode.h"
#include "Core/Orca/Profile.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/RegionRing.h"
#include "Core/Rollback/Rollback.h"
#include "Core/System.h"
#include "VideoCommon/Fifo.h"
#include "VideoCommon/VideoConfig.h"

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
                  "Orca engine: {} (the gameplay session's pacing) is not ported; ignored",
                  what);
  }
}

class OrcaEngine final : public ::BrawlOnline::Engine
{
public:
  ::BrawlOnline::EngineIdentity Identity() const override
  {
    return {"orca", BoProto::Mm::EngineVersion()};
  }

  // ---- The core's gameplay session's loop control (the vendored core; DolphinEngine.cpp:43-113) ----
  // Called on the CPU thread from the session's hooks (HersHooks): the PowerPC state is the
  // guest's at the hook.
  void ContinueFrame() override
  {
    auto& ppc = Ppc();
    ppc.gpr[25] = 1;  // the replaced li r25,1
    ppc.npc = ::BrawlOnline::LOOP_TOP + 4;
  }
  void SkipFrame() override
  {
    auto& ppc = Ppc();
    ppc.gpr[25] = 1;
    ppc.npc = ::BrawlOnline::LOOP_END;  // hooked: the pass ends without running the frame
  }
  void BackToLoopTop() override { Ppc().npc = ::BrawlOnline::LOOP_TOP; }
  void FinishFrameEnd() override
  {
    auto& system = Core::System::GetInstance();
    auto& ppc = system.GetPPCState();
    const Core::CPUThreadGuard guard(system);
    // The replaced stw r0,0x100(r23), before the next loop top's save (HLE_Misc.cpp:350-354).
    PowerPC::MMU::HostWrite<u32>(guard, ppc.gpr[0], ppc.gpr[23] + 0x100);
    ppc.npc = ::BrawlOnline::FRAME_END + 4;
  }
  void CallFromLoopTop(u32 function, std::initializer_list<u32> args) override
  {
    auto& ppc = Ppc();
    int r = 3;
    for (const u32 a : args)
      ppc.gpr[r++] = a;
    ppc.spr[SPR_LR] = ::BrawlOnline::LOOP_TOP;  // returns into the loop-top hook
    ppc.npc = function;
  }
  u32 Gpr(int index) const override { return Ppc().gpr[index]; }
  void SaveGuestRegs(::BrawlOnline::GuestRegs* out) const override
  {
    const auto& ppc = Ppc();
    std::copy(std::begin(ppc.gpr), std::end(ppc.gpr), out->gpr.begin());
    for (size_t i = 0; i < out->ps.size(); ++i)
      out->ps[i] = {ppc.ps[i].PS0AsU64(), ppc.ps[i].PS1AsU64()};
    std::copy(std::begin(ppc.cr.fields), std::end(ppc.cr.fields), out->cr.begin());
    out->fpscr = ppc.fpscr.Hex;  // Orca keeps no lazy FPRF, so the register is current
    out->xer_ca = ppc.xer_ca;
    out->xer_so_ov = ppc.xer_so_ov;
    out->xer_stringctrl = ppc.xer_stringctrl;
    out->lr = ppc.spr[SPR_LR];
    out->ctr = ppc.spr[SPR_CTR];
  }
  void RestoreGuestRegs(const ::BrawlOnline::GuestRegs& in) override
  {
    auto& ppc = Ppc();
    std::copy(in.gpr.begin(), in.gpr.end(), std::begin(ppc.gpr));
    for (size_t i = 0; i < in.ps.size(); ++i)
      ppc.ps[i].SetBoth(in.ps[i][0], in.ps[i][1]);
    std::copy(in.cr.begin(), in.cr.end(), std::begin(ppc.cr.fields));
    const bool rounding_changed = ppc.fpscr.Hex != in.fpscr;
    ppc.fpscr.Hex = in.fpscr;
    if (rounding_changed)
      PowerPC::RoundingModeUpdated(ppc);
    ppc.xer_ca = in.xer_ca;
    ppc.xer_so_ov = in.xer_so_ov;
    ppc.xer_stringctrl = in.xer_stringctrl;
    ppc.spr[SPR_LR] = in.lr;
    ppc.spr[SPR_CTR] = in.ctr;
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

  // A re-run is unthrottled and its picture is not presented. The audio clock can wait for it.
  void SetRollbackResimulating(bool resimulating) override
  {
    const bool was_resimulating = Rollback::IsResimulating();
    Rollback::SetResimulating(resimulating);
    if (!resimulating && Timing().InPacedSession())
      Timing().EndRollbackResimulation(was_resimulating);
  }

  // ---- The core's gameplay session's GPU: the frame that just ended goes to the GPU now ----
  // (the session turned the deterministic GPU thread on at its start).
  void FlushGpuAtLoopTop() override
  {
    Core::System::GetInstance().GetFifo().RunGpuAtFrameBoundary();
  }

  // ---- The core's gameplay session's time sync ----
  // The emulation speed times the factor; an advance moves the throttle's reference earlier, so the
  // next frames run that much sooner (her CoreTimingManager::AdvanceThrottle).
  void SetRollbackSpeedAdjustment(double factor) override { Timing().SetSpeedAdjustment(factor); }
  void AdvanceThrottle(DT amount) override { Timing().AdvanceThrottle(amount); }

  // ---- The gameplay session's host clock and presentation ----
  void SetPresentPacing([[maybe_unused]] bool on) override
  {
#ifdef ORCA_BO_SERVERS_HERS_FULL
    Timing().SetPresentPacing(on && Enabled());
#endif
  }
  void SetPacedSleepLead(PacedSleepLead lead) override { Timing().SetPacedSleepLead(lead); }
  void BeginRollbackBurst() override { Timing().BeginRollbackBurst(); }
  DT TakeMaxBehindSchedule() override { return Timing().TakeMaxBehindSchedule(); }
  std::optional<TimePoint> ScheduledHostTime() override { return Timing().ScheduledHostTime(); }
  void SetFrameEndPresent(bool on) override
  {
    // The core also sets this back to true after the game. Orca's menus keep their own pacing.
    Timing().SetFrameEndPresent(on && FrameEndPacingAllowed());
  }
  bool PaceLoopTop() override { return Timing().PaceLoopTop(); }
  void ResetThrottleToNow() override { Timing().ResetThrottleToNow(); }
  void SleepUntil(TimePoint time_point) override { Timing().SleepUntil(time_point); }

#ifdef ORCA_BO_SERVERS_HERS_FULL
  // The core asks before StartRunning, only for automatic local delay. The frame-end picture
  // comes one field earlier. A delay the player specified in frames stays as set.
  int ProfileDelayFrames() const override
  {
    static const bool frame_end = !Orca::GetEnv("PPR_GPRB_FRAME_END").starts_with('0');
    const bool supported = g_backend_info.bSupportsCopyToVram &&
                           !Config::Get(Config::GFX_HACK_DISABLE_COPY_TO_VRAM);
    return Enabled() && frame_end && FrameEndPacingAllowed() && supported &&
           CoreTiming::CoreTimingManager::SessionImmediateXFB();
  }
#endif

  // The countdown can wait for loads before StartRunning turns on the session's pacing.
  void SetRollbackLoadWait([[maybe_unused]] bool waiting) override
  {
#ifdef ORCA_BO_SERVERS_HERS_FULL
    Timing().SetRollbackLoadWait(waiting && Enabled());
#endif
  }
  void SetRollbackAudioWaits(bool wait) override
  {
    auto& timing = Timing();
    timing.SetRollbackAudioWaits(wait && timing.InPacedSession());
  }
  void AddRollbackAudioPause(s64 ticks) override { Timing().AddRollbackAudioPause(ticks); }

  // ---- The core's gameplay session's snapshots: region mode on Orca's copy-on-write tracker ----
  // (Rollback/RegionRing.h). Only the session's region set (minus its excludes, the mailbox among
  // them) and the main thread's registers go back on a load, as on a stock client.
  void BeginRegionMode(const Ranges& ranges, const Ranges& exclude) override
  {
    Rollback::GameplayRegionRing().Begin(Core::System::GetInstance(), ranges, exclude);
  }
  void EndRegionMode() override { Rollback::GameplayRegionRing().End(); }
  // Only her "whole" comparison set asks for this (GameplaySession.cpp:4832-4842): Orca has no
  // whole-machine ring for the session, so the set stays a region set.
  void ToggleFrameSave() override { Unsupported("ToggleFrameSave (the \"whole\" region set)"); }
  void SaveFrame(s64 tag) override
  {
    Rollback::GameplayRegionRing().Save(Core::System::GetInstance(), tag);
  }
  bool LoadFrame(int frames_back) override
  {
    return Rollback::GameplayRegionRing().Load(Core::System::GetInstance(), frames_back);
  }
  int SlotsBackForTag(s64 tag) const override
  {
    return Rollback::GameplayRegionRing().SlotsBackForTag(tag);
  }
  int RingCount() const override { return Rollback::GameplayRegionRing().Count(); }
  std::vector<std::pair<std::string, double>> SnapshotStats() const override
  {
    return Rollback::GameplayRegionRing().Stats();
  }
  std::vector<std::pair<u32, u64>> PartialGranuleSkips() const override
  {
    return Rollback::GameplayRegionRing().PartialGranules();
  }

  // ---- The plugin's mailbox, as the game bridge found it ----
  // The session excludes it from its region set (GameplaySession.cpp:4858-4862): the bridge
  // writes it from the host.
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
  static bool FrameEndPacingAllowed()
  {
    static const bool on = !Orca::GetEnv("PPR_FRAME_END_PACING").starts_with('0');
    return on;
  }

  static PowerPC::PowerPCState& Ppc() { return Core::System::GetInstance().GetPPCState(); }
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
