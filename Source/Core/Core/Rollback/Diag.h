// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"

namespace Core
{
class CPUThreadGuard;
class System;
}

// Opt-in measurements for rollback performance work, each enabled by an environment variable:
//   YG_FRAMETIME=<frame>  wall time between first-pass frame boundaries from that frame on
//   YG_THROTTLE=1         keep Dolphin's throttle in offline harness runs (normally unthrottled)
//   YG_SNAPTIME=1         time snapshot saves and loads, and count copy-on-write faults per frame
//   YG_NTCOPY=1           copy RAM into snapshots with non-temporal stores (x86-64 only)
//   YG_PAGEDIFF=<frame>   from that frame, count 4 KB pages of RAM that differ from 1, 2 and 4
//                         frames earlier, bucketed per 1 MB
//   YG_KEEPJIT=0|2        which compiled code a load keeps (Rollback.h CodeKeepCheck): 0 drops
//                         the blocks of changed pages on every load, as before code was kept; 2
//                         keeps all or nothing (A/B runs; not a measurement)
//   YG_JITCODE_LOG=<path> log instruction words a JIT compile reads that differ from the previous
//                         compile ("chg") or from RAM ("stale"), plus what invalidated that address
//                         in between, cache clears, and free JIT code space
// Results are logged when the harness stops at YG_EXIT_AFTER.
namespace Rollback
{
enum class CodeKept;
}

namespace Rollback::Diag
{
bool KeepThrottle();
bool SnapTime();

// Called at every first-pass frame boundary.
void OnFirstPassBoundary(Core::System& system, int frame);
void LogSummary();

// Copies RAM into a snapshot buffer, using non-temporal stores if YG_NTCOPY is set.
void CopyRam(std::vector<u8>* dst, const u8* src, std::size_t size);
void AddSnapshotSave(double state_ms, double mem1_ms, double mem2_ms);
void AddCowSave(double state_ms, double protect_ms);
// `kept`: what the load did with compiled code (Rollback.h CodeKeepCheck); it dropped
// `blocks_dropped` blocks.
void AddRingLoad(double ms, std::size_t changed_blocks, CodeKept kept, std::size_t blocks_dropped);
// JIT blocks compiled while one rollback's frames were re-run.
void AddRerunCompiles(std::size_t blocks);
void AddPortSave(double ms);
void AddPortLoad(double ms);
// Region loads keep the live slice. The throttle must skip exactly one entire burst.
void CheckRegionLoad(Core::System& system, u64 ticks, s32 downcount);
void CheckRegionBurst(Core::System& system, s64 start_ticks, s64 reference_before);

// Per-pass time split (YG_SNAPTIME=1), logged by LogSummary: where the wall time of each pass
// between two frame boundaries goes, first runs and rollback re-runs apart (re-runs also split by
// whether RerunHide hid them). The boundary itself (saves, loads, the session's waits) is outside
// every pass. The CPU-thread works add up with "guest code" (the rest: JIT-compiled game code, the
// interpreter, MMIO) to the pass; a CoreTiming event's time excludes the waits, sleeps and presents
// timed inside it. The video thread's works run alongside and are listed apart, put against the
// pass that was running on the CPU thread when they ended.
// Columns: enum name, log name, video thread (true) or CPU thread.
#define YG_PASS_WORKS(X)                                                                           \
  X(EvGpu, "events: GPU (FIFO preprocess, CP/PE)", false)                                          \
  X(EvVi, "events: VI", false)                                                                     \
  X(EvAudio, "events: audio (AI, DSP, ARAM)", false)                                               \
  X(EvIos, "events: IOS/IPC/DVD", false)                                                           \
  X(EvOther, "events: other (SI, EXI, throttle...)", false)                                        \
  X(GpuWait, "waits for the video thread", false)                                                  \
  X(Sleep, "throttle sleep", false)                                                                \
  X(Jit, "JIT compiles", false)                                                                    \
  X(CpuPresent, "present on the CPU thread", false)                                                \
  X(VideoBusy, "video thread: decoding commands (all)", true)                                      \
  X(VideoEfbCopy, "video thread: EFB/XFB copies", true)                                            \
  X(VideoTexture, "video thread: texture lookups/decodes", true)                                   \
  X(VideoPresent, "video thread: present", true)

enum class PassWork : u8
{
#define YG_PASS_WORK_ENUM(name, label, video) name,
  YG_PASS_WORKS(YG_PASS_WORK_ENUM)
#undef YG_PASS_WORK_ENUM
      Count
};
constexpr std::size_t PASS_WORKS = static_cast<std::size_t>(PassWork::Count);

extern const bool g_pass_timing;
inline bool PassTiming()
{
  return g_pass_timing;
}
// A CoreTiming event's work column, by the event's name (cached by the name's address).
PassWork EventWork(const std::string* name);
// Adds time to a column. CPU-thread columns: the CPU thread only. Video columns: any thread.
void PassAdd(PassWork work, u64 ns);
// CPU thread: the time of the columns that can run inside a CoreTiming event (waits, sleeps,
// presents, compiles) so far, for taking them out of that event's own time.
u64 PassNestedNs();
// At the start and the end of a frame boundary (Rollback::OnFrameBoundary). `rerun`: the pass that
// runs next is a rollback re-run; `hidden`: RerunHide hid it.
void PassBoundaryStart();
void PassBoundaryEnd(bool rerun, bool hidden);
// The same split for one pass's numbers, for the log and the tests: what a pass of `wall_ns` had
// left for guest code once its CPU-thread columns are taken out (0 if they add up to more).
u64 PassGuestNs(u64 wall_ns, const u64 (&cpu_ns)[PASS_WORKS]);
std::string DescribePasses();

// Times its scope into `work` while pass timing is on.
class PassScope
{
public:
  explicit PassScope(PassWork work) : m_work(work), m_on(PassTiming())
  {
    if (m_on)
      m_start = NowNs();
  }
  ~PassScope()
  {
    if (m_on)
      PassAdd(m_work, NowNs() - m_start);
  }
  PassScope(const PassScope&) = delete;
  PassScope& operator=(const PassScope&) = delete;
  static u64 NowNs();

private:
  PassWork m_work;
  bool m_on;
  u64 m_start = 0;
};

// True when YG_JITCODE_LOG is set. A plain bool so the per-compile check stays cheap.
extern const bool g_jit_code_log;
void JitCodeSetFrame(int frame);
void JitCodeCompiled(u32 block_start, const std::vector<std::pair<u32, u32>>& words);
void JitCodeInvalidated(u32 address, u32 length, bool forced);
void JitCodeCleared(const char* why);
void JitCodeNote(const std::string& line);
// Logs ("stalecode") every word a live JIT block was compiled from that no longer matches what a
// fetch would read: code the guest rewrote without invalidating, which the JIT still runs.
void JitCodeCensus(const Core::CPUThreadGuard& guard, const char* why);
}  // namespace Rollback::Diag
