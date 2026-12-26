// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/Rollback.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <span>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_set>

#include <xxh3.h>

#if defined(_M_X86_64) || defined(__x86_64__)
#include <xmmintrin.h>
#elif defined(_MSC_VER) && (defined(_M_ARM64) || defined(_M_ARM64EC))
#include <intrin.h>
#endif

#include "Common/FPURoundMode.h"
#include "Common/Logging/Log.h"
#include "Common/PictureGap.h"
#include "Common/ScopeGuard.h"
#include "Core/CoreTiming.h"
#include "Core/HW/GCPad.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/SI/SI.h"
#include "Core/HW/SystemTimers.h"
#include "Core/HW/VideoInterface.h"
#include "Core/IOS/FS/HostBackend/FS.h"
#include "Core/IOS/IOS.h"
#include "Core/Omc/Hooks.h"
#include "Core/Omc/LocalPad.h"
#include "Core/Omc/Match.h"
#include "Core/Omc/SecondSeat.h"
#include "Core/Omc/SelectExit.h"
#include "Core/Orca/Activity.h"
#include "Core/Orca/FrameLog.h"
#include "Core/Orca/JitWarm.h"
#include "Core/Orca/Perf.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Session/Events.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/Session/PadCodec.h"
#include "Core/Orca/Status.h"
#include "Core/Orca/UX/ControllerSource.h"
#include "Core/Orca/UX/Controllers.h"
#include "Core/Orca/UX/DialogInput.h"
#include "Core/Orca/UX/GamePatches.h"
#include "Core/Orca/UX/OrbCombo.h"
#include "Core/Orca/UX/OverlayKey.h"
#include "Core/Orca/UX/TextEntry.h"
#include "Core/Orca/VideoWait.h"
#include "Core/PowerPC/JitCommon/JitBase.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/Cow.h"
#include "Core/Rollback/Diag.h"
#include "Core/Rollback/Harness.h"
#include "Core/Rollback/InputGate.h"
#include "Core/Rollback/LinkSession.h"
#include "Core/Rollback/OnlineMatch.h"
#include "Core/Rollback/RerunHide.h"
#include "Core/Rollback/SessionPort.h"
#include "Core/State.h"
#include "Core/System.h"
#include "InputCommon/ControlReference/ControlReference.h"
#include "InputCommon/ControllerInterface/ControllerInterface.h"
#include "InputCommon/LocalInput.h"
#include "VideoCommon/TextureCacheBase.h"
#include "VideoCommon/VideoState.h"

namespace Rollback
{
namespace
{
std::atomic<bool> s_in_snapshot{false};
std::atomic<bool> s_resimulating{false};
// Whether the frame now running is rendered, for the overlay's frame meter. CPU thread only.
bool s_frame_shown = true;
// Emulated ticks and host time when the frame now running began (after any load at its boundary),
// ticks 0 if unknown; how long the game held the shown frame that just ended (Events::GameHeldMs),
// and the fraction of a frame held over to the next hold. CPU thread only.
u64 s_frame_start_ticks = 0;
std::chrono::steady_clock::time_point s_frame_start_wall{};
double s_frame_held_ms = 0;
int s_frame_held_frames = 0;
double s_frame_held_carry = 0;
// FrameHeld: the emulated tick past which the frame now running counts as held, 0 if none.
std::atomic<s64> s_hold_after_ticks{0};

bool HoldUnthrottleOn()
{
  static const bool on = [] {
    const char* v = std::getenv("ORCA_HOLD_UNTHROTTLE");
    return !(v && v[0] == '0');
  }();
  return on;
}

// The emulated length of the frame that just ended, past one video frame, if it was shown.
void TimeEndedFrame(Core::System& system)
{
  s_frame_held_ms = 0;
  s_frame_held_frames = 0;
  const u64 ticks = system.GetCoreTiming().GetTicks();
  if (!s_frame_shown || s_frame_start_ticks == 0 || ticks <= s_frame_start_ticks)
    return;
  const double rate = system.GetVideoInterface().GetTargetRefreshRate();
  const double frame_ms = 1000 / (rate > 0 ? rate : 59.94);
  const double emulated_ms = static_cast<double>(ticks - s_frame_start_ticks) * 1000 /
                             system.GetSystemTimers().GetTicksPerSecond();
  const double wall_ms = std::chrono::duration<double, std::milli>(
                             std::chrono::steady_clock::now() - s_frame_start_wall)
                             .count();
  s_frame_held_ms = Orca::Events::GameHeldMs(emulated_ms, wall_ms, frame_ms);
  s_frame_held_frames = Orca::Events::GameHeldFrames(s_frame_held_ms, frame_ms, s_frame_held_carry);
}

constexpr std::size_t RESTORE_PAGE = 4096;
constexpr u32 MEM1_VIRTUAL = 0x80000000u;
constexpr u32 MEM2_VIRTUAL = 0x90000000u;
// Effective to physical for MEM1/MEM2 and their uncached mirrors (0x8/0xC -> 0x0, 0x9/0xD -> 0x1).
constexpr u32 PHYSICAL_MASK = 0x1FFFFFFFu;

// Copies saved RAM back one page at a time, skipping pages that already match, and collects the
// changed pages by physical address. `code` sees each one before it is overwritten.
void RestoreRam(u8* live, const std::vector<u8>& saved, u32 physical_base, CodeKeepCheck* code,
                std::vector<u32>* changed)
{
  const std::size_t size = saved.size();
  for (std::size_t offset = 0; offset < size; offset += RESTORE_PAGE)
  {
    const std::size_t length = std::min(RESTORE_PAGE, size - offset);
    if (std::memcmp(live + offset, saved.data() + offset, length) == 0)
      continue;
    const u32 physical = physical_base + static_cast<u32>(offset);
    code->Compare(physical, live + offset, saved.data() + offset, static_cast<u32>(length));
    std::memcpy(live + offset, saved.data() + offset, length);
    changed->push_back(physical);
  }
}

// The JIT also remembers per-instruction facts (GPU FIFO writes, paired quantization, no
// speculative constants). A restored page may hold different instructions, so forget its entries.
// Done here in bulk because the JIT's own per-word invalidation is too slow for thousands of pages.
void ForgetLearnedJitAddresses(Core::System& system, const std::vector<u32>& changed_pages)
{
  // JitInterface only holds a JitBase (null for the interpreter). static_cast because MSVC builds
  // have RTTI off.
  auto* jit = static_cast<JitBase*>(system.GetJitInterface().GetCore());
  if (!jit || changed_pages.empty())
    return;
  const std::unordered_set<u32> pages(changed_pages.begin(), changed_pages.end());
  const auto in_changed_page = [&pages](u32 address) {
    return pages.contains(address & PHYSICAL_MASK & ~static_cast<u32>(RESTORE_PAGE - 1));
  };
  const std::size_t forgotten = std::erase_if(jit->js.fifoWriteAddresses, in_changed_page) +
                                std::erase_if(jit->js.pairedQuantizeAddresses, in_changed_page) +
                                std::erase_if(jit->js.noSpeculativeConstantsAddresses,
                                              in_changed_page);
  if (forgotten != 0)
    JitBaseBlockCache::NoteCodeChanged();
}

// YG_KEEPJIT (Rollback.h CodeKeepCheck): 0 = the old rule, 2 = keep all or nothing, else the
// default rule. It changes only what this machine recompiles, never what the game computes.
enum class KeepRule
{
  Old,
  AllOrNothing,
  AllButChangedCode,
};
KeepRule KeepCodeRule()
{
  static const KeepRule rule = [] {
    const char* value = std::getenv("YG_KEEPJIT");
    const std::string_view v = value ? value : "";
    return v == "0" ? KeepRule::Old : v == "2" ? KeepRule::AllOrNothing : KeepRule::AllButChangedCode;
  }();
  return rule;
}

// The NAND file system, which is always the host backend. Its journal undoes NAND writes.
IOS::HLE::FS::HostFileSystem* HostNand(Core::System& system)
{
  IOS::HLE::EmulationKernel* ios = system.GetIOS();
  return ios ? static_cast<IOS::HLE::FS::HostFileSystem*>(ios->GetFS().get()) : nullptr;
}
}  // namespace

CodeKeepCheck CodeKeepCheck::ForSnapshot(const JitInterface& jit, u64 generation)
{
  return CodeKeepCheck(jit, KeepCodeRule() != KeepRule::Old && generation != 0 &&
                                generation == JitInterface::CodeGeneration());
}

bool CodeKeepCheck::OnlyCodeMatters() const
{
  return m_possible && KeepCodeRule() == KeepRule::AllButChangedCode;
}

CodeKept CodeKeepCheck::Invalidate(Core::System& system, u64 generation,
                                   const std::vector<u32>& changed_blocks) const
{
  auto& jit = system.GetJitInterface();
  const KeepRule rule = KeepCodeRule();
  CodeKept kept;
  if (KeepAll())
    kept = CodeKept::All;
  else if (Possible())
    kept = rule == KeepRule::AllButChangedCode ? CodeKept::AllButCode : CodeKept::CodeChanged;
  else if (rule == KeepRule::Old || generation == 0)
    kept = CodeKept::Unknown;
  else
    kept = CodeKept::NotSince;
  // MEM1 is at 0x80000000 and MEM2 at 0x90000000: both are physical | 0x80000000.
  if (kept == CodeKept::AllButCode)
  {
    // Forced: the facts stay, being the snapshot's.
    for (const u32 physical : ChangedCode())
      jit.InvalidateICache(physical | MEM1_VIRTUAL, 4, true);
  }
  else if (kept != CodeKept::All)
  {
    for (const u32 physical : changed_blocks)
      jit.InvalidateICache(physical | MEM1_VIRTUAL, static_cast<u32>(RESTORE_PAGE), true);
    ForgetLearnedJitAddresses(system, changed_blocks);
  }
  return kept;
}

void CodeKeepCheck::Compare(u32 physical, const u8* live, const u8* saved, u32 length)
{
  if (!m_possible)
    return;
  constexpr u32 LINE = 32;
  for (u32 line = 0; line < length; line += LINE)
  {
    const u32 line_length = std::min(LINE, length - line);
    if (std::memcmp(live + line, saved + line, line_length) == 0)
      continue;
    // Most changed lines hold no code at all; one query rules a whole line out.
    if (!m_jit.HasCompiledCode(physical + line, line_length))
      continue;
    for (u32 word = line; word < line + line_length; word += 4)
    {
      if (std::memcmp(live + word, saved + word, 4) != 0 &&
          m_jit.HasCompiledCode(physical + word, 4))
      {
        m_changed_code.push_back(physical + word);
      }
    }
  }
}

u64 RamChecksum(std::span<const u8> mem1, std::span<const u8> mem2, std::vector<u16>* blocks)
{
  XXH3_state_t* const state = XXH3_createState();
  XXH3_64bits_reset(state);
  if (blocks)
    blocks->clear();
  for (const std::span<const u8> area : {mem1, mem2})
  {
    if (!blocks)
    {
      XXH3_64bits_update(state, area.data(), area.size());
      continue;
    }
    // Block by block while each is in cache; the digest is the same as one update.
    for (std::size_t at = 0; at < area.size(); at += RAM_BLOCK_SIZE)
    {
      const std::size_t size = std::min(RAM_BLOCK_SIZE, area.size() - at);
      XXH3_64bits_update(state, area.data() + at, size);
      blocks->push_back(static_cast<u16>(XXH3_64bits(area.data() + at, size)));
    }
  }
  const u64 hash = XXH3_64bits_digest(state);
  XXH3_freeState(state);
  return hash;
}

bool InSnapshotDoState()
{
  return s_in_snapshot.load(std::memory_order_relaxed);
}

s64 HoldTicks(double refresh_rate, s64 ticks_per_second)
{
  const double rate = refresh_rate > 0 ? refresh_rate : 59.94;
  return static_cast<s64>(3 * static_cast<double>(ticks_per_second) / rate);
}

bool FrameHeld(s64 ticks)
{
  const s64 after = s_hold_after_ticks.load(std::memory_order_relaxed);
  return after != 0 && ticks > after;
}

bool IsResimulating()
{
  return s_resimulating.load(std::memory_order_relaxed);
}

void SetResimulating(bool resimulating)
{
  const bool was = s_resimulating.exchange(resimulating, std::memory_order_relaxed);
  if (was == resimulating || !Diag::SnapTime())
    return;
  static u64 s_compiled_before = 0;
  if (resimulating)
    s_compiled_before = JitBaseBlockCache::BlocksCompiled();
  else
    Diag::AddRerunCompiles(JitBaseBlockCache::BlocksCompiled() - s_compiled_before);
}

SnapshotScope::SnapshotScope()
{
  s_in_snapshot.store(true, std::memory_order_relaxed);
  // In a session, host GPU state (EFB, texture cache, bounding box) never reaches emulated RAM, so
  // snapshots skip it: no GPU readback on save, no texture-cache reload on load.
  VideoCommon_SetRollbackSnapshot(true);
}

SnapshotScope::~SnapshotScope()
{
  VideoCommon_SetRollbackSnapshot(false);
  s_in_snapshot.store(false, std::memory_order_relaxed);
}

SnapshotRing::SnapshotRing(std::size_t slots) : m_slots(std::max<std::size_t>(slots, 2))
{
}

SnapshotRing::~SnapshotRing()
{
  Cow::Disarm(this);
}

void SnapshotRing::Forget(Slot* slot)
{
  if (slot->cow_id != 0)
    Cow::Drop(slot->cow_id);
  slot->cow_id = 0;
  slot->frame = -1;
  if (slot->devices.use_count() > 1)
    slot->devices = std::make_shared<DeviceSnapshot>();
  slot->devices->video.reset();
  slot->imported_video.clear();
}

bool SnapshotRing::UseCow(Core::System& system, bool* armed_now)
{
  *armed_now = false;
  // If tracking stopped under us (emulation stopped, or an unsupported RAM mapping), the
  // copy-on-write snapshots are gone.
  if (m_cow.value_or(false) && !Cow::IsArmedFor(this))
  {
    for (Slot& slot : m_slots)
    {
      if (slot.cow_id != 0)
      {
        slot.cow_id = 0;
        slot.frame = -1;
      }
    }
    m_cow.reset();
  }
  if (!m_cow)
  {
    m_cow = Orca::SessionActive() && !Orca::TestFullSnapshots() && Cow::ArmForSystem(system, this);
    *armed_now = *m_cow;
  }
  return *m_cow;
}

SnapshotRing::Slot* SnapshotRing::Find(s64 frame)
{
  for (Slot& slot : m_slots)
  {
    if (slot.frame == frame)
      return &slot;
  }
  return nullptr;
}

const SnapshotRing::Slot* SnapshotRing::Find(s64 frame) const
{
  for (const Slot& slot : m_slots)
  {
    if (slot.frame == frame)
      return &slot;
  }
  return nullptr;
}

bool SnapshotRing::Has(s64 frame) const
{
  const Slot* slot = Find(frame);
  return slot && (slot->cow_id == 0 || Cow::Has(slot->cow_id));
}

void SnapshotRing::Reset(Core::System& system)
{
  std::vector<const void*> slots;
  for (Slot& slot : m_slots)
  {
    slot.frame = -1;
    slot.cow_id = 0;
    slots.push_back(&slot);
  }
  VideoCommon_ForgetStreamSnapshots(slots);
  Cow::Disarm(this);
  m_cow.reset();
  m_next = 0;
  // A worker checksum still running is abandoned with the snapshots; a later session's frame of
  // the same number must not take its result.
  m_checksum_cow_id = 0;
  m_checksum_frame = -1;
  if (IOS::HLE::FS::HostFileSystem* nand = HostNand(system))
    nand->JournalStop();
}

SnapshotRing::SaveResult SnapshotRing::Save(Core::System& system, s64 frame,
                                             RecoveryCopy* recovery, bool portable)
{
  const Common::PictureGap::Scope gap(Common::PictureGap::Work::Rollback);
  // Region uses the ring only for its recovery point. Alternate two device slots so even
  // a partial write (including a slot-keyed video capture) cannot corrupt the last good one.
  Slot* const previous = Find(frame);
  Slot* slot = recovery ? &m_slots[previous == &m_slots[0] ? 1 : 0] : previous;
  if (!slot)
  {
    slot = &m_slots[m_next];
    m_next = (m_next + 1) % m_slots.size();
  }
  Forget(slot);
  bool armed_now = false;
  const bool cow = !recovery && UseCow(system, &armed_now);
  const auto buffers = [slot] {
    return std::tuple{slot->devices->state.data(), slot->mem1.capacity(), slot->mem2.capacity()};
  };
  const auto buffers_before = buffers();

  // Non-RAM state first, so anything DoState writes into RAM is in the RAM snapshot.
  const auto t0 = std::chrono::steady_clock::now();
  {
    SnapshotScope scope;
    VideoCommon_SetStreamSnapshotSlot(slot);
    slot->stream = VideoCommon_IsStreamSnapshot();
    if (portable && slot->stream)
      slot->devices->video = std::make_shared<VideoPin>();
    VideoCommon_SetJoinCapture(slot->devices->video, nullptr);
    slot->devices->state_size = State::SaveToBufferForRollback(
        system, slot->devices->state, slot->devices->video ? &slot->devices->layout : nullptr);
    VideoCommon_SetJoinCapture({}, nullptr);
    VideoCommon_SetStreamSnapshotSlot(nullptr);
  }
  if (recovery && recovery->fail_state_for_test)
    slot->devices->state_size = 0;
  if (!slot->devices->state_size)
    return SaveResult::Failed;
  m_last = static_cast<std::size_t>(slot - m_slots.data());
  const auto t1 = std::chrono::steady_clock::now();
  const auto ms = [](auto from, auto to) {
    return std::chrono::duration<double, std::milli>(to - from).count();
  };

  auto& memory = system.GetMemory();
  // Copy-on-write: write-protect RAM again and open this snapshot's undo log. A 0 id means
  // tracking stopped, so fall back to a full copy.
  if (cow)
    slot->cow_id = Cow::Snapshot();
  std::optional<std::size_t> copied;
  if (recovery && previous)
  {
    // Serialization succeeded. Transfer the existing RAM baseline without copying it.
    slot->mem1.swap(previous->mem1);
    slot->mem2.swap(previous->mem2);
    Forget(previous);
    copied = Cow::RefreshRecovery(&recovery->owner, slot->mem1, slot->mem2);
  }
  if (slot->cow_id != 0)
  {
    if (Diag::SnapTime())
      Diag::AddCowSave(ms(t0, t1), ms(t1, std::chrono::steady_clock::now()));
  }
  else if (copied)
  {
    recovery->bytes = *copied;
  }
  else
  {
    Diag::CopyRam(&slot->mem1, memory.GetRAM(), memory.GetRamSize());
    const auto t2 = std::chrono::steady_clock::now();
    if (memory.GetEXRAM())
      Diag::CopyRam(&slot->mem2, memory.GetEXRAM(), memory.GetExRamSize());
    else
      slot->mem2.clear();
    if (recovery)
      recovery->bytes = slot->mem1.size() + slot->mem2.size();
    if (Diag::SnapTime())
      Diag::AddSnapshotSave(ms(t0, t1), ms(t1, t2), ms(t2, std::chrono::steady_clock::now()));
  }
  slot->devices->l1_cache.assign(memory.GetL1Cache(), memory.GetL1Cache() + memory.GetL1CacheSize());
  slot->frame = frame;
  slot->jit_generation = JitInterface::CodeGeneration();

  // NAND changes older than the oldest snapshot can never be undone, so trim them.
  if (IOS::HLE::FS::HostFileSystem* nand = HostNand(system))
  {
    slot->nand_journal_mark = nand->LastJournalMark();
    u64 oldest = slot->nand_journal_mark;
    for (const Slot& other : m_slots)
    {
      if (other.frame >= 0)
        oldest = std::min(oldest, other.nand_journal_mark);
    }
    nand->JournalTrim(oldest);
  }
  // Arming write-protects all of RAM once; that one-off cost counts as an allocation.
  return armed_now || buffers() != buffers_before ? SaveResult::Allocated : SaveResult::Saved;
}

u64 SnapshotRing::BeginExport(s64 frame, MachineImage* image) const
{
  const Slot* slot = Find(frame);
  if (!slot || !slot->cow_id || !slot->devices->state_size || slot->devices->state_size > (63u << 20))
    return 0;
  // Only the authority exports device state. Other machines read RAM to vote.
  if (image)
  {
    if (!slot->stream || !slot->devices->video || slot->devices->state_size > (8u << 20))
      return 0;
    image->pin = slot->devices;
    image->layout = slot->devices->layout;
  }
  return slot->cow_id;
}

bool MachineImage::Materialize()
{
  if (!pin || !pin->video || !layout.safe || !layout.synthetic)
    return false;
  const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
  auto gpu = pin->video->Load();
  while (!gpu && std::chrono::steady_clock::now() < until)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    gpu = pin->video->Load();
  }
  if (!gpu)
    return false;
  video = *gpu;
  state.assign(pin->state.data(), pin->state.data() + pin->state_size);
  l1_cache = pin->l1_cache;
  pin.reset();
  return true;
}

bool SnapshotRing::Load(Core::System& system, s64 frame)
{
  const Common::PictureGap::Scope gap(Common::PictureGap::Work::Rollback);
  return LoadSlot(system, frame, false);
}

bool SnapshotRing::LoadSlot(Core::System& system, s64 frame, bool redisplay)
{
  Slot* slot = Find(frame);
  if (!slot || slot->devices->state_size == 0)
  {
    ERROR_LOG_FMT(CORE, "Rollback: no snapshot for frame {}", frame);
    return false;
  }

  // Restore RAM before device state: some devices (emulated Bluetooth) re-parse pending IOS
  // requests from RAM while loading, and live RAM may already hold a newer reply. The device-state
  // load writes no RAM in a session, since EFB copies stay on the GPU.
  const auto start = std::chrono::steady_clock::now();
  auto& memory = system.GetMemory();
  auto& jit = system.GetJitInterface();
  // Compiled code survives the load unless the JIT lost something since the snapshot; then only
  // blocks over restored words that differ go (CodeKeepCheck, Rollback.h).
  auto code = CodeKeepCheck::ForSnapshot(jit, slot->jit_generation);
  std::vector<u32> changed_blocks;  // 4 KB, by physical address
  const u64 put_back_before = Diag::SnapTime() ? Cow::GetCounters().pages_put_back : 0;
  if (slot->cow_id != 0)
  {
    Cow::RestoreHints hints;
    if (code.OnlyCodeMatters())
    {
      hints.report_page = [&jit, size = static_cast<u32>(Cow::PageSize())](u32 physical_page) {
        return jit.MayHaveCompiledCodeInPageRange(physical_page, size);
      };
    }
    // The undo logs of this snapshot and every newer one list exactly the pages written since.
    if (!Cow::Restore(
            slot->cow_id,
            [&](u32 physical, u32 length, const u8* live, const u8* saved) {
              code.Compare(physical, live, saved, length);
              const u32 block = physical & ~static_cast<u32>(RESTORE_PAGE - 1);
              if (changed_blocks.empty() || changed_blocks.back() != block)
                changed_blocks.push_back(block);
            },
            [&] {
              std::memcpy(memory.GetL1Cache(), slot->devices->l1_cache.data(), slot->devices->l1_cache.size());
            },
            {}, hints))
    {
      ERROR_LOG_FMT(CORE, "Rollback: the copy-on-write snapshot for frame {} is gone", frame);
      return false;
    }
    // Granules of one page can come in more than one run.
    std::sort(changed_blocks.begin(), changed_blocks.end());
    changed_blocks.erase(std::unique(changed_blocks.begin(), changed_blocks.end()),
                         changed_blocks.end());
  }
  else
  {
    RestoreRam(memory.GetRAM(), slot->mem1, MEM1_VIRTUAL & PHYSICAL_MASK, &code, &changed_blocks);
    if (memory.GetEXRAM() && !slot->mem2.empty())
    {
      RestoreRam(memory.GetEXRAM(), slot->mem2, MEM2_VIRTUAL & PHYSICAL_MASK, &code,
                 &changed_blocks);
    }
    std::memcpy(memory.GetL1Cache(), slot->devices->l1_cache.data(), slot->devices->l1_cache.size());
  }
  const std::size_t blocks_before = jit.GetBlockCount();
  const CodeKept kept = code.Invalidate(system, slot->jit_generation, changed_blocks);
  const std::size_t blocks_dropped = blocks_before - jit.GetBlockCount();

  bool ok;
  {
    SnapshotScope scope;
    const bool network = !slot->imported_video.empty();
    VideoCommon_SetSnapshotRedisplays(redisplay && !network);
    VideoCommon_SetJoinCapture({}, network ? &slot->imported_video : nullptr);
    // A keyframe or machine image is a full state even in next-gen dual core.
    VideoCommon_SetStreamSnapshotSlot(slot->stream ? slot : nullptr);
    const Common::ScopeGuard clear_video_flags([] {
      VideoCommon_SetJoinCapture({}, nullptr);
      VideoCommon_SetStreamSnapshotSlot(nullptr);
      VideoCommon_SetSnapshotRedisplays(false);
    });
    ok = State::LoadFromBufferForRollback(
        system, std::span<u8>(slot->devices->state.data(), slot->devices->state_size),
        network ? &slot->devices->layout : nullptr);
  }
  if (!ok)
  {
    ERROR_LOG_FMT(CORE, "Rollback: snapshot for frame {} did not load", frame);
    return false;
  }
  // A machine image has no local EFB copies. Ordinary rewinds only refresh known plates.
  if (g_texture_cache)
    g_texture_cache->RefreshFighterTags(redisplay);
  // The NAND journal must have undone every change since this snapshot.
  if (IOS::HLE::FS::HostFileSystem* nand = HostNand(system); nand && nand->TakeJournalError())
  {
    ERROR_LOG_FMT(CORE, "Rollback: the NAND could not be restored to frame {}", frame);
    return false;
  }

  // The JIT now matches this snapshot as a fresh save would see it: what it dropped above is
  // accounted for, so the next load of this frame compares against now.
  slot->jit_generation = JitInterface::CodeGeneration();

  // Later frames are about to be re-run and re-saved, so drop their snapshots.
  for (Slot& other : m_slots)
  {
    if (other.frame > frame || (other.cow_id != 0 && !Cow::Has(other.cow_id)))
      Forget(&other);
  }
  m_next = (static_cast<std::size_t>(slot - m_slots.data()) + 1) % m_slots.size();
  if (Diag::SnapTime())
  {
    Diag::AddRingLoad(
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(),
        slot->cow_id != 0 ? Cow::GetCounters().pages_put_back - put_back_before :
                            changed_blocks.size(),
        kept, blocks_dropped);
  }
  return true;
}

bool SnapshotRing::Capture(Core::System& system, MachineImage* image, bool stop_journal)
{
  const Common::PictureGap::Scope gap(Common::PictureGap::Work::Rollback);
  Common::UniqueBuffer<u8> state;
  std::size_t state_size;
  {
    SnapshotScope scope;
    state_size = State::SaveToBufferForRollback(system, state, &image->layout);
  }
  if (state_size == 0)
    return false;
  image->state.assign(state.data(), state.data() + state_size);
  auto& memory = system.GetMemory();
  image->mem1.assign(memory.GetRAM(), memory.GetRAM() + memory.GetRamSize());
  if (memory.GetEXRAM())
    image->mem2.assign(memory.GetEXRAM(), memory.GetEXRAM() + memory.GetExRamSize());
  else
    image->mem2.clear();
  image->l1_cache.assign(memory.GetL1Cache(), memory.GetL1Cache() + memory.GetL1CacheSize());
  if (stop_journal)
  {
    if (IOS::HLE::FS::HostFileSystem* nand = HostNand(system))
      nand->JournalStop();
  }
  return true;
}

bool SnapshotRing::LoadMachineImage(Core::System& system, MachineImage image, s64 frame)
{
  auto& memory = system.GetMemory();
  if (image.state.empty() || image.mem1.size() != memory.GetRamSize() ||
      image.mem2.size() != (memory.GetEXRAM() ? memory.GetExRamSize() : 0) ||
      image.l1_cache.size() != memory.GetL1CacheSize())
  {
    ERROR_LOG_FMT(CORE, "Rollback: a keyframe for frame {} doesn't fit this machine", frame);
    return false;
  }
  if (image.network && (!image.prepared || image.video.empty() || !Orca::SessionActive()))
    return false;
  Slot* slot = Find(frame);
  if (!slot)
  {
    slot = &m_slots[m_next];
    m_next = (m_next + 1) % m_slots.size();
  }
  // Store as a full-copy slot (cow_id 0), so LoadSlot restores mem1/mem2 directly.
  Forget(slot);
  slot->devices->state.reset(image.state.size());
  std::memcpy(slot->devices->state.data(), image.state.data(), image.state.size());
  slot->devices->state_size = image.state.size();
  slot->mem1 = std::move(image.mem1);
  slot->mem2 = std::move(image.mem2);
  slot->devices->l1_cache = std::move(image.l1_cache);
  slot->frame = frame;
  slot->nand_journal_mark = 0;
  slot->stream = image.network;
  if (image.network)
  {
    if (image.video.empty())
      return false;
    slot->imported_video = std::move(image.video);
    slot->devices->layout = std::move(image.layout);
  }
  slot->jit_generation = 0;  // not this machine's own past: never keep code on its first load
  // A joining machine has nothing on screen yet, so show the keyframe's frame.
  return LoadSlot(system, frame, true);
}

std::optional<u64> SnapshotRing::RamChecksum(s64 frame, std::vector<u16>* blocks) const
{
  const Slot* slot = Find(frame);
  if (!slot || slot->devices->state_size == 0)
    return std::nullopt;
  // Copy-on-write snapshots keep no full copy: rebuild RAM from live RAM plus the undo logs.
  if (slot->cow_id != 0)
    return Cow::Checksum(slot->cow_id, blocks);
  return Rollback::RamChecksum(slot->mem1, slot->mem2, blocks);
}

std::optional<u64> SnapshotRing::RamChecksumAsync(s64 frame, std::vector<u16>* blocks)
{
  if (m_checksum_cow_id != 0)
  {
    Cow::ChecksumResult result;
    const Cow::ChecksumProgress progress = Cow::TakeChecksum(m_checksum_cow_id, &result);
    if (progress == Cow::ChecksumProgress::Running)
      return std::nullopt;
    const s64 hashed = m_checksum_frame;
    m_checksum_cow_id = 0;
    m_checksum_frame = -1;
    if (progress == Cow::ChecksumProgress::Done && hashed == frame)
    {
      if (blocks)
        *blocks = std::move(result.blocks);
      return result.hash;
    }
    // Abandoned, or another frame's: start over for this one.
  }
  const Slot* slot = Find(frame);
  if (!slot || slot->devices->state_size == 0)
    return std::nullopt;
  if (slot->cow_id == 0 || !Cow::StartChecksum(slot->cow_id))
    return RamChecksum(frame, blocks);
  m_checksum_cow_id = slot->cow_id;
  m_checksum_frame = frame;
  return std::nullopt;
}

std::span<const u8> SnapshotRing::LastState() const
{
  const Slot& slot = m_slots[m_last];
  return {slot.devices->state.data(), slot.devices->state_size};
}

std::optional<GCPadStatus> InputOverride(int port)
{
  const auto pad = RawInputOverride(port);
  if (!pad)
    return std::nullopt;
  // The second seat's pad is Orca's own (the other player's pick, shown), not a player's: the
  // online select's gate is for players' hands. Without a header (With Friends) it eats A wherever
  // the hand rests off the grid (OnlineSeats::GateMasks), so the second seat never joined and the
  // select never started. A queue select locks its header and has no gate, so it always joined.
  if (!RingPort::Active() && Omc::SecondSeat::Pad(port))
    return pad;
  return InputGate::GatePad(port, *pad);
}

std::optional<GCPadStatus> RawInputOverride(int port)
{
  if (const RingPort* session_port = RingPort::Active())
    return session_port->Pad(port);
  // The other player is gone: out of the select screens, whatever else drives them. On the
  // results that is every fighter of the last match, each machine drives them all (w5x4g).
  if (const auto pad = Omc::SelectExit::Pad(port))
  {
    // It drives the game, but the panel that opened with it ("<name> left" and its Leave) still
    // reads this player's pad: without a sample here its presses and let-gos never reached it.
    // A scripted pad (YG_INPUT) presses it as a player's would.
    if (port == 0 && Omc::Hooks::Enabled() && Orca::UX::TextEntry::Capturing())
    {
      if (const auto scripted = Harness::InputOverride(port))
        Omc::MenuPad(*scripted);
      else
        Omc::MenuPad();
    }
    return pad;
  }
  // A contract match's select screen takes a second player, who is on another machine. It comes
  // before scripted pads, so a scripted copy shows the other copy's pick as a player would (#79).
  if (const auto pad = Omc::SecondSeat::Pad(port))
    return pad;
  if (port == Omc::SecondSeat::LocalPort() && Omc::Hooks::Enabled())
  {
    // A new pairing's select first puts this player's own pick back, until they touch anything.
    const bool drives = Omc::SecondSeat::OwnDrives();
    const auto own = [&](const GCPadStatus& read) {
      const GCPadStatus pad = Omc::SecondSeat::OwnPlates(read);
      Omc::SecondSeat::OwnInput(pad);
      // Before a search START and B are Orca's, also while the pick goes back.
      const GCPadStatus left = Omc::g_lift_press.Read(Omc::g_fighter_input.Read(pad));
      return drives ? Omc::SecondSeat::OwnPad(left) : left;
    };
    // An open join panel takes a scripted pad as its keys, as it takes a player's.
    const auto scripted = Harness::InputOverride(0);
    if (scripted && !Orca::UX::TextEntry::Capturing())
      return own(*scripted);
    if (const auto pad = Omc::MenuPad(scripted))
      return own(*pad);
    // Dolphin normally falls back to the polled port's own mapping. On the guest's
    // character select P2 needs the same keyboard or controller that drove P1.
    if (port != 0 || drives || Omc::SecondSeat::NearPlates() || Omc::g_fighter_input.Enabled() ||
        Omc::g_lift_press.On())
      return own(Pad::GetStatus(0));
    // The game reads the same mapping itself.
    Omc::SecondSeat::OwnInput(Pad::GetStatus(0));
    return std::nullopt;
  }
  if (const auto pad = Harness::InputOverride(port))
    return pad;
  // Friends at this computer, in the game's own modes only.
  if (const auto pad = Orca::UX::SharedPad(port))
    return pad;
  // In a session, local controllers never reach the game, even during boot before the session
  // supplies pads: the game would latch a host pad's status (its origin, say) and desync later.
  if (Orca::SessionActive())
    return Orca::Net::DecodePad(Orca::Net::Pad{});
  return std::nullopt;
}

namespace
{
// The host's floating-point control register: FPCR on ARM64, MXCSR on x86-64, 0 elsewhere.
u64 HostFloatControl()
{
#if defined(_M_X86_64) || defined(__x86_64__)
  return _mm_getcsr();
#elif defined(_MSC_VER) && (defined(_M_ARM64) || defined(_M_ARM64EC))
  return _ReadStatusReg(ARM64_FPCR);
#elif defined(__aarch64__)
  u64 fpcr;
  __asm__ __volatile__("mrs %0, fpcr" : "=r"(fpcr));
  return fpcr;
#else
  return 0;
#endif
}

// The CPU thread runs in the guest's floating-point mode (rounding, flush-to-zero, and FPCR.AH on
// ARM64), which also affects compiled C++. Under FPCR.AH, FNEG leaves a NaN's sign alone, and clang
// builds some integer constants with MOVI + FNEG, so they come out wrong. The hook therefore runs
// in the host's default mode and restores the guest's from FPSCR on exit (a load may change it).
class HostFloatScope
{
public:
  explicit HostFloatScope(PowerPC::PowerPCState& ppc_state) : m_ppc_state(ppc_state)
  {
    const u64 guest = HostFloatControl();
    Common::FPU::LoadDefaultSIMDState();
    static bool s_logged = false;
    if (!s_logged && guest != HostFloatControl())
    {
      s_logged = true;
      NOTICE_LOG_FMT(ROLLBACK,
                     "Frame hook: the CPU thread arrived in the guest's floating-point mode "
                     "({:#x}); the hook runs in the host's ({:#x})",
                     guest, HostFloatControl());
    }
  }
  ~HostFloatScope() { PowerPC::RoundingModeUpdated(m_ppc_state); }
  HostFloatScope(const HostFloatScope&) = delete;
  HostFloatScope& operator=(const HostFloatScope&) = delete;

private:
  PowerPC::PowerPCState& m_ppc_state;
};
}  // namespace

u64 HostFloatControlForTests()
{
  return HostFloatControl();
}

double LastFrameHeldMs()
{
  return s_frame_held_ms;
}

int LastFrameHeldFrames()
{
  return s_frame_held_frames;
}

// A local player's pad for the next frame, for a session that sends it: a test script's, the
// app's input stream (local player `ordinal`), or, for the lead seat only, Dolphin's first
// controller. `filter` takes out the YouGame shortcut (Up + Start) before the pad is sent. A
// co-seat (`lead` false) with nothing from the app is neutral.
template <typename Filter>
static Orca::Net::Pad ReadLocalPad(int local_seat, int ordinal, bool lead, const Filter& filter)
{
  // `first_run` uses the session's flag, which counts a joiner's catch-up as a first run; the
  // app stream times its input only on frames that are neither re-runs nor catch-up.
  const RingPort* const ring = RingPort::Active();
  const bool first_run = ring ? !ring->Resimulating() : !IsResimulating();
  // The activity lines (Orca/Activity.h) also see a script's or Dolphin's own pad; the
  // app's controllers they read from its stream themselves.
  if (const auto scripted = Harness::InputOverride(local_seat))
  {
    // Test only (ORCA_TEST_FRAMELOG): when the lead seat's pad was read for a new frame.
    if (Orca::FrameLog::On() && lead && !IsResimulating())
      Orca::FrameLog::NotePoll('s');
    if (!IsResimulating())
      Orca::Activity::NoteLocalPad(Orca::Activity::PAD_SCRIPT | static_cast<u32>(local_seat),
                                   *scripted);
    return Orca::Net::EncodePad(filter(*scripted, first_run, true));
  }
  const bool live = ControlReference::GetInputGate();
  if (const auto from_app = Orca::Events::LocalPad(ordinal, !IsResimulating()))
  {
    if (Orca::FrameLog::On() && lead && !IsResimulating())
      Orca::FrameLog::NotePoll('a');
    return Orca::Net::EncodePad(
        filter(*from_app, first_run, live || InputCommon::VirtualPadOnly()));
  }
  if (!lead)
    return Orca::Net::EncodePad(Orca::UX::NeutralPad());
  // Dolphin's own controller reaches a screen that holds the pads as its keys, as the app's does
  // (UX/DialogInput.h), and a button pressed there stays hidden from the game until let go.
  namespace Dialog = Orca::UX::DialogInput;
  bool polled = false;
  u16 hidden;
  if (first_run && Dialog::Wanted(Dialog::Source::Standard, 0))
  {
    g_controller_interface.SetCurrentInputChannel(ciface::InputChannel::SerialInterface);
    g_controller_interface.UpdateInput();
    polled = true;
    hidden = Dialog::Sample(Dialog::Source::Standard, 0, Dialog::StandardPad(0), Dialog::InFront());
  }
  else
  {
    hidden = Dialog::Hidden(Dialog::Source::Standard, 0);
  }
  // A screen holding the keyboard: Dolphin's own pad (keyboard devices included) is neutral
  // too, from its first frame, before the input gate next moves.
  if (Orca::UX::TextEntry::Capturing())
    return Orca::Net::EncodePad(filter(Orca::UX::NeutralPad(), first_run, false));
  if (!polled)
  {
    g_controller_interface.SetCurrentInputChannel(ciface::InputChannel::SerialInterface);
    g_controller_interface.UpdateInput();
  }
  const GCPadStatus pad = Dialog::ForGame(Pad::GetStatus(0), hidden);
  if (Orca::FrameLog::On() && !IsResimulating())
    Orca::FrameLog::NotePoll('d');
  if (!IsResimulating())
    Orca::Activity::NoteLocalPad(Orca::Activity::PAD_DOLPHIN, pad);
  return Orca::Net::EncodePad(filter(pad, first_run, live));
}

void OnFrameBoundary(const Core::CPUThreadGuard& guard, std::optional<u32> hook)
{
  HostFloatScope host_float(guard.GetSystem().GetPPCState());
  // YG_SNAPTIME=1: the pass that just ended stops here, and the next one starts as this returns.
  Diag::PassBoundaryStart();
  // A hidden re-run's drawing goes back on before anything saves or loads (RerunHide.h).
  RerunHide::OnBoundaryStart(guard.GetSystem());
  bool hidden = false;
  struct PassStart
  {
    const bool* was_hidden;
    ~PassStart()
    {
      Diag::PassBoundaryEnd(IsResimulating(), *was_hidden);
      Orca::VideoWait::StartPass(IsResimulating(), *was_hidden);
    }
  } pass_start{&hidden};
  // A launcher profile's hook is installed before its loader puts the game in RAM; until then,
  // whatever runs at that address is not the game's frame loop.
  if (const Orca::Profile* profile = Orca::ActiveProfile();
      profile && !Orca::FrameHookLive(guard, *profile))
  {
    InputGate::Clear();
    s_frame_start_ticks = 0;
    s_hold_after_ticks.store(0, std::memory_order_relaxed);
    s_frame_held_carry = 0;
    return;
  }
  Orca::Status::GameStarted();
  // A loader's codes rewrite game code without invalidating the JIT, so clear it once at the
  // profile's jit_clear_frame. Count only first runs (a joiner's catch-up counts; a rollback's
  // re-run does not) so every machine clears at the same frame.
  const RingPort* const port = RingPort::Active();
  if (!(port ? port->Resimulating() : IsResimulating()) && Orca::JitClearDue())
  {
    if (Diag::g_jit_code_log)
      Diag::JitCodeNote("the profile's JitClearFrame");
    guard.GetSystem().GetJitInterface().ClearSafe();
    NOTICE_LOG_FMT(ROLLBACK, "JIT cleared once: the loader's codes have landed");
  }
  // Report the frame that just ended to the overlay's frame meter. Host time only.
  TimeEndedFrame(guard.GetSystem());
  Orca::Events::NotifyBoundary(s_frame_shown, s_frame_held_ms, s_frame_held_frames);
  // Inside a JIT block pc and npc are stale, and a snapshot would record and later resume at a
  // wrong address. Pin both to the hook address so every snapshot resumes here; the rest of the
  // block runs normally and updates them on exit.
  if (const Orca::Profile* profile = Orca::ActiveProfile(); !hook && profile)
    hook = profile->frame_hook;
  if (hook)
  {
    auto& ppc_state = guard.GetSystem().GetPPCState();
    ppc_state.pc = *hook;
    ppc_state.npc = *hook;
  }

  // An online match runs its session here.
  if (Orca::Online::Enabled())
  {
    const auto local_pad = [](int local_seat) {
      const bool lead = local_seat == OnlineMatch::LocalSeat();
      int ordinal = lead ? 0 : Orca::Online::LocalIndex(local_seat);
      if (!lead && ordinal < 0 && !Orca::Online::InRoom())
        ordinal = OnlineMatch::LocalOrdinal(local_seat);
      if (ordinal < 0)
        return Orca::Net::EncodePad(Orca::UX::NeutralPad());
      static std::array<Orca::UX::OrbCombo, Orca::UX::MAX_LOCAL> co_combos{};
      const auto filter = [&](GCPadStatus pad, bool first, bool live) {
        return lead ? Orca::UX::FilterLocalPad(pad, first, live) :
            Orca::UX::FilterCoSeatPad(pad, co_combos[std::min(ordinal, Orca::UX::MAX_LOCAL - 1)],
                                    first, live);
      };
      return ReadLocalPad(local_seat, ordinal, lead, filter);
    };
    // While the session holds this frame on a friend's input, the same pad read again, only so a
    // talk press ends when Start is let go (UX/OrbCombo.h LocalPadWaiting). Host only: nothing
    // read here is recorded, sent, timed or noted, and it runs only while a talk press is down.
    const auto local_pad_waiting = [](int local_seat) {
      if (!Orca::UX::OverlayKey::Pad().IsDown())
        return;
      // A test script's pad changes only with frames.
      if (Harness::InputOverride(local_seat))
        return;
      // No focus check: the input gate is this thread's and moves only at the SI poll, so it is
      // the last frame's here. Focus lost mid-stall is handled when frames resume.
      if (const auto from_app = Orca::Events::LocalPad(false))
      {
        Orca::UX::LocalPadWaiting(from_app->button);
        return;
      }
      g_controller_interface.SetCurrentInputChannel(ciface::InputChannel::SerialInterface);
      g_controller_interface.UpdateInput();
      Orca::UX::LocalPadWaiting(Pad::GetStatus(0).button);
    };
    const auto on_frame = [&guard](int frame, bool resimulating,
                                   const std::vector<Orca::Events::PortInfo>& ports, bool alone) {
      Orca::Events::NotifyFrame(guard, frame, resimulating, ports, alone);
    };
    if (const auto rewound_to =
            OnlineMatch::OnBoundary(guard.GetSystem(), local_pad, on_frame, local_pad_waiting))
      Harness::RewindTo(*rewound_to);
  }
  // A fixed-seat session over an embedder's own link (Rollback/LinkSession.h) runs here instead.
  else if (LinkSession::Active())
  {
    // One local player, read as an online match's lead seat.
    const auto local_pad = [](int local_seat) {
      return ReadLocalPad(local_seat, 0, true, [](GCPadStatus pad, bool first, bool live) {
        return Orca::UX::FilterLocalPad(pad, first, live);
      });
    };
    if (const auto rewound_to = LinkSession::OnBoundary(guard, local_pad))
      Harness::RewindTo(*rewound_to);
  }
  else if (Orca::ActiveProfile() && !Orca::SessionActive())
  {
    // Offline Play has no session frame callback. Keep the profile patches, except for
    // continuing without saving, without installing online menu or seat handlers.
    Orca::UX::ApplyGamePatches(guard);
    Orca::UX::ApplyToggledGamePatches(guard);
  }

  Harness::OnFrameBoundary(guard);
  Omc::Hooks::FrameBoundary(guard);

  // Compute the input gate's masks for the next frame from current RAM, after any snapshot load,
  // on every pass. Must precede the relatch below. See ORCA.md, "Input gate".
  InputGate::OnBoundary(guard);

  // The SI's last poll ran just before this hook, so relatch now or the game reads the previous
  // frame's pads (a full frame of added latency). Done on every pass, after any snapshot save or
  // load, so every machine relatches the same pads. See ORCA.md, "Input latency".
  if (Orca::SessionActive())
  {
    // The relatch overwrites the preceding SI poll. Time its actual local read, without
    // polling again or treating the menu's input as a session's frame input.
    const auto* match = Omc::Hooks::Enabled() ? Omc::Match::Made() : nullptr;
    const Orca::UX::LocalPadRelatchScope timing(match && match->LocalGame() && !IsResimulating());
    guard.GetSystem().GetSerialInterface().RelatchInputs();
  }

  // Presentation diagnostics include menus, loads and transitions without match warm-up.
  if (Orca::SessionActive() && Orca::Perf::Measuring() && !IsResimulating())
    Orca::Perf::NotePaceScene(guard);

  // JIT warm-up: precompile blocks earlier matches needed and record this match's for next time.
  // Only on first runs, and not while catching up, whose frames run back to back.
  if (Orca::SessionActive() && Orca::JitWarm::ScenesReadable() && !IsResimulating() &&
      !(RingPort::Active() && RingPort::Active()->CatchingUp()))
  {
    Orca::JitWarm::OnBoundary(guard);
    // This machine's speed counts frames only once a match is under way (Orca/Perf.h).
    if (Orca::Perf::Measuring())
      Orca::Perf::NoteScene(Orca::JitWarm::SceneIsMatch(guard));
  }

  // A re-run another re-run follows is never shown: the module can skip drawing it (RerunHide.h).
  hidden = RerunHide::OnBoundaryEnd(guard.GetSystem(), IsResimulating());
  // Skip host rendering for re-run frames. The emulated GPU still runs, so RAM and timing match.
  VideoCommon_SetSkipRender(IsResimulating() || Orca::TestSkipRender());
  s_frame_shown = !IsResimulating();
  // The app's activity lines read this machine's controllers before a frame that runs for the
  // first time in real time. Host-only: nothing it does reaches emulation.
  if (Orca::SessionActive())
    Orca::Activity::OnBoundary(!IsResimulating());
  s_frame_start_ticks = guard.GetSystem().GetCoreTiming().GetTicks();
  s_frame_start_wall = std::chrono::steady_clock::now();
  // A re-run is unthrottled already; a first run past three video frames is the game holding it.
  s64 hold_after = 0;
  if (s_frame_shown && Orca::SessionActive() && HoldUnthrottleOn())
  {
    auto& system = guard.GetSystem();
    hold_after = static_cast<s64>(s_frame_start_ticks) +
                 HoldTicks(system.GetVideoInterface().GetTargetRefreshRate(),
                           system.GetSystemTimers().GetTicksPerSecond());
  }
  s_hold_after_ticks.store(hold_after, std::memory_order_relaxed);
}
}  // namespace Rollback
