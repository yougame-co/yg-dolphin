// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/LoadWait.h"

#include <algorithm>
#include <array>
#include <iterator>

#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "Core/CoreTiming.h"
#include "Core/Omc/BrawlMatch.h"
#include "Core/Omc/Guest.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/Rollback.h"
#include "Core/System.h"

namespace Omc::LoadWait
{
namespace
{
constexpr u32 FILE_IO_MANAGER_PTR = 0x8059FFF4;
constexpr u32 FILE_IO_UPDATE = 0x80022F84;  // hands out queued requests, retires finished ones
constexpr u32 VI_WAIT_FOR_RETRACE = 0x801E892C;
constexpr u32 SOUND_SYSTEM_PTR = 0x805A01D0, SOUND_LOADER = 0xB98;
constexpr u32 MAX_RETRACES = 600;

struct Registers
{
  std::array<u32, 32> gpr;
  std::array<std::array<u64, 2>, 32> ps;
  std::array<u64, 8> cr;
  u32 fpscr, lr, ctr;
  u8 xer_ca, xer_so_ov;
  u16 xer_stringctrl;
};

// The game comes back to LOOP_TOP before the frame runs, so no snapshot is ever taken in between.
Registers s_saved;
bool s_waiting = false, s_update = false;
u32 s_retraces = 0;
bool s_stream_stuck = false;  // a music stream that never got ready: not waited for again
s64 s_counted_to = 0;  // the wait is in s_waited_ticks up to here
s64 s_waited_ticks = 0;
bool s_timed_out = false;
bool s_timeout_for_test = false;

void Save(const PowerPC::PowerPCState& ppc, Registers* out)
{
  std::copy(std::begin(ppc.gpr), std::end(ppc.gpr), out->gpr.begin());
  for (size_t i = 0; i < out->ps.size(); ++i)
    out->ps[i] = {ppc.ps[i].PS0AsU64(), ppc.ps[i].PS1AsU64()};
  std::copy(std::begin(ppc.cr.fields), std::end(ppc.cr.fields), out->cr.begin());
  out->fpscr = ppc.fpscr.Hex;
  out->xer_ca = ppc.xer_ca;
  out->xer_so_ov = ppc.xer_so_ov;
  out->xer_stringctrl = ppc.xer_stringctrl;
  out->lr = ppc.spr[SPR_LR];
  out->ctr = ppc.spr[SPR_CTR];
}

void Restore(const Registers& in, PowerPC::PowerPCState& ppc)
{
  std::copy(in.gpr.begin(), in.gpr.end(), std::begin(ppc.gpr));
  for (size_t i = 0; i < in.ps.size(); ++i)
    ppc.ps[i].SetBoth(in.ps[i][0], in.ps[i][1]);
  std::copy(in.cr.begin(), in.cr.end(), std::begin(ppc.cr.fields));
  ppc.fpscr.Hex = in.fpscr;
  PowerPC::RoundingModeUpdated(ppc);
  ppc.xer_ca = in.xer_ca;
  ppc.xer_so_ov = in.xer_so_ov;
  ppc.xer_stringctrl = in.xer_stringctrl;
  ppc.spr[SPR_LR] = in.lr;
  ppc.spr[SPR_CTR] = in.ctr;
}

// Sudden death starts the music again and rebuilds the stage once the stream is prepared, which
// another thread does.
bool PreparingStream(const Guest& g)
{
  // nw4r's SoundArchivePlayer in the sound system, and its list of streams.
  constexpr u32 STREAMS = 0x18C + 0x60 + 0x8, STREAM_LINK = 0xB8;
  constexpr u32 STREAM_FLAGS = 0x190, STREAM_FAILED = 0x194;
  const auto sound = g.Ptr(SOUND_SYSTEM_PTR);
  if (!sound)
    return false;
  const u32 end = *sound + STREAMS;
  auto node = g.Ptr(end);
  for (u32 i = 0; i < 16 && node && *node != end; ++i, node = g.Ptr(*node))
  {
    const u32 stream = *node - STREAM_LINK;
    // A byte each: set up, active, started, prepared.
    const u32 flags = g.U32(stream + STREAM_FLAGS);
    if ((flags >> 24) != 0 && (flags >> 16 & 0xFF) != 0 && (flags & 0xFF) == 0 &&
        g.U8(stream + STREAM_FAILED) == 0)
    {
      return true;
    }
  }
  return false;
}

bool Loading(const Guest& g)
{
  const bool stream = PreparingStream(g);
  // A rollback to before a stuck stream started must not wait for it again.
  if (!stream && !Rollback::IsResimulating())
    s_stream_stuck = false;
  if (stream && !s_stream_stuck)
    return true;
  // Two request queues; a queue's count is the low half of its list's first word.
  if (const auto manager = g.Ptr(FILE_IO_MANAGER_PTR))
  {
    for (const u32 offset : {0x8u, 0xCu})
    {
      const auto queue = g.Ptr(*manager + offset);
      const auto list = queue ? g.Ptr(*queue + 0x18) : std::nullopt;
      if (list && g.U16(*list + 2) != 0)
        return true;
    }
  }
  const auto sound = g.Ptr(SOUND_SYSTEM_PTR);
  const auto loader = sound ? g.Ptr(*sound + SOUND_LOADER) : std::nullopt;
  if (!loader)
    return false;
  const u32 queued = g.U32(*loader + 0xCC8), loading = g.U32(*loader + 0xCCC);
  // At most 0x95 queue entries: anything else is not the loader.
  return queued <= 0x95 && loading <= 0x95 && queued + loading != 0;
}

void CountTime(Core::System& system)
{
  const s64 now = system.GetCoreTiming().GetTicks();
  const s64 ticks = now - s_counted_to;
  s_counted_to = now;
  s_waited_ticks += ticks;
  // Re-runs are off the schedule; it is put right when the rollback ends.
  if (!Rollback::IsResimulating())
    SkipOnSchedule(system, ticks);
}
}  // namespace

void Reset()
{
  s_waiting = s_update = s_stream_stuck = s_timed_out = s_timeout_for_test = false;
  s_retraces = 0;
  s_counted_to = s_waited_ticks = 0;
}

bool Settled(const Guest& g)
{
  return !s_waiting && !Loading(g);
}

void SetTimeoutForTest(bool enabled)
{
  s_timeout_for_test = enabled;
}

bool TimedOut()
{
  return s_timed_out;
}

s64 WaitedTicks()
{
  return s_waited_ticks;
}

void SetWaitedTicks(s64 ticks)
{
  s_waited_ticks = ticks;
}

void SkipOnSchedule(Core::System& system, s64 ticks)
{
  auto& timing = system.GetCoreTiming();
  auto reference = timing.GetThrottleReference();
  reference.first += ticks;
  timing.SetThrottleReference(reference);
}

bool Wait(Core::System& system, const Guest& g)
{
  auto& ppc = system.GetPPCState();
  s_timed_out = false;
  if (s_waiting)
    CountTime(system);
  const bool loading = s_retraces < MAX_RETRACES && Loading(g);
  if (loading && !s_waiting)
  {
    INFO_LOG_FMT(ROLLBACK, "omc: waiting for I/O at game frame {}", GameFrame(g));
    Save(ppc, &s_saved);
    s_waiting = s_update = true;
    s_counted_to = system.GetCoreTiming().GetTicks();
    if (s_timeout_for_test)
    {
      s_timeout_for_test = false;
      s_retraces = MAX_RETRACES;
    }
  }
  if (loading && s_retraces < MAX_RETRACES)
  {
    if (s_update)
      ppc.gpr[3] = g.U32(FILE_IO_MANAGER_PTR);
    else
      ++s_retraces;
    ppc.spr[SPR_LR] = LOOP_TOP;
    ppc.npc = s_update ? FILE_IO_UPDATE : VI_WAIT_FOR_RETRACE;
    s_update = !s_update;
    return true;
  }
  if (s_waiting)
  {
    if (s_retraces >= MAX_RETRACES)
    {
      s_timed_out = true;
      s_stream_stuck = PreparingStream(g);
      WARN_LOG_FMT(ROLLBACK, "omc: a load did not finish in {} retraces; going on", s_retraces);
    }
    Restore(s_saved, ppc);
    s_waiting = false;
  }
  s_retraces = 0;
  return false;
}
}  // namespace Omc::LoadWait
