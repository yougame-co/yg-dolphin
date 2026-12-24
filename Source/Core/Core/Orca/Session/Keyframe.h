// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <set>
#include <span>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/Orca/Session/YouGameRoom.h"
#include "Core/Orca/Session/Replay.h"
#include "Core/Rollback/Rollback.h"

// Every drop-in has a bounded controller replay. A private P+ room can additionally offer
// a voted checkpoint. NAND helpers are local only, including for checkpoint loads.
namespace Orca::Net
{
// One file or folder of the session NAND, by its '/'-separated path under the NAND root.
struct NandEntry
{
  std::string path;
  bool directory = false;
  std::vector<u8> data;
  // A file the joiner's own boot also writes (Profile::boot_nand_frame): the keyframe carries only
  // its XXH3-64, and the joiner uses its own copy if the hash matches.
  bool reference = false;
  u64 hash = 0;
};

// A file's hash as a reference carries it.
u64 NandHash(const std::vector<u8>& data);
// The NAND's files under `root` as {path: hash} (no folders), for references.
std::map<std::string, u64> HashNandTree(const std::string& root);
// Replaces each reference in `entries` with the joiner's own file at that path under `root`. False,
// with the path in `error`, if one is missing or differs.
bool ResolveNandReferences(const std::string& root, std::vector<NandEntry>* entries,
                           std::string* error);

// The NAND's files under `root`, in name order. False if the tree can't be read.
bool ReadNandTree(const std::string& root, std::vector<NandEntry>* entries);
// Replaces everything under `root` with `entries`. `root` must be a temporary session NAND; the
// caller checks.
bool ReplaceNandTree(const std::string& root, const std::vector<NandEntry>& entries);

// Packs and unpacks a keyframe. `hash` is the hex XXH3 of the compressed bytes.
std::vector<u8> PackKeyframe(int frame, const ReplayArchive& replay);
bool UnpackKeyframe(const std::vector<u8>& blob, int* frame, ReplayArchive* replay);
std::string KeyframeHash(const std::vector<u8>& blob);

// ---- Replay streams: saved matches and live watching ----
// A replay stream is a file, or bytes on the wire, that grows while a match is played: a header,
// then chunks of the match's final frames (every seat's confirmed inputs and the typed UI events,
// the same records a drop-in join replays), each carrying the session's RAM checksums for the
// frames it covers. Any prefix that ends on a chunk is a complete replay up to that frame, so the
// same bytes serve a saved replay and a live watcher a few frames behind. Inputs only: never RAM
// images, NAND files or addresses, as for a join.
struct ReplayStreamInfo
{
  // Online::CompatibilityKey() of the recording build: a replay plays back only where it matches.
  std::string compat;
  // The recording build's git revision, so a player can fetch that build.
  std::string build;
  std::string game_id;
  u64 origin_hash = 0;
  int first_frame = -1;
  // This process's history count: a fresh start or a join starts another.
  u32 segment = 0;
  std::string room;
  // Seat labels differ from the live names in RAM, including game-owned copies.
  bool seat_labels = false;
};

struct ReplayChunk
{
  int first = 0;
  // The recording machine's own newest frame when it wrote this chunk (its live frame), so a
  // watcher knows how far behind the match itself it is, not only behind the stream.
  int live = 0;
  std::vector<ReplayFrame> frames;
  // (frame, RamChecksum of the state at that frame's start, after its hook), from the session.
  std::vector<std::pair<int, u64>> checksums;
};

std::vector<u8> PackReplayStreamHeader(const ReplayStreamInfo& info);
// Whether `bytes` begin a stream's header (PackReplayStreamHeader), not a chunk.
bool IsReplayStreamHeader(const std::vector<u8>& bytes);
// Empty if the frames can't be written (too large, a seed or menu exit past the history's start).
std::vector<u8> PackReplayChunk(const ReplayChunk& chunk, bool history_start);

// A whole history as one compact stream: the header, then chunks of up to a minute of frames with
// every checksum, for keeping a finished match (a live stream's small chunks compress poorly).
// Empty if a frame can't be written.
std::vector<u8> PackReplayStream(const ReplayStreamInfo& info, const ReplayArchive& replay,
                                 const std::map<int, u64>& checksums);
// A saved copy (PackReplayStream) goes to the room in `rp` pieces (Online::SendReplayPacked): at
// most 1 MiB in all, at most 32 KiB a piece before base64.
constexpr size_t REPLAY_PACKED_MAX = 1u << 20;
constexpr size_t REPLAY_PACKED_PIECE_MAX = 32u << 10;
// A replay the app hands over as a file: a saved copy, or a stream segment as the site keeps it
// (up to 8 MiB, a long friends session). Read whole into memory.
constexpr size_t REPLAY_FILE_MAX = 8u << 20;

// Decodes a replay stream fed in pieces (a growing file, or network messages). Feed takes the
// next bytes; a partial chunk waits for the rest. Frames must arrive in order with no gap. Resume
// begins another segment of the same history: its header (all but the segment count the same),
// then frames from its start, comparing the overlap and appending only what wasn't already read.
//
// The bytes come from other players (a file they made, later the room), so this is an untrusted
// parser: every length is bounded before it is used, the stream's compatibility key is checked
// before any frame is decoded, and frames, checksums and port metadata are capped in total.
class ReplayStreamReader
{
public:
  // `compat`: the only compatibility key accepted (this build's Online::CompatibilityKey()); empty
  // accepts any (tests and tools that only read).
  explicit ReplayStreamReader(std::string compat = {}) : m_compat(std::move(compat)) {}
  // False, with `error`, on bytes that aren't a valid stream; the reader is then spent.
  bool Feed(const u8* data, size_t size, std::string* error);
  // A room reset: discard an incomplete tail, keeping the archive, checksums and metadata budget.
  // The next header must be the same history (all but its segment count); the overlap is then
  // compared frame by frame. A failed reader stays failed.
  void Resume();
  const std::optional<ReplayStreamInfo>& Info() const { return m_info; }
  // Every frame decoded so far, from Info()->first_frame.
  ReplayArchive& Archive() { return m_archive; }
  const std::map<int, u64>& Checksums() const { return m_checksums; }
  // A gap before the first sample (including a late join) is unverified.
  // This representation survives existing chunk writers and resumed streams.
  int UnverifiedBefore() const
  {
    return m_checksums.empty() ? m_archive.EndFrame() : m_checksums.begin()->first;
  }
  // The newest live frame a chunk named (ReplayChunk::live), or -1.
  int LiveFrame() const { return m_live; }
  u64 BytesRead() const { return m_bytes; }
  u32 Chunks() const { return m_chunks; }
  // Resumed segments whose identical header has been accepted (not just a reset received).
  u32 Resumes() const { return m_resumes; }
  // At saved-file EOF (or live end): a complete header and no partial chunk/next segment.
  bool Complete() const { return m_info.has_value() && m_pending.empty() && !m_resuming && !m_failed; }

private:
  bool Parse(std::string* error);
  std::string m_compat;
  std::vector<u8> m_pending;
  std::optional<ReplayStreamInfo> m_info;
  bool m_resuming = false;
  int m_segment_end = -1;
  // Port metadata still allowed (as PackKeyframe's budget): names and controls that change every
  // frame can't grow memory past it.
  size_t m_metadata_budget = 64ull << 20;
  ReplayArchive m_archive;
  std::map<int, u64> m_checksums;
  u64 m_bytes = 0;
  u32 m_chunks = 0;
  u32 m_resumes = 0;
  int m_live = -1;
  bool m_failed = false;
};

constexpr size_t MAX_STATE_RAW = 160u << 20;
constexpr size_t MAX_STATE_WIRE = 48u << 20;
constexpr size_t MAX_STATE_PACKED = MAX_STATE_WIRE - 12 - 16;  // GCM IV and tag
enum class JoinReason
{
  Pin, Filesystem, Agreement, Expired, Format, Upload, Prepared, Download, Refused, Retry, Recovered,
  Verified, Stale
};
inline std::string_view JoinReasonName(JoinReason reason)
{
  static constexpr std::string_view names[] = {
      "pin", "filesystem", "agreement", "expired", "format", "upload", "prepared",
      "download", "refused", "retry", "recovered", "verified", "stale"};
  const auto i = static_cast<size_t>(reason);
  return i < std::size(names) ? names[i] : "unknown";
}
inline bool RetryJoin(bool from_state, bool retried, bool ended)
{
  return from_state && !retried && !ended;
}
inline bool PinAllowed(double elapsed_ms, size_t size)
{
  return elapsed_ms < 1.0 && size && size <= (8u << 20);
}
bool SameOrigin(const Rollback::MachineImage& pinned, const Rollback::MachineImage& origin);
std::string StateBuild();
std::string StateId(int frame, std::string_view hash);
u64 OriginCommitment(const std::vector<NandEntry>& entries, const Rollback::MachineImage& origin);
bool PrepareJoinState(Rollback::MachineImage& image, const Rollback::MachineImage& origin,
                      const Rollback::MachineImage& current);
bool ValidJoinEvents(std::span<const u8> bytes,
                     const std::function<bool(const std::string&)>& registered = {});
// Created once on the checkpoint worker. Retain the captured (never live) RAM
// together with its local digest for the lifetime of any encode or download.
class JoinStateOrigin
{
public:
  JoinStateOrigin(std::shared_ptr<const Rollback::MachineImage> image, int frame,
                  const std::string& profile);
  const std::string& Digest() const { return m_digest; }
  const Rollback::MachineImage& Image() const { return *m_image; }

private:
  std::shared_ptr<const Rollback::MachineImage> m_image;
  std::string m_digest;
};

// Pass an origin only after every participant has advertised this digest for the ballot.
std::vector<u8> PackJoinState(const Rollback::MachineImage& image,
                              const JoinStateOrigin* origin = nullptr);
std::optional<Rollback::MachineImage> UnpackJoinState(const std::vector<u8>& packed,
                                                      const JoinStateOrigin* origin = nullptr);

// AES-256-GCM over a packed keyframe, so YouGame's store only holds ciphertext. The key is random
// per keyframe and reaches the joiner only in the room's `kf` message (KeyframeInfo::key, 64 hex).
// Body: IV (12) | ciphertext | tag (16); the frame number is authenticated too.
bool EncryptKeyframe(int frame, std::vector<u8>* blob, std::string* key_hex);
bool DecryptKeyframe(int frame, const std::string& key_hex, std::vector<u8>* blob);

// A joiner's checks on the host's encrypted replay, whether downloaded from the store or inline in
// the offer (KeyframeInfo::inline_blob): the size and hash the offer named, decryption with its
// key, and unpacking at its frame. False, with `error` saying which, on any mismatch.
bool OpenKeyframe(const KeyframeInfo& info, std::vector<u8> blob, int* frame, ReplayArchive* replay,
                  std::string* error);

// One absolute budget on the optional worker only, across ticket refresh,
// backoff and every HTTP attempt. The mandatory replay keeps its own lifetime.
class StateTransfer
{
public:
  using Clock = std::chrono::steady_clock;
  using Duration = std::chrono::milliseconds;
  enum class Direction { Put, Get };
  static constexpr Duration MAX_TOTAL{75000};
  static constexpr Duration PROBE_LIMIT{3000};
  static constexpr Duration BODY_STALL{400};
  static constexpr Duration EXPECTED_RESPONSE{800};
  static constexpr Duration MAX_PUT_RESPONSE{10000};
  static constexpr Duration RESTORE{500};
  static constexpr Duration MARGIN{500};

  // a test system rebuilt 5111 frames in 20325 ms, then chased for 10925 ms.
  // At 250 fps, chasing a moving 60 Hz target at 180 fps adds half the rebuild.
  static constexpr Duration ReplaySeat(int frames)
  {
    return Duration{static_cast<s64>(std::max(0, frames)) * 1000 / 250} * 3 / 2;
  }

  // From the pin at K, the host advances at 60 Hz until restore. At 180 fps
  // the guest then needs half that time to catch up. Solve
  // (elapsed + response + GET + restore) * 3/2 + margin < replay seat.
  static constexpr Clock::time_point LatestGet(Clock::time_point pin, int frames)
  {
    const Clock::duration seat_budget = ReplaySeat(frames + 60) - MARGIN;
    return pin + seat_budget * 2 / 3 - RESTORE;
  }

  // K is the snapshot. The replay rebuilds through K+60. The receiver charges
  // elapsed time on its own clock. Keep the independent room and request caps.
  static constexpr Duration Limit(int frames, Direction, Duration elapsed = {})
  {
    if (frames <= 600)
      return {};
    const auto latest = std::min(ReplaySeat(frames + 60) - RESTORE - MARGIN, MAX_TOTAL);
    return std::clamp(latest - elapsed, Duration::zero(), Duration{60000});
  }

  enum class Action { Rebuild, Replay, Restore };
  // Rebuild means keep running the replay while the worker races it. Replay
  // commits to that same timeline. Neither result pauses the CPU.
  static constexpr Action Choose(Duration state, Duration replay, Duration elapsed, int frames_left,
                                 bool done, bool verified)
  {
    if (frames_left <= 60 || state + MARGIN >= std::min(replay, elapsed + ReplaySeat(frames_left)) ||
        (done && !verified))
      return Action::Replay;
    return done ? Action::Restore : Action::Rebuild;
  }

  // No joiner waits on this clock. Replay is already running. The CPU and
  // curl both retire a transfer when it stalls or its projected finish loses.
  struct Progress
  {
    mutable std::mutex mutex;
    Clock::time_point release_at = Clock::time_point::max();
    Duration remaining{};
    bool Stalled(Clock::time_point now) const
    {
      std::lock_guard lock(mutex);
      return now >= release_at;
    }
    Duration Estimate(Duration elapsed) const
    {
      std::lock_guard lock(mutex);
      return elapsed + remaining + RESTORE;
    }
  };

  void Track(Progress& progress, Direction direction, u64 size,
             Clock::time_point latest_get = Clock::time_point::max())
  {
    m_progress = &progress;
    m_upload = direction == Direction::Put;
    m_latest_get = latest_get;
    m_size = size;
    BeginAttempt();
  }

  static bool Tracking() { return s_active && s_active->m_progress; }

  // Re-probing a refreshed ticket costs time on the same deadline. The warm
  // probe has no body to track. Start with 3 MB/s until a useful body sample.
  static void BeginAttempt()
  {
    if (Tracking())
    {
      auto& t = *s_active;
      t.m_bytes = 0;
      t.m_complete.reset();
      t.Project(t.m_now());
    }
  }

  static long ResponseMs()
  {
    if (!Tracking() || !s_active->m_upload || !s_active->m_complete)
      return 0;
    return static_cast<long>(std::chrono::duration_cast<Duration>(
        s_active->m_now() - *s_active->m_complete).count());
  }

  static bool Advance(u64 bytes)
  {
    auto* t = s_active;
    if (!Tracking() || bytes <= t->m_bytes || bytes > t->m_size)
      return !Stop();
    const auto now = t->m_now();
    if (t->m_progress->Stalled(now))
      return false;
    if (!t->m_bytes)
    {
      // Exclude DNS, TLS and Continue from the throughput measurement.
      t->m_started = now;
      t->m_first = bytes;
    }
    t->m_bytes = bytes;
    if (bytes == t->m_size)
      t->m_complete = now;
    t->Project(now);
    return !Stop();
  }

  StateTransfer(Clock::time_point start, Duration limit, std::function<bool()> current,
                std::function<Clock::time_point()> now = Clock::now)
      : m_deadline(start + limit), m_current(std::move(current)),
        m_now(std::move(now)), m_previous(s_active)
  {
    s_active = this;
  }
  StateTransfer(const StateTransfer&) = delete;
  ~StateTransfer() { s_active = m_previous; }
  static bool Stop()
  {
    return s_active && (s_active->m_now() >= s_active->m_deadline ||
                        (Tracking() && s_active->m_progress->Stalled(s_active->m_now())) ||
                        !s_active->m_current());
  }
  static std::optional<Clock::time_point> Deadline()
  {
    if (s_active)
      return s_active->m_deadline;
    return std::nullopt;
  }
  static long RemainingMs()
  {
    return s_active ? static_cast<long>(std::max<s64>(1, std::chrono::duration_cast<
        std::chrono::milliseconds>(s_active->m_deadline - s_active->m_now()).count())) : 0;
  }
private:
  void Project(Clock::time_point now)
  {
    const auto sample = static_cast<s64>(m_bytes ? m_bytes - m_first : 0);
    const auto elapsed = std::chrono::duration_cast<Duration>(now - m_started);
    const auto cost = [&](u64 bytes) {
      if (sample > 0 && elapsed.count() > 0 && (sample >= (1 << 20) || elapsed >= Duration{1000}))
        return elapsed * static_cast<s64>(bytes) / sample;
      return Duration{static_cast<s64>(bytes) / 3000};
    };
    // Keep reserving a response and a GET at the measured upload rate even
    // after the last byte. Repeated curl polls cannot move the cutoff.
    auto remaining = cost(m_size - m_bytes);
    if (m_upload)
      remaining += cost(m_size) + EXPECTED_RESPONSE;
    auto release = m_deadline - remaining;
    if (m_complete && m_upload)
      release = std::min({release, m_latest_get - remaining, *m_complete + MAX_PUT_RESPONSE});
    // A complete GET is local verification work. PollCheckpoint still races
    // it against the running rebuild on every frame under the same deadline.
    else if (m_bytes && !m_complete)
      release = std::min(release, now + BODY_STALL);
    std::lock_guard lock(m_progress->mutex);
    m_progress->remaining = remaining;
    m_progress->release_at = release;
  }

  std::optional<Clock::time_point> m_complete;
  Clock::time_point m_latest_get{};
  Progress* m_progress = nullptr;
  Clock::time_point m_started{};
  bool m_upload = false;
  u64 m_size = 0;
  u64 m_first = 0;
  u64 m_bytes = 0;
  Clock::time_point m_deadline;
  std::function<bool()> m_current;
  std::function<Clock::time_point()> m_now;
  StateTransfer* m_previous;
  static inline thread_local StateTransfer* s_active = nullptr;
};

// A candidate owns its own cancellable store. Share only this result across
// candidates in the same room, including workers finishing after a leave.
enum class StateStoreSupport { Unknown, Available, Unsupported, TooBig };

// Where keyframes travel: the host puts one, the joiner gets it, and it's deleted once loaded. Put
// and Get block, so call them on their own thread; the progress callback can return false to abort.
// Delete never blocks.
class KeyframeStore
{
public:
  virtual ~KeyframeStore() = default;
  void ShareStateSupport(const KeyframeStore& room) { m_state_support = room.m_state_support; }
  StateStoreSupport StateSupport() const
  {
    std::lock_guard lock(m_state_support->mutex);
    return m_state_support->status;
  }
  bool CanPutState() const
  {
    const auto support = StateSupport();
    return support == StateStoreSupport::Unknown || support == StateStoreSupport::Available;
  }

  virtual bool Put(const KeyframeInfo& info, const std::vector<u8>& data, std::string* error) = 0;
  virtual std::optional<std::vector<u8>> Get(const KeyframeInfo& info,
                                             const std::function<bool(u64, u64)>& progress,
                                             std::string* error) = 0;
  virtual void Delete(const std::string& id) = 0;
  // Makes Put and Get give up as soon as they can (emulation is stopping).
  virtual void Cancel() {}
  // Host state worker only, serialized with state PUTs. Local stores need no probe.
  virtual void ProbeStateSupport() {}

protected:
  struct StateProbe
  {
    std::mutex mutex;
    StateStoreSupport status = StateStoreSupport::Unknown;
    std::string base;
    std::string ticket_digest;
    std::set<std::string> refused_origins;
  };
  std::shared_ptr<StateProbe> m_state_support = std::make_shared<StateProbe>();
};

// CPU-owned. While a probe is queued or running, even a previous ticket's
// positive answer must not queue a pin behind it. Replay proceeds immediately.
struct RoomStateProbe
{
  using Clock = StateTransfer::Clock;
  struct Attempt
  {
    u64 generation = 0;  // Written by the worker with each supplied ticket.
    std::atomic<bool> done{false};
    std::weak_ptr<KeyframeStore> store;
  };
  std::shared_ptr<Attempt> pending;
  u64 generation = 0;
  Clock::time_point retry{};

  bool Due(StateProbeTicket ticket, StateStoreSupport support, Clock::time_point now)
  {
    if (pending)
    {
      if (!pending->done)
        return false;
      generation = pending->generation;
      retry = now + std::chrono::seconds(30);
      pending.reset();
    }
    // The CPU may have sampled the room just before a renewal completed.
    // Only a strictly newer ticket can bypass the completed probe's cooldown.
    if (ticket.generation != generation)
      return ticket.generation > generation;
    return ticket.generation && now >= retry &&
           (support == StateStoreSupport::Unknown ||
            (ticket.refresh && support == StateStoreSupport::Available));
  }
  std::shared_ptr<Attempt> Start(StateProbeTicket ticket)
  {
    pending = std::make_shared<Attempt>();
    pending->generation = ticket.generation;
    return pending;
  }
  bool Available(StateProbeTicket ticket, StateStoreSupport support) const
  {
    return !pending && ticket.generation && generation == ticket.generation && !ticket.refresh &&
           support == StateStoreSupport::Available;
  }
  void Cancel()
  {
    if (pending)
    {
      if (auto store = pending->store.lock())
        store->Cancel();
    }
    *this = {};
  }
};

// Supplies a room ticket (a newly minted one when `fresh`) and the store's URL for the room.
using TicketSource = std::function<bool(bool fresh, std::string* ticket, std::string* store_url,
                                        std::string* error)>;

// ORCA_TEST_KEYFRAME_DIR: a folder shared by two processes on one machine (tests). Otherwise
// YouGame's keyframe endpoint, authorized with room tickets.
std::unique_ptr<KeyframeStore> MakeKeyframeStore(TicketSource tickets);

// The HTTP store alone (tests point it at a local server).
std::unique_ptr<KeyframeStore> MakeHttpKeyframeStore(TicketSource tickets);

// After a Put or Get on this thread failed: why, when YouGame's store refused for good (its code,
// such as "signed_out"). Empty when another try could work (a network error, 429, 5xx, a 4xx
// without YouGame's code) or the call was cancelled.
std::string LastRefusal();
}  // namespace Orca::Net
