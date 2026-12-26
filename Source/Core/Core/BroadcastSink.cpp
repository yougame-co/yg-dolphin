// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/BroadcastSink.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>

#include <fmt/format.h>

#include "AudioCommon/Mixer.h"
#include "Common/BroadcastRing.h"
#include "Common/Logging/Log.h"
#include "Core/Orca/BroadcastTrace.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Status.h"
#include "Core/Rollback/ReplayStream.h"
#include "VideoCommon/VideoBackendBase.h"

#ifdef _WIN32
#include <windows.h>
#include "Common/StringUtil.h"
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace Broadcast
{
namespace
{
class Mapping
{
public:
  explicit Mapping(const std::string& path)
  {
#ifdef _WIN32
    m_file = CreateFileW(UTF8ToWString(path).c_str(), GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (m_file == INVALID_HANDLE_VALUE)
      return;
    LARGE_INTEGER size;
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileSizeEx(m_file, &size) || size.QuadPart != SIZE ||
        !GetFileInformationByHandle(m_file, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
      return;
    m_mapping = CreateFileMappingW(m_file, nullptr, PAGE_READWRITE, 0, 0, nullptr);
    if (m_mapping)
      m_data = static_cast<u32*>(MapViewOfFile(m_mapping, FILE_MAP_WRITE | FILE_MAP_READ, 0, 0, SIZE));
#else
    m_file = open(path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    struct stat statbuf;
    if (m_file < 0 || fstat(m_file, &statbuf) != 0 || !S_ISREG(statbuf.st_mode) ||
        statbuf.st_size != static_cast<off_t>(SIZE))
      return;
    void* data = mmap(nullptr, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, m_file, 0);
    if (data != MAP_FAILED)
      m_data = static_cast<u32*>(data);
#endif
  }
  ~Mapping()
  {
#ifdef _WIN32
    if (m_data)
      UnmapViewOfFile(m_data);
    if (m_mapping)
      CloseHandle(m_mapping);
    if (m_file != INVALID_HANDLE_VALUE)
      CloseHandle(m_file);
#else
    if (m_data)
      munmap(m_data, SIZE);
    if (m_file >= 0)
      close(m_file);
#endif
  }
  std::span<u32> Memory() { return m_data ? std::span<u32>(m_data, SIZE / 4) : std::span<u32>{}; }
private:
  u32* m_data = nullptr;
#ifdef _WIN32
  HANDLE m_file = INVALID_HANDLE_VALUE;
  HANDLE m_mapping = nullptr;
#else
  int m_file = -1;
#endif
};
// Intentionally leaked: static destruction can race the video/audio writer threads at exit.
// The OS releases the mapping and handles after the last thread has gone.
Mapping* s_mapping = nullptr;
bool s_attempted = false;

// One clock for a device-less stream. Live feeds use the normal pre-volume Mixer::Mix tap.
// Product replays keep their existing silent sample clock.
class NullAudioClock
{
public:
  ~NullAudioClock() { Stop(); }
  bool Running() const { return m_thread.joinable(); }
  void Start(Mixer* mixer)
  {
    if (Running())
      return;
    m_stop = false;
    m_mixer = mixer;
    if (mixer)
      mixer->SetSampleRate(RATE);
    m_thread = std::thread([this, mixer] {
      constexpr auto period = std::chrono::milliseconds(10);
      std::array<s16, AUDIO_FRAMES * CHANNELS> samples{};
      auto deadline = std::chrono::steady_clock::now();
      u64 timestamp = NowMicros();
      std::unique_lock lock(m_mutex);
      while (!m_wake.wait_until(lock, deadline += period, [this] { return m_stop; }))
      {
        if (!Active())
          break;
        if (mixer)
          mixer->Mix(samples.data(), AUDIO_FRAMES);
        else
          Write(s_mapping->Memory(), true, {reinterpret_cast<const u8*>(samples.data()), AUDIO_BYTES},
                timestamp);
        timestamp += AUDIO_FRAMES * 1000000ull / RATE;
      }
    });
    if (mixer)
      NOTICE_LOG_FMT(ROLLBACK, "orca: broadcast audio without an output device (48 kHz)");
  }
  void Stop()
  {
    if (!Running())
      return;
    {
      std::lock_guard lock(m_mutex);
      m_stop = true;
    }
    m_wake.notify_one();
    m_thread.join();
    // Mix divides by the rate. Only disable sample producers once its last call has returned.
    if (m_mixer)
      m_mixer->SetSampleRate(0);
    m_mixer = nullptr;
  }
private:
  Mixer* m_mixer = nullptr;
  std::thread m_thread;
  std::mutex m_mutex;
  std::condition_variable m_wake;
  bool m_stop = false;
};
NullAudioClock s_null_clock;
// Serialize sink/backend lifetime changes. Only NullSound supplies a mixer, never a device backend.
std::mutex s_control_mutex;
bool s_silent_audio = false;
Mixer* s_live_null_mixer = nullptr;
// The live feed's LiveOptions, packed for the video thread's lock-free read:
// width << 20 | height << 8 | fps.
constexpr u32 PackOptions(const LiveOptions& o)
{
  return o.width << 20 | o.height << 8 | o.fps;
}
std::atomic<u32> s_live_options{PackOptions(LiveOptions{})};
std::atomic<float> s_display_aspect{0.0f};
void UpdateNullAudio()
{
  if (Active() && (s_silent_audio || s_live_null_mixer))
    s_null_clock.Start(s_live_null_mixer);
  else
    s_null_clock.Stop();
}
}  // namespace

u64 NowMicros()
{
  return static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count());
}
namespace
{
// Under s_control_mutex. Opens ORCA_BROADCAST_SINK the first time; the mapping is then kept for the
// process, so a live session can turn the feed on and off without reopening it.
bool OpenSink()
{
  if (s_mapping)
    return true;
  const std::string path = Orca::GetEnv("ORCA_BROADCAST_SINK");
  if (path.empty())
    return false;
  auto mapping = std::make_unique<Mapping>(path);
  if (!Valid(mapping->Memory()))
  {
    Orca::Status::Line("orca error broadcast_sink The broadcast file could not be opened");
    return false;
  }
  s_mapping = mapping.release();
  return true;
}
void TraceLive(bool enabled, const LiveOptions& options)
{
  if (!Orca::BroadcastTrace::On() || Orca::GetEnv("ORCA_TEST_PERF").empty())
    return;
  const std::string backend = g_video_backend ? g_video_backend->GetConfigName() : "unknown";
  Orca::BroadcastTrace::SetLive(enabled, options, backend);
}

// Under s_control_mutex, with the sink open.
void Enable(bool enabled)
{
  s_enabled.store(enabled, std::memory_order_release);
  UpdateNullAudio();
  if (s_mapping)
    Store(s_mapping->Memory(), 80, enabled ? 1 : 2);
}
}  // namespace

void StartReplay()
{
  std::lock_guard lock(s_control_mutex);
  if (s_attempted || !Rollback::ReplayStream::ProductMode())
    return;
  s_attempted = true;
  if (OpenSink())
    Enable(true);
}
void StopReplay()
{
  std::lock_guard lock(s_control_mutex);
  Enable(false);
}
std::optional<LiveOptions> ParseLiveOptions(std::string_view words)
{
  std::array<std::string_view, 3> parts{};
  size_t count = 0;
  while (!words.empty())
  {
    const size_t start = words.find_first_not_of(" \t");
    if (start == std::string_view::npos)
      break;
    words.remove_prefix(start);
    const size_t end = std::min(words.find_first_of(" \t"), words.size());
    if (count == parts.size())
      return std::nullopt;
    parts[count++] = words.substr(0, end);
    words.remove_prefix(end);
  }
  if (count == 0)
    return LiveOptions{};
  if (count != 2)
    return std::nullopt;
  // Exactly these spellings: no other size, leading zero, sign or capital X.
  struct Size
  {
    std::string_view text;
    u32 width, height;
  };
  constexpr std::array<Size, 4> sizes{{{"1280x720", 1280, 720},
                                       {"960x540", 960, 540},
                                       {"640x480", 640, 480},
                                       {"640x360", 640, 360}}};
  const auto size = std::ranges::find(sizes, parts[0], &Size::text);
  if (size == sizes.end() || (parts[1] != "30" && parts[1] != "60"))
    return std::nullopt;
  return LiveOptions{size->width, size->height, parts[1] == "60" ? 60u : 30u};
}

void SetDisplayAspect(float aspect)
{
  s_display_aspect.store(aspect, std::memory_order_relaxed);
}

std::string LiveAnswer()
{
  if (!Active())
    return "orca broadcast off";
  float aspect = s_display_aspect.load(std::memory_order_relaxed);
  if (!std::isfinite(aspect) || aspect <= 0)
  {
    // Same fallback as BroadcastFrame::Capture when no valid VI aspect is available.
    const auto options = CurrentOptions();
    aspect = static_cast<float>(options.width) / options.height;
  }
  return fmt::format("orca broadcast on aspect={:.3f}", aspect);
}

LiveResult StartLive(LiveOptions options)
{
  std::lock_guard lock(s_control_mutex);
  // A product replay owns the sink for its whole lifetime.
  if (Rollback::ReplayStream::ProductMode())
    return LiveResult::Replay;
  if (Orca::GetEnv("ORCA_BROADCAST_SINK").empty())
    return LiveResult::NoSink;
  if (!OpenSink())
    return LiveResult::Failed;
  TraceLive(true, options);
  // Before the feed turns on, so its first capture has them; a running feed switches at its next.
  s_live_options.store(PackOptions(options), std::memory_order_release);
  if (!Active())
    Enable(true);
  return LiveResult::On;
}

LiveOptions CurrentOptions()
{
  const u32 packed = s_live_options.load(std::memory_order_acquire);
  return LiveOptions{packed >> 20, (packed >> 8) & 0xfff, packed & 0xff};
}
LiveResult StopLive()
{
  std::lock_guard lock(s_control_mutex);
  if (Rollback::ReplayStream::ProductMode())
    return LiveResult::Replay;
  if (Active())
    Enable(false);
  TraceLive(false, CurrentOptions());
  return LiveResult::Off;
}
void SetLiveNullMixer(Mixer* mixer)
{
  if (Rollback::ReplayStream::ProductMode())
    return;
  std::lock_guard lock(s_control_mutex);
  if (s_live_null_mixer == mixer)
    return;
  s_null_clock.Stop();
  s_live_null_mixer = mixer;
  UpdateNullAudio();
}
bool LiveNullMixerRunning()
{
  std::lock_guard lock(s_control_mutex);
  return s_live_null_mixer && s_null_clock.Running();
}
void SetSilentAudio(bool enabled)
{
  std::lock_guard lock(s_control_mutex);
  s_silent_audio = enabled && Rollback::ReplayStream::ProductMode();
  UpdateNullAudio();
}
bool SilentAudioRunning()
{
  std::lock_guard lock(s_control_mutex);
  return s_silent_audio && s_null_clock.Running();
}
bool Video(const u8* rgba, size_t stride, u32 width, u32 height, u64 timestamp)
{
  if (Active() && rgba && stride >= size_t{width} * 4)
    return WriteVideo(s_mapping->Memory(), {rgba, stride * height}, stride, width, height,
                      timestamp) != 0;
  return false;
}
void VideoDrop()
{
  if (Active())
  {
    const auto memory = s_mapping->Memory();
    std::atomic_ref<u32>(memory[72 / 4]).fetch_add(1, std::memory_order_relaxed);
  }
}
void Audio(const s16* samples, size_t frames, u32 rate)
{
  if (!Active() || !rate)
    return;
  // Only the final mixer thread calls this. Fixed storage, no allocation, locks or file I/O.
  static std::array<s16, AUDIO_FRAMES * CHANNELS> chunk{};
  static size_t filled = 0;
  static u64 timestamp = 0;
  static u32 phase = 0;
  static std::array<s16, 2> previous{};
  static u64 last_call = 0;
  static u32 input_rate = 0;
  const u64 now = NowMicros();
  if (!last_call || now - last_call > 250000 || input_rate != rate)
  {
    filled = 0;
    phase = 0;
    previous = {};
    timestamp = now;
    input_rate = rate;
  }
  last_call = now;
  for (size_t i = 0; i < frames; ++i)
  {
    phase += RATE;
    while (phase >= rate)
    {
      phase -= rate;
      for (size_t channel = 0; channel < CHANNELS; ++channel)
      {
        const float fraction = 1.0f - static_cast<float>(phase) / RATE;
        chunk[filled * 2 + channel] = static_cast<s16>(previous[channel] +
            (samples[i * 2 + channel] - previous[channel]) * fraction);
      }
      if (++filled == AUDIO_FRAMES)
      {
        Write(s_mapping->Memory(), true,
              {reinterpret_cast<const u8*>(chunk.data()), AUDIO_BYTES}, timestamp);
        // Chunk timestamps follow the sample clock, never sound callback scheduling jitter.
        timestamp += AUDIO_FRAMES * 1000000ull / RATE;
        filled = 0;
      }
    }
    previous = {samples[i * 2], samples[i * 2 + 1]};
  }
}
}  // namespace Broadcast
