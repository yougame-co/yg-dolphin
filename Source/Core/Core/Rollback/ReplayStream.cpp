// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/ReplayStream.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdlib>
#include <mutex>
#include <sstream>
#include <thread>
#include <sys/stat.h>

#ifdef _WIN32
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include <fmt/format.h>
#include <picojson.h>
#include <zstd.h>

#include "Common/FileUtil.h"
#include "Common/HttpRequest.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Common/ScopeGuard.h"
#include "Common/Version.h"
#include "Common/WebSocket.h"
#include "Core/HW/Memmap.h"
#include "Core/BroadcastSink.h"
#include "Core/Omc/Feed.h"
#include "Core/Omc/Match.h"
#include "Core/Orca/BootAudit.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/SafeJson.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/Session/YouGameRoom.h"
#include "Core/Orca/Status.h"
#include "Core/Orca/UX/Probe.h"
#include "Core/Orca/UX/Chat.h"
#include "Core/System.h"

namespace Rollback::ReplayStream
{
namespace
{
using Clock = std::chrono::steady_clock;

std::mutex s_control_mutex;
std::optional<bool> s_pause;
std::optional<int> s_seek;
std::optional<NameMap> s_names;

double MsSince(Clock::time_point start)
{
  return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

u64 MemoryChecksum(Core::System& system)
{
  auto& memory = system.GetMemory();
  return RamChecksum({memory.GetRAM(), memory.GetRamSize()},
                     {memory.GetEXRAM(), memory.GetEXRAM() ? memory.GetExRamSize() : 0});
}
}  // namespace

bool ProductMode()
{
  return !Orca::GetEnv("ORCA_REPLAY_SOURCE").empty();
}

namespace
{
struct WatchOrigin
{
  std::string scheme;
  std::string host;
  unsigned port;
};

// Deliberately accept only the DNS/IPv4 authorities used by rooms. Reject ambiguous encodings
// before passing the original URL to the socket library.
std::optional<WatchOrigin> ParseWatchOrigin(std::string_view url, bool origin_only)
{
  if (url.find_first_of("\\@#") != std::string_view::npos ||
      std::any_of(url.begin(), url.end(), [](unsigned char c) { return c <= 32 || c >= 127; }))
    return std::nullopt;
  const size_t split = url.find("://");
  if (split == std::string_view::npos)
    return std::nullopt;
  const std::string scheme(url.substr(0, split));
  if (scheme != "wss" && scheme != "ws" && scheme != "https" && scheme != "http")
    return std::nullopt;
  url.remove_prefix(split + 3);
  const size_t end = url.find_first_of("/?");
  if (origin_only && end != std::string_view::npos && url.substr(end) != "/")
    return std::nullopt;
  const auto authority = url.substr(0, end);
  const size_t colon = authority.find(':');
  std::string host(authority.substr(0, colon));
  if (host.empty() || host.front() == '.' || host.back() == '.' ||
      std::any_of(host.begin(), host.end(), [](char c) {
        return !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '.' || c == '-');
      }))
    return std::nullopt;
  unsigned port = scheme == "wss" || scheme == "https" ? 443 : 80;
  if (colon != std::string_view::npos)
  {
    const auto field = authority.substr(colon + 1);
    const auto [last, ec] = std::from_chars(field.data(), field.data() + field.size(), port);
    if (ec != std::errc{} || last != field.data() + field.size() || port == 0 || port > 65535)
      return std::nullopt;
  }
  return WatchOrigin{scheme, std::move(host), port};
}
}  // namespace

bool WatchSourceAllowed(std::string_view source, std::string_view rooms_origin, bool test_knobs,
                        std::string* error)
{
  const auto target = ParseWatchOrigin(source, false);
  const auto rooms = ParseWatchOrigin(rooms_origin, true);
  // A supplied URL has its own watch ticket. It can name production even in a staging
  // app, but only the exact Worker selected for that link may receive the ticket.
  const bool local = test_knobs && target && target->scheme == "ws" &&
                     (target->host == "localhost" || target->host == "127.0.0.1");
  if (!target || (!local && (target->scheme != "wss" || target->port != 443 ||
                             Orca::Net::RoomWorkerSite("https://" + target->host).empty())))
    *error = "the replay watch source must use an approved wss URL";
  else if (!rooms || (local ? (rooms->scheme != "http" && rooms->scheme != "ws") :
                             (rooms->scheme != "https" && rooms->scheme != "wss")))
    *error = "the replay rooms origin is missing or invalid";
  else if (target->host != rooms->host)
    *error = "the replay watch host does not match the rooms origin";
  else if (target->port != rooms->port)
    *error = "the replay watch port does not match the rooms origin";
  else
    return true;
  return false;
}

std::unique_ptr<File::IOFile> OpenReplayFile(const std::string& path, std::string* error)
{
#ifdef _WIN32
  auto file = std::make_unique<File::IOFile>(path, "rb", File::SharedAccess::ReadWrite);
  if (!*file)
  {
    *error = "the replay file can't be opened";
    return nullptr;
  }
  struct _stat64 info;
  if (_fstat64(_fileno(file->GetHandle()), &info) != 0 ||
      (info.st_mode & _S_IFMT) != _S_IFREG)
#else
  // A FIFO must not block before its descriptor can be checked.
  const int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0)
  {
    *error = "the replay file can't be opened";
    return nullptr;
  }
  Common::ScopeGuard close_fd([fd] { close(fd); });
  struct stat info;
  if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode))
#endif
  {
    *error = "the replay source must be a regular file";
    return nullptr;
  }
#ifndef _WIN32
  std::FILE* handle = fdopen(fd, "rb");
  if (!handle)
  {
    *error = "the replay file can't be opened";
    return nullptr;
  }
  close_fd.Dismiss();
  auto file = std::make_unique<File::IOFile>(handle);
#endif
  return file;
}

bool WatchPending::Append(std::span<const u8> incoming)
{
  if (incoming.size() > WATCH_PENDING_MAX - bytes.size() - resets.size() * sizeof(size_t))
    return false;
  bytes.insert(bytes.end(), incoming.begin(), incoming.end());
  return true;
}

bool WatchPending::Reset()
{
  if (WATCH_PENDING_MAX - bytes.size() - resets.size() * sizeof(size_t) < sizeof(size_t))
    return false;
  resets.push_back(bytes.size());
  return true;
}

std::optional<NameMap> ParseNames(std::string_view fields)
{
  if (fields.size() > 4 * (Orca::UX::Chat::NAME_ENCODED + 3))
    return std::nullopt;
  std::istringstream in{std::string(fields)};
  NameMap names;
  for (std::string port, encoded; in >> port;)
  {
    if (port.size() != 1 || port[0] < '0' || port[0] > '3' || !(in >> encoded))
      return std::nullopt;
    auto name = Orca::UX::Chat::DecodeField(encoded, Orca::UX::Chat::NAME_ENCODED,
                                          Orca::UX::Chat::NAME_POINTS);
    if (!name || !names.emplace(port[0] - '0', std::move(*name)).second)
      return std::nullopt;
  }
  return names;
}

std::vector<Orca::Events::PortInfo> ViewPorts(const std::vector<Orca::Events::PortInfo>& ports,
                                          const NameMap& names)
{
  auto view = ports;
  for (auto& port : view)
  {
    const auto it = names.find(port.port);
    port.name = it != names.end() ? it->second : fmt::format("Player {}", port.port + 1);
  }
  return view;
}

bool Command(std::string_view line)
{
  if (!ProductMode())
    return false;
  std::istringstream in{std::string(line)};
  std::string prefix, verb, value, more;
  in >> prefix >> verb;
  if (prefix != "replay")
    return false;
  if ((verb == "pause" || verb == "resume") && !(in >> more))
  {
    std::lock_guard lock(s_control_mutex);
    s_pause = verb == "pause";
    return true;
  }
  if (verb == "seek" && (in >> value) && !(in >> more))
  {
    int frame = -1;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), frame);
    if (error != std::errc{} || end != value.data() + value.size() || frame < 0)
      return false;
    std::lock_guard lock(s_control_mutex);
    s_seek = frame;
    return true;
  }
  if (verb == "names")
  {
    std::string fields;
    std::getline(in, fields);
    auto names = ParseNames(fields);
    if (!names)
      return false;
    std::lock_guard lock(s_control_mutex);
    s_names = std::move(*names);
    return true;
  }
  return false;
}

std::vector<std::vector<u8>> RepackedPieces(const std::vector<u8>& written, int* frames,
                                            size_t max_piece, bool* too_big)
{
  *frames = 0;
  if (too_big)
    *too_big = false;
  if (max_piece == 0 || written.empty())
    return {};
  // Our own bytes, but read back with the untrusted reader's bounds all the same.
  Orca::Net::ReplayStreamReader reader;
  std::string error;
  if (!reader.Feed(written.data(), written.size(), &error) || !reader.Info() ||
      reader.Archive().frames.empty())
  {
    WARN_LOG_FMT(ROLLBACK, "Replay: the written history doesn't read back ({}); no saved copy",
                 error.empty() ? "no frames" : error);
    return {};
  }
  const std::vector<u8> bytes =
      Orca::Net::PackReplayStream(*reader.Info(), reader.Archive(), reader.Checksums());
  if (bytes.empty() || bytes.size() > Orca::Net::REPLAY_PACKED_MAX)
  {
    if (too_big)
      *too_big = bytes.size() > Orca::Net::REPLAY_PACKED_MAX;
    WARN_LOG_FMT(ROLLBACK, "Replay: the saved copy packs to {} bytes, over 1 MiB or empty: skipped",
                 bytes.size());
    return {};
  }
  max_piece = std::min(max_piece, Orca::Net::REPLAY_PACKED_PIECE_MAX);
  std::vector<std::vector<u8>> pieces;
  pieces.reserve((bytes.size() + max_piece - 1) / max_piece);
  for (size_t at = 0; at < bytes.size(); at += max_piece)
  {
    const size_t last = std::min(at + max_piece, bytes.size());
    pieces.emplace_back(bytes.begin() + static_cast<std::ptrdiff_t>(at),
                        bytes.begin() + static_cast<std::ptrdiff_t>(last));
  }
  *frames = static_cast<int>(reader.Archive().frames.size());
  return pieces;
}

// ---- PackedSender ----

PackedSender::PackedSender(Send send) : m_send(std::move(send))
{
}

PackedSender::~PackedSender()
{
  m_thread.Shutdown();
}

bool PackedSender::TooBig(u32 history) const
{
  return m_too_big.load() == history;
}

void PackedSender::Submit(std::vector<u8> written, u64 generation, u32 history)
{
  if (!m_started)
  {
    m_started = true;
    m_thread.Reset("Replay packer", [this](Job job) {
      // A newer copy is waiting: it covers this one.
      if (job.sequence != m_latest.load())
        return;
      int frames = 0;
      bool too_big = false;
      const auto pieces =
          RepackedPieces(job.written, &frames, Orca::Net::REPLAY_PACKED_PIECE_MAX, &too_big);
      if (too_big)
        m_too_big = job.history;
      if (!pieces.empty())
        m_send(pieces, frames, job.generation);
    });
  }
  const u64 sequence = m_latest.fetch_add(1) + 1;
  m_thread.Push(Job{std::move(written), generation, history, sequence});
}

// ---- Writer ----

struct Writer::Timing
{
  std::vector<double> calls;
  std::vector<double> chunks;
  std::vector<double> early;
  int next_log = 3600;
  int live = -1;
};

std::unique_ptr<Writer> Writer::ForMatch()
{
  std::string base;
  bool to_room = false;
  if (Orca::UX::TestKnobsAllowed())
  {
    base = Orca::GetEnv("ORCA_TEST_REPLAY_OUT");
    to_room = Orca::GetEnv("ORCA_TEST_REPLAY_ROOM") == "1";
  }
  // The product's writer: room only, while the room records (Online::RecordWanted).
  if (base.empty() && !to_room)
  {
    if (!Orca::SessionActive())
      return nullptr;
    return std::make_unique<Writer>(std::string(), true, true);
  }
  auto writer = std::make_unique<Writer>(std::move(base), to_room);
  if (Orca::GetEnv("ORCA_TEST_REPLAY_TIMING") == "1")
    writer->m_timing = std::make_unique<Timing>();
  return writer;
}

Writer::Writer(std::string base, bool to_room, bool gated)
    : m_base(std::move(base)), m_to_room(to_room), m_gated(gated)
{
}

// The next whole unit to the file and, once its stream has started there, to the room.
bool Writer::Emit(const std::vector<u8>& bytes)
{
  if (m_file && (!m_file->WriteBytes(bytes.data(), bytes.size()) || !m_file->Flush()))
    return false;
  if (m_to_room && m_room_started)
    Orca::Online::SendReplayStream(bytes);
  if (m_to_room && !m_written_over)
  {
    // ~60 KB a minute: past this, about 6 hours in, the copy wouldn't pack into 1 MiB anyway.
    constexpr size_t MAX_WRITTEN = 24u << 20;
    if (m_written.size() + bytes.size() > MAX_WRITTEN)
    {
      WARN_LOG_FMT(ROLLBACK, "Replay: history {} is past {} MiB: no more saved copies of it",
                   m_segment, MAX_WRITTEN >> 20);
      m_written_over = true;
      m_written = {};
    }
    else
    {
      m_written.insert(m_written.end(), bytes.begin(), bytes.end());
    }
  }
  return true;
}

// The room's stream starts: the header, then the frames written so far, a few hundred a message
// (a room message holds at most 64 KiB).
bool Writer::StartRoom(const Orca::Net::ReplayArchive& replay, int live)
{
  bool emitted = false;
  m_room_started = true;
  Orca::Online::SendReplayStream(m_header);
  constexpr int PER_MESSAGE = 600;
  for (int first = m_first; first < m_written_end; first += PER_MESSAGE)
  {
    Orca::Net::ReplayChunk chunk;
    chunk.first = first;
    chunk.live = live;
    const int last = std::min(first + PER_MESSAGE, m_written_end);
    for (int f = first; f < last; ++f)
    {
      Orca::Net::ReplayFrame frame = *replay.At(f);
      if (!frame.ports)
      {
        frame.ports = chunk.frames.empty() ?
                          std::make_shared<const std::vector<Orca::Events::PortInfo>>() :
                          chunk.frames.back().ports;
      }
      frame.ports = std::make_shared<const std::vector<Orca::Events::PortInfo>>(
          Orca::Net::RecordingPorts(*frame.ports));
      chunk.frames.push_back(std::move(frame));
    }
    for (auto it = m_room_checksums.upper_bound(first);
         it != m_room_checksums.end() && it->first <= last; ++it)
    {
      chunk.checksums.emplace_back(it->first, it->second);
    }
    const std::vector<u8> bytes = Orca::Net::PackReplayChunk(chunk, first == m_first);
    if (bytes.empty())
    {
      ERROR_LOG_FMT(ROLLBACK, "Replay: couldn't pack frames {}-{} for the room", first, last);
      m_to_room = false;
      return emitted;
    }
    Orca::Online::SendReplayStream(bytes);
    emitted = true;
  }
  NOTICE_LOG_FMT(ROLLBACK, "Replay: streaming history {} to the room from frame {} ({} frames "
                           "already written)",
                 m_segment, m_first, m_written_end - m_first);
  return emitted;
}

bool Writer::RecordingWanted() const
{
  return !m_gated || Orca::Online::RecordWanted();
}

void Writer::SendPacked()
{
  if (!m_to_room || !m_room_started || m_written_over || m_written_end <= m_first ||
      Orca::Online::RoomGeneration() != m_room_generation)
  {
    return;
  }
  if (!RecordingWanted())
    return;
  // This history's copy already packed past 1 MiB: later ones only grow.
  if (m_packer && m_packer->TooBig(m_segment))
    return;
  if (!m_packer)
  {
    // A room reopened while this packed: its stream starts again and the next result's copy goes
    // there.
    m_packer = std::make_unique<PackedSender>(&Orca::Online::SendReplayPacked);
  }
  // A copy of what was written (a memcpy of ~60 KB a minute of play); the packing happens there.
  m_packer->Submit(m_written, m_room_generation, m_segment);
}

void Writer::LogTiming(bool final) const
{
  if (!m_timing)
    return;
  const auto describe = [](std::vector<double> calls) {
    std::sort(calls.begin(), calls.end());
    double total = 0;
    for (double us : calls)
      total += us;
    // Nearest-rank percentiles; an empty group has no cost.
    const auto percentile = [&calls](size_t percent) {
      return calls.empty() ? 0.0 : calls[(calls.size() * percent + 99) / 100 - 1];
    };
    return fmt::format("count={} total={:.3f} mean={:.3f} p50={:.3f} p99={:.3f} max={:.3f}",
                       calls.size(), total, calls.empty() ? 0.0 : total / calls.size(),
                       percentile(50), percentile(99), calls.empty() ? 0.0 : calls.back());
  };
  NOTICE_LOG_FMT(ROLLBACK,
                 "Replay: writer timing {} frame={} us: all [{}], chunk [{}], early [{}]",
                 final ? "final" : "periodic", m_timing->live, describe(m_timing->calls),
                 describe(m_timing->chunks), describe(m_timing->early));
}

Writer::~Writer()
{
  LogTiming(true);
}

bool Writer::Pump(const Orca::Net::ReplayArchive& replay, int end, int live,
                  const std::map<int, u64>* checksums, bool room_ready)
{
  // The product writer does nothing while this room doesn't record. The answer (the app's caps,
  // the player's choice, the room) changes rarely and takes three locks: asked twice a second.
  if (m_gated)
  {
    if (!room_ready)
      return true;
    if (m_record_checked < 0 || live < m_record_checked || live - m_record_checked >= 30)
    {
      m_record_wanted = RecordingWanted();
      m_record_checked = live;
    }
    if (!m_record_wanted)
      return true;
  }
  // The test timer covers every return, including calls with nothing settled yet. With it off,
  // no timing samples or clock reads are added to the writer's normal flush cadence.
  const auto started = m_timing ? Clock::now() : Clock::time_point{};
  bool emitted = false;
  Common::ScopeGuard timing([&] {
    if (!m_timing)
      return;
    const double us = std::chrono::duration<double, std::micro>(Clock::now() - started).count();
    m_timing->calls.push_back(us);
    (emitted ? m_timing->chunks : m_timing->early).push_back(us);
    m_timing->live = live;
    if (live >= m_timing->next_log)
    {
      LogTiming(false);
      m_timing->next_log = (live / 3600 + 1) * 3600;
    }
  });
  if (replay.first_frame < 0 || replay.frames.empty())
    return true;
  end = std::min(end, replay.EndFrame());
  if (m_to_room)
  {
    const u64 generation = Orca::Online::RoomGeneration();
    const u64 epoch = Orca::Online::ReplayStreamEpoch();
    // A reopened room, or the same room after a reconnect: its stream starts again from the header.
    if (generation != m_room_generation || epoch != m_room_epoch)
    {
      m_room_generation = generation;
      m_room_epoch = epoch;
      m_room_started = false;
    }
  }
  const u32 seed = replay.frames[0].seed;
  // Another history (a fresh start or a join: a new first frame, origin or seed, or an archive that
  // starts over shorter than what was written). Not a rollback: the session loads the newest
  // snapshot at or before the frame it guessed wrong, which on a machine that snapshots every few
  // frames (Windows: 3-11 ms each) can be before frames already written; they re-run with the same
  // inputs and `end` dips under m_written_end until the re-run passes it, with nothing new to write.
  if (!m_started || replay.first_frame != m_first || replay.origin_hash != m_origin ||
      seed != m_seed || replay.EndFrame() < m_written_end)
  {
    // Another history: a file of its own, from its first frame.
    ++m_segment;
    const std::string path =
        m_base.empty() ? std::string() : fmt::format("{}-{}.ygr", m_base, m_segment);
    // Others may read it as it grows (a live watcher of the file, on Windows too).
    m_file = path.empty() ? nullptr :
                            std::make_unique<File::IOFile>(path, "wb", File::SharedAccess::Read);
    Orca::Net::ReplayStreamInfo info;
    info.compat = Orca::Online::CompatibilityKey();
    info.build = Common::GetScmRevGitStr();
    if (const Orca::Profile* profile = Orca::ActiveProfile())
      info.game_id = profile->game_id;
    info.origin_hash = replay.origin_hash;
    info.first_frame = replay.first_frame;
    info.segment = m_segment;
    info.seat_labels = true;
    info.room = Orca::Online::Code();
    const std::vector<u8> header = Orca::Net::PackReplayStreamHeader(info);
    m_header = header;
    m_room_started = false;
    m_room_checksums.clear();
    m_written.clear();
    m_written_over = false;
    if ((m_file && !*m_file) || !Emit(header))
    {
      ERROR_LOG_FMT(ROLLBACK, "Replay: couldn't write {}", path);
      return false;
    }
    m_started = true;
    m_first = replay.first_frame;
    m_origin = replay.origin_hash;
    m_seed = seed;
    m_written_end = m_first;
    NOTICE_LOG_FMT(ROLLBACK, "Replay: writing history {} (from frame {}, origin {:016x}) to {}",
                   m_segment, m_first, m_origin, path);
    if (!m_gated)
      Orca::Status::Line(fmt::format("orca replay-out {}", path.empty() ? "room" : path));
  }
  if (m_to_room && room_ready && m_room_generation != 0 && !m_room_started)
    emitted = StartRoom(replay, live);
  const int pending = end - m_written_end;
  if (pending <= 0 || (pending < 6 && Clock::now() - m_flushed < std::chrono::milliseconds(100)))
    return true;
  Orca::Net::ReplayChunk chunk;
  chunk.first = m_written_end;
  chunk.live = live;
  const int count = std::min(pending, 3600);
  chunk.frames.reserve(static_cast<size_t>(count));
  for (int f = chunk.first; f < chunk.first + count; ++f)
  {
    Orca::Net::ReplayFrame frame = *replay.At(f);
    // A frame recorded before its hook ran (none should be final) takes the last ports.
    if (!frame.ports)
    {
      frame.ports = chunk.frames.empty() ?
                        std::make_shared<const std::vector<Orca::Events::PortInfo>>() :
                        chunk.frames.back().ports;
    }
    frame.ports = std::make_shared<const std::vector<Orca::Events::PortInfo>>(
        Orca::Net::RecordingPorts(*frame.ports));
    chunk.frames.push_back(std::move(frame));
  }
  if (checksums)
  {
    for (auto it = checksums->upper_bound(chunk.first);
         it != checksums->end() && it->first <= chunk.first + count; ++it)
    {
      chunk.checksums.emplace_back(it->first, it->second);
    }
  }
  const std::vector<u8> bytes = Orca::Net::PackReplayChunk(chunk, chunk.first == replay.first_frame);
  if (bytes.empty() || !Emit(bytes))
  {
    ERROR_LOG_FMT(ROLLBACK, "Replay: couldn't write frames {}-{}", chunk.first,
                  chunk.first + count);
    return false;
  }
  emitted = true;
  if (m_to_room)
  {
    for (const auto& [frame, hash] : chunk.checksums)
      m_room_checksums[frame] = hash;
  }
  m_written_end = chunk.first + count;
  m_flushed = Clock::now();
  return true;
}

// ---- Player ----

// A watch URL's stream, handed from its socket's thread to the player.
struct Watch
{
  Watch(std::string source, bool product, bool omc)
  {
    audit = Orca::BootAudit::SessionAudit();
    thread = std::thread(&Watch::Run, std::ref(*this), std::move(source), product, omc);
  }
  ~Watch()
  {
    stop = true;
    if (thread.joinable())
      thread.join();
  }
  static void Run(Watch& watch, std::string source, bool product, bool omc);

  std::shared_ptr<Orca::BootAudit::Audit> audit;
  std::thread thread;
  std::atomic<bool> stop{false};
  std::mutex mutex;
  WatchPending pending;
  bool ended = false;
  bool auditing = true;
  bool fatal = false;
  std::string error;
};

Player::Player() = default;

Player::~Player()
{
  if (m_product)
    Broadcast::StopReplay();
}

std::string WatchTicketUrl(const std::string& site, const std::string& room,
                           const std::string& url, const std::string& path,
                           const std::string& ticket)
{
  std::string base;
  if (site.empty() || !Orca::Net::ValidRoomCode(room) || path != "/watch/" + room ||
      ticket.empty() || Orca::Net::TicketSite(site, url, &base).empty())
    return {};
  Common::HttpRequest escape;
  return base + path + "?ticket=" + escape.EscapeComponent(ticket);
}

// The URL to watch on, with a ticket good now. A `watch:<room>` source gets a watch ticket from the
// site for the dev game, as the app's page would get one for a real listing, so every reconnect
// has a fresh one; a ws(s):// URL is used as given (its ticket expires).
static std::string WatchTarget(const std::string& source, std::string* error)
{
  if (!source.starts_with("watch:"))
    return source;
  const auto site = Orca::Net::ConfiguredRoomSite(Orca::GetEnv("ORCA_SITE"), true);
  const std::string room = source.substr(6);
  if (site.empty() || !Orca::Net::ValidRoomCode(room))
  {
    *error = site.empty() ? "No trusted YouGame watch ticket site" : "no watch ticket";
    return {};
  }
  picojson::object request;
  request["dev"] = picojson::value(Orca::GetEnv("ORCA_TEST_DEV_GAME"));
  request["watch"] = picojson::value(room);
  Common::HttpRequest http(std::chrono::seconds(10));
  const Common::HttpRequest::Response response =
      http.Post(site + "/api/multiplayer/ticket", picojson::value(request).serialize(),
                {{"Content-Type", "application/json"}}, Common::HttpRequest::AllowedReturnCodes::All);
  picojson::value json;
  if (!response || http.GetLastResponseCode() != 200 ||
      !Orca::Json::ParseJson(std::string(response->begin(), response->end()), &json) ||
      !json.is<picojson::object>())
  {
    *error = fmt::format("no watch ticket (HTTP {})", http.GetLastResponseCode());
    return {};
  }
  const picojson::object& reply = json.get<picojson::object>();
  const auto str = [&reply](const char* key) {
    const auto it = reply.find(key);
    return it != reply.end() && it->second.is<std::string>() ? it->second.get<std::string>() :
                                                                std::string();
  };
  const auto url = WatchTicketUrl(site, room, str("url"), str("watch"), str("ticket"));
  if (url.empty())
    *error = "no watch ticket";
  return url;
}

bool WatchCutShort(std::string_view reason)
{
  return reason == "unavailable" || reason == "expired";
}

bool WatchRefused(std::string_view error)
{
  return error.ends_with("(HTTP 401)") || error.ends_with("(HTTP 403)");
}

void Watch::Run(Watch& watch, std::string source, bool product, bool omc)
{
  const auto fail = [&watch](std::string why, bool fatal = false) {
    std::lock_guard lock(watch.mutex);
    if (watch.error.empty())
      watch.error = std::move(why);
    watch.ended = true;
    watch.fatal = fatal;
    if (fatal)
      watch.pending = {};
  };
  const auto admitted = [&] {
    if (Orca::BootAudit::WaitForOnline(watch.audit, &watch.stop))
      return true;
    if (!watch.stop)
      fail(watch.audit->Error(), true);
    return false;
  };
  // ORCA_TEST_REPLAY_WATCH_DROP=<s>: the socket drops once, that long after it first connected, as
  // a network failure would (the reconnect test).
  const int drop_after = !product && Orca::UX::TestKnobsAllowed() ?
                            std::max(0, std::atoi(Orca::GetEnv("ORCA_TEST_REPLAY_WATCH_DROP").c_str())) :
                            0;
  bool dropped = false;
  // This segment's bytes taken so far. A connection starts the newest segment from its header,
  // so after a reconnect the first `received` bytes are ones already played: they are skipped,
  // and the first of them (`head`) must be the same, or it is another stream.
  u64 received = 0;
  std::vector<u8> head;
  int connections = 0;
  // Connections in a row that closed with nothing new (a finished stream sends its backlog and
  // closes): the stream is over after a few, rather than reconnecting forever.
  int fruitless = 0;
  // A cup feed that broke off has to be back, with everything already taken repeated, this long
  // after: a caster started again with a new ticket is sooner live than one that keeps trying.
  constexpr auto FOLLOW_BACK = std::chrono::seconds(5);
  std::optional<Clock::time_point> follow_lost;
  const char* follow_why = FOLLOW_TICKET;
  while (!watch.stop)
  {
    // A busy room may take a while to answer: a few tries, a moment apart, before giving up; a
    // dropped connection gets about half a minute to come back (a cup feed: FOLLOW_BACK).
    std::optional<Common::WebSocket> socket;
    std::string error;
    bool connected = false;
    const int tries = connections == 0 ? 5 : 15;
    for (int attempt = 0; attempt < tries && !watch.stop && !connected; ++attempt)
    {
      if (attempt > 0)
      {
        WARN_LOG_FMT(ROLLBACK, "Replay: the match's stream didn't answer ({}); trying again", error);
        std::this_thread::sleep_for(std::chrono::milliseconds(follow_lost ? 500 : 2000));
      }
      auto patience = std::chrono::seconds(10);
      if (follow_lost)
      {
        const auto left = FOLLOW_BACK - (Clock::now() - *follow_lost);
        if (left <= Clock::duration::zero())
        {
          error = "not back in time";
          break;
        }
        patience = std::chrono::ceil<std::chrono::seconds>(left);
      }
      // Both the dev ticket POST and the app-supplied socket check admission here, off the
      // CPU thread. Destruction can interrupt the wait without cancelling the session's audit.
      if (!admitted())
        return;
      {
        std::lock_guard lock(watch.mutex);
        watch.auditing = false;
      }
      const std::string url = WatchTarget(source, &error);
      if (!source.starts_with("watch:") &&
          !WatchSourceAllowed(url, Orca::GetEnv("ORCA_REPLAY_ROOMS_ORIGIN"),
                              omc ? !Orca::GetEnv("ORCA_TEST_DEV_GAME").empty() :
                                    Orca::UX::TestKnobsAllowed(), &error))
      {
        fail(error, true);
        return;
      }
      // A dev ticket request may have outlasted the background hash.
      if (!admitted())
        return;
      if (!url.empty())
        connected = socket.emplace().Connect(url, patience, &error);
      // A cup feed's ticket is short-lived and this process has only the one. Say so at once,
      // so the app can start again with a new one instead of holding a still picture.
      if (omc && !connected && WatchRefused(error))
      {
        WARN_LOG_FMT(ROLLBACK, "Replay: the live feed refused the watch ticket: {}", error);
        fail(FOLLOW_TICKET, true);
        return;
      }
    }
    if (watch.stop)
      return;
    if (!connected && omc)
    {
      WARN_LOG_FMT(ROLLBACK, "Replay: no live feed after {} connections: {}", connections, error);
      fail(follow_lost ? follow_why : FOLLOW_CUT, true);
      return;
    }
    if (!connected)
    {
      fail(connections == 0 ? "couldn't connect to the match: " + error :
                              "lost the match's stream: " + error);
      return;
    }
    if (connections++ > 0)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay: back on the match's stream; skipping the {} bytes already "
                               "played",
                     received);
      Orca::Status::Line(fmt::format("orca replay reconnected {}", connections - 1));
    }
    const auto connected_at = Clock::now();
    u64 received_before = received;
    u64 seen = 0;  // this connection's bytes
    auto last_ping = Clock::now();
    auto heard = last_ping;
    bool lost = false;
    while (!watch.stop)
    {
      if (omc && Clock::now() - heard > FOLLOW_BACK)
      {
        // A quiet match still answers pings. This line is dead without having closed.
        WARN_LOG_FMT(ROLLBACK, "Replay: the live feed's line is dead");
        fail(follow_why, true);
        return;
      }
      if (follow_lost && Clock::now() - *follow_lost > FOLLOW_BACK)
      {
        WARN_LOG_FMT(ROLLBACK, "Replay: the live feed didn't come back in time");
        fail(follow_why, true);
        return;
      }
      if (drop_after > 0 && !dropped &&
          Clock::now() - connected_at > std::chrono::seconds(drop_after))
      {
        dropped = true;
        WARN_LOG_FMT(ROLLBACK, "Replay: test: the watch connection drops");
        socket->Close(4000);
        lost = true;
        break;
      }
      if (Clock::now() - last_ping > std::chrono::seconds(omc ? 2 : 15))
      {
        socket->SendText(R"({"t":"ping"})", std::chrono::seconds(2));
        last_ping = Clock::now();
      }
      const std::optional<std::string> text = socket->ReceiveText(std::chrono::milliseconds(100));
      if (!text)
      {
        if (!socket->IsOpen())
        {
          WARN_LOG_FMT(ROLLBACK, "Replay: the watch connection closed ({}, code {})",
                       socket->Error(), socket->CloseCode());
          lost = true;
          break;
        }
        continue;
      }
      heard = Clock::now();
      picojson::value value;
      if (!Orca::Json::ParseJson(*text, &value) || !value.is<picojson::object>())
        continue;
      const picojson::object& message = value.get<picojson::object>();
      const auto type = message.find("t");
      if (type == message.end() || !type->second.is<std::string>())
        continue;
      const std::string& t = type->second.get<std::string>();
      if (t == "rs")
      {
        const auto b = message.find("b");
        if (b == message.end() || !b->second.is<std::string>())
          continue;
        const std::string& text64 = b->second.get<std::string>();
        size_t pad = 0;
        while (pad < 2 && pad < text64.size() && text64[text64.size() - 1 - pad] == '=')
          ++pad;
        const std::optional<std::vector<u8>> bytes =
            text64.size() % 4 == 0 ?
                Orca::Net::DecodeInlineKeyframe(text64, text64.size() / 4 * 3 - pad) :
                std::nullopt;
        if (!bytes)
        {
          fail("the match's stream is damaged");
          return;
        }
        // What this connection repeats of the stream already taken: compared where it is the
        // stream's head, then skipped.
        size_t from = 0;
        if (seen < received)
        {
          from = static_cast<size_t>(std::min<u64>(received - seen, bytes->size()));
          for (size_t i = 0; i < from; ++i)
          {
            if (seen + i < head.size() && head[seen + i] != (*bytes)[i])
            {
              fail("the match's stream changed while reconnecting");
              return;
            }
          }
        }
        seen += bytes->size();
        if (follow_lost && seen >= received)
        {
          follow_lost.reset();
          follow_why = FOLLOW_TICKET;
        }
        if (from == bytes->size())
          continue;
        received += bytes->size() - from;
        const size_t compare_limit = omc ? WATCH_PENDING_MAX : 65536;
        if (head.size() < compare_limit)
        {
          head.insert(head.end(), bytes->begin() + from,
                      bytes->begin() + std::min(bytes->size(), from + (compare_limit - head.size())));
        }
        bool queued;
        {
          std::lock_guard lock(watch.mutex);
          queued = watch.pending.Append(std::span(*bytes).subspan(from));
        }
        if (!queued)
        {
          fail("the replay watch queue is over 8 MiB", true);
          return;
        }
      }
      else if (t == "reset")
      {
        if (omc)
        {
          WARN_LOG_FMT(ROLLBACK, "Replay: the live feed started over");
          fail(FOLLOW_CUT, true);
          return;
        }
        // The room starts another segment, possibly a repack of this same history. The player
        // checks its header and overlap, after every byte queued before this marker.
        bool queued;
        {
          std::lock_guard lock(watch.mutex);
          queued = watch.pending.Reset();
        }
        if (!queued)
        {
          fail("the replay watch queue is over 8 MiB", true);
          return;
        }
        received = 0;
        received_before = 0;
        head.clear();
        seen = 0;
        fruitless = 0;
      }
      else if (t == "end")
      {
        if (omc)
        {
          const auto reason = message.find("reason");
          if (reason != message.end() && reason->second.is<std::string>() &&
              WatchCutShort(reason->second.get<std::string>()))
          {
            WARN_LOG_FMT(ROLLBACK, "Replay: the live feed was cut ({}); connecting again",
                         reason->second.get<std::string>());
            socket->Close();
            follow_why = FOLLOW_CUT;
            lost = true;
            break;
          }
          if (seen != received)
          {
            WARN_LOG_FMT(ROLLBACK, "Replay: the live feed ended {} bytes short", received - seen);
            fail(FOLLOW_CUT, true);
            return;
          }
        }
        {
          std::lock_guard lock(watch.mutex);
          watch.ended = true;
        }
        socket->SendText(R"({"t":"leave"})", std::chrono::seconds(1));
        socket->Close();
        return;
      }
    }
    if (!lost)
    {
      socket->Close();
      return;
    }
    // A cup feed that hasn't caught up with itself yet is bounded by FOLLOW_BACK alone: a server
    // that takes the line and drops it again for a moment may still come back in time.
    if (received != received_before)
      fruitless = 0;
    else if (!omc || !follow_lost)
      ++fruitless;
    if (omc && !follow_lost)
      follow_lost = Clock::now();
    if (omc && received == received_before)
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
    if (fruitless >= 3)
    {
      if (omc)
      {
        WARN_LOG_FMT(ROLLBACK, "Replay: the live feed keeps closing with nothing new and no end");
        fail(FOLLOW_CUT, true);
        return;
      }
      WARN_LOG_FMT(ROLLBACK, "Replay: the match's stream keeps closing with nothing new; it's over");
      std::lock_guard lock(watch.mutex);
      watch.ended = true;
      return;
    }
  }
}

namespace
{
// Product seek points: every 30 seconds at first, at most 12 kept and 512 MiB packed.
constexpr int SEEK_POINT_SPACING = 30 * 60;
constexpr std::size_t SEEK_POINT_CAP = 12;
constexpr std::size_t SEEK_POINT_BYTES = std::size_t{512} << 20;
constexpr u32 PACKED_IMAGE_MAGIC = 0x4f534950;  // "PISO"
constexpr std::size_t PACKED_IMAGE_HEADER = 4 + 4 * 8;
constexpr u64 PACKED_IMAGE_MAX = u64{1} << 30;

void PutU64(std::vector<u8>* out, std::size_t at, u64 v)
{
  for (int i = 0; i < 8; ++i)
    (*out)[at + i] = static_cast<u8>(v >> (8 * i));
}

u64 GetU64(std::span<const u8> in, std::size_t at)
{
  u64 v = 0;
  for (int i = 0; i < 8; ++i)
    v |= u64{in[at + i]} << (8 * i);
  return v;
}

bool SameNand(const std::vector<Orca::Net::NandEntry>& a, const std::vector<Orca::Net::NandEntry>& b)
{
  return std::ranges::equal(a, b, [](const auto& x, const auto& y) {
    return x.path == y.path && x.directory == y.directory && x.data == y.data &&
           x.reference == y.reference && x.hash == y.hash;
  });
}
}  // namespace

std::vector<u8> PackImage(const MachineImage& image)
{
  // Streamed part by part, so packing never holds a second unpacked copy of the image.
  const std::vector<u8>* parts[] = {&image.state, &image.mem1, &image.mem2, &image.l1_cache};
  std::size_t total = 0;
  for (const auto* part : parts)
    total += part->size();
  std::vector<u8> out(PACKED_IMAGE_HEADER + ZSTD_compressBound(total));
  for (int i = 0; i < 4; ++i)
    out[i] = static_cast<u8>(PACKED_IMAGE_MAGIC >> (8 * i));
  for (int i = 0; i < 4; ++i)
    PutU64(&out, 4 + 8 * i, parts[i]->size());
  ZSTD_CCtx* const cctx = ZSTD_createCCtx();
  if (!cctx)
    return {};
  Common::ScopeGuard free_cctx([cctx] { ZSTD_freeCCtx(cctx); });
  if (ZSTD_isError(ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, 1)) ||
      ZSTD_isError(ZSTD_CCtx_setPledgedSrcSize(cctx, total)))
    return {};
  ZSTD_outBuffer output{out.data() + PACKED_IMAGE_HEADER, out.size() - PACKED_IMAGE_HEADER, 0};
  for (int i = 0; i < 4; ++i)
  {
    ZSTD_inBuffer input{parts[i]->data(), parts[i]->size(), 0};
    const ZSTD_EndDirective mode = i == 3 ? ZSTD_e_end : ZSTD_e_continue;
    for (;;)
    {
      const std::size_t left = ZSTD_compressStream2(cctx, &output, &input, mode);
      if (ZSTD_isError(left))
        return {};
      if (mode == ZSTD_e_end ? left == 0 : input.pos == input.size)
        break;
      if (output.pos == output.size)
        return {};
    }
  }
  out.resize(PACKED_IMAGE_HEADER + output.pos);
  out.shrink_to_fit();
  return out;
}

bool UnpackImage(std::span<const u8> packed, MachineImage* image)
{
  if (packed.size() < PACKED_IMAGE_HEADER)
    return false;
  u32 magic = 0;
  for (int i = 0; i < 4; ++i)
    magic |= u32{packed[i]} << (8 * i);
  if (magic != PACKED_IMAGE_MAGIC)
    return false;
  u64 sizes[4];
  u64 total = 0;
  for (int i = 0; i < 4; ++i)
  {
    sizes[i] = GetU64(packed, 4 + 8 * i);
    if (sizes[i] > PACKED_IMAGE_MAX)
      return false;
    total += sizes[i];
  }
  if (total > PACKED_IMAGE_MAX)
    return false;
  const std::span<const u8> body = packed.subspan(PACKED_IMAGE_HEADER);
  if (ZSTD_getFrameContentSize(body.data(), body.size()) != total)
    return false;
  ZSTD_DCtx* const dctx = ZSTD_createDCtx();
  if (!dctx)
    return false;
  Common::ScopeGuard free_dctx([dctx] { ZSTD_freeDCtx(dctx); });
  std::vector<u8>* parts[] = {&image->state, &image->mem1, &image->mem2, &image->l1_cache};
  ZSTD_inBuffer input{body.data(), body.size(), 0};
  std::size_t last = 1;
  for (int i = 0; i < 4; ++i)
  {
    parts[i]->resize(sizes[i]);
    ZSTD_outBuffer output{parts[i]->data(), parts[i]->size(), 0};
    while (output.pos < output.size)
    {
      const std::size_t before_in = input.pos, before_out = output.pos;
      last = ZSTD_decompressStream(dctx, &output, &input);
      if (ZSTD_isError(last))
        return false;
      if (input.pos == before_in && output.pos == before_out)
        return false;
    }
  }
  // The frame must end exactly here, with nothing after it.
  if (last != 0)
  {
    u8 extra = 0;
    ZSTD_outBuffer output{&extra, 1, 0};
    last = ZSTD_decompressStream(dctx, &output, &input);
    if (ZSTD_isError(last) || last != 0 || output.pos != 0)
      return false;
  }
  return input.pos == input.size;
}

SeekPoints::SeekPoints(int spacing, std::size_t cap, std::size_t max_bytes)
    : m_spacing(std::max(spacing, 1)), m_cap(std::max<std::size_t>(cap, 1)), m_max_bytes(max_bytes)
{
}

bool SeekPoints::Due(int frame, int origin) const
{
  return frame >= (m_points.empty() ? origin : m_points.back().frame) + m_spacing;
}

void SeekPoints::Add(Point point)
{
  if (point.image.empty() || !point.nand ||
      (!m_points.empty() && point.frame <= m_points.back().frame))
    return;
  m_bytes += point.image.size();
  m_points.push_back(std::move(point));
  while (!m_points.empty() && (m_points.size() > m_cap || m_bytes > m_max_bytes))
  {
    // Keep the odd ones: with the spacing doubled, they still sit on its grid.
    std::vector<Point> kept;
    m_bytes = 0;
    for (std::size_t i = 1; i < m_points.size(); i += 2)
    {
      m_bytes += m_points[i].image.size();
      kept.push_back(std::move(m_points[i]));
    }
    m_points = std::move(kept);
    m_spacing *= 2;
  }
}

const SeekPoints::Point* SeekPoints::AtOrBefore(int frame) const
{
  const auto it = std::ranges::upper_bound(m_points, frame, {}, &Point::frame);
  return it == m_points.begin() ? nullptr : &*std::prev(it);
}

std::shared_ptr<const std::vector<Orca::Net::NandEntry>> SeekPoints::LastNand() const
{
  return m_points.empty() ? nullptr : m_points.back().nand;
}

SeekStart ChooseSeekStart(int target, int next, int origin, std::optional<int> point)
{
  if (target >= next)
  {
    if (point && *point > next)
      return {SeekStart::From::Point, *point};
    return {SeekStart::From::Here, next};
  }
  if (point)
    return {SeekStart::From::Point, *point};
  return {SeekStart::From::Origin, origin};
}

bool StillSkippingMenus(std::optional<bool> in_fight, int frame, int origin)
{
  return in_fight.has_value() && !*in_fight && frame - origin < MENU_SKIP_MAX_FRAMES;
}

std::unique_ptr<Player> Player::FromEnv()
{
  const bool product = ProductMode();
  std::string path = Orca::GetEnv("ORCA_REPLAY_SOURCE");
  if (!product && Orca::UX::TestKnobsAllowed())
    path = Orca::GetEnv("ORCA_TEST_REPLAY_IN");
  if (path.empty())
    return nullptr;
  auto play = std::make_unique<Player>();
  play->m_path = std::move(path);
  play->m_product = product;
  if (product)
  {
    Broadcast::StartReplay();
    // Names only when the app gives them (a public replay's view-time names); a player's own replay
    // keeps the recording's labels. A malformed map shows every port as "Player N".
    if (const std::string names = Orca::GetEnv("ORCA_REPLAY_NAMES"); !names.empty())
      play->m_names = ParseNames(names).value_or(NameMap{});
    play->m_follow = play->m_path.starts_with("ws://") || play->m_path.starts_with("wss://");
    play->m_realtime = !play->m_follow;
    play->m_skip_menus = !play->m_follow;
    play->m_points =
        std::make_unique<SeekPoints>(SEEK_POINT_SPACING, SEEK_POINT_CAP, SEEK_POINT_BYTES);
    // One game of a saved recording: open at its first frame (a seek, so the menus before it run
    // unseen and flat out). Not a frame number: the whole replay, from its start. A live replay
    // follows the match and ignores it, as it does ORCA_REPLAY_END.
    if (const std::string at = Orca::GetEnv("ORCA_REPLAY_START"); !at.empty() && !play->m_follow)
    {
      int frame = 0;
      const auto [end, ec] = std::from_chars(at.data(), at.data() + at.size(), frame);
      if (ec == std::errc() && end == at.data() + at.size() && frame > 0)
        play->m_open_at = frame;
      else
        WARN_LOG_FMT(ROLLBACK, "Replay: ORCA_REPLAY_START={} is not a frame; playing from the start",
                     at);
    }
    if (const std::string at = Orca::GetEnv("ORCA_REPLAY_END"); !at.empty() && !play->m_follow)
    {
      int frame = 0;
      const auto [end, ec] = std::from_chars(at.data(), at.data() + at.size(), frame);
      if (ec == std::errc() && end == at.data() + at.size() && frame > 0)
        play->m_close_at = frame;
      else
        WARN_LOG_FMT(ROLLBACK, "Replay: ORCA_REPLAY_END={} is not a frame; playing to the end", at);
    }
    play->m_started = Clock::now();
    play->m_last_data = play->m_started;
    return play;
  }
  play->m_follow = Orca::GetEnv("ORCA_TEST_REPLAY_FOLLOW") == "1";
  play->m_realtime = Orca::GetEnv("ORCA_TEST_REPLAY_REALTIME") == "1";
  play->m_skip_menus = play->m_realtime && Orca::GetEnv("ORCA_TEST_REPLAY_SKIP_MENUS") == "1";
  if (const std::string points = Orca::GetEnv("ORCA_TEST_REPLAY_SEEK_POINTS"); !points.empty())
  {
    play->m_points = std::make_unique<SeekPoints>(std::clamp(std::atoi(points.c_str()), 60, 36000),
                                                  SEEK_POINT_CAP, SEEK_POINT_BYTES);
  }
  if (const std::string delay = Orca::GetEnv("ORCA_TEST_REPLAY_DELAY"); !delay.empty())
    play->m_delay = std::clamp(std::atoi(delay.c_str()), 0, 600);
  if (const std::string seek = Orca::GetEnv("ORCA_TEST_REPLAY_SEEK"); !seek.empty())
  {
    const size_t colon = seek.find(':');
    if (colon != std::string::npos)
    {
      const int a = std::atoi(seek.substr(0, colon).c_str());
      const int b = std::atoi(seek.substr(colon + 1).c_str());
      if (a > 0 && b > a)
        play->m_seek = std::make_pair(a, b);
    }
  }
  play->m_repack = Orca::GetEnv("ORCA_TEST_REPLAY_REPACK");
  play->m_started = Clock::now();
  play->m_last_data = play->m_started;
  return play;
}

// Feeds the reader whatever the file has gained. False, with `error`, if it isn't a valid stream
// for this build.
bool Player::Poll(std::string* error)
{
  if (!m_reader)
    m_reader = std::make_unique<Orca::Net::ReplayStreamReader>(Orca::Online::CompatibilityKey());
  if (m_path.starts_with("ws://") || m_path.starts_with("wss://") ||
      (!m_product && m_path.starts_with("watch:")))
  {
    if (!m_path.starts_with("watch:") &&
        !WatchSourceAllowed(m_path, Orca::GetEnv("ORCA_REPLAY_ROOMS_ORIGIN"),
                            Orca::UX::TestKnobsAllowed(), error))
      return false;
    if (!m_watch)
      m_watch = std::make_unique<Watch>(m_path, m_product, false);
    std::vector<u8> bytes;
    std::vector<size_t> resets;
    {
      std::lock_guard lock(m_watch->mutex);
      // Disk verification has no network timeout. Start that clock when online is allowed.
      if (m_watch->auditing)
        m_last_data = Clock::now();
      bytes.swap(m_watch->pending.bytes);
      resets.swap(m_watch->pending.resets);
      if (m_watch->ended)
        m_source_ended = true;
      if (!m_watch->error.empty() && (m_watch->fatal || !m_reader->Info()))
      {
        *error = m_watch->error;
        return false;
      }
    }
    if (bytes.empty() && resets.empty())
      return true;
    m_last_data = Clock::now();
    const auto feed = [&](size_t from, size_t to) {
      if (from == to)
        return true;
      const u32 resumes = m_reader->Resumes();
      if (!m_reader->Feed(bytes.data() + from, to - from, error))
        return false;
      if (m_reader->Resumes() != resumes)
      {
        NOTICE_LOG_FMT(ROLLBACK, "Replay: resumed the match's history at frame {} after a reset",
                       m_reader->Archive().EndFrame());
        Orca::Status::Line(fmt::format("orca replay resumed {} end={}", m_reader->Resumes(),
                                     m_reader->Archive().EndFrame()));
      }
      return true;
    };
    size_t from = 0;
    for (const size_t reset : resets)
    {
      if (!feed(from, reset))
        return false;
      m_reader->Resume();
      from = reset;
    }
    return feed(from, bytes.size());
  }
  if (!m_file)
  {
    // The writer may still have it open for writing (a live watcher of a growing file).
    m_file = OpenReplayFile(m_path, error);
    if (!m_file)
    {
      if (!m_follow || *error != "the replay file can't be opened")
        return false;
      error->clear();
      return true;  // a live stream not started yet
    }
  }
  const u64 size = m_file->GetSize();
  if (m_product && (size == 0 || size > Orca::Net::REPLAY_FILE_MAX))
  {
    *error = size == 0 ? "the saved replay is empty" : "the saved replay is over 8 MiB";
    return false;
  }
  if (size <= m_offset)
    return true;
  std::vector<u8> bytes(static_cast<size_t>(size - m_offset));
  if (!m_file->Seek(static_cast<s64>(m_offset), File::SeekOrigin::Begin) ||
      !m_file->ReadBytes(bytes.data(), bytes.size()))
  {
    *error = "the replay file can't be read";
    return false;
  }
  m_offset = size;
  m_last_data = Clock::now();
  if (!m_reader->Feed(bytes.data(), bytes.size(), error))
    return false;
  if (m_product && (!m_reader->Complete() || m_reader->Archive().frames.empty()))
  {
    *error = "the saved replay is incomplete";
    return false;
  }
  return true;
}

void Player::PrintTime(int frame, bool force)
{
  if (!m_product || !m_loaded || !m_reader->Info())
    return;
  if (!force && Clock::now() - m_time_printed < std::chrono::milliseconds(250))
    return;
  m_time_printed = Clock::now();
  const s64 elapsed = std::max<s64>(0, static_cast<s64>(frame) - m_reader->Info()->first_frame);
  Orca::Status::Line(fmt::format("orca replay time {} {}", frame, elapsed * 1000 / 60));
}

void Player::Fail(const PlayerHost& host, const std::string& why)
{
  if (!m_over)
    Finish(host, false, why);
}

void Player::Finish(const PlayerHost& host, bool ok, const std::string& why)
{
  if (ok && m_product && (!m_reader || !m_reader->Complete() || m_reader->Archive().frames.empty()))
  {
    Finish(host, false, "the replay stream ended incomplete");
    return;
  }
  PrintTime(m_position, true);
  const auto ms = [](double frames) { return frames * 1000.0 / 60.0; };
  const double avg = m_behind_samples ? static_cast<double>(m_behind_sum) / m_behind_samples : 0.0;
  const double live_avg =
      m_behind_samples ? static_cast<double>(m_live_sum) / m_behind_samples : 0.0;
  if (m_reader && m_reader->UnverifiedBefore() > m_reader->Archive().first_frame + 60)
    NOTICE_LOG_FMT(ROLLBACK, "Replay: unverified prefix before frame {}", m_reader->UnverifiedBefore());
  std::string_view comparison = "checksums compared";
  if (m_labeled_recording)
    comparison = "checksums not compared (labeled recording)";
  else if (m_product && m_names)
    comparison = "checksums not compared (view names)";
  Orca::Status::Line(fmt::format(
      "orca replay done {} frames={} checked={} mismatched={} first_mismatch={} seek={} "
      "behind_avg_ms={:.0f} behind_max_ms={:.0f} live_avg_ms={:.0f} live_max_ms={:.0f} "
      "caught_up_ms={:.0f} waits={} waited_ms={:.0f} wall_ms={:.0f} verification={} why={}",
      ok && m_mismatched == 0 ? "ok" : "fail", m_played, m_checked, m_mismatched, m_first_mismatch,
      m_seek_done ? "done" : (m_seek ? "missed" : "none"), ms(avg), ms(m_behind_max), ms(live_avg),
      ms(m_live_max), m_caught_up_ms, m_waits, m_waited_ms, MsSince(m_started), comparison,
      why.empty() ? "-" : why));
  NOTICE_LOG_FMT(ROLLBACK, "Replay: {} after {} frames, {} checksums checked, {} differ ({})",
                 ok ? "over" : "failed", m_played, m_checked, m_mismatched, why);
  m_over = true;
  if (m_product)
    Broadcast::StopReplay();
  host.stop(ok ? "The replay is over; " + std::string(comparison) :
                 "The replay couldn't be played: " + why);
}

void Player::TakeSeekPoint(Core::System& system, const PlayerHost& host, int frame)
{
  const auto started = Clock::now();
  auto nand = std::make_shared<std::vector<Orca::Net::NandEntry>>();
  MachineImage image;
  if (!host.read_nand(nand.get()) || !SnapshotRing::Capture(system, &image, false))
  {
    WARN_LOG_FMT(ROLLBACK, "Replay: couldn't take a seek point at frame {}; seeks start from the "
                           "origin or an earlier point",
                 frame);
    m_points.reset();
    return;
  }
  std::shared_ptr<const std::vector<Orca::Net::NandEntry>> keep = std::move(nand);
  if (const auto last = m_points->LastNand(); last && SameNand(*last, *keep))
    keep = last;
  NOTICE_LOG_FMT(ROLLBACK, "Replay: seek point at frame {} took {:.1f} ms", frame, MsSince(started));
  m_packing = std::async(std::launch::async,
                         [frame, image = std::move(image), keep = std::move(keep)]() {
                           return SeekPoints::Point{frame, PackImage(image), keep};
                         });
}

std::optional<int> Player::Step(Core::System& system, const PlayerHost& host, int* running,
                                u64 origin_hash, int origin_frame,
                                const OnlineMatch::FrameHook& on_frame)
{
  if (m_over)
    return std::nullopt;
  std::optional<int> rewound;
  std::string error;
  if (!Poll(&error))
  {
    Finish(host, false, error);
    return std::nullopt;
  }
  if (!m_loaded)
  {
    // A live stream may not have its header yet.
    while (!m_reader->Info())
    {
      if (host.stopping())
        return std::nullopt;
      // A watch URL may take several tries to connect (WatchThread).
      const auto limit = m_watch ? std::chrono::seconds(75) : std::chrono::seconds(30);
      if (m_source_ended || Clock::now() - m_last_data > limit)
      {
        Finish(host, false, "the replay never started");
        return std::nullopt;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      if (!Poll(&error))
      {
        Finish(host, false, error);
        return std::nullopt;
      }
    }
    const Orca::Net::ReplayStreamInfo& info = *m_reader->Info();
    if (info.origin_hash != origin_hash || info.first_frame != origin_frame)
    {
      Finish(host, false, "the replay starts from another origin");
      return std::nullopt;
    }
    if (!host.restore_origin())
    {
      Finish(host, false, "couldn't restore this game's local boot");
      return std::nullopt;
    }
    *running = origin_frame - 1;
    m_loaded = true;
    m_labeled_recording = info.seat_labels;
    m_position = origin_frame;
    m_catching = !m_realtime && !m_follow;
    host.set_catching_up(m_catching);
    rewound = origin_frame;
    Orca::Status::Line(fmt::format("orca replay start build={} game={} first={} origin={:016x}",
                                   info.build, info.game_id, info.first_frame, info.origin_hash));
    PrintTime(m_position, true);
  }
  // The window thread never touches the player or machine state. Apply its mailbox here, even
  // while paused or waiting on a live chunk, so stdin and the window heartbeat keep working.
  const auto controls = [&] {
    if (!m_product)
      return true;
    std::optional<bool> pause;
    std::optional<int> seek;
    std::optional<NameMap> names;
    {
      std::lock_guard lock(s_control_mutex);
      pause.swap(s_pause);
      seek.swap(s_seek);
      names.swap(s_names);
    }
    if (names)
      m_names = std::move(names);
    // The opening frame is a seek of its own, unless the viewer already asked for another.
    if (seek)
    {
      m_open_at.reset();
    }
    else if (m_open_at)
    {
      const auto& archive = m_reader->Archive();
      if (*m_open_at <= archive.first_frame)
      {
        m_open_at.reset();
      }
      else if (m_close_at && *m_open_at >= *m_close_at)
      {
        Orca::Status::Line(fmt::format("orca replay start {} is past the end {}; playing from the start",
                                       *m_open_at, *m_close_at));
        m_open_at.reset();
      }
      else if (*m_open_at < archive.EndFrame())
      {
        seek = m_open_at;
        m_open_at.reset();
      }
      else if (m_reader->Complete() || m_source_ended)
      {
        Orca::Status::Line(fmt::format("orca replay start {} is past the end {}; playing from the start",
                                       *m_open_at, archive.EndFrame()));
        m_open_at.reset();
      }
    }
    if (pause)
    {
      m_paused = *pause;
      Orca::Status::Line(m_paused ? "state paused" : "state running");
    }
    if (m_seek_target && *running >= *m_seek_target)
      m_seek_target.reset();
    if (seek)
    {
      const auto& archive = m_reader->Archive();
      // Live playback can seek only within the history already received. An invalid target
      // leaves the run and its pause alone, like any unsupported embed command.
      const int last = m_close_at ? std::min(*m_close_at, archive.EndFrame()) : archive.EndFrame();
      if (*seek < archive.first_frame || *seek >= last)
      {
        Orca::Status::Line("unsupported replay");
      }
      else
      {
        // A point still being packed is wanted now: wait for it.
        if (m_points && m_packing.valid())
          m_points->Add(m_packing.get());
        const int next = *running + 1;
        const SeekPoints::Point* point = m_points ? m_points->AtOrBefore(*seek) : nullptr;
        const SeekStart start = ChooseSeekStart(
            *seek, next, origin_frame, point ? std::optional<int>(point->frame) : std::nullopt);
        bool restored = true;
        if (start.from == SeekStart::From::Origin)
        {
          restored = host.restore_origin();
        }
        else if (start.from == SeekStart::From::Point)
        {
          MachineImage image;
          restored = UnpackImage(point->image, &image) &&
                     host.restore(std::move(image), *point->nand, point->frame);
        }
        if (!restored)
        {
          Finish(host, false, "couldn't seek in the replay");
          return false;
        }
        Orca::Status::Line(fmt::format("orca replay seek {} -> {}", next, *seek));
        if (start.from != SeekStart::From::Here)
        {
          *running = start.frame - 1;
          m_position = start.frame;
          rewound = start.frame;
        }
        m_seek_target = *seek;
        m_catching = true;
        host.set_catching_up(true);
        // A seek ends the menu skip: the target plays in real time, whatever scene it is.
        m_skip_menus = false;
      }
    }
    return true;
  };
  const auto wait_paused = [&] {
    if (!controls())
      return false;
    // A pause queued during boot still presents the first replay frame before holding it.
    while (m_paused && !m_seek_target && *running >= origin_frame)
    {
      // Keep the last picture visible while the CPU thread waits at its next boundary.
      host.set_catching_up(false);
      m_catching = false;
      PrintTime(m_position);
      if (host.stopping())
        return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      if (!Poll(&error))
      {
        Finish(host, false, error);
        return false;
      }
      if (!controls())
        return false;
    }
    return true;
  };
  if (!wait_paused())
    return std::nullopt;
  int frame = *running + 1;
  if (m_seek && m_seek_taken && !m_seek_done && frame == m_seek->second)
  {
    const int to = m_seek->first;
    if (!host.restore(std::move(m_seek_image), m_seek_nand, to))
    {
      Finish(host, false, "couldn't seek in the replay");
      return std::nullopt;
    }
    *running = to - 1;
    host.set_catching_up(m_catching);
    m_seek_done = true;
    m_seek_nand.clear();
    Orca::Status::Line(fmt::format("orca replay seek {} -> {}", frame, to));
    frame = to;
    rewound = to;
  }
  Orca::Net::ReplayArchive& archive = m_reader->Archive();
  if (m_follow && !m_seek_target)
  {
    // A live watcher stays `delay` frames behind the newest final frame, so a late chunk doesn't
    // freeze the picture; it waits when closer, and plays out the tail once the stream goes quiet.
    if (archive.EndFrame() - frame <= m_delay)
    {
      const auto wait_start = Clock::now();
      ++m_waits;
      while (archive.EndFrame() - frame <= m_delay)
      {
        if (!wait_paused())
          return std::nullopt;
        frame = *running + 1;
        if (m_seek_target || archive.EndFrame() - frame > m_delay)
          break;
        PrintTime(m_position);
        // A file is over once it stops growing; a watch socket says so ({"t":"end"}, or it is lost
        // for good), and its silence is a network hiccup or a reconnect, not the end.
        const auto quiet_after = m_watch ? std::chrono::seconds(150) : std::chrono::seconds(5);
        const bool quiet = m_source_ended || Clock::now() - m_last_data > quiet_after;
        if (quiet && frame < archive.EndFrame())
          break;
        if (quiet)
        {
          m_waited_ms += MsSince(wait_start);
          // A watch socket lost for good ends the watching early: not a whole match.
          std::string lost;
          if (m_watch)
          {
            std::lock_guard lock(m_watch->mutex);
            lost = m_watch->error;
          }
          Finish(host, lost.empty(), lost.empty() ? "the stream ended" : lost);
          return std::nullopt;
        }
        if (host.stopping())
          return std::nullopt;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (!Poll(&error))
        {
          Finish(host, false, error);
          return std::nullopt;
        }
      }
      m_waited_ms += MsSince(wait_start);
    }
  }
  else if (frame >= archive.EndFrame() || (m_close_at && frame >= *m_close_at))
  {
    if (!m_repack.empty() && m_mismatched == 0)
    {
      const std::vector<u8> bytes =
          Orca::Net::PackReplayStream(*m_reader->Info(), archive, m_reader->Checksums());
      File::IOFile out(m_repack, "wb");
      const bool written = !bytes.empty() && out && out.WriteBytes(bytes.data(), bytes.size());
      Orca::Status::Line(fmt::format("orca replay repack {} {} bytes", written ? "ok" : "fail",
                                     bytes.size()));
    }
    Finish(host, true, "");
    return std::nullopt;
  }
  const int behind = archive.EndFrame() - frame;
  // A saved replay plays flat out unless asked for real time. A watcher plays flat out while far
  // behind (joining late, or after a stall) and in real time once back near its delay; the gap
  // between the two thresholds keeps it from flapping.
  // Render the requested frame before a paused seek waits at the next boundary. Earlier seek
  // frames are hidden and unthrottled, as the canonical boot is.
  const bool seeking = m_seek_target.has_value();
  if (m_skip_menus && !StillSkippingMenus(host.in_fight ? host.in_fight() : std::nullopt, frame,
                                          origin_frame))
  {
    m_skip_menus = false;
    NOTICE_LOG_FMT(ROLLBACK, "Replay: menus run flat out up to frame {}, real time from there", frame);
  }
  bool catching = seeking ? frame < *m_seek_target : (!m_realtime || m_skip_menus);
  if (m_follow && !m_realtime && !seeking)
    catching = m_catching ? behind > m_delay + 2 : behind > m_delay + 30;
  if (m_paused && !seeking)
    catching = false;
  if (catching != m_catching)
  {
    host.set_catching_up(catching);
    m_catching = catching;
    if (!catching && m_caught_up_ms < 0)
      m_caught_up_ms = MsSince(m_started);
  }
  if (m_product)
  {
    // The app hides the window while nothing is drawn: progress toward a known target (a watcher
    // reaching live, a seek), then one line as drawing starts again.
    if (rewound)
      m_drawing = false;
    if (catching)
    {
      const std::optional<int> target = seeking ? m_seek_target :
                                        m_follow ? std::optional<int>(archive.EndFrame() - m_delay) :
                                                   std::nullopt;
      if (target && Clock::now() - m_catchup_printed >= std::chrono::milliseconds(250))
      {
        m_catchup_printed = Clock::now();
        Orca::Status::Line(fmt::format("orca replay catchup {} {}", frame, *target));
      }
    }
    else if (!m_drawing)
    {
      Orca::Status::Line(fmt::format("orca replay live {}", frame));
    }
    m_drawing = !catching;
  }
  if (m_follow && !catching)
  {
    const int behind_live = std::max(behind, m_reader->LiveFrame() - frame);
    m_behind_sum += behind;
    m_live_sum += behind_live;
    ++m_behind_samples;
    m_behind_max = std::max(m_behind_max, behind);
    m_live_max = std::max(m_live_max, behind_live);
  }
  // A seek point: the state at this frame's start, before its hook, as an origin is taken.
  if (m_seek && !m_seek_taken && frame == m_seek->first)
  {
    m_seek_taken =
        host.read_nand(&m_seek_nand) && SnapshotRing::Capture(system, &m_seek_image, false);
    Orca::Status::Line(fmt::format("orca replay seek-point {} {}", frame,
                                   m_seek_taken ? "taken" : "failed"));
  }
  // A product seek point, taken where the test one is; packed off the CPU thread.
  if (m_points)
  {
    using namespace std::chrono_literals;
    if (m_packing.valid() && m_packing.wait_for(0s) == std::future_status::ready)
      m_points->Add(m_packing.get());
    if (!m_packing.valid() && m_points->Due(frame, origin_frame))
      TakeSeekPoint(system, host, frame);
  }
  Orca::Net::ReplayFrame* const record = archive.At(frame);
  if (!record)
  {
    Finish(host, false, "the replay has no frame at this position");
    return std::nullopt;
  }
  // Earlier labeled recordings predate the header flag. Recognize their seat metadata
  // too; empty startup frames have no names yet and are not compared below.
  if (!m_labeled_recording && !record->ports->empty() &&
      std::ranges::all_of(*record->ports, [](const auto& port) {
        return port.name == fmt::format("P{}", port.port + 1);
      }))
    m_labeled_recording = true;
  {
    Orca::Net::ReplayFrame view = *record;
    if (m_product && m_names)
    {
      view.ports = std::make_shared<const std::vector<Orca::Events::PortInfo>>(
          ViewPorts(*record->ports, *m_names));
    }
    Orca::Net::ReplayScope scope(&view, true, true, m_product && m_names.has_value(), true);
    on_frame(frame, true, *view.ports, false);
  }
  // Names are also copied/rendered by the game outside Orca's writes. Labeled recordings
  // and view-time names cannot reproduce the live run's full RAM.
  if (const auto it = m_reader->Checksums().find(frame);
      it != m_reader->Checksums().end() && !m_labeled_recording && !record->ports->empty() &&
      !(m_product && m_names))
  {
    const u64 hash = MemoryChecksum(system);
    ++m_checked;
    if (hash != it->second)
    {
      ++m_mismatched;
      if (m_first_mismatch < 0)
      {
        m_first_mismatch = frame;
        WARN_LOG_FMT(ROLLBACK, "Replay: frame {} is {:016x} here, {:016x} in the recording", frame,
                     hash, it->second);
      }
    }
  }
  host.set_pads(frame, record->pads);
  *running = frame;
  m_position = frame;
  PrintTime(frame);
  ++m_played;
  if (frame - m_last_progress >= 600)
  {
    m_last_progress = frame;
    Orca::Status::Line(fmt::format("orca replay at {} of {} behind {} checked {} mismatched {}",
                                   frame, archive.EndFrame(), behind, m_checked, m_mismatched));
  }
  return rewound;
}
}  // namespace Rollback::ReplayStream

namespace Omc
{
namespace
{
using namespace Rollback::ReplayStream;

// A local fixture is deliberately opt-in. A companion .end file stands for
// the explicit end message, so reaching the current EOF never ends a match.
bool Fixture(const std::string& source)
{
  return source.ends_with(".oml") && source.find("://") == std::string::npos &&
         Orca::GetEnv("ORCA_TEST_COMMANDS") == "1";
}

// "ol" and the first ten hex digits of the match id: a feed's room.
std::optional<FollowFeed::Prefix> MatchPrefix(std::string_view room)
{
  if (!room.starts_with("ol") || room.size() != 12)
    return std::nullopt;
  FollowFeed::Prefix prefix;
  for (size_t i = 0; i < prefix.size(); ++i)
  {
    const auto hex = room.substr(2 + 2 * i, 2);
    const auto [end, ec] = std::from_chars(hex.data(), hex.data() + 2, prefix[i], 16);
    if (ec != std::errc{} || end != hex.data() + 2)
      return std::nullopt;
  }
  return prefix;
}

std::optional<FollowFeed::Prefix> FollowPrefix(std::string_view source)
{
  if (!source.starts_with("wss://") && !source.starts_with("ws://"))
    return std::nullopt;
  source.remove_prefix(source.find("://") + 3);
  const auto slash = source.find_first_of("/?");
  if (slash == std::string_view::npos)
    return std::nullopt;
  const auto path = source.substr(slash, source.find('?') - slash);
  constexpr std::string_view WATCH = "/watch/";
  return path.starts_with(WATCH) ? MatchPrefix(path.substr(WATCH.size())) : std::nullopt;
}

class WatchInput final : public FeedInput
{
public:
  std::string Poll(FollowFeed& feed) override
  {
    if (!m_watch)
      m_watch = std::make_unique<Watch>(Orca::GetEnv("ORCA_REPLAY_SOURCE"), true, true);
    WatchPending pending;
    bool ended;
    {
      std::lock_guard lock(m_watch->mutex);
      if (!m_watch->error.empty())
        return m_watch->error;
      pending.bytes.swap(m_watch->pending.bytes);
      ended = m_watch->ended;
    }
    if (!pending.bytes.empty() && !feed.Append(pending.bytes))
      return feed.Error();
    if (ended)
      feed.End();
    return feed.Error();
  }

private:
  std::unique_ptr<Watch> m_watch;
};

// A fixture cut from a real sender is named after its feed's room.
FollowFeed::Prefix FixturePrefix(std::string_view path)
{
  if (const auto slash = path.find_last_of("/\\"); slash != std::string_view::npos)
    path.remove_prefix(slash + 1);
  return MatchPrefix(path.substr(0, path.rfind('.'))).value_or(FollowFeed::Prefix{1, 2, 3, 4, 5});
}

class FixtureInput final : public FeedInput
{
public:
  explicit FixtureInput(std::string path) : m_path(std::move(path)) {}

  std::string Poll(FollowFeed& feed) override
  {
    if (!m_file)
    {
      std::string error;
      m_file = OpenReplayFile(m_path, &error);
      if (!m_file)
        return error;
    }
    const bool end = File::Exists(m_path + ".end");
    const u64 size = m_file->GetSize();
    if (size < m_offset || size > WATCH_PENDING_MAX)
      return "invalid live fixture length";
    if (size > m_offset)
    {
      std::vector<u8> bytes(static_cast<size_t>(size - m_offset));
      if (!m_file->Seek(static_cast<s64>(m_offset), File::SeekOrigin::Begin) ||
          !m_file->ReadBytes(bytes.data(), bytes.size()))
        return "cannot read live fixture";
      m_offset = size;
      if (!feed.Append(bytes))
        return feed.Error();
    }
    if (end)
      feed.End();
    return feed.Error();
  }

private:
  std::string m_path;
  std::unique_ptr<File::IOFile> m_file;
  u64 m_offset = 0;
};
}  // namespace

bool FollowRequested()
{
  static const bool follow = [] {
    const auto source = Orca::GetEnv("ORCA_REPLAY_SOURCE");
    return FollowPrefix(source).has_value() || Fixture(source);
  }();
  return follow;
}

std::unique_ptr<Match> MakeFollow()
{
  const auto source = Orca::GetEnv("ORCA_REPLAY_SOURCE");
  if (Fixture(source))
    return MakeFollowReplay(FixturePrefix(source), std::make_unique<FixtureInput>(source),
                            Orca::GetEnv("OMC_OUT"));
  if (const auto prefix = FollowPrefix(source))
    return MakeFollowReplay(*prefix, std::make_unique<WatchInput>(), {});
  return nullptr;
}
}  // namespace Omc
