// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VideoState.h"

#include <atomic>
#include <cstddef>
#include <cstring>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Common/ChunkFile.h"
#include "Common/Logging/Log.h"
#include "Core/System.h"
#include "VideoCommon/AbstractGfx.h"
#include "VideoCommon/AsyncRequests.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/BPStructs.h"
#include "VideoCommon/BoundingBox.h"
#include "VideoCommon/CPMemory.h"
#include "VideoCommon/CommandProcessor.h"
#include "VideoCommon/Fifo.h"
#include "VideoCommon/FrameDumper.h"
#include "VideoCommon/FramebufferManager.h"
#include "VideoCommon/GeometryShaderManager.h"
#include "VideoCommon/PixelEngine.h"
#include "VideoCommon/PixelShaderManager.h"
#include "VideoCommon/Present.h"
#include "VideoCommon/TMEM.h"
#include "VideoCommon/TextureCacheBase.h"
#include "VideoCommon/TextureDecoder.h"
#include "VideoCommon/VertexLoaderManager.h"
#include "VideoCommon/VertexManagerBase.h"
#include "VideoCommon/VertexShaderManager.h"
#include "VideoCommon/Widescreen.h"
#include "VideoCommon/XFMemory.h"
#include "VideoCommon/XFStateManager.h"

static std::atomic<bool> s_skip_render{false};
// What the CPU thread last asked for. In next-gen dual core s_skip_render follows it in the
// command stream, so it can lag.
static bool s_skip_render_requested = false;
static bool s_rollback_snapshot = false;
static bool s_snapshot_redisplays = false;

// Next-gen dual core: the video thread skips rendering while a rollback load drains the commands
// after the last present. The restore that follows clears it.
static std::atomic<bool> s_drain_skip{false};

// Next-gen dual core, CPU thread: the rollback ring slot whose snapshot is being saved or loaded
// (null: any other state), and for each slot the capture its last save queued.
static const void* s_stream_slot = nullptr;
static std::unordered_map<const void*, u64> s_slot_capture;
static u64 s_last_capture = 0;
// More slots than any ring has; past it the oldest rings' captures are dropped.
constexpr std::size_t MAX_STREAM_CAPTURES = 64;

// Video thread: the video state at each ring slot's save, as its capture action found it.
struct StreamCapture
{
  u64 id = 0;
  std::shared_ptr<std::vector<u8>> data;
  std::size_t size = 0;
};
static std::unordered_map<const void*, StreamCapture> s_captures;
static std::shared_ptr<VideoPin> s_pin;
static std::vector<u8>* s_import;

void VideoCommon_SetJoinCapture(std::shared_ptr<VideoPin> pin, std::vector<u8>* restore)
{
  s_pin = std::move(pin);
  s_import = restore;
}

// Video thread, while a capture or restore runs: it is a rollback snapshot, and whether its load
// redisplays the last frame.
struct StreamStateScope
{
  bool active = false;
  bool redisplays = false;
};
static thread_local StreamStateScope s_stream_state;

void VideoCommon_SetRollbackSnapshot(bool snapshot)
{
  s_rollback_snapshot = snapshot;
}

bool VideoCommon_IsRollbackSnapshot()
{
  return s_stream_state.active || s_rollback_snapshot;
}

void VideoCommon_SetSnapshotRedisplays(bool redisplays)
{
  s_snapshot_redisplays = redisplays;
}

bool VideoCommon_LoadRedisplays()
{
  if (s_stream_state.active)
    return s_stream_state.redisplays;
  return !s_rollback_snapshot || s_snapshot_redisplays;
}

void VideoCommon_SetStreamSnapshotSlot(const void* slot)
{
  s_stream_slot = slot;
}

bool VideoCommon_IsStreamSnapshot()
{
  return s_stream_slot != nullptr && Core::System::GetInstance().GetFifo().DualCoreNG();
}

void VideoCommon_ForgetStreamSnapshots(std::span<const void* const> slots)
{
  std::vector<const void*> captured;
  for (const void* const slot : slots)
  {
    if (s_slot_capture.erase(slot) != 0)
      captured.push_back(slot);
  }
  auto& fifo = Core::System::GetInstance().GetFifo();
  if (captured.empty() || !fifo.DualCoreNG())
    return;
  fifo.QueueAtStreamPosition([captured = std::move(captured)] {
    for (const void* const slot : captured)
      s_captures.erase(slot);
  });
}

std::size_t VideoCommon_StreamCaptureCount()
{
  return s_captures.size();
}

void VideoCommon_SetSkipRender(bool skip)
{
  auto& system = Core::System::GetInstance();
  if (!skip && g_texture_cache && (!system.IsDualCoreMode() || system.GetFifo().DualCoreNG()))
    g_texture_cache->RefreshFighterTags(false);
  if (system.IsDualCoreMode())
  {
    auto& fifo = system.GetFifo();
    if (fifo.DualCoreNG())
    {
      // The video thread lags the CPU thread, so the switch travels in the command stream: it
      // applies from the first command the CPU thread preprocesses after this point, the same
      // commands single core would skip.
      if (skip != s_skip_render_requested)
      {
        s_skip_render_requested = skip;
        fifo.QueueAtStreamPosition(
            [skip] { s_skip_render.store(skip, std::memory_order_relaxed); });
      }
      return;
    }
    // Set now, the flag would reach whatever the video thread is decoding at the time.
    if (skip)
    {
      WARN_LOG_FMT(VIDEO, "Skip render refused: dual core");
      skip = false;
    }
  }
  s_skip_render_requested = skip;
  s_skip_render.store(skip, std::memory_order_relaxed);
}

bool VideoCommon_IsSkippingRender()
{
  return s_skip_render.load(std::memory_order_relaxed) ||
         s_drain_skip.load(std::memory_order_relaxed);
}

bool VideoCommon_CPUSkipsRender()
{
  return s_skip_render_requested;
}

// BP, CP, XF, texture memory and TMEM. In a full state the preprocessor's CP copy follows the
// loaded one; a next-gen dual core snapshot keeps the preprocessor's own.
static void DoRegisters(PointerWrap& p, bool copy_to_preprocess)
{
  // BP Memory
  p.Do(bpmem);
  p.DoMarker("BP Memory");

  // CP Memory
  // A full state saves only the main copy: the GPU is synced around it.
  p.Do(g_main_cp_state);
  p.DoMarker("CP Memory");
  if (p.IsReadMode() && copy_to_preprocess)
    CopyPreprocessCPStateFromMain();

  // XF Memory
  p.Do(xfmem);
  p.DoMarker("XF Memory");
  // Orca: a state from elsewhere (a peer's keyframe) gets the same texgen limit as a guest's write.
  if (p.IsReadMode())
  {
    xfmem.numTexGen.hex = ClampNumTexGenWrite(xfmem.numTexGen.hex);
    bpmem.genMode.hex = ClampGenModeWrite(bpmem.genMode.hex);
  }

  // Texture decoder
  p.DoArray(s_tex_mem);
  p.DoMarker("texMem");

  // TMEM
  TMEM::DoState(p);
  p.DoMarker("TMEM");
}

// The shader managers, vertex manager and host-side video state.
static void DoManagers(PointerWrap& p, Core::System& system)
{
  const bool rollback_snapshot = VideoCommon_IsRollbackSnapshot();

  // the old way of replaying current bpmem as writes to push side effects to pixel shader manager
  // doesn't really work.
  system.GetPixelShaderManager().DoState(p);
  p.DoMarker("PixelShaderManager");

  system.GetVertexShaderManager().DoState(p);
  p.DoMarker("VertexShaderManager");

  system.GetGeometryShaderManager().DoState(p);
  p.DoMarker("GeometryShaderManager");

  // Orca: always saved, even for rollback: it holds emulated GX state (z slope, cached
  // normal/tangent/binormal). Its flush on load is a no-op after the flush above.
  g_vertex_manager->DoState(p);
  p.DoMarker("VertexManager");

  if (!rollback_snapshot)
    g_framebuffer_manager->DoState(p);
  p.DoMarker("FramebufferManager");

  if (!rollback_snapshot)
    g_texture_cache->DoState(p);
  else if (p.IsReadMode())
    g_texture_cache->ForgetBindings();  // Restored TMEM flags do not describe our local pointers.
  p.DoMarker("TextureCache");

  g_presenter->DoState(p);
  g_frame_dumper->DoState(p);
  p.DoMarker("Presenter");

  if (!rollback_snapshot)
    g_bounding_box->DoState(p);
  p.DoMarker("Bounding Box");

  g_widescreen->DoState(p);
  p.DoMarker("Widescreen");

  system.GetXFStateManager().DoState(p);
  p.DoMarker("XFStateManager");
}

// Video thread, next-gen dual core: the video state at a ring snapshot's position in the command
// stream. A full state's sections without the CPU thread's (FIFO, CP and PE registers).
static void DoVideoThreadState(PointerWrap& p)
{
  auto& system = Core::System::GetInstance();
  if (p.IsReadMode())
    g_vertex_manager->Flush();
  DoRegisters(p, false);
  DoManagers(p, system);
  if (p.IsReadMode())
  {
    BPReload();
    // The preprocessor's side belongs to the CPU thread, which marked it at the load.
    VertexLoaderManager::MarkMainDirty();
  }
  if (!p.IsMeasureMode())
    g_gfx->Flush();
}

static void CaptureVideoThreadState(const void* slot, u64 id, const std::shared_ptr<VideoPin>& pin)
{
  if (s_captures.size() >= MAX_STREAM_CAPTURES && !s_captures.contains(slot))
    s_captures.clear();
  StreamCapture& capture = s_captures[slot];
  capture.id = 0;
  if (!capture.data || capture.data.use_count() > 1)
    capture.data = std::make_shared<std::vector<u8>>();
  s_stream_state = {.active = true};
  // A first capture (or one that grew) measures, then writes again.
  for (int attempt = 0; attempt < 2; ++attempt)
  {
    u8* ptr = capture.data->data();
    PointerWrap p(&ptr, capture.data->size(), PointerWrap::Mode::Write);
    DoVideoThreadState(p);
    const std::size_t size = p.GetOffsetFromPreviousPosition(capture.data->data());
    if (p.IsWriteMode())
    {
      capture.size = size;
      capture.id = id;
      if (pin && size && size <= (8u << 20))
      {
        capture.data->resize(size);
        pin->Store(capture.data);
      }
      break;
    }
    capture.data->resize(size);
  }
  s_stream_state = {};
  if (capture.id != id)
    ERROR_LOG_FMT(VIDEO, "Rollback snapshot: video capture {} failed", id);
}

// Video thread: the decoder's vertex descriptor and formats must be the preprocessor's at the same
// point in the command stream, or the two split the commands differently and the decoder waits for
// data that never comes. Both read the same commands, so a difference is a bug: log it, and follow
// the preprocessor. The rest of the CP state decides no command's length, and XF writes change the
// decoder's matrix indices alone, so it is left as it is.
static void MatchPreprocessCPState(const CPState& expected, const char* where)
{
  if (std::memcmp(&g_main_cp_state.vtx_desc, &expected.vtx_desc, sizeof(expected.vtx_desc)) == 0 &&
      std::memcmp(&g_main_cp_state.vtx_attr, &expected.vtx_attr, sizeof(expected.vtx_attr)) == 0)
  {
    return;
  }
  static int s_logged = 0;
  if (s_logged < 10)
  {
    ++s_logged;
    ERROR_LOG_FMT(VIDEO,
                  "Next-gen dual core: CP state mismatch at a {}: vertex descriptor {:08x} {:08x}, "
                  "preprocessor {:08x} {:08x}",
                  where, g_main_cp_state.vtx_desc.low.Hex, g_main_cp_state.vtx_desc.high.Hex,
                  expected.vtx_desc.low.Hex, expected.vtx_desc.high.Hex);
  }
  std::memcpy(static_cast<void*>(&g_main_cp_state.vtx_desc), &expected.vtx_desc,
              sizeof(expected.vtx_desc));
  std::memcpy(static_cast<void*>(&g_main_cp_state.vtx_attr), &expected.vtx_attr,
              sizeof(expected.vtx_attr));
  VertexLoaderManager::MarkMainDirty();
}

static void RestoreVideoThreadState(const void* slot, u64 id, bool redisplays)
{
  const auto it = s_captures.find(slot);
  if (id == 0 || it == s_captures.end() || it->second.id != id)
  {
    // Only the picture is off until the game sets it again: the CP state, which decides how long a
    // command is, comes from the preprocessor (MatchPreprocessCPState).
    ERROR_LOG_FMT(VIDEO, "Rollback snapshot: no video capture {} to restore", id);
    return;
  }
  StreamCapture& capture = it->second;
  s_stream_state = {.active = true, .redisplays = redisplays};
  u8* ptr = capture.data->data();
  PointerWrap p(&ptr, capture.size, PointerWrap::Mode::Read);
  DoVideoThreadState(p);
  s_stream_state = {};
  if (!p.IsReadMode())
    ERROR_LOG_FMT(VIDEO, "Rollback snapshot: video capture {} did not load", id);
}

// CPU thread, next-gen dual core, a rollback ring snapshot: no wait for the video thread on a save.
// The snapshot holds the CPU thread's side of video (the preprocessor's CP state, the partial
// command it stopped at, CP and PE registers); the video thread captures its side when it reaches
// the same point in the command stream. A load drains the abandoned commands (rendering only up to
// the last queued present), then the video thread restores the capture before the loaded commands.
static void DoStreamSnapshot(PointerWrap& p)
{
  auto& system = Core::System::GetInstance();
  auto& fifo = system.GetFifo();
  const void* const slot = s_stream_slot;
  const bool loading = p.IsReadMode();

  if (loading)
  {
    // Frames already emulated that the video thread has not presented yet are still shown: the
    // drain renders up to the last present and skips only what comes after it.
    fifo.WaitForSwap(fifo.SwapsQueued());
    s_drain_skip.store(true, std::memory_order_relaxed);
    fifo.SyncGPU(Fifo::SyncGPUReason::Other, true);
  }

  p.Do(g_preprocess_cp_state);
  p.DoMarker("Preprocess CP Memory");

  if (loading && p.IsReadMode())
  {
    // Queued before DoStreamState publishes the saved partial command. The video thread may still
    // be looking for work: it must not see that command with the abandoned frames' CP state, which
    // could make a partial draw look complete and leave the decoder out of step for good.
    VertexLoaderManager::MarkPreprocessDirty();
    const auto it = s_slot_capture.find(slot);
    const u64 id = it != s_slot_capture.end() ? it->second : 0;
    const bool redisplays = VideoCommon_LoadRedisplays();
    const bool skip = s_skip_render_requested;
    if (s_import)
    {
      // The joining GPU was drained above. Validate and apply synchronously
      // while it is idle, before allowing any guest commands to run.
      bool ok = false;
      AsyncRequests::GetInstance()->PushBlockingEvent([&] {
        s_stream_state = {.active = true};
        u8* ptr = s_import->data();
        PointerWrap reader(&ptr, s_import->size(), PointerWrap::Mode::Read);
        reader.NetworkRead();
        DoVideoThreadState(reader);
        ok = reader.Complete();
        s_stream_state = {};
        s_drain_skip.store(false, std::memory_order_relaxed);
      });
      if (!ok)
        return p.SetMeasureMode();
    }
    else
    {
      fifo.QueueAtStreamPosition([slot, id, redisplays, skip, cp_state = g_preprocess_cp_state] {
        RestoreVideoThreadState(slot, id, redisplays);
        MatchPreprocessCPState(cp_state, "load");
        s_skip_render.store(skip, std::memory_order_relaxed);
        s_drain_skip.store(false, std::memory_order_relaxed);
      });
    }
  }
  else if (loading)
  {
    // A load that failed: nothing restores, so stop the drain's skip here.
    s_drain_skip.store(false, std::memory_order_relaxed);
  }

  fifo.DoStreamState(p);
  p.DoMarker("Fifo");

  system.GetCommandProcessor().DoState(p);
  p.DoMarker("CommandProcessor");

  system.GetPixelEngine().DoState(p);
  p.DoMarker("PixelEngine");

  if (p.IsWriteMode())
  {
    const u64 id = ++s_last_capture;
    if (s_slot_capture.size() >= MAX_STREAM_CAPTURES && !s_slot_capture.contains(slot))
      s_slot_capture.clear();
    s_slot_capture[slot] = id;
    fifo.QueueAtStreamPosition([slot, id, pin = s_pin, cp_state = g_preprocess_cp_state] {
      MatchPreprocessCPState(cp_state, "save");
      CaptureVideoThreadState(slot, id, pin);
    });
  }
}

void VideoCommon_DoState(PointerWrap& p)
{
  if (VideoCommon_IsStreamSnapshot())
  {
    DoStreamSnapshot(p);
    return;
  }

  bool software = false;
  p.Do(software);

  if (p.IsReadMode() && software == true)
  {
    // change mode to abort load of incompatible save state.
    p.SetVerifyMode();
  }

  // Orca: on a load, draw any buffered vertices first, while the old registers are still in
  // place. Flushed after the restore, they would be drawn with the snapshot's matrices and TEV
  // state and show up as garbage triangles. See ORCA.md, "Rollback and snapshots".
  if (p.IsReadMode())
    g_vertex_manager->Flush();

  DoRegisters(p, true);

  // FIFO
  auto& system = Core::System::GetInstance();
  system.GetFifo().DoState(p);
  p.DoMarker("Fifo");

  auto& command_processor = system.GetCommandProcessor();
  command_processor.DoState(p);
  p.DoMarker("CommandProcessor");

  system.GetPixelEngine().DoState(p);
  p.DoMarker("PixelEngine");

  DoManagers(p, system);

  // Refresh state.
  if (p.IsReadMode())
  {
    // Inform backend of new state from registers.
    BPReload();
    VertexLoaderManager::MarkAllDirty();
  }

  // Orca: a full save submits GPU work through its EFB readback, but a rollback snapshot skips
  // that. Submit encoded work here (no wait): some backends (Metal) otherwise submit only on
  // present, and re-run frames present nothing.
  if (s_rollback_snapshot && !p.IsMeasureMode())
    g_gfx->Flush();
}
