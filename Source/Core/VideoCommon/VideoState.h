// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <memory>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"

class PointerWrap;

// Only requested for a candidate ring save. Publication is by the video thread
// when it naturally reaches that exact stream position. Never drain to obtain it.
struct VideoPin
{
  using Data = std::shared_ptr<const std::vector<u8>>;

  void Store(Data data)
  {
    std::lock_guard lock(m_mutex);
    m_data = std::move(data);
  }

  Data Load() const
  {
    std::lock_guard lock(m_mutex);
    return m_data;
  }

private:
  mutable std::mutex m_mutex;
  Data m_data;
};
void VideoCommon_SetJoinCapture(std::shared_ptr<VideoPin> pin, std::vector<u8>* restore);

void VideoCommon_DoState(PointerWrap& p);

// Orca: skip host rendering on throwaway re-run frames. The GX command stream is still parsed, so
// registers, TMEM, PE tokens, interrupts and emulated GPU timing match a rendered frame; only
// vertex loading, draws, copies, clears and presentation are skipped. Texture-only copies still
// write their placeholder, so RAM matches too. In next-gen dual core the switch reaches the video
// thread through the command stream (Fifo::QueueAtStreamPosition) and IsSkippingRender is the
// video thread's view; the older dual core refuses it.
void VideoCommon_SetSkipRender(bool skip);
bool VideoCommon_IsSkippingRender();
// CPU thread: whether the frame being emulated now skips rendering. In next-gen dual core the
// video thread's view (IsSkippingRender) catches up with this when it reaches the same commands.
bool VideoCommon_CPUSkipsRender();

// Orca: set around a rollback snapshot's DoState (the same for measure, save and load). Host GPU
// state is then skipped: no EFB readback, texture cache or bounding box. None of it reaches RAM in
// a session, and skipping it saves a GPU sync per snapshot. After a load, EFB-copy effects may show
// the newest frame's copy for one frame.
void VideoCommon_SetRollbackSnapshot(bool snapshot);
bool VideoCommon_IsRollbackSnapshot();

// Orca: whether loading a state shows its last frame again. Savestates and drop-in keyframes do,
// so something is on screen until the next frame. Rollback snapshots don't: the re-run frames end
// with the corrected frame, and showing the stale one first would flicker backward for a frame.
void VideoCommon_SetSnapshotRedisplays(bool redisplays);
bool VideoCommon_LoadRedisplays();

// Orca: set by the rollback ring around a snapshot's save or load, to the ring slot it uses
// (null after). In next-gen dual core such a snapshot keeps only the CPU thread's side of video, and the
// video thread captures and restores its side in the command stream, so neither waits for it.
// Everything else (savestates, keyframes, machine images) stays a full state.
void VideoCommon_SetStreamSnapshotSlot(const void* slot);
bool VideoCommon_IsStreamSnapshot();
// CPU thread: these ring slots end, so the video thread drops what it captured for them (about 1 MiB
// a slot) once it has run every save and load queued before. Call it before the slots are freed.
void VideoCommon_ForgetStreamSnapshots(std::span<const void* const> slots);
// Tests: the slots the video thread holds a capture for. Only while it is synced.
std::size_t VideoCommon_StreamCaptureCount();
