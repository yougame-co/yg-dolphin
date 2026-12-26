// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/UX/ControllerSource.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <curl/curl.h>
#include <fmt/format.h>

#include "Common/HttpRequest.h"
#include "Common/Logging/Log.h"
#include "Common/Network.h"
#ifdef ORCA_BRAWL_ONLINE
#include "Core/Core.h"
#include "Core/Host.h"
#include "Core/Orca/BrawlOnline/BoMode.h"
#include "Core/Orca/BrawlOnline/BoUi.h"
#endif
#include "Core/Orca/Bridge.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Status.h"
#include "Core/Orca/Session/PadCodec.h"
#include "Core/Orca/UX/Controllers.h"
#include "Core/Orca/UX/DialogInput.h"
#include "Core/Orca/UX/LocalPorts.h"
#include "Core/Orca/UX/OrbCombo.h"
#include "Core/Orca/UX/TextEntry.h"
#include "InputCommon/ControlReference/ControlReference.h"
#include "InputCommon/LocalInput.h"

namespace Orca::UX
{
namespace
{
using Clock = std::chrono::steady_clock;

// After the stream drops, input is neutral for this long, then falls back to Dolphin's mapping.
constexpr auto DETACHED_FALLBACK = std::chrono::seconds(1);
constexpr size_t TIMING_SAMPLES = 4096;
// How often to log an input-age line.
constexpr auto AGE_LOG_PERIOD = std::chrono::seconds(10);
// Window for the fastest hop that hop jitter is measured against.
constexpr auto HOP_FLOOR_PERIOD = std::chrono::seconds(1);

double EpochMs()
{
  return std::chrono::duration<double, std::milli>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// Only accept a loopback bridge, so the token is never sent anywhere else.
bool LoopbackBridge(std::string_view bridge)
{
  constexpr std::string_view prefix = "http://127.0.0.1:";
  if (bridge.ends_with("/"))
    bridge.remove_suffix(1);
  if (!bridge.starts_with(prefix))
    return false;
  const std::string_view port = bridge.substr(prefix.size());
  return !port.empty() && port.size() <= 5 &&
         std::all_of(port.begin(), port.end(), [](char c) { return c >= '0' && c <= '9'; });
}

std::string Env(const char* name)
{
  const char* v = std::getenv(name);
  return v ? v : "";
}

// Ring buffer of the newest TIMING_SAMPLES values.
class Samples
{
public:
  void Add(double value)
  {
    if (m_values.size() < TIMING_SAMPLES)
      m_values.push_back(value);
    else
      m_values[m_next++ % TIMING_SAMPLES] = value;
  }
  void Clear()
  {
    m_values.clear();
    m_next = 0;
  }
  const std::vector<double>& Values() const { return m_values; }

private:
  std::vector<double> m_values;
  size_t m_next = 0;
};

struct Percentiles
{
  double p50 = 0, p95 = 0, p99 = 0, max = 0;
};

// Takes a copy so callers can sort outside their lock.
Percentiles Summarize(std::vector<double> values)
{
  Percentiles p;
  if (values.empty())
    return p;
  std::sort(values.begin(), values.end());
  const auto at = [&values](double q) {
    return values[std::min(values.size() - 1, static_cast<size_t>(q * values.size()))];
  };
  p.p50 = at(0.50);
  p.p95 = at(0.95);
  p.p99 = at(0.99);
  p.max = values.back();
  return p;
}

// Input-age numbers over a window of frames, plus their log line.
struct AgeWindow
{
  Clock::time_point start{};
  u64 frames = 0;
  u64 reports = 0;
  std::vector<double> age, helper, cache, hop;

  // `hop_ms` < 0 means no hop for this read.
  void Add(double helper_ms, double cache_ms, double hop_ms)
  {
    if (age.size() >= TIMING_SAMPLES)
      return;
    age.push_back(helper_ms + cache_ms);
    helper.push_back(helper_ms);
    cache.push_back(cache_ms);
    if (hop_ms >= 0)
      hop.push_back(hop_ms);
  }

  std::string Describe(std::string_view over) const
  {
    std::string line = fmt::format("Orca: controller input age {}: {} frames read the adapter, {} "
                                   "with a new pad",
                                   over, frames, age.size());
    if (!age.empty())
    {
      double sum = 0;
      for (const double a : age)
        sum += a;
      const Percentiles p = Summarize(age);
      line += fmt::format("; newest report at the read: mean {:.2f}, p50 {:.1f}, p95 {:.1f}, p99 "
                          "{:.1f}, max {:.1f} ms (p50 helper {:.2f}, in Orca's cache {:.2f})",
                          sum / age.size(), p.p50, p.p95, p.p99, p.max, Summarize(helper).p50,
                          Summarize(cache).p50);
    }
    if (!hop.empty())
    {
      const Percentiles h = Summarize(hop);
      line += fmt::format("; the hop through the app, not in the age, above its fastest in the "
                          "last second: p50 {:.2f}, p95 {:.2f}, max {:.2f} ms",
                          h.p50, h.p95, h.max);
    }
    if (frames > 0)
      line += fmt::format("; {:.2f} reports per frame", static_cast<double>(reports) / frames);
    return line;
  }
};

// Stream callbacks run independently of the menu and the CPU thread.
std::atomic<bool> s_local_team_room{false};

class Stream
{
public:
  Stream(std::string bridge, std::string token)
      : m_url((bridge.ends_with("/") ? bridge.substr(0, bridge.size() - 1) : bridge) +
              "/controllers/events"),
        m_token(std::move(token))
  {
    m_thread = std::thread([this] { Run(); });
  }
  // The stdio bridge's stream: no thread of its own; the app's snapshots arrive through Accept, on
  // the stdin reader's thread (Orca/Bridge.h).
  Stream() = default;
  ~Stream()
  {
    m_done = true;
    if (m_thread.joinable())
      m_thread.join();
  }
  Stream(const Stream&) = delete;
  Stream& operator=(const Stream&) = delete;

  struct Cached
  {
    std::shared_ptr<const Snapshot> snapshot;
    double age_ms = 0;  // time since we received it, on our steady clock
    // Hop jitter: this snapshot's trip minus the fastest trip of the last HOP_FLOOR_PERIOD, or -1
    // without an adapter report. The raw trip spans two processes' clocks and can't be trusted, but
    // over one second the clock offset cancels out.
    double hop_ms = -1;
    std::optional<MenuPadOrder::Device> lead;
    std::optional<SharedPads> shared;  // two or more controllers share the game
  };

  void SetMatch(bool match)
  {
    std::lock_guard lk(m_lock);
    m_locked = match ? m_order.Lead() : std::nullopt;
  }

  // Return the match device and its snapshot under the same lock. A detached stream still
  // names the missing device so its input stays neutral instead of falling back to another pad.
  std::optional<Cached> Latest(std::optional<MenuPadOrder::Device>* match = nullptr)
  {
    std::lock_guard lk(m_lock);
    const auto now = Clock::now();
    const bool available = m_latest && (m_attached || now - m_detached_at <= DETACHED_FALLBACK);
    if (match)
    {
      if (available && !m_locked)
        m_locked = m_order.Lead();
      *match = m_locked;
    }
    if (!available)
      return std::nullopt;
    return Cached{m_latest, std::chrono::duration<double, std::milli>(now - m_arrived).count(),
                  m_latest_hop, m_order.Lead(),
                  m_sharing && m_shared.Shared() ? std::optional{m_shared} : std::nullopt};
  }

  // SharePads below.
  void Share(bool on)
  {
    std::lock_guard lk(m_lock);
    if (on == m_sharing)
      return;
    m_sharing = on;
    // Stop routing extra pads to the game, but keep observing presses for the room.
    if (on)
    {
      m_shared = {};
      if (m_latest)
        m_shared.Observe(*m_latest);
    }
  }

  std::optional<LocalTeamPads> PinTeam() const
  {
    std::lock_guard lk(m_lock);
    if (!m_latest || !m_attached)
      return {};
    const auto age = std::chrono::duration<double, std::milli>(Clock::now() - m_arrived);
    return LocalTeamPads::Pin(m_shared, *m_latest, age.count());
  }

  // Records the input age for a frame's read (`choice` is null when the app gave no pad).
  // CPU thread. Returns a log line when one is due, for the caller to log outside the locks.
  std::string NoteFrame(const Cached& cached, const LocalChoice* choice)
  {
    const auto now = Clock::now();
    std::lock_guard lk(m_lock);
    const u64 reports = m_reports - m_reports_at_frame;
    m_reports_at_frame = m_reports;
    const Snapshot& snapshot = *cached.snapshot;
    // Only adapter reports carry a receive time; skip gamepads and neutral reads.
    if (!choice || choice->source != PadSource::Adapter || choice->neutral ||
        snapshot.received_at <= 0)
    {
      m_last_pad.reset();
      return {};
    }
    if (m_window.frames == 0)
      m_window.start = now;
    ++m_input.frames;
    m_input.reports += reports;
    ++m_window.frames;
    m_window.reports += reports;
    const Orca::Net::Pad pad = Orca::Net::EncodePad(choice->pad);
    if (m_last_pad && *m_last_pad != pad)
    {
      // Two spans, each timed on one clock: time in the helper and time in our cache. The
      // cross-process hop is reported separately.
      const double helper = std::max(0.0, snapshot.sent_at - snapshot.received_at);
      const double cache = cached.age_ms;
      ++m_input.changes;
      m_input.age_ms += helper + cache;
      m_age.Add(helper + cache);
      m_helper.Add(helper);
      m_cache.Add(cache);
      if (cached.hop_ms >= 0)
        m_hop.Add(cached.hop_ms);
      m_window.Add(helper, cache, cached.hop_ms);
    }
    m_last_pad = pad;
    if (now - m_window.start < AGE_LOG_PERIOD)
      return {};
    const std::string line = m_window.Describe(fmt::format(
        "over {:.0f} s", std::chrono::duration<double>(now - m_window.start).count()));
    m_window = {};
    return line;
  }

  Orca::Events::InputAge Input() const
  {
    std::lock_guard lk(m_lock);
    return m_input;
  }

  // Input-age summary for the log when the stream stops (empty if no frame read the adapter).
  std::string RunSummary() const
  {
    AgeWindow run;
    {
      std::lock_guard lk(m_lock);
      run.frames = m_input.frames;
      run.reports = m_input.reports;
      run.age = m_age.Values();
      run.helper = m_helper.Values();
      run.cache = m_cache.Values();
      run.hop = m_hop.Values();
    }
    if (run.frames == 0)
      return {};
    return run.Describe(run.age.size() < TIMING_SAMPLES ? "over the run" :
                                                          "over the run (newest 4096 changes)");
  }

  ControllerTiming Timing() const
  {
    ControllerTiming t;
    std::vector<double> transport, age, helper, cache, hop;
    {
      std::lock_guard lk(m_lock);
      t = m_timing;
      t.attached = m_attached;
      t.input = m_input;
      transport = m_samples.Values();
      age = m_age.Values();
      helper = m_helper.Values();
      cache = m_cache.Values();
      hop = m_hop.Values();
    }
    t.samples = transport.size();
    const Percentiles tp = Summarize(std::move(transport));
    t.p50_ms = tp.p50;
    t.p95_ms = tp.p95;
    t.p99_ms = tp.p99;
    t.max_ms = tp.max;
    t.age_samples = age.size();
    const Percentiles ap = Summarize(std::move(age));
    t.age_p50_ms = ap.p50;
    t.age_p95_ms = ap.p95;
    t.age_p99_ms = ap.p99;
    t.age_max_ms = ap.max;
    t.helper_p50_ms = Summarize(std::move(helper)).p50;
    t.cache_p50_ms = Summarize(std::move(cache)).p50;
    t.hop_samples = hop.size();
    const Percentiles hp = Summarize(std::move(hop));
    t.hop_p50_ms = hp.p50;
    t.hop_p95_ms = hp.p95;
    return t;
  }

  void ResetTiming()
  {
    std::lock_guard lk(m_lock);
    m_timing = {};
    m_samples.Clear();
    m_input = {};
    m_age.Clear();
    m_helper.Clear();
    m_cache.Clear();
    m_hop.Clear();
    m_window = {};
    m_last_pad.reset();
    m_reports_at_frame = m_reports;
  }

private:
  static size_t OnData(char* data, size_t size, size_t count, void* user)
  {
    auto* self = static_cast<Stream*>(user);
    if (self->m_done)
      return 0;  // aborts the transfer
    // SSE lines may end in LF, CRLF or CR; treat a lone CR as LF and drop the CR of a CRLF.
    for (size_t i = 0; i < size * count; ++i)
    {
      const char c = data[i];
      if (c == '\r')
      {
        self->m_after_cr = true;
        self->m_pending.push_back('\n');
        continue;
      }
      if (c == '\n' && self->m_after_cr)
      {
        self->m_after_cr = false;
        continue;  // the LF of a CRLF
      }
      self->m_after_cr = false;
      self->m_pending.push_back(c);
    }
    if (self->m_pending.size() > 256 * 1024)
      return 0;
    // A blank line ends an event. `data:` lines are joined with LF; keepalives and other fields
    // are ignored.
    size_t end;
    while ((end = self->m_pending.find("\n\n")) != std::string::npos)
    {
      std::string_view block(self->m_pending.data(), end);
      std::string payload;
      bool has_data = false;
      while (!block.empty())
      {
        const size_t nl = block.find('\n');
        const std::string_view line = block.substr(0, nl);
        block = nl == std::string_view::npos ? std::string_view{} : block.substr(nl + 1);
        if (!line.starts_with("data:"))
          continue;
        if (has_data)
          payload.push_back('\n');
        payload.append(line.substr(line.starts_with("data: ") ? 6 : 5));
        has_data = true;
      }
      if (has_data)
        self->OnEvent(payload);
      self->m_pending.erase(0, end + 2);
    }
    return size * count;
  }

  static int OnProgress(void* user, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
  {
    return static_cast<Stream*>(user)->m_done ? 1 : 0;
  }

  void OnEvent(std::string_view json) { Accept(ParseSnapshotEvent(json)); }

public:
  // One snapshot from the app (nullopt: a malformed one), newest wins.
  void Accept(std::optional<Snapshot> parsed)
  {
    const auto arrived = Clock::now();
    const double arrived_epoch = EpochMs();
    std::lock_guard lk(m_lock);
    if (!parsed)
    {
      ++m_timing.refused;
      return;
    }
    // Sequence numbers restart with each helper run, so only compare within one session.
    // Sequence 0 is the app's own snapshot for an idle or failed helper and is never stale.
    if (m_latest && m_latest->session == parsed->session && parsed->sequence != 0 &&
        parsed->sequence < m_latest->sequence)
    {
      return;
    }
    if (parsed->received_at > 0 && parsed->received_at != m_last_report)
    {
      m_last_report = parsed->received_at;
      ++m_reports;
      m_samples.Add(arrived_epoch - parsed->received_at);
    }
    m_latest_hop =
        parsed->received_at > 0 ? HopAboveFloor(arrived, arrived_epoch - parsed->sent_at) : -1;
    ++m_timing.snapshots;
    if (m_latest && m_latest->session != parsed->session)
    {
      m_order = {};
      m_shared = {};
    }
    m_order.Observe(*parsed);
    // A released snapshot between two frame reads counts. A held replacement never inherits
    // the match if the original device comes back before that release.
    if (m_locked && LocalPadCount() == 1)
      m_locked = m_order.MatchDevice(*parsed, *m_locked);
    if (m_sharing || s_local_team_room.load(std::memory_order_relaxed))
      m_shared.Observe(*parsed);
    m_latest = std::make_shared<const Snapshot>(std::move(*parsed));
    m_arrived = arrived;
    m_attached = true;
  }

private:
  // `trip` is arrival time minus sent_at, across two clocks. Returns it minus the fastest trip of
  // the last HOP_FLOOR_PERIOD. Only adapter snapshots count, since only they use the helper's
  // clock. Call under m_lock.
  double HopAboveFloor(Clock::time_point arrived, double trip)
  {
    while (!m_hop_floor.empty() && m_hop_floor.back().second >= trip)
      m_hop_floor.pop_back();
    m_hop_floor.emplace_back(arrived, trip);
    while (arrived - m_hop_floor.front().first > HOP_FLOOR_PERIOD)
      m_hop_floor.pop_front();
    return trip - m_hop_floor.front().second;
  }

  void Detach()
  {
    std::lock_guard lk(m_lock);
    if (m_attached)
      m_detached_at = Clock::now();
    m_attached = false;
  }

  void Run()
  {
    // Local input arrives on this thread, so give it latency priority.
    Orca::PrioritizeThread(Orca::LatencyThread::Controllers);
    int backoff_ms = 500;
    while (!m_done)
    {
      CURL* curl = curl_easy_init();
      if (!curl)
        return;
      m_pending.clear();
      m_after_cr = false;
      curl_slist* headers = curl_slist_append(nullptr, ("Authorization: Bearer " + m_token).c_str());
      curl_easy_setopt(curl, CURLOPT_URL, m_url.c_str());
      curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
      curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &OnData);
      curl_easy_setopt(curl, CURLOPT_WRITEDATA, this);
      curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
      curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, &OnProgress);
      curl_easy_setopt(curl, CURLOPT_XFERINFODATA, this);
      curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 2000L);
      curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
      curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
      // Loopback: no proxy, and Nagle off so small events are sent at once.
      curl_easy_setopt(curl, CURLOPT_NOPROXY, "*");
      curl_easy_setopt(curl, CURLOPT_TCP_NODELAY, 1L);
      // Treat 30 s of silence as a hung bridge. A live helper sends every 100 ms, and reconnecting
      // sooner would only respawn a failed one.
      curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
      curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 30L);
      const CURLcode result = curl_easy_perform(curl);
      long status = 0;
      curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
      curl_slist_free_all(headers);
      curl_easy_cleanup(curl);
      Detach();
      if (m_done)
        return;
      // These won't succeed on retry.
      if (status == 401 || status == 403 || status == 404)
      {
        ERROR_LOG_FMT(CONTROLLERINTERFACE,
                      "Orca: the YouGame app refused its controller stream (HTTP {}); using "
                      "Dolphin's controller mapping",
                      status);
        return;
      }
      int wait_ms;
      if (status == 409)
        wait_ms = 1000;  // the previous stream is still closing, or another game holds it
      else if (status == 503)
        wait_ms = 5000;  // the app has no controller helper
      else if (status == 200)
        wait_ms = backoff_ms = 500;  // the app restarted the stream
      else
        wait_ms = backoff_ms = std::min(backoff_ms * 2, 5000);
      // Log only when the status changes.
      if (status != m_last_status || result != m_last_result)
      {
        WARN_LOG_FMT(CONTROLLERINTERFACE, "Orca: controller stream ended ({}, HTTP {})",
                     curl_easy_strerror(result), status);
        m_last_status = status;
        m_last_result = result;
      }
      for (int waited = 0; waited < wait_ms && !m_done; waited += 50)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
  }

  const std::string m_url;
  const std::string m_token;
  std::atomic<bool> m_done{false};
  std::string m_pending;  // stream thread only
  bool m_after_cr = false;
  long m_last_status = -1;
  CURLcode m_last_result = CURLE_OK;

  mutable std::mutex m_lock;
  std::shared_ptr<const Snapshot> m_latest;
  Clock::time_point m_arrived{};
  double m_latest_hop = -1;  // m_latest's Cached::hop_ms
  // Monotonic queue of recent trips; the front is the fastest of the last HOP_FLOOR_PERIOD.
  std::deque<std::pair<Clock::time_point, double>> m_hop_floor;
  Clock::time_point m_detached_at{};
  bool m_attached = false;
  double m_last_report = 0;
  ControllerTiming m_timing;
  MenuPadOrder m_order;
  std::optional<MenuPadOrder::Device> m_locked;
  bool m_sharing = false;
  SharedPads m_shared;
  Samples m_samples;  // transport timing
  // Distinct adapter reports received, and the count at the last frame's read.
  u64 m_reports = 0;
  u64 m_reports_at_frame = 0;
  // Input-age state.
  Orca::Events::InputAge m_input;
  Samples m_age, m_helper, m_cache, m_hop;
  AgeWindow m_window;
  std::optional<Orca::Net::Pad> m_last_pad;

  std::thread m_thread;  // declared last so it starts after every member above is constructed
};

std::mutex s_stream_lock;
std::unique_ptr<Stream> s_stream;
PadAssignment s_assignment = PadAssignment::Default;
// The stdio bridge's handler for the controller snapshots, while its stream runs.
u64 s_bridge_token = 0;

// Swaps the stream out and joins it outside the lock. `log` writes the input-age summary first;
// skip it at static destruction, when the logger may be gone.
void StopStream(bool log)
{
  // The stdin thread may be handing over a snapshot: this waits it out (no lock held here).
  Orca::Bridge::ClearControllersHandler(std::exchange(s_bridge_token, 0));
  std::unique_ptr<Stream> stream;
  {
    std::lock_guard lk(s_stream_lock);
    stream.swap(s_stream);
  }
  const std::string summary = stream && log ? stream->RunSummary() : std::string();
  stream.reset();
  if (!summary.empty())
    NOTICE_LOG_FMT(ROLLBACK, "{}", summary);
}

// Joins the stream thread at exit.
struct Teardown
{
  ~Teardown() { StopStream(false); }
} s_teardown;

// LastLocalDevice, packed so one atomic holds it: the source in bit 16, the index below.
constexpr int NO_DEVICE = -1;
std::array<std::atomic<int>, MAX_LOCAL> s_local_devices{NO_DEVICE, NO_DEVICE};
std::atomic<int> s_local_count{1};
std::optional<LocalTeamPads> s_team;  // under s_stream_lock
std::array<std::atomic<bool>, MAX_LOCAL> s_assignment_known{false, false};
thread_local std::optional<GCPadStatus>* s_versus_second = nullptr;
thread_local bool s_measure_relatch = false;

int PackDevice(PadSource source, int index)
{
  return (source == PadSource::Gamepad ? 1 << 16 : 0) | (index & 0xffff);
}

// The pad from the newest snapshot; `for_frame` also records input age.
LocalChoice MissingDevice(MenuPadOrder::Device device)
{
  if (device.slot == MenuPadOrder::STANDARD)
    return {PadSource::Gamepad, device.index.value_or(0), NeutralPad(), true};
  return {PadSource::Adapter, device.slot, NeutralPad(), true};
}

std::optional<LocalChoice> Choose(int ordinal, bool for_frame)
{
  std::optional<LocalChoice> choice;
  std::string age_line;
  {
    // Hold the lock through the (quick) choice so the stream can't be torn down meanwhile.
    std::lock_guard lk(s_stream_lock);
    if (!s_stream)
      return std::nullopt;
    if (ordinal < 0 || ordinal >= MAX_LOCAL)
      return std::nullopt;
    const int count = s_local_count.load(std::memory_order_relaxed);
    const bool solo = !s_versus_second && count == 1 && ordinal == 0;
    std::optional<MenuPadOrder::Device> locked;
    const bool match = solo && s_assignment == PadAssignment::Match;
    const auto cached = s_stream->Latest(match ? &locked : nullptr);
    if (!cached && locked)
      return MissingDevice(*locked);
    if (!cached)
      return std::nullopt;
    if (count == 2 && s_team)
      choice = s_team->Read(*cached->snapshot, cached->age_ms, ordinal);
    else if (cached->shared && solo)
      choice = cached->shared->Read(*cached->snapshot, cached->age_ms)[0];
    else if (s_assignment != PadAssignment::Default && solo)
    {
      const auto device = locked ? locked : cached->lead;
      if (device)
      {
        choice = MenuPadOrder::Read(*cached->snapshot, cached->age_ms, *device);
        if (!choice && (locked || ChooseLocalPad(*cached->snapshot, cached->age_ms)))
          choice = MissingDevice(*device);
      }
    }
    if (s_versus_second && ordinal == 0 && count == 1)
    {
      // The classic boundary owns the assignment, even after a drop-in unplugs P2.
      // The first input due after an early rollback is read with for_frame still false.
      const auto pair = ChooseLocalPads(*cached->snapshot, cached->age_ms, 2);
      if (pair[0] && pair[1])
      {
        choice = pair[0];
        *s_versus_second = pair[1]->pad;
      }
    }
    if (!choice)
      choice = ChooseLocalPads(*cached->snapshot, cached->age_ms, count)[ordinal];
    if (for_frame && ordinal == 0)
      age_line = s_stream->NoteFrame(*cached, choice ? &*choice : nullptr);
  }
  if (!age_line.empty())
    NOTICE_LOG_FMT(ROLLBACK, "{}", age_line);
  return choice;
}
}  // namespace

void StartControllerStream(const std::string& bridge, const std::string& token)
{
  std::unique_ptr<Stream> next;
  if (!Common::OfflineReplay() && LoopbackBridge(bridge) && !token.empty())
  {
    // Run libcurl's global init (via HttpRequest's once-only path) before the thread uses curl.
    { Common::HttpRequest init; }
    next = std::make_unique<Stream>(bridge, token);
  }
  {
    std::lock_guard lk(s_stream_lock);
    next.swap(s_stream);
  }
  next.reset();  // the old stream joins outside the lock
}

void StopControllerStream()
{
  StopStream(true);
}

// The standard east button (Xbox B) plays as GameCube X. Only the online panel
// also reads it as Back. Keep X down so the closing press stays hidden on release.
static GCPadStatus PanelPad(const LocalChoice& choice)
{
  auto pad = choice.pad;
  if (choice.source == PadSource::Gamepad && (pad.button & PAD_BUTTON_X) &&
      TextEntry::OnlinePanelCapturesPad())
    pad.button |= PAD_BUTTON_B;
  return pad;
}

std::optional<GCPadStatus> LatestPad()
{
  if (const auto choice = Choose(0, false))
    return PanelPad(*choice);
  return std::nullopt;
}

std::shared_ptr<const Snapshot> LatestSnapshot(double* age_ms)
{
  std::lock_guard lk(s_stream_lock);
  if (!s_stream)
    return nullptr;
  const std::optional<Stream::Cached> cached = s_stream->Latest();
  if (!cached)
    return nullptr;
  *age_ms = cached->age_ms;
  return cached->snapshot;
}

void StartControllerStreamFromStdio()
{
  StopStream(false);
  {
    std::lock_guard lk(s_stream_lock);
    s_stream = std::make_unique<Stream>();
  }
  s_bridge_token = Orca::Bridge::SetControllersHandler([](const picojson::value& event) {
    // Parsed before the lock, so the CPU thread's read never waits on it.
    std::optional<Snapshot> parsed = ParseSnapshotEvent(event);
    std::lock_guard lk(s_stream_lock);
    if (s_stream)
      s_stream->Accept(std::move(parsed));
  });
}

void StartAppPadsOutsideSession()
{
  if (!Orca::Bridge::Enabled() || Orca::SessionActive())
    return;
  StartControllerStreamFromStdio();
  Orca::Events::SetLocalPadSource(
      [](int ordinal, bool for_frame) { return LocalPad(ordinal, for_frame); });
}

void AcceptAppPads(std::optional<Snapshot> snapshot)
{
  if (snapshot)
  {
    // The local ports mode (UX/LocalPorts.h) maps every pad by slot, a friend's included, here on
    // the stdin thread. Everything else only ever sees this computer's own pads: a relayed pad is
    // never a seat of the player's, a netplay seat or the rumble's.
    LocalPorts::Accept(*snapshot);
    std::erase_if(snapshot->pads, [](const StandardPad& pad) { return pad.remote; });
  }
  bool first = false;
  {
    std::lock_guard lk(s_stream_lock);
    if (!s_stream)
    {
      s_stream = std::make_unique<Stream>();
      first = true;
    }
    s_stream->Accept(std::move(snapshot));
  }
  // In a session UX::Init already reads this cache through Orca::Events.
  if (first && !Orca::SessionActive())
  {
    Orca::Events::SetLocalPadSource(
        [](int ordinal, bool for_frame) { return LocalPad(ordinal, for_frame); });
  }
}

void StartControllerStreamFromEnvironment()
{
  // Under the app on the stdio bridge, the snapshots come on stdin.
  if (Orca::Bridge::Enabled())
  {
    StartControllerStreamFromStdio();
    return;
  }
  if (InputCommon::MacBackgroundTest())
    return;  // The harness can inject through stdin, never subscribe to a local device helper.
  const std::string bridge = Env("YOUGAME_BRIDGE"), token = Env("YOUGAME_TOKEN");
  if (bridge.empty() || token.empty())
    return;
  if (!LoopbackBridge(bridge))
  {
    ERROR_LOG_FMT(CONTROLLERINTERFACE, "Orca: YOUGAME_BRIDGE is not a loopback address");
    return;
  }
  StartControllerStream(bridge, token);
}

void SetPadAssignment(PadAssignment assignment)
{
  std::lock_guard lk(s_stream_lock);
  if (s_assignment == assignment)
    return;
  s_assignment = assignment;
  if (s_stream)
    s_stream->SetMatch(assignment == PadAssignment::Match && s_local_count.load() == 1);
}

void SharePads(bool on)
{
  std::lock_guard lk(s_stream_lock);
  if (s_stream)
    s_stream->Share(on);
}

bool PinLocalTeam()
{
  std::lock_guard lk(s_stream_lock);
  s_team = s_stream ? s_stream->PinTeam() : std::nullopt;
  return s_team.has_value();
}

void BeginLocalTeam(bool active)
{
  std::lock_guard lk(s_stream_lock);
  s_local_team_room.store(active, std::memory_order_relaxed);
  s_team.reset();
}

u8 SharedPorts()
{
  std::lock_guard lk(s_stream_lock);
  const auto cached = s_stream ? s_stream->Latest() : std::nullopt;
  return cached && cached->shared ? cached->shared->Ports() : 0;
}

std::optional<GCPadStatus> SharedPad(int port)
{
  if (port < 1 || port >= SharedPads::PORTS)
    return std::nullopt;
  std::optional<LocalChoice> choice;
  {
    std::lock_guard lk(s_stream_lock);
    const auto cached = s_stream ? s_stream->Latest() : std::nullopt;
    if (!cached || !cached->shared)
      return std::nullopt;
    choice = cached->shared->Read(*cached->snapshot, cached->age_ms)[port];
  }
  if (!choice)
  {
    // Port 2 always has a controller in it. The others are plugged in only as they are needed.
    if (port == 1)
      return std::nullopt;
    return GCPadStatus{.isConnected = false};
  }
  if (TextEntry::PadCaptured() ||
      (!ControlReference::GetInputGate() && !InputCommon::VirtualPadOnly()))
    return NeutralPad();
  static std::array<OrbCombo, SharedPads::PORTS> s_combos;
  return FilterCoSeatPad(choice->pad, s_combos[port], true, true);
}

int LocalPadCount()
{
  return s_local_count.load(std::memory_order_relaxed);
}

void SetLocalPadCount(int n)
{
  if (s_local_count.exchange(std::clamp(n, 1, MAX_LOCAL), std::memory_order_relaxed) !=
      std::clamp(n, 1, MAX_LOCAL))
    for (int ordinal = 0; ordinal < MAX_LOCAL; ++ordinal)
    {
      s_local_devices[ordinal].store(NO_DEVICE, std::memory_order_relaxed);
      s_assignment_known[ordinal].store(false, std::memory_order_relaxed);
    }
}

std::optional<GCPadStatus> LocalPad(bool for_frame)
{
  return LocalPad(0, for_frame);
}

std::optional<GCPadStatus> LocalPad(int ordinal, bool for_frame)
{
  if (ordinal < 0 || ordinal >= MAX_LOCAL)
    return NeutralPad();
  // Time the lead before the focus check, as in one-seat mode.
  const bool relatch = ordinal == 0 && std::exchange(s_measure_relatch, false);
  const auto choice = Choose(ordinal, for_frame || relatch);
  if (for_frame)
  {
    const bool multiple = s_local_count.load(std::memory_order_relaxed) > 1;
    bool changed = false;
    for (int index = 0; index < (multiple ? MAX_LOCAL : 1); ++index)
    {
      const auto selected = index == ordinal ? choice : Choose(index, false);
      const int device = selected ? PackDevice(selected->source, selected->index) : NO_DEVICE;
      const int previous = s_local_devices[index].exchange(device, std::memory_order_relaxed);
      const bool known = s_assignment_known[index].exchange(true, std::memory_order_relaxed);
      changed |= !known || previous != device;
    }
    if (multiple && changed)
    {
      std::string line = "orca seats";
      for (int index = 0; index < Net::MAX_SEATS; ++index)
      {
        const auto selected = LastLocalDevice(index);
        line += fmt::format(" {}={}", index + 1, selected ?
            fmt::format("{}:{}", selected->source == PadSource::Adapter ? "adapter" : "pad",
                        selected->index) : "none");
      }
      Status::Line(line);
    }
  }
  // A screen holding the keyboard: neutral whatever the gate, background input or
  // ORCA_VIRTUAL_PAD_ONLY say. Read here because the gate moves only once per frame. The app's
  // pad still reaches the screen as its keys (UX/DialogInput.h: the same keys whichever read of
  // this pad sees a press first, the join panel's menu read included).
  const bool capturing = TextEntry::PadCaptured();
  u16 hidden = DialogInput::Hidden(DialogInput::Source::App, ordinal);
  bool sample_keys = for_frame;
  bool send_keys = true;
#ifdef ORCA_BRAWL_ONLINE
  // BO polls port 1 without a session frame read. The panel itself closes the input gate,
  // so check focus separately. Track presses even on blur so refocusing can't accept one.
  if (!for_frame && BoMode::Enabled() && Core::IsCPUThread())
  {
    sample_keys = !capturing || !BoMode::ChatHoldsKeyboard();
    send_keys = !capturing || Host_RendererHasFocus() || InputCommon::VirtualPadOnly();
  }
#endif
  if (sample_keys)
  {
    hidden = DialogInput::Sample(DialogInput::Source::App, ordinal,
                                 choice ? PanelPad(*choice) : NeutralPad(), send_keys);
  }
  if (capturing)
    return NeutralPad();
  if (!choice)
    return s_local_count.load(std::memory_order_relaxed) > 1 ?
               std::optional<GCPadStatus>(NeutralPad()) : std::nullopt;
  if (!ControlReference::GetInputGate() && !InputCommon::VirtualPadOnly())
    return NeutralPad();
  return DialogInput::ForGame(choice->pad, hidden);
}

std::optional<GCPadStatus> PeekLocalPad(int ordinal)
{
  const auto choice = Choose(ordinal, false);
  return choice ? std::optional<GCPadStatus>(choice->pad) : std::nullopt;
}

LocalPadRelatchScope::LocalPadRelatchScope(bool measure)
    : m_previous(std::exchange(s_measure_relatch, measure))
{
}

LocalPadRelatchScope::~LocalPadRelatchScope()
{
  s_measure_relatch = m_previous;
}

VersusPadScope::VersusPadScope(bool enabled)
    : m_include_second(enabled), m_previous(std::exchange(s_versus_second, &m_second))
{
}

VersusPadScope::~VersusPadScope()
{
  s_versus_second = m_previous;
}

std::optional<GCPadStatus> VersusPadScope::Second(OrbCombo& combo) const
{
  if (!m_include_second || !m_second)
    return std::nullopt;
  if (TextEntry::PadCaptured() ||
      (!ControlReference::GetInputGate() && !InputCommon::VirtualPadOnly()))
    return NeutralPad();
  return FilterCoSeatPad(*m_second, combo, true, true);
}

std::optional<LocalDevice> LastLocalDevice()
{
  return LastLocalDevice(0);
}

std::optional<LocalDevice> LastLocalDevice(int ordinal)
{
  if (ordinal < 0 || ordinal >= MAX_LOCAL)
    return std::nullopt;
  const int packed = s_local_devices[ordinal].load(std::memory_order_relaxed);
  if (packed == NO_DEVICE)
    return std::nullopt;
  return LocalDevice{(packed >> 16) ? PadSource::Gamepad : PadSource::Adapter, packed & 0xffff};
}

ControllerTiming GetControllerTiming()
{
  std::lock_guard lk(s_stream_lock);
  return s_stream ? s_stream->Timing() : ControllerTiming{};
}

void ResetControllerTiming()
{
  std::lock_guard lk(s_stream_lock);
  if (s_stream)
    s_stream->ResetTiming();
}

Orca::Events::InputAge GetInputAge()
{
  std::lock_guard lk(s_stream_lock);
  return s_stream ? s_stream->Input() : Orca::Events::InputAge{};
}
}  // namespace Orca::UX
