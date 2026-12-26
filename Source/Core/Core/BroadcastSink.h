// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include <atomic>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include "Common/BroadcastRing.h"
#include "Common/CommonTypes.h"

class Mixer;

namespace Broadcast
{
// Only the product replay player's lifetime enables media. An env variable alone never does.
void StartReplay();
void StopReplay();
// A live session's feed, switched by the app's stdin "broadcast on" / "broadcast off" so frames are
// read back only while someone watches. The first "on" opens ORCA_BROADCAST_SINK and keeps it
// mapped; "off" stops every readback and marks the ring stopped. Inert in product playback, whose
// replay lifetime owns the sink.
enum class LiveResult
{
  On,
  Off,
  NoSink,
  Failed,
  Replay,
};
// The live feed's frame size and cadence (cap "broadcast-opts"): `broadcast on <w>x<h> <fps>`,
// with 1280x720, 960x540, 640x480 or 640x360 at 30 or 60 fps. Bare `broadcast on` is 1280x720 at 30.
// The ring's layout never changes (Common/BroadcastRing.h): a smaller frame fills its
// slot's top-left, with its size in the slot prefix.
struct LiveOptions
{
  u32 width = WIDTH;
  u32 height = HEIGHT;
  u32 fps = FPS;
  bool operator==(const LiveOptions&) const = default;
};
// The words after `broadcast on`: none (the defaults) or exactly `<w>x<h> <fps>` as above.
std::optional<LiveOptions> ParseLiveOptions(std::string_view words);
// Turns the feed on, or switches a running one to `options` at its next capture.
LiveResult StartLive(LiveOptions options = {});
LiveResult StopLive();
// The video thread supplies the unstretched display aspect even before the first "on".
// The command thread can answer without reading the presenter's mutable state.
void SetDisplayAspect(float aspect);
std::string LiveAnswer();
// The video thread, at each capture: the live feed's options (a replay's are the defaults).
LiveOptions CurrentOptions();
// A replay without a device keeps its silent clock. Live feeds pull the running NullSound
// mixer instead. Passing nullptr joins the worker before the sound stream can be destroyed.
void SetLiveNullMixer(Mixer* mixer);
bool LiveNullMixerRunning();
void SetSilentAudio(bool enabled);
bool SilentAudioRunning();
inline std::atomic<bool> s_enabled{false};
inline bool Active() { return s_enabled.load(std::memory_order_acquire); }
u64 NowMicros();
// One captured frame, `width` x `height` (at most 1280x720), its rows `stride` bytes apart.
// True if the worker published it (the feed may have stopped since capture).
bool Video(const u8* rgba, size_t stride, u32 width, u32 height, u64 timestamp);
void VideoDrop();
// Sound stream thread, after every source has been mixed. Resamples the final stereo mix to 48k.
void Audio(const s16* samples, size_t frames, u32 rate);
}  // namespace Broadcast
