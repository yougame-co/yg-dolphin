// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Session/Keyframe.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

#include <chrono>
#include <limits>
#include <map>
#include <mutex>
#include <string_view>
#include <thread>

#include <atomic>

#include <curl/curl.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/gcm.h>
#include <mbedtls/sha256.h>
#include <fmt/format.h>
#include <picojson.h>
#include <xxh3.h>
#include <zstd.h>

#include "Common/CommonFuncs.h"
#include "Common/CurlTLS.h"
#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Common/Network.h"
#include "Common/Version.h"
#include "Core/Orca/Mod.h"
#include "Core/State.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/SafeJson.h"

namespace Orca::Net
{
namespace
{
// ORP3 adds name-free tag assignment events. Legacy machine images are rejected.
constexpr char MAGIC[4] = {'O', 'R', 'P', '3'};
constexpr int WINDOW_LOG = 26;
constexpr int LEVEL = 3;
// Sanity limit per section (MEM2 is 64 MB; a Wii NAND is at most 512 MB).
constexpr u64 MAX_SECTION = 512ull << 20;
constexpr u64 MAX_RAW = 64ull << 20;
// The site accepts at most 128 MB.
constexpr u64 MAX_KEYFRAME_BYTES = 128ull << 20;

class Writer
{
public:
  void U32(u32 v) { Bytes(&v, sizeof(v)); }
  void U64(u64 v) { Bytes(&v, sizeof(v)); }
  void Bytes(const void* data, size_t size)
  {
    if (size > MAX_RAW - out.size())
      throw std::length_error("Replay too large");
    if (size == 0)
      return;
    const auto* p = static_cast<const u8*>(data);
    out.insert(out.end(), p, p + size);
  }
  void Blob(const std::vector<u8>& data)
  {
    U64(data.size());
    Bytes(data.data(), data.size());
  }
  std::vector<u8> out;
};

class Reader
{
public:
  explicit Reader(const std::vector<u8>& data) : m_data(data) {}
  bool Bytes(void* out, size_t size)
  {
    if (size > m_data.size() - m_pos)
      return false;
    std::memcpy(out, m_data.data() + m_pos, size);
    m_pos += size;
    return true;
  }
  bool U32(u32* v) { return Bytes(v, sizeof(*v)); }
  bool U64(u64* v) { return Bytes(v, sizeof(*v)); }
  bool Blob(std::vector<u8>* out, u64 limit = MAX_SECTION)
  {
    u64 size;
    if (!U64(&size) || size > limit || size > m_data.size() - m_pos)
      return false;
    out->assign(m_data.begin() + m_pos, m_data.begin() + m_pos + size);
    m_pos += size;
    return true;
  }
  bool AtEnd() const { return m_pos == m_data.size(); }

private:
  const std::vector<u8>& m_data;
  size_t m_pos = 0;
};

void Collect(const File::FSTEntry& entry, const std::string& prefix,
             std::vector<NandEntry>* entries, bool* ok)
{
  std::vector<const File::FSTEntry*> children;
  for (const auto& child : entry.children)
    children.push_back(&child);
  std::sort(children.begin(), children.end(),
            [](const auto* a, const auto* b) { return a->virtualName < b->virtualName; });
  for (const File::FSTEntry* child : children)
  {
    NandEntry out;
    out.path = prefix.empty() ? child->virtualName : prefix + "/" + child->virtualName;
    out.directory = child->isDirectory;
    if (!out.directory)
    {
      // GetSize() seeks to EOF and back; those seeks can stall the frame capturing the origin.
      // Query the opened descriptor instead: unlike the scan's size, this also sees later growth.
      std::string data;
      {
        File::IOFile file(child->physicalName, "rb");
        const auto size = file ? file.GetSizeOnDisk() : std::nullopt;
        if (!size || *size > std::numeric_limits<size_t>::max() || *size > data.max_size() ||
            *size > out.data.max_size())
        {
          *ok = false;
        }
        else
        {
          data.resize(static_cast<size_t>(*size));
          if (!file.ReadBytes(data.data(), data.size()))
            *ok = false;
        }
      }
      out.data.assign(data.begin(), data.end());
    }
    const std::string path = out.path;
    entries->push_back(std::move(out));
    if (child->isDirectory)
      Collect(*child, path, entries, ok);
  }
}

bool SafeRelative(const std::string& path)
{
  if (path.empty() || path.size() > 1024 || path.front() == '/' || path.find('\\') != std::string::npos ||
      path.find('\0') != std::string::npos)
  {
    return false;
  }
  size_t start = 0;
  while (start <= path.size())
  {
    const size_t end = std::min(path.find('/', start), path.size());
    const std::string_view part(path.data() + start, end - start);
    if (part.empty() || part == "." || part == "..")
      return false;
    start = end + 1;
  }
  return true;
}
}  // namespace

bool ReadNandTree(const std::string& root, std::vector<NandEntry>* entries)
{
  entries->clear();
  if (!File::IsDirectory(root))
    return false;
  bool ok = true;
  Collect(File::ScanDirectoryTree(root, true), "", entries, &ok);
  return ok;
}

namespace
{
// The OS's error text, for logging a failed NAND replacement step.
std::string LastOsError()
{
#ifdef _WIN32
  return Common::GetLastErrorString();
#else
  return Common::LastStrerrorString();
#endif
}
}  // namespace

namespace
{
// Whether the file at `path` already holds exactly `data`.
bool SameFile(const std::string& path, const std::vector<u8>& data)
{
  if (!File::IsFile(path) || File::GetSize(path) != data.size())
    return false;
  File::IOFile file(path, "rb");
  std::vector<u8> have(data.size());
  return file && file.ReadBytes(have.data(), have.size()) && have == data;
}

// Removes what `entries` doesn't hold under `tree`, and anything held there as the other kind (a
// file where a folder belongs). A name differing only in case is removed too, before the right one
// is written, so a case-insensitive disk ends with the replacement's spelling.
bool RemoveExtras(const File::FSTEntry& tree, const std::string& prefix,
                  const std::map<std::string, bool>& wanted)
{
  for (const File::FSTEntry& child : tree.children)
  {
    const std::string path = prefix.empty() ? child.virtualName : prefix + "/" + child.virtualName;
    const auto it = wanted.find(path);
    if (it != wanted.end() && it->second == child.isDirectory)
    {
      if (child.isDirectory && !RemoveExtras(child, path, wanted))
        return false;
      continue;
    }
    const bool removed = child.isDirectory ? File::DeleteDirRecursively(child.physicalName) :
                                             File::Delete(child.physicalName);
    if (!removed)
    {
      ERROR_LOG_FMT(ROLLBACK, "Drop-in: couldn't remove {}: {}", child.physicalName,
                    LastOsError());
      return false;
    }
  }
  return true;
}
}  // namespace

bool ReplaceNandTree(const std::string& root, const std::vector<NandEntry>& entries)
{
  if (root.empty())
    return false;
  std::map<std::string, bool> wanted;
  for (const NandEntry& entry : entries)
  {
    if (!SafeRelative(entry.path))
    {
      ERROR_LOG_FMT(ROLLBACK, "Drop-in: the keyframe's NAND has an unsafe path");
      return false;
    }
    wanted[entry.path] = entry.directory;
  }
  if (!File::CreateFullPath(root + "/"))
  {
    ERROR_LOG_FMT(ROLLBACK, "Drop-in: couldn't create {}: {}", root, LastOsError());
    return false;
  }
  // Only what differs is written. A restore usually changes a few save files of a tree that holds
  // Brawl's 39 MB of boot files, and on Windows every file written is scanned again.
  if (!RemoveExtras(File::ScanDirectoryTree(root, true), "", wanted))
    return false;
  for (const NandEntry& entry : entries)
  {
    const std::string path = root + "/" + entry.path;
    if (entry.directory)
    {
      if (!File::CreateFullPath(path + "/"))
      {
        ERROR_LOG_FMT(ROLLBACK, "Drop-in: couldn't create {}: {}", path, LastOsError());
        return false;
      }
      continue;
    }
    if (SameFile(path, entry.data))
      continue;
    File::CreateFullPath(path);
    File::IOFile file(path, "wb");
    if (!file || !file.WriteBytes(entry.data.data(), entry.data.size()))
    {
      ERROR_LOG_FMT(ROLLBACK, "Drop-in: couldn't write {}: {}", path, LastOsError());
      return false;
    }
  }
  return true;
}

namespace
{
size_t ReplayMetadataBytes(const ReplayFrame& frame)
{
  size_t bytes = sizeof(std::vector<Events::PortInfo>) + 96;
  for (const auto& port : *frame.ports)
    bytes += sizeof(Events::PortInfo) + 96 + port.name.size() + port.controls.size() + port.queue.size();
  return bytes;
}

bool ChargeMetadata(const ReplayFrame& frame, const ReplayFrame* previous, size_t* budget)
{
  if (previous && *previous->ports == *frame.ports)
    return true;
  const size_t bytes = ReplayMetadataBytes(frame);
  if (bytes > *budget)
    return false;
  *budget -= bytes;
  return true;
}

bool WriteReplayFrame(Writer& w, const ReplayFrame& frame)
{
  if (!frame.ports || frame.ports->size() > MAX_SEATS)
    return false;
  u32 seen = 0;
  for (const auto& port : *frame.ports)
  {
    if (port.port < 0 || port.port >= MAX_SEATS || (seen & (1u << port.port)) ||
        port.name.size() > 128 || port.controls.size() > MAX_CONTROLS || port.queue.size() > MAX_QUEUE)
      return false;
    seen |= 1u << port.port;
  }
  if (frame.header && (frame.header->mode > 2 || frame.header->ruleset > 2 ||
                       frame.header->coin > 1 || (frame.header->flags & ~3u)))
    return false;
  if (frame.menu_exit != 0 && !ValidMenuExit(frame.menu_exit))
    return false;
  if (frame.room_teams && !ValidRoomTeams(*frame.room_teams))
    return false;
  w.Bytes(frame.pads.data(), sizeof(frame.pads));
  w.U32(frame.ports ? static_cast<u32>(frame.ports->size()) : 0);
  if (frame.ports)
  {
    for (const auto& port : *frame.ports)
    {
      w.U32(port.port);
      w.U32(static_cast<u32>(port.name.size()));
      w.Bytes(port.name.data(), port.name.size());
      w.Blob(port.controls);
      w.Blob(port.queue);
    }
  }
  w.U32(u32(frame.header.has_value()) | (u32(frame.room_teams.has_value()) << 1));
  if (frame.header)
  {
    w.U32(frame.header->mode);
    w.U32(frame.header->ruleset);
    w.U32(frame.header->coin);
    w.U32(frame.header->flags);
    w.U32(frame.header->room);
  }
  if (frame.room_teams)
    w.U32(*frame.room_teams);
  w.U32(frame.clear_ready);
  w.U32(frame.tag_assignments ? static_cast<u32>(frame.tag_assignments->size()) + 1 : 0);
  if (frame.tag_assignments)
  {
    if (frame.tag_assignments->size() > MAX_SEATS)
      return false;
    u32 assigned = 0;
    for (const auto& tag : *frame.tag_assignments)
    {
      if (tag.port < 0 || tag.port >= MAX_SEATS || tag.slot < 0 || tag.slot >= 120 ||
          (assigned & (1u << tag.port)))
        return false;
      assigned |= 1u << tag.port;
      w.U32(static_cast<u32>(tag.port | tag.slot << 2 | int{tag.created} << 9 |
                             int{tag.controls} << 10));
    }
  }
  w.U32(frame.menu_exit);
  w.U32(frame.seed);
  return true;
}

bool ReadReplayFrame(Reader& r, ReplayFrame* frame)
{
  u32 count;
  if (!r.Bytes(frame->pads.data(), sizeof(frame->pads)) || !r.U32(&count) || count > MAX_SEATS)
    return false;
  auto ports = std::make_shared<std::vector<Events::PortInfo>>();
  ports->reserve(count);
  u32 seen = 0;
  for (u32 i = 0; i < count; ++i)
  {
    Events::PortInfo port;
    u32 seat, length;
    if (!r.U32(&seat) || seat >= MAX_SEATS || (seen & (1u << seat)) || !r.U32(&length) || length > 128)
      return false;
    seen |= 1u << seat;
    port.port = static_cast<int>(seat);
    port.remote = true;
    port.name.resize(length);
    if (!r.Bytes(port.name.data(), length) || !r.Blob(&port.controls, MAX_CONTROLS) ||
        !r.Blob(&port.queue, MAX_QUEUE))
      return false;
    ports->push_back(std::move(port));
  }
  frame->ports = std::move(ports);
  u32 header, clear;
  if (!r.U32(&header) || header > 3)
    return false;
  if (header & 1)
  {
    u32 mode, ruleset, coin, flags, room;
    if (!r.U32(&mode) || mode > 2 || !r.U32(&ruleset) || ruleset > 2 ||
        !r.U32(&coin) || coin > 1 || !r.U32(&flags) || (flags & ~3u) || !r.U32(&room))
      return false;
    frame->header = ReplayHeader{static_cast<u8>(mode), static_cast<u8>(ruleset),
                                static_cast<u8>(coin), static_cast<u8>(flags), room};
  }
  if (header & 2)
  {
    u32 teams;
    if (!r.U32(&teams) || !ValidRoomTeams(teams))
      return false;
    frame->room_teams = static_cast<u8>(teams);
  }
  if (!r.U32(&clear) || clear > 1)
    return false;
  frame->clear_ready = clear != 0;
  u32 assignments;
  if (!r.U32(&assignments) || assignments > MAX_SEATS + 1)
    return false;
  if (assignments)
  {
    frame->tag_assignments.emplace();
    u32 assigned = 0;
    for (u32 i = 1; i < assignments; ++i)
    {
      u32 tag;
      if (!r.U32(&tag) || (tag & ~0x7ffu) || ((tag >> 2) & 127) >= 120 ||
          (assigned & (1u << (tag & 3))))
        return false;
      assigned |= 1u << (tag & 3);
      frame->tag_assignments->push_back({static_cast<int>(tag & 3),
                                       static_cast<int>((tag >> 2) & 127),
                                       bool(tag & 0x200), bool(tag & 0x400)});
    }
  }
  u32 menu_exit;
  if (!r.U32(&menu_exit) || (menu_exit != 0 && !ValidMenuExit(menu_exit)))
    return false;
  frame->menu_exit = static_cast<u8>(menu_exit);
  u32 seed;
  if (!r.U32(&seed))
    return false;
  frame->seed = seed;
  return true;
}

// The smallest a frame's record can be: pads, a port count, the header and clear-ready flags, the
// menu exit, the seed.
constexpr size_t MIN_FRAME_BYTES = sizeof(Pads) + 6 * 4;
// Magic, the frame count, the first frame, the origin and target hashes.
constexpr size_t PREAMBLE_BYTES = 4 + 4 + 4 + 8 + 8;
}  // namespace

std::vector<u8> PackKeyframe(int frame, const ReplayArchive& replay)
{
  try
  {
    // The replay holds frames [first_frame, frame); only its first frame may leave the main menu.
    const int first = replay.first_frame;
    if (first < 0 || frame < first || static_cast<size_t>(frame) > MAX_REPLAY_FRAMES ||
        replay.frames.size() < static_cast<size_t>(frame - first))
      return {};
    const size_t count = static_cast<size_t>(frame - first);
    Writer w;
    w.Bytes(MAGIC, sizeof(MAGIC));
    w.U32(static_cast<u32>(frame));
    w.U32(static_cast<u32>(first));
    w.U64(replay.origin_hash);
    w.U64(replay.target_hash);
    size_t budget = MAX_RAW - (count + 1) * sizeof(ReplayFrame);
    const ReplayFrame* previous = nullptr;
    for (size_t i = 0; i < count; ++i)
    {
      if ((i > 0 && (replay.frames[i].menu_exit != 0 || replay.frames[i].seed != 0)) ||
          !WriteReplayFrame(w, replay.frames[i]))
        return {};
      if (!ChargeMetadata(replay.frames[i], previous, &budget))
        return {};
      previous = &replay.frames[i];
    }
    if ((count > 0 && (replay.boundary.menu_exit != 0 || replay.boundary.seed != 0)) ||
        !WriteReplayFrame(w, replay.boundary) ||
        !ChargeMetadata(replay.boundary, previous, &budget))
      return {};
    if (w.out.size() > MAX_RAW)
      return {};
    std::vector<u8> out(ZSTD_compressBound(w.out.size()));
    const size_t size = ZSTD_compress(out.data(), out.size(), w.out.data(), w.out.size(), LEVEL);
    if (ZSTD_isError(size))
      return {};
    out.resize(size);
    return out;
  }
  catch (const std::exception&)
  {
    return {};
  }
}

bool UnpackKeyframe(const std::vector<u8>& blob, int* frame, ReplayArchive* replay)
{
  try
  {
    const auto raw_size = ZSTD_getFrameContentSize(blob.data(), blob.size());
    if (raw_size == ZSTD_CONTENTSIZE_ERROR || raw_size == ZSTD_CONTENTSIZE_UNKNOWN ||
        raw_size > MAX_RAW)
      return false;
    std::vector<u8> raw(raw_size);
    ZSTD_DCtx* dctx = ZSTD_createDCtx();
    if (!dctx)
      return false;
    ZSTD_DCtx_setParameter(dctx, ZSTD_d_windowLogMax, WINDOW_LOG);
    const size_t size = ZSTD_decompressDCtx(dctx, raw.data(), raw.size(), blob.data(), blob.size());
    ZSTD_freeDCtx(dctx);
    if (ZSTD_isError(size) || size != raw.size())
      return false;
    Reader r(raw);
    char magic[4];
    u32 end, first;
    ReplayArchive decoded;
    if (raw.size() < PREAMBLE_BYTES || !r.Bytes(magic, sizeof(magic)) ||
        std::memcmp(magic, MAGIC, sizeof(MAGIC)) != 0 || !r.U32(&end) ||
        end > MAX_REPLAY_FRAMES || !r.U32(&first) || first > end ||
        !r.U64(&decoded.origin_hash) || !r.U64(&decoded.target_hash))
      return false;
    const u32 count = end - first;
    if (static_cast<u64>(count + 1) * MIN_FRAME_BYTES > raw.size() - PREAMBLE_BYTES)
      return false;
    decoded.first_frame = static_cast<int>(first);
    decoded.frames.reserve(count);
    size_t budget = MAX_RAW - (static_cast<size_t>(count) + 1) * sizeof(ReplayFrame);
    for (u32 i = 0; i < count; ++i)
    {
      ReplayFrame next;
      if (!ReadReplayFrame(r, &next) || (i > 0 && (next.menu_exit != 0 || next.seed != 0)))
        return false;
      if (!ChargeMetadata(next, decoded.frames.empty() ? nullptr : &decoded.frames.back(), &budget))
        return false;
      if (!decoded.frames.empty() && *decoded.frames.back().ports == *next.ports)
        next.ports = decoded.frames.back().ports;
      decoded.frames.push_back(std::move(next));
    }
    if (!ReadReplayFrame(r, &decoded.boundary) ||
        (count > 0 && (decoded.boundary.menu_exit != 0 || decoded.boundary.seed != 0)) ||
        !ChargeMetadata(decoded.boundary, decoded.frames.empty() ? nullptr : &decoded.frames.back(),
                        &budget) ||
        !r.AtEnd())
      return false;
    *frame = static_cast<int>(end);
    *replay = std::move(decoded);
    return true;
  }
  catch (const std::exception&)
  {
    return false;
  }
}

namespace
{
constexpr char STREAM_MAGIC[4] = {'Y', 'G', 'R', 'S'};
constexpr char CHUNK_MAGIC[4] = {'Y', 'G', 'R', 'C'};
// The container's version: the preamble, the header and the chunk framing. The rooms Worker
// (rooms/src/replay-stream.ts) and the site (api/replays/orca, tournament-replay-body.ts) refuse
// any other, so it changes only together with them. 0.3.46 raised it with the frame layout and no
// recording reached a server.
constexpr u32 STREAM_VERSION = 1;
// The layout of the frames inside the chunks, written as the header's "v" for tools: 2 is ORP3,
// with typed events (including the optional room-team presence bit). Frames without room-team
// events retain their byte layout. The reader doesn't check it: the site rebuilds a tournament download's
// header with "v":1, and the compat key (it carries the git revision) already keeps builds apart.
constexpr u32 FRAME_LAYOUT = 2;
constexpr u32 MAX_STREAM_HEADER = 16u << 10;
// A chunk holds at most a minute of frames and 8 MB compressed.
constexpr u32 MAX_CHUNK_FRAMES = 3600;
constexpr u32 MAX_CHUNK_BYTES = 8u << 20;
// Magic, first frame, frame count, live frame, checksum count, payload size, then the XXH3 of all
// of those and the payload: every byte of a chunk is covered.
constexpr size_t CHUNK_FIELDS = 4 + 4 + 4 + 4 + 4 + 4;
constexpr size_t CHUNK_PREAMBLE = CHUNK_FIELDS + 8;

u64 ChunkHash(const u8* fields, const u8* payload, size_t size)
{
  XXH3_state_t* state = XXH3_createState();
  if (!state)
    return 0;
  XXH3_64bits_reset(state);
  XXH3_64bits_update(state, fields, CHUNK_FIELDS);
  XXH3_64bits_update(state, payload, size);
  const u64 hash = XXH3_64bits_digest(state);
  XXH3_freeState(state);
  return hash;
}
constexpr size_t STREAM_PREAMBLE = 4 + 4 + 4;

void PutU32(std::vector<u8>* out, u32 v)
{
  const auto* p = reinterpret_cast<const u8*>(&v);
  out->insert(out->end(), p, p + sizeof(v));
}
void PutU64(std::vector<u8>* out, u64 v)
{
  const auto* p = reinterpret_cast<const u8*>(&v);
  out->insert(out->end(), p, p + sizeof(v));
}
u32 GetU32(const u8* p)
{
  u32 v;
  std::memcpy(&v, p, sizeof(v));
  return v;
}
u64 GetU64(const u8* p)
{
  u64 v;
  std::memcpy(&v, p, sizeof(v));
  return v;
}
}  // namespace

std::vector<u8> PackReplayStreamHeader(const ReplayStreamInfo& info)
{
  picojson::object o;
  o["v"] = picojson::value(static_cast<double>(FRAME_LAYOUT));
  o["compat"] = picojson::value(info.compat);
  o["build"] = picojson::value(info.build);
  o["game"] = picojson::value(info.game_id);
  o["origin_hash"] = picojson::value(fmt::format("{:016x}", info.origin_hash));
  o["first_frame"] = picojson::value(static_cast<double>(info.first_frame));
  o["segment"] = picojson::value(static_cast<double>(info.segment));
  o["room"] = picojson::value(info.room);
  o["seat_labels"] = picojson::value(info.seat_labels);
  const std::string json = picojson::value(o).serialize();
  std::vector<u8> out(STREAM_MAGIC, STREAM_MAGIC + sizeof(STREAM_MAGIC));
  PutU32(&out, STREAM_VERSION);
  PutU32(&out, static_cast<u32>(json.size()));
  out.insert(out.end(), json.begin(), json.end());
  return out;
}

bool IsReplayStreamHeader(const std::vector<u8>& bytes)
{
  return bytes.size() >= sizeof(STREAM_MAGIC) &&
         std::memcmp(bytes.data(), STREAM_MAGIC, sizeof(STREAM_MAGIC)) == 0;
}

std::vector<u8> PackReplayChunk(const ReplayChunk& chunk, bool history_start)
{
  try
  {
    if (chunk.first < 0 || chunk.frames.empty() || chunk.frames.size() > MAX_CHUNK_FRAMES ||
        static_cast<size_t>(chunk.first) + chunk.frames.size() > MAX_REPLAY_FRAMES)
      return {};
    Writer w;
    for (size_t i = 0; i < chunk.frames.size(); ++i)
    {
      const ReplayFrame& frame = chunk.frames[i];
      // A seed or a menu exit belongs only to a history's first frame (as in PackKeyframe).
      if (!(history_start && i == 0) && (frame.menu_exit != 0 || frame.seed != 0))
        return {};
      if (!WriteReplayFrame(w, frame))
        return {};
    }
    for (const auto& [frame, hash] : chunk.checksums)
    {
      w.U32(static_cast<u32>(frame));
      w.U64(hash);
    }
    std::vector<u8> payload(ZSTD_compressBound(w.out.size()));
    const size_t size =
        ZSTD_compress(payload.data(), payload.size(), w.out.data(), w.out.size(), LEVEL);
    if (ZSTD_isError(size) || size > MAX_CHUNK_BYTES)
      return {};
    payload.resize(size);
    std::vector<u8> out(CHUNK_MAGIC, CHUNK_MAGIC + sizeof(CHUNK_MAGIC));
    PutU32(&out, static_cast<u32>(chunk.first));
    PutU32(&out, static_cast<u32>(chunk.frames.size()));
    PutU32(&out, static_cast<u32>(std::max(chunk.live, 0)));
    PutU32(&out, static_cast<u32>(chunk.checksums.size()));
    PutU32(&out, static_cast<u32>(payload.size()));
    PutU64(&out, ChunkHash(out.data(), payload.data(), payload.size()));
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
  }
  catch (const std::exception&)
  {
    return {};
  }
}

std::vector<u8> PackReplayStream(const ReplayStreamInfo& info, const ReplayArchive& replay,
                                 const std::map<int, u64>& checksums)
{
  std::vector<u8> out = PackReplayStreamHeader(info);
  const int last = replay.EndFrame();
  for (size_t start = 0; start < replay.frames.size(); start += MAX_CHUNK_FRAMES)
  {
    ReplayChunk chunk;
    chunk.first = replay.first_frame + static_cast<int>(start);
    chunk.live = last;
    const size_t end = std::min(start + MAX_CHUNK_FRAMES, replay.frames.size());
    chunk.frames.assign(replay.frames.begin() + static_cast<std::ptrdiff_t>(start),
                        replay.frames.begin() + static_cast<std::ptrdiff_t>(end));
    const int chunk_end = replay.first_frame + static_cast<int>(end);
    for (auto it = checksums.upper_bound(chunk.first); it != checksums.end() && it->first <= chunk_end;
         ++it)
    {
      chunk.checksums.emplace_back(it->first, it->second);
    }
    const std::vector<u8> bytes = PackReplayChunk(chunk, start == 0);
    if (bytes.empty())
      return {};
    out.insert(out.end(), bytes.begin(), bytes.end());
  }
  return out;
}

void ReplayStreamReader::Resume()
{
  m_pending.clear();
  m_resuming = true;
}

bool ReplayStreamReader::Feed(const u8* data, size_t size, std::string* error)
{
  if (m_failed)
  {
    *error = "the replay stream already failed";
    return false;
  }
  m_pending.insert(m_pending.end(), data, data + size);
  m_bytes += size;
  if (!Parse(error))
  {
    m_failed = true;
    return false;
  }
  return true;
}

bool ReplayStreamReader::Parse(std::string* error)
{
  size_t pos = 0;
  const auto fail = [error](const char* why) {
    *error = why;
    return false;
  };
  try
  {
    if (!m_info || m_resuming)
    {
      if (m_pending.size() < STREAM_PREAMBLE)
        return true;
      if (std::memcmp(m_pending.data(), STREAM_MAGIC, sizeof(STREAM_MAGIC)) != 0)
        return fail(m_info ? "the match's stream moved to another history" : "not a replay stream");
      const u32 version = GetU32(m_pending.data() + 4);
      const u32 size = GetU32(m_pending.data() + 8);
      if (version != STREAM_VERSION)
        return fail(m_info ? "the match's stream moved to another history" :
                             "a replay stream of another version");
      if (size > MAX_STREAM_HEADER)
        return fail("the replay's header is too large");
      if (m_pending.size() < STREAM_PREAMBLE + size)
        return true;
      pos = STREAM_PREAMBLE + size;
      picojson::value value;
      const std::string json(m_pending.begin() + STREAM_PREAMBLE,
                             m_pending.begin() + STREAM_PREAMBLE + size);
      if (!Json::ParseJson(json, &value) || !value.is<picojson::object>())
        return fail(m_info ? "the match's stream moved to another history" :
                             "the replay's header isn't valid");
      const picojson::object& o = value.get<picojson::object>();
      const auto text = [&o](const char* key) -> std::optional<std::string> {
        const auto it = o.find(key);
        if (it == o.end() || !it->second.is<std::string>())
          return std::nullopt;
        return it->second.get<std::string>();
      };
      const auto number = [&o](const char* key) -> std::optional<double> {
        const auto it = o.find(key);
        if (it == o.end() || !it->second.is<double>())
          return std::nullopt;
        return it->second.get<double>();
      };
      // Another build's stream is refused before anything else of it is read.
      if (!m_info && !m_compat.empty() && text("compat") != m_compat)
        return fail("the replay was recorded by another build");
      ReplayStreamInfo info;
      const auto compat = text("compat"), build = text("build"), game = text("game"),
                 origin = text("origin_hash"), room = text("room");
      const auto first = number("first_frame"), segment = number("segment");
      if (!compat || !build || !game || !origin || origin->size() != 16 || !first || *first < 0 ||
          *first > MAX_REPLAY_FRAMES || !segment || *segment < 0)
      {
        return fail(m_info ? "the match's stream moved to another history" :
                             "the replay's header is incomplete");
      }
      if (const auto labels = o.find("seat_labels"); labels != o.end())
      {
        if (!labels->second.is<bool>())
          return fail("the replay's seat label flag isn't valid");
        info.seat_labels = labels->second.get<bool>();
      }
      info.compat = *compat;
      info.build = *build;
      info.game_id = *game;
      info.room = room.value_or("");
      info.origin_hash = std::strtoull(origin->c_str(), nullptr, 16);
      info.first_frame = static_cast<int>(*first);
      info.segment = static_cast<u32>(*segment);
      if (m_info)
      {
        // The same history: everything but the writer's own segment count, which moves on when
        // a recorder drops back into its match through a keyframe (its history rebuilt from the
        // host's). That it is the same match is then proven frame by frame on the overlap.
        if (info.compat != m_info->compat || info.build != m_info->build ||
            info.game_id != m_info->game_id || info.origin_hash != m_info->origin_hash ||
            info.first_frame != m_info->first_frame || info.room != m_info->room ||
            info.seat_labels != m_info->seat_labels)
        {
          return fail("the match's stream moved to another history");
        }
        ++m_resumes;
      }
      else
      {
        m_archive = {};
        m_archive.origin_hash = info.origin_hash;
        m_archive.first_frame = info.first_frame;
        m_info = std::move(info);
      }
      m_resuming = false;
      m_segment_end = m_archive.first_frame;
    }
    while (m_pending.size() - pos >= CHUNK_PREAMBLE)
    {
      const u8* p = m_pending.data() + pos;
      if (std::memcmp(p, CHUNK_MAGIC, sizeof(CHUNK_MAGIC)) != 0)
        return fail("the replay has a damaged chunk");
      const u32 first = GetU32(p + 4), count = GetU32(p + 8), live = GetU32(p + 12),
                checks = GetU32(p + 16), size = GetU32(p + 20);
      const u64 hash = GetU64(p + 24);
      if (count == 0 || count > MAX_CHUNK_FRAMES || size > MAX_CHUNK_BYTES ||
          checks > count + 1 || static_cast<u64>(first) + count > MAX_REPLAY_FRAMES)
        return fail("the replay has a damaged chunk");
      if (static_cast<int>(first) != m_segment_end)
        return fail("the replay's frames don't follow on");
      if (m_pending.size() - pos - CHUNK_PREAMBLE < size)
        break;  // the rest of this chunk hasn't arrived yet
      const u8* payload = p + CHUNK_PREAMBLE;
      if (ChunkHash(p, payload, size) != hash)
        return fail("the replay has a damaged chunk");
      const auto raw_size = ZSTD_getFrameContentSize(payload, size);
      if (raw_size == ZSTD_CONTENTSIZE_ERROR || raw_size == ZSTD_CONTENTSIZE_UNKNOWN ||
          raw_size > MAX_RAW)
        return fail("the replay has a damaged chunk");
      std::vector<u8> raw(raw_size);
      ZSTD_DCtx* dctx = ZSTD_createDCtx();
      if (!dctx)
        return fail("out of memory");
      ZSTD_DCtx_setParameter(dctx, ZSTD_d_windowLogMax, WINDOW_LOG);
      const size_t got = ZSTD_decompressDCtx(dctx, raw.data(), raw.size(), payload, size);
      ZSTD_freeDCtx(dctx);
      if (ZSTD_isError(got) || got != raw.size())
        return fail("the replay has a damaged chunk");
      Reader r(raw);
      for (u32 i = 0; i < count; ++i)
      {
        ReplayFrame next;
        if (!ReadReplayFrame(r, &next))
          return fail("the replay has a damaged frame");
        const int frame = static_cast<int>(first + i);
        if (const ReplayFrame* previous = m_archive.At(frame))
        {
          if (next.pads != previous->pads || *next.ports != *previous->ports ||
              next.header != previous->header || next.room_teams != previous->room_teams ||
              next.clear_ready != previous->clear_ready ||
              next.menu_exit != previous->menu_exit || next.seed != previous->seed ||
              next.tag_assignments != previous->tag_assignments)
            return fail("the match's stream changed");
          continue;
        }
        if (frame != m_archive.first_frame && (next.menu_exit != 0 || next.seed != 0))
          return fail("the replay has a damaged frame");
        if (!ChargeMetadata(next, m_archive.frames.empty() ? nullptr : &m_archive.frames.back(),
                            &m_metadata_budget))
          return fail("the replay's player names and controls are too large");
        if (!m_archive.frames.empty() && *m_archive.frames.back().ports == *next.ports)
          next.ports = m_archive.frames.back().ports;
        m_archive.frames.push_back(std::move(next));
      }
      for (u32 i = 0; i < checks; ++i)
      {
        u32 frame;
        u64 value;
        if (!r.U32(&frame) || !r.U64(&value) || frame < first || frame > first + count)
          return fail("the replay has a damaged checksum");
        const auto [it, inserted] = m_checksums.emplace(static_cast<int>(frame), value);
        if (!inserted && it->second != value)
          return fail("the match's stream changed");
      }
      if (!r.AtEnd())
        return fail("the replay has a damaged chunk");
      pos += CHUNK_PREAMBLE + size;
      m_segment_end = static_cast<int>(first + count);
      ++m_chunks;
      if (live <= MAX_REPLAY_FRAMES)
        m_live = std::max(m_live, static_cast<int>(live));
    }
  }
  catch (const std::exception&)
  {
    return fail("the replay couldn't be read");
  }
  m_pending.erase(m_pending.begin(), m_pending.begin() + static_cast<std::ptrdiff_t>(pos));
  return true;
}


namespace
{
constexpr size_t GCM_IV = 12;
constexpr size_t GCM_TAG = 16;
static_assert(MAX_STATE_PACKED + GCM_IV + GCM_TAG == MAX_STATE_WIRE);

std::string Aad(int frame)
{
  return fmt::format("orca-keyframe-{}", frame);
}

bool RandomBytes(u8* out, size_t size)
{
  mbedtls_entropy_context entropy;
  mbedtls_ctr_drbg_context drbg;
  mbedtls_entropy_init(&entropy);
  mbedtls_ctr_drbg_init(&drbg);
  static constexpr char personal[] = "orca-keyframe";
  const bool ok =
      mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy,
                            reinterpret_cast<const unsigned char*>(personal), sizeof(personal)) ==
          0 &&
      mbedtls_ctr_drbg_random(&drbg, out, size) == 0;
  mbedtls_ctr_drbg_free(&drbg);
  mbedtls_entropy_free(&entropy);
  return ok;
}

bool KeyFromHex(const std::string& hex, u8 key[32])
{
  if (hex.size() != 64)
    return false;
  for (size_t i = 0; i < 32; ++i)
  {
    unsigned value = 0;
    for (size_t k = 0; k < 2; ++k)
    {
      const char c = hex[i * 2 + k];
      const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
      if (digit < 0)
        return false;
      value = value * 16 + static_cast<unsigned>(digit);
    }
    key[i] = static_cast<u8>(value);
  }
  return true;
}
}  // namespace

bool EncryptKeyframe(int frame, std::vector<u8>* blob, std::string* key_hex)
{
  u8 key[32], iv[GCM_IV];
  if (!RandomBytes(key, sizeof(key)) || !RandomBytes(iv, sizeof(iv)))
    return false;
  std::vector<u8> out(GCM_IV + blob->size() + GCM_TAG);
  std::copy(iv, iv + GCM_IV, out.begin());
  const std::string aad = Aad(frame);
  mbedtls_gcm_context gcm;
  mbedtls_gcm_init(&gcm);
  const bool ok =
      mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key, 256) == 0 &&
      mbedtls_gcm_crypt_and_tag(&gcm, MBEDTLS_GCM_ENCRYPT, blob->size(), iv, GCM_IV,
                                reinterpret_cast<const unsigned char*>(aad.data()), aad.size(),
                                blob->data(), out.data() + GCM_IV, GCM_TAG,
                                out.data() + GCM_IV + blob->size()) == 0;
  mbedtls_gcm_free(&gcm);
  if (!ok)
    return false;
  key_hex->clear();
  for (u8 b : key)
    *key_hex += fmt::format("{:02x}", b);
  *blob = std::move(out);
  return true;
}

bool DecryptKeyframe(int frame, const std::string& key_hex, std::vector<u8>* blob)
{
  u8 key[32];
  if (!KeyFromHex(key_hex, key) || blob->size() < GCM_IV + GCM_TAG)
    return false;
  const size_t length = blob->size() - GCM_IV - GCM_TAG;
  std::vector<u8> out(length);
  const std::string aad = Aad(frame);
  mbedtls_gcm_context gcm;
  mbedtls_gcm_init(&gcm);
  const bool ok =
      mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key, 256) == 0 &&
      mbedtls_gcm_auth_decrypt(&gcm, length, blob->data(), GCM_IV,
                               reinterpret_cast<const unsigned char*>(aad.data()), aad.size(),
                               blob->data() + GCM_IV + length, GCM_TAG, blob->data() + GCM_IV,
                               out.data()) == 0;
  mbedtls_gcm_free(&gcm);
  if (!ok)
    return false;
  *blob = std::move(out);
  return true;
}

u64 NandHash(const std::vector<u8>& data)
{
  return XXH3_64bits(data.data(), data.size());
}

std::map<std::string, u64> HashNandTree(const std::string& root)
{
  std::map<std::string, u64> hashes;
  std::vector<NandEntry> entries;
  if (!ReadNandTree(root, &entries))
    return hashes;
  for (const NandEntry& entry : entries)
  {
    if (!entry.directory)
      hashes[entry.path] = NandHash(entry.data);
  }
  return hashes;
}

bool ResolveNandReferences(const std::string& root, std::vector<NandEntry>* entries,
                           std::string* error)
{
  for (NandEntry& entry : *entries)
  {
    if (!entry.reference)
      continue;
    std::string data;
    if (!File::ReadFileToString(root + "/" + entry.path, data))
    {
      *error = entry.path + " is missing";
      return false;
    }
    entry.data.assign(data.begin(), data.end());
    if (NandHash(entry.data) != entry.hash)
    {
      *error = entry.path + " differs";
      return false;
    }
    entry.reference = false;
  }
  return true;
}

std::string StateId(int frame, std::string_view hash)
{
  return fmt::format("state-{}-{}", frame, hash.substr(0, 8));
}

std::string StateBuild()
{
  const auto& revision = Common::GetScmRevGitStr();
  if (revision.size() != 40 || revision.find_first_not_of("0123456789abcdef") != std::string::npos ||
      revision.find_first_not_of('0') == std::string::npos)
    return {};
  const auto format = State::JoinFormat();
  return format.empty() ? std::string{} :
                          fmt::format("{}{}/{}/", format, revision, Mod::EngineVersion());
}

namespace
{
// Retail Wii backing allocations (including MEM1 padding), then Dolphin's DoState buffer.
// No peer-selected lengths, addresses, files or paths.
constexpr size_t MEM1_BYTES = 32u << 20;
constexpr size_t MEM2_BYTES = 64u << 20;
constexpr size_t L1_BYTES = 256u << 10;
constexpr size_t BLOCK_BYTES = 256;
constexpr size_t MEMORY_BYTES = MEM1_BYTES + MEM2_BYTES + L1_BYTES;
constexpr size_t MAX_DEVICE = 8u << 20;
constexpr size_t MAX_JOIN_RAW = MEMORY_BYTES + 2 * MAX_DEVICE + 4096;
static_assert(MAX_JOIN_RAW <= MAX_STATE_RAW);
using Field = Common::JoinField;

std::span<const u8> Section(const Rollback::MachineImage& image, const Common::JoinSpan& s)
{
  if (s.offset > image.state.size() || s.size > image.state.size() - s.offset)
    return {};
  return std::span(image.state).subspan(s.offset, s.size);
}

bool CheckLayout(const Rollback::MachineImage& image)
{
  const auto& layout = image.layout;
  if (!layout.safe || !layout.synthetic || layout.disc.empty() || layout.disc.size() > 40 ||
      layout.count > layout.spans.size() || image.state.size() > MAX_DEVICE)
    return false;
  unsigned selectors = 0, locals = 0, handles = 0, events = 0, gather = 0;
  size_t end = 0;
  for (u32 i = 0; i < layout.count; ++i)
  {
    const auto& s = layout.spans[i];
    auto bytes = Section(image, s);
    if (s.offset < end || bytes.empty())
      return false;
    end = size_t(s.offset) + s.size;
    switch (s.field)
    {
    case Field::Selector:
      ++selectors;
      break;
    case Field::Inactive:
      break;
    case Field::Local:
      ++locals;
      break;
    case Field::Handles:
      ++handles;
      break;
    case Field::Events:
      if (!ValidJoinEvents(bytes))
        return false;
      ++events;
      break;
    case Field::Gather:
      if (bytes.size() != 4 || bytes[0] >= 32 || bytes[1] || bytes[2] || bytes[3])
        return false;
      ++gather;
      break;
    default:
      return false;
    }
  }
  // SI x4, disc path and mount, EXI x9, HSP, title, five remote sources.
  // DSP variants, disc partition, Bluetooth and pending ES path. Card headers,
  // SRAM, IOSC, journal and six local Bluetooth identities never leave the host.
  // Two Bluetooth endpoints and the STM event hook are pinned as well.
  return selectors == 30 && locals == 12 && handles == 3 && events == 1 && gather == 1;
}

}  // namespace

// Only periodic P+ work and the local session's fixed hardware. No device
// changes, disc transitions, outstanding DVD reads, boot or accessory callbacks.
bool ValidJoinEvents(std::span<const u8> bytes,
                     const std::function<bool(const std::string&)>& registered)
{
  const auto take = [&](size_t n) {
    if (n > bytes.size())
      return false;
    bytes = bytes.subspan(n);
    return true;
  };
  const auto count = [&]() -> u32 {
    u32 value = ~0u;
    if (bytes.size() >= sizeof(value))
    {
      std::memcpy(&value, bytes.data(), sizeof(value));
      take(sizeof(value));
    }
    return value;
  };
  const auto n = count();
  if (!n || n > 256)
    return false;
  for (u32 i = 0; i < n; ++i)
  {
    if (!take(2 * sizeof(u64)) || bytes.size() < sizeof(u64))
      return false;
    u64 userdata;
    std::memcpy(&userdata, bytes.data(), sizeof(userdata));
    take(sizeof(userdata));
    const auto len = count();
    if (!len || len > 64 || len > bytes.size())
      return false;
    std::string_view name(reinterpret_cast<const char*>(bytes.data()), len);
    static constexpr std::string_view allowed[] = {
        "DecCallback", "VICallback", "DSPCallback", "AudioDMACallback", "IPC_HLE_UpdateCallback",
        "GPUSleeper", "PatchEngine", "AICallback", "SyncGPUCallback", "CPInterrupt",
        "SetTokenFinish", "DSPint", "ARAMint", "EXIUpdateInterrupts", "SITransferPending",
        "IPCInterrupt", "IPCEvent", "FinishExecutingCommand", "FinishDICommand"};
    if (std::ranges::find(allowed, name) == std::end(allowed) ||
        (registered && !registered(std::string(name))) ||
        (name == "FinishExecutingCommand" && userdata != 0x300000001ULL) ||
        (name == "IPCEvent" && (userdata >> 33 || (userdata & 3))))
      return false;
    take(len);
  }
  return bytes.empty();
}

u64 OriginCommitment(const std::vector<NandEntry>& entries, const Rollback::MachineImage& origin)
{
  if (entries.empty() || entries.size() > 8192 || !origin.layout.safe ||
      origin.layout.count > origin.layout.spans.size())
    return 0;
  u64 hash = 1, size = 0;
  for (const auto& e : entries)
  {
    if (e.reference || e.path.size() > 1024 || e.data.size() > (128u << 20) - size)
      return 0;
    size += e.data.size();
    hash = XXH3_64bits_withSeed(e.path.data(), e.path.size(), hash ^ u64(e.directory));
    hash = XXH3_64bits_withSeed(e.data.data(), e.data.size(), hash);
  }
  for (u32 i = 0; i < origin.layout.count; ++i)
  {
    const auto& field = origin.layout.spans[i];
    if (field.field != Field::Handles)
      continue;
    const auto bytes = Section(origin, field);
    if (bytes.empty())
      return 0;
    hash = XXH3_64bits_withSeed(bytes.data(), bytes.size(), hash);
  }
  return hash;
}

// An origin restore resets the baseline. A mutation (including one later
// undone) invalidates the fast path. Journal trimming never resets this clock.
bool SameOrigin(const Rollback::MachineImage& pinned, const Rollback::MachineImage& origin)
{
  if (!origin.nand || !pinned.pin || !pinned.layout.safe || !pinned.layout.synthetic ||
      pinned.layout.mutations != origin.layout.mutations ||
      pinned.layout.count != origin.layout.count || pinned.layout.count > pinned.layout.spans.size())
    return false;
  unsigned seen = 0;
  for (u32 i = 0; i < pinned.layout.count; ++i)
  {
    const auto& span = pinned.layout.spans[i];
    if (span.field != Field::Handles)
      continue;
    const auto local = Section(origin, origin.layout.spans[i]);
    if (span.size > 65536 || local.empty() || local.size() != span.size ||
        span.offset > pinned.pin->state_size || span.size > pinned.pin->state_size - span.offset ||
        std::memcmp(local.data(), pinned.pin->state.data() + span.offset, span.size))
      return false;
    ++seen;
  }
  return seen == 3;
}

// Side-effect-free preflight. Local sections on the wire must be all zero.
// Restore them from the guest's own origin. No peer journal offsets or IOSC.
bool PrepareJoinState(Rollback::MachineImage& image, const Rollback::MachineImage& origin,
                      const Rollback::MachineImage& current)
{
  image.prepared = false;
  if (!image.network || !image.nand || image.nand != origin.nand ||
      !CheckLayout(image) || !origin.layout.synthetic || !current.layout.synthetic ||
      !origin.layout.safe || !current.layout.safe || image.layout.disc != origin.layout.disc ||
      image.layout.disc != current.layout.disc || image.layout.count != origin.layout.count ||
      image.layout.count != current.layout.count || image.header != StateBuild() + image.layout.disc)
    return false;
  for (u32 i = 0; i < image.layout.count; ++i)
  {
    const auto& span = image.layout.spans[i];
    const auto& local = origin.layout.spans[i];
    const auto& live = current.layout.spans[i];
    if (span.field != local.field || span.field != live.field)
      return false;
    const auto bytes = Section(image, span);
    const auto expected = Section(origin, local);
    if (span.field == Field::Local || span.field == Field::Inactive)
    {
      if (bytes.size() != expected.size() || std::ranges::any_of(bytes, [](u8 b) { return b; }))
        return false;
      if (span.field == Field::Local)
        std::copy(expected.begin(), expected.end(), image.state.begin() + span.offset);
    }
    else if (span.field == Field::Selector || span.field == Field::Handles)
    {
      if (!std::ranges::equal(bytes, expected) ||
          (span.field == Field::Selector && !std::ranges::equal(bytes, Section(current, live))))
        return false;
    }
  }
  image.prepared = true;
  return true;
}

JoinStateOrigin::JoinStateOrigin(std::shared_ptr<const Rollback::MachineImage> image, int frame,
                                 const std::string& profile)
    : m_image(std::move(image))
{
  const auto build = StateBuild();
  if (!m_image || build.empty() || profile.empty() || frame < 0 || m_image->layout.disc.empty() ||
      m_image->mem1.size() != MEM1_BYTES || m_image->mem2.size() != MEM2_BYTES)
    return;
  const auto& disc = m_image->layout.disc;
  const auto header = fmt::format("ORD1/{}/{}/{}:{}/{}:{}/{}:{}/{}/{}/", frame, BLOCK_BYTES,
                                  build.size(), build, disc.size(), disc, profile.size(), profile,
                                  MEM1_BYTES, MEM2_BYTES);
  mbedtls_sha256_context ctx;
  mbedtls_sha256_init(&ctx);
  std::array<u8, 32> digest{};
  const bool ok = mbedtls_sha256_starts_ret(&ctx, 0) == 0 &&
                  mbedtls_sha256_update_ret(&ctx, reinterpret_cast<const u8*>(header.data()),
                                            header.size()) == 0 &&
                  mbedtls_sha256_update_ret(&ctx, m_image->mem1.data(), MEM1_BYTES) == 0 &&
                  mbedtls_sha256_update_ret(&ctx, m_image->mem2.data(), MEM2_BYTES) == 0 &&
                  mbedtls_sha256_finish_ret(&ctx, digest.data()) == 0;
  mbedtls_sha256_free(&ctx);
  if (ok)
    for (const u8 byte : digest)
      m_digest += fmt::format("{:02x}", byte);
}

namespace
{
// ORD1 is one zstd frame: magic, local origin digest, ordinary sanitized prefix,
// two fixed bitmaps, MEM1 then MEM2 literals in ascending order, full L1 and a checksum.
// Both backing sizes are exact multiples of eight blocks: no spare bits.
constexpr std::string_view DELTA_MAGIC = "ORD1";
constexpr size_t MAP1 = MEM1_BYTES / BLOCK_BYTES / 8;
constexpr size_t MAP2 = MEM2_BYTES / BLOCK_BYTES / 8;
static_assert(MAP1 * 8 * BLOCK_BYTES == MEM1_BYTES && MAP2 * 8 * BLOCK_BYTES == MEM2_BYTES);

void AppendBlocks(std::vector<u8>& raw, size_t map, const std::vector<u8>& ram,
                  const std::vector<u8>& base)
{
  for (size_t offset = 0; offset < ram.size(); offset += BLOCK_BYTES)
  {
    if (std::memcmp(ram.data() + offset, base.data() + offset, BLOCK_BYTES) == 0)
      continue;
    const size_t block = offset / BLOCK_BYTES;
    raw[map + block / 8] |= static_cast<u8>(1u << (block % 8));
    raw.insert(raw.end(), ram.data() + offset, ram.data() + offset + BLOCK_BYTES);
  }
}

bool ReadBlocks(Reader& r, const std::vector<u8>& map, const std::vector<u8>& base,
                std::vector<u8>& ram)
{
  ram = base;
  for (size_t block = 0; block < map.size() * 8; ++block)
  {
    if ((map[block / 8] & (1u << (block % 8))) &&
        !r.Bytes(ram.data() + block * BLOCK_BYTES, BLOCK_BYTES))
      return false;
  }
  return true;
}

std::vector<u8> CompressState(const std::vector<u8>& raw)
{
  if (StateTransfer::Stop())
    return {};
  std::vector<u8> packed(std::min(MAX_STATE_PACKED, ZSTD_compressBound(raw.size())));
  const size_t size = ZSTD_compress(packed.data(), packed.size(), raw.data(), raw.size(), LEVEL);
  if (ZSTD_isError(size))
    return {};
  packed.resize(size);
  return packed;
}
}  // namespace

std::vector<u8> PackJoinState(const Rollback::MachineImage& image, const JoinStateOrigin* origin)
{
  const std::string build = StateBuild();
  if (build.empty() || !image.nand || image.network || !CheckLayout(image) ||
      image.mem1.size() != MEM1_BYTES || image.mem2.size() != MEM2_BYTES ||
      image.l1_cache.size() != L1_BYTES || image.video.empty() || image.video.size() > MAX_DEVICE)
    return {};
  Writer w;
  w.Bytes(build.data(), build.size());
  w.U32(static_cast<u32>(image.layout.disc.size()));
  w.Bytes(image.layout.disc.data(), image.layout.disc.size());
  w.U64(image.nand);
  w.U32(image.layout.count);
  auto devices = image.state;
  for (u32 i = 0; i < image.layout.count; ++i)
  {
    const auto& span = image.layout.spans[i];
    w.U32(static_cast<u32>(span.field));
    w.U32(span.offset);
    w.U32(span.size);
    if (span.field == Field::Local || span.field == Field::Inactive)
      std::fill_n(devices.begin() + span.offset, span.size, 0);
  }
  w.Blob(devices);
  w.Blob(image.video);
  const size_t full_size = w.out.size() + MEMORY_BYTES;
  if (full_size > MAX_JOIN_RAW || StateTransfer::Stop())
    return {};

  // The replay can be ready just one second after capture. Never hold a usable
  // encoding for a second compression pass while the PUT has no progress.
  if (origin && !origin->Digest().empty() && origin->Image().layout.disc == image.layout.disc)
  {
    Writer delta;
    auto& raw = delta.out;
    raw.reserve(full_size + MAP1 + MAP2 + 128);
    delta.Bytes(DELTA_MAGIC.data(), DELTA_MAGIC.size());
    delta.Bytes(origin->Digest().data(), origin->Digest().size());
    delta.Bytes(w.out.data(), w.out.size());
    delta.U32(MAP1);
    delta.U32(MAP2);
    const size_t maps = raw.size();
    raw.resize(maps + MAP1 + MAP2);
    AppendBlocks(raw, maps, image.mem1, origin->Image().mem1);
    AppendBlocks(raw, maps + MAP1, image.mem2, origin->Image().mem2);
    // Dense maps can cost more than the bytes omitted. Decide before compression.
    if (raw.size() + L1_BYTES + sizeof(u64) < full_size)
    {
      raw.insert(raw.end(), image.l1_cache.begin(), image.l1_cache.end());
      const u64 checksum = XXH3_64bits(raw.data(), raw.size());
      raw.insert(raw.end(), reinterpret_cast<const u8*>(&checksum),
                 reinterpret_cast<const u8*>(&checksum) + sizeof(checksum));
      auto packed = CompressState(raw);
      if (!packed.empty())
        return packed;
    }
    // No usable delta. Only rebuild full while the same ballot and budget survive.
    if (StateTransfer::Stop())
      return {};
  }
  w.out.reserve(full_size);
  for (const auto* part : {&image.mem1, &image.mem2, &image.l1_cache})
    w.out.insert(w.out.end(), part->begin(), part->end());
  return CompressState(w.out);
}

std::optional<Rollback::MachineImage> UnpackJoinState(const std::vector<u8>& packed,
                                                      const JoinStateOrigin* origin)
{
  const std::string build = StateBuild();
  if (build.empty() || packed.empty() || packed.size() > MAX_STATE_PACKED ||
      ZSTD_findFrameCompressedSize(packed.data(), packed.size()) != packed.size())
    return std::nullopt;
  const auto size = ZSTD_getFrameContentSize(packed.data(), packed.size());
  if (size <= L1_BYTES + build.size() || size > MAX_JOIN_RAW)
    return std::nullopt;
  std::vector<u8> raw(static_cast<size_t>(size));
  if (ZSTD_decompress(raw.data(), raw.size(), packed.data(), packed.size()) != raw.size())
    return std::nullopt;
  Reader r(raw);
  const bool delta = std::memcmp(raw.data(), DELTA_MAGIC.data(), DELTA_MAGIC.size()) == 0;
  if (delta)
  {
    std::array<u8, DELTA_MAGIC.size()> magic;
    std::string digest(64, ' ');
    if (!origin || !r.Bytes(magic.data(), magic.size()) || !r.Bytes(digest.data(), digest.size()) ||
        digest != origin->Digest())
      return std::nullopt;
  }
  else if (size <= MEMORY_BYTES + build.size())
    return std::nullopt;
  Rollback::MachineImage image;
  auto& layout = image.layout;
  image.header.resize(build.size());
  u32 len;
  if (!r.Bytes(image.header.data(), build.size()) || image.header != build ||
      !r.U32(&len) || !len || len > 40)
    return std::nullopt;
  layout.disc.resize(len);
  if (!r.Bytes(layout.disc.data(), len) || !r.U64(&image.nand) || !image.nand ||
      !r.U32(&layout.count) || layout.count > layout.spans.size())
    return std::nullopt;
  image.header += layout.disc;
  for (u32 i = 0; i < layout.count; ++i)
  {
    auto& span = layout.spans[i];
    u32 field;
    if (!r.U32(&field) || !r.U32(&span.offset) || !r.U32(&span.size))
      return std::nullopt;
    span.field = static_cast<Field>(field);
  }
  image.network = true;
  layout.synthetic = true;
  if (!r.Blob(&image.state, MAX_DEVICE) || !r.Blob(&image.video, MAX_DEVICE) ||
      image.video.empty() || !CheckLayout(image))
    return std::nullopt;
  if (delta)
  {
    const auto& base = origin->Image();
    u32 map1, map2;
    std::vector<u8> first(MAP1), second(MAP2);
    if (layout.disc != base.layout.disc || !r.U32(&map1) || map1 != MAP1 ||
        !r.U32(&map2) || map2 != MAP2 || !r.Bytes(first.data(), MAP1) ||
        !r.Bytes(second.data(), MAP2) || !ReadBlocks(r, first, base.mem1, image.mem1) ||
        !ReadBlocks(r, second, base.mem2, image.mem2))
      return std::nullopt;
  }
  else
  {
    image.mem1.resize(MEM1_BYTES);
    image.mem2.resize(MEM2_BYTES);
    if (!r.Bytes(image.mem1.data(), MEM1_BYTES) || !r.Bytes(image.mem2.data(), MEM2_BYTES))
      return std::nullopt;
  }
  image.l1_cache.resize(L1_BYTES);
  if (!r.Bytes(image.l1_cache.data(), L1_BYTES))
    return std::nullopt;
  u64 checksum;
  if (delta && (!r.U64(&checksum) ||
                checksum != XXH3_64bits(raw.data(), raw.size() - sizeof(checksum))))
    return std::nullopt;
  if (!r.AtEnd())
    return std::nullopt;
  return image;
}

std::string KeyframeHash(const std::vector<u8>& blob)
{
  return fmt::format("{:016x}", XXH3_64bits(blob.data(), blob.size()));
}

bool OpenKeyframe(const KeyframeInfo& info, std::vector<u8> blob, int* frame, ReplayArchive* replay,
                  std::string* error)
{
  if (blob.size() != info.size || KeyframeHash(blob) != info.hash ||
      !DecryptKeyframe(info.frame, info.key, &blob))
  {
    *error = "the keyframe arrived damaged";
    return false;
  }
  if (!UnpackKeyframe(blob, frame, replay) || *frame != info.frame)
  {
    *error = "the keyframe doesn't unpack";
    return false;
  }
  return true;
}

namespace
{
// LastRefusal, per thread: the job and the download threads each read their own.
thread_local std::string t_last_refusal;

bool ValidStoredObject(const KeyframeInfo& info)
{
  return (ValidReplayId(info.id) && info.size <= MAX_KEYFRAME_BYTES) ||
         (ValidStateId(info.id) && info.size <= MAX_STATE_WIRE);
}

// A folder shared by two Orcas on one machine (tests): the host writes <id>.okf, the joiner reads
// it.
class LocalKeyframeStore final : public KeyframeStore
{
public:
  explicit LocalKeyframeStore(std::string dir) : m_dir(std::move(dir))
  {
    File::CreateFullPath(m_dir + "/");
    m_state_support->status = StateStoreSupport::Available;
  }
  bool Put(const KeyframeInfo& info, const std::vector<u8>& data, std::string* error) override
  {
    if (!ValidStoredObject(info) || data.size() != info.size)
    {
      *error = "invalid replay offer";
      return false;
    }
    const std::string path = Path(info.id);
    const std::string temp = path + ".part";
    File::IOFile file(temp, "wb");
    if (!file || !file.WriteBytes(data.data(), data.size()) || !file.Close() ||
        !File::Rename(temp, path))
    {
      *error = "could not write " + path;
      return false;
    }
    return true;
  }
  std::optional<std::vector<u8>> Get(const KeyframeInfo& info,
                                     const std::function<bool(u64, u64)>& progress,
                                     std::string* error) override
  {
    if (!ValidStoredObject(info) || info.size == 0)
    {
      *error = "invalid replay offer";
      return std::nullopt;
    }
    File::IOFile file(Path(info.id), "rb");
    if (!file || file.GetSize() != info.size)
    {
      *error = "no keyframe " + info.id;
      return std::nullopt;
    }
    std::vector<u8> data(info.size);
    constexpr u64 CHUNK = 4 << 20;
    for (u64 done = 0; done < info.size;)
    {
      const u64 n = std::min(CHUNK, info.size - done);
      if (!file.ReadBytes(data.data() + done, n))
      {
        *error = "could not read keyframe " + info.id;
        return std::nullopt;
      }
      done += n;
      if (!progress(done, info.size))
      {
        *error = "cancelled";
        return std::nullopt;
      }
    }
    return data;
  }
  void Delete(const std::string& id) override
  {
    if ((ValidReplayId(id) || ValidStateId(id)) &&
        Orca::GetEnv("ORCA_TEST_KEEP_KEYFRAMES") != "1")
      File::Delete(Path(id));
  }

private:
  std::string Path(const std::string& id) const { return m_dir + "/" + id + ".okf"; }
  std::string m_dir;
};

// YouGame's keyframe endpoint: PUT, GET and DELETE on <store_url>/<id> with "Authorization: Ticket
// <room ticket>". A 401 with code "ticket", or a 403 "signed_out" (the player may have signed in
// since), retries with a new ticket; network errors, 429 and 5xx retry with backoff; other refusals
// are final. A 409 "exists" on PUT means an earlier attempt landed but its reply was lost.
class HttpKeyframeStore final : public KeyframeStore
{
public:
  explicit HttpKeyframeStore(TicketSource tickets) : m_tickets(std::move(tickets)) {}
  ~HttpKeyframeStore() override
  {
    std::lock_guard lock(m_deletes_mutex);
    for (std::thread& t : m_deletes)
      t.join();
  }

  void ProbeStateSupport() override
  {
    StateTransfer budget(StateTransfer::Clock::now(), StateTransfer::PROBE_LIMIT,
                         [this] { return !m_cancel; });
    std::string error;
    WithRetries(&error, [&](const std::string& ticket, const std::string& base, Result* result) {
      if (CheckStateSupport(ticket, base, result))
        result->status = 200;
    }, Operation::StatePut);
  }

  bool Put(const KeyframeInfo& info, const std::vector<u8>& data, std::string* error) override
  {
    t_last_refusal.clear();
    if (!ValidStoredObject(info) || data.size() != info.size)
    {
      *error = "invalid replay offer";
      return false;
    }
    const bool state = ValidStateId(info.id);
    if (state && !CanPutState())
    {
      t_last_refusal = StateSupport() == StateStoreSupport::TooBig ? "too_big" : "store_unsupported";
      *error = t_last_refusal;
      return false;
    }
    return WithRetries(error, [&](const std::string& ticket, const std::string& base,
                                  Result* result) {
      if (state && !CheckStateSupport(ticket, base, result))
        return;
      *result = Request("PUT", base + "/" + info.id,
                        {"Authorization: Ticket " + ticket,
                         "Content-Type: application/octet-stream",
                         fmt::format("X-Orca-Frame: {}", info.frame), "X-Orca-Hash: " + info.hash},
                        &data, nullptr, nullptr, &m_cancel, MAX_KEYFRAME_BYTES, state);
      if (state && (result->status == 401 || result->status == 403))
      {
        // Even a renewal returning identical bytes must prove itself before a resend.
        std::lock_guard lock(m_state_support->mutex);
        m_state_support->status = StateStoreSupport::Unknown;
      }
      if (result->status == 409 && result->code == "exists")
        result->status = 200;
    }, state ? Operation::StatePut : Operation::Replay);
  }

  std::optional<std::vector<u8>> Get(const KeyframeInfo& info,
                                     const std::function<bool(u64, u64)>& progress,
                                     std::string* error) override
  {
    if (!ValidStoredObject(info) || info.size == 0)
    {
      *error = fmt::format("a keyframe of {} bytes", info.size);
      return std::nullopt;
    }
    std::vector<u8> body;
    const bool ok = WithRetries(error, [&](const std::string& ticket, const std::string& base,
                                           Result* result) {
      body.clear();
      body.reserve(info.size);
      *result = Request("GET", base + "/" + info.id, {"Authorization: Ticket " + ticket}, nullptr,
                        &body, [&](u64 done, u64) { return progress(done, info.size); }, &m_cancel,
                        info.size);
    }, ValidStateId(info.id) ? Operation::StateGet : Operation::Replay);
    if (!ok)
      return std::nullopt;
    if (body.size() != info.size)
    {
      *error = fmt::format("the keyframe arrived with {} bytes of {}", body.size(), info.size);
      return std::nullopt;
    }
    return body;
  }

  void Delete(const std::string& id) override
  {
    if (Common::OfflineReplay() || (!ValidReplayId(id) && !ValidStateId(id)))
      return;
    // Best effort, off the caller's thread (the CPU thread calls this right after a load); the
    // site's cleanup catches anything missed. Copy the ticket now, since the room may be gone when
    // the thread runs.
    std::string ticket, base, error;
    if (!m_tickets || !m_tickets(false, &ticket, &base, &error))
    {
      WARN_LOG_FMT(NETPLAY, "Orca keyframe: can't delete {}: {}", id, error);
      return;
    }
    std::lock_guard lock(m_deletes_mutex);
    m_deletes.emplace_back([ticket, base, id] {
      for (int attempt = 0; attempt < 3; ++attempt)
      {
        const Result result = Request("DELETE", base + "/" + id, {"Authorization: Ticket " + ticket},
                                      nullptr, nullptr, nullptr, nullptr);
        if ((result.status >= 200 && result.status < 300) || result.status == 404)
          return;
        if (result.status != 0 && result.status != 429 && result.status < 500)
        {
          WARN_LOG_FMT(NETPLAY, "Orca keyframe: deleting {} refused (HTTP {})", id, result.status);
          return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500 << attempt));
      }
    });
  }

private:
  void Cancel() override { m_cancel = true; }

  struct Result
  {
    long status = 0;  // 0: no HTTP response
    std::string error;
    std::string code;  // YouGame's {"code"} in a refusal
    bool final = false;  // not worth retrying
  };

  static std::string StoreOrigin(const std::string& base)
  {
    const auto scheme = base.find("://");
    return scheme == std::string::npos ? base : base.substr(0, base.find('/', scheme + 3));
  }

  // Only the host's state worker writes this cache. Never hold its mutex
  // over I/O or retain the ticket. A renewed ticket must pass its own GET.
  bool CheckStateSupport(const std::string& ticket, const std::string& base, Result* result)
  {
    const auto digest = Mod::Sha256Hex(ticket);
    {
      std::lock_guard lock(m_state_support->mutex);
      // A size refusal belongs to this origin for the room's whole lifetime.
      if (m_state_support->refused_origins.contains(StoreOrigin(base)))
      {
        m_state_support->status = StateStoreSupport::TooBig;
        result->final = true;
        return false;
      }
      if (m_state_support->base == base && m_state_support->ticket_digest == digest &&
          m_state_support->status != StateStoreSupport::TooBig &&
          m_state_support->status != StateStoreSupport::Unknown)
      {
        const bool available = m_state_support->status == StateStoreSupport::Available;
        NOTICE_LOG_FMT(NETPLAY, "Drop-in state HTTP probe ms=0 status=cached available={}", available);
        result->final = !available;
        return available;
      }
      m_state_support->base = base;
      m_state_support->ticket_digest = digest;
      m_state_support->status = StateStoreSupport::Unknown;
    }

    // Frame zero never has a checkpoint. Only a recognized, absent object
    // authorizes sending a body. An unexpected 2xx is not a successful PUT.
    *result = Request("GET", base + "/state-0-00000000", {"Authorization: Ticket " + ticket},
                      nullptr, nullptr, nullptr);
    if (result->status != 404 || result->code != "gone" || StateTransfer::Stop())
    {
      if (result->status >= 200 && result->status < 300)
        result->status = 409;
      // A live probe gets one window, not four timeouts plus backoff.
      // WithRetries still handles a coded auth refusal before this flag.
      if (StateTransfer::Deadline())
        result->final = true;
      return false;
    }
    std::lock_guard lock(m_state_support->mutex);
    m_state_support->status = StateStoreSupport::Available;
    return true;
  }

  enum class Operation { Replay, StatePut, StateGet };
  static constexpr int ATTEMPTS = 4;

  bool WithRetries(std::string* error,
                   const std::function<void(const std::string&, const std::string&, Result*)>& op,
                   Operation operation)
  {
    if (Common::OfflineReplay())
    {
      *error = "network off for file replay";
      return false;
    }
    t_last_refusal.clear();
    bool fresh = false;
    bool refreshed = false;
    for (int attempt = 0; attempt < ATTEMPTS; ++attempt)
    {
      if (attempt > 0 && !fresh)
      {
        const auto until =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(500 << (attempt - 1));
        while (!m_cancel && !StateTransfer::Stop() && std::chrono::steady_clock::now() < until)
          std::this_thread::sleep_for(std::chrono::milliseconds(20));
      }
      if (m_cancel || StateTransfer::Stop())
      {
        *error = "cancelled";
        return false;
      }
      std::string ticket, base, ticket_error;
      if (!m_tickets || !m_tickets(fresh, &ticket, &base, &ticket_error))
      {
        *error = "no ticket: " + ticket_error;
        return false;
      }
      if (StateTransfer::Stop())
        return false;
      refreshed |= fresh;
      Result result;
      op(ticket, base, &result);
      // Remember a size refusal even if replay won while the response was arriving.
      if (StateTransfer::Stop() && !(operation == Operation::StatePut && result.status == 413))
        return false;
      if (result.status >= 200 && result.status < 300)
      {
        error->clear();
        return true;
      }
      StateTransfer::BeginAttempt();  // Discard progress before any backoff or renewal.
      *error = result.status ? fmt::format("HTTP {}{}{}", result.status,
                                           result.error.empty() ? "" : ": ", result.error) :
                               result.error;
      // Expired or unknown ticket, or one minted before the player signed in: retry once with a
      // new one.
      const bool auth = (result.status == 401 && result.code == "ticket") ||
                        (result.status == 403 && result.code == "signed_out");
      if (auth && !fresh && (operation == Operation::Replay || !refreshed))
      {
        // On the last attempt, fall out with an empty refusal. A new capture
        // can still succeed, and waiting peers must stay in the queue.
        fresh = true;
        continue;
      }
      if (operation == Operation::StatePut &&
          (result.status == 413 || (result.status == 404 && result.code == "bad_id") ||
           (auth && refreshed)))
      {
        const bool large = result.status == 413;
        {
          std::lock_guard lock(m_state_support->mutex);
          if (large)
            m_state_support->refused_origins.insert(StoreOrigin(base));
          m_state_support->status = large ? StateStoreSupport::TooBig : StateStoreSupport::Unsupported;
        }
        t_last_refusal = large ? "too_big" : "store_unsupported";
        NOTICE_LOG_FMT(NETPLAY, "Drop-in state replay fallback status={} reason={}",
                       result.status, t_last_refusal);
        return false;
      }
      fresh = false;
      // A live checkpoint loses immediately on transport or HTTP failure.
      // Replay keeps its retries. A coded auth renewal above is still allowed.
      const bool retry = !StateTransfer::Tracking() && !result.final &&
                         (result.status == 0 || result.status == 429 || result.status >= 500);
      if (!retry)
      {
        // Only YouGame's own refusals carry a code; a bare 4xx (an edge page) may pass next time.
        if (result.status >= 400 && result.status < 500 && result.status != 429)
          t_last_refusal = result.code;
        return false;
      }
      WARN_LOG_FMT(NETPLAY, "Orca keyframe: {}; trying again", *error);
    }
    return false;
  }

  struct Transfer
  {
    CURL* curl = nullptr;
    const std::vector<u8>* upload = nullptr;
    size_t sent = 0;
    bool may_send = true;
    std::vector<u8>* download = nullptr;
    std::vector<u8>* error_body = nullptr;
    u64 limit = 0;
    std::function<bool(u64, u64)> progress;
    const std::atomic<bool>* cancel = nullptr;
  };

  static int OnProgress(void* user, curl_off_t, curl_off_t, curl_off_t, curl_off_t sent)
  {
    const auto* t = static_cast<Transfer*>(user);
    if (t->cancel && t->cancel->load())
      return 1;
    // Probe and refusal bodies do not count as checkpoint progress.
    const u64 bytes = t->upload ? static_cast<u64>(sent) : (t->download ? t->download->size() : 0);
    return StateTransfer::Advance(bytes) ? 0 : 1;
  }

  static size_t OnStateHeader(char* data, size_t size, size_t count, void* user)
  {
    auto* t = static_cast<Transfer*>(user);
    if (std::string_view(data, size * count).starts_with("HTTP/"))
    {
      long status = 0;
      curl_easy_getinfo(t->curl, CURLINFO_RESPONSE_CODE, &status);
      if (status == 417)
        return 0;  // Otherwise curl automatically retries without Expect.
      if (status == 100 || status >= 200)
        t->may_send = status == 100;
    }
    return size * count;
  }

  static size_t OnRead(char* buffer, size_t size, size_t count, void* user)
  {
    auto* t = static_cast<Transfer*>(user);
    if (!t->may_send || StateTransfer::Stop())
      return CURL_READFUNC_ABORT;
    const size_t n = std::min(size * count, t->upload->size() - t->sent);
    std::memcpy(buffer, t->upload->data() + t->sent, n);
    t->sent += n;
    return n;
  }

  static size_t OnWrite(char* data, size_t size, size_t count, void* user)
  {
    try
    {
      auto* t = static_cast<Transfer*>(user);
      const size_t n = size * count;
      // A refusal's body is YouGame's {error, code}, not the keyframe.
      long status = 0;
      curl_easy_getinfo(t->curl, CURLINFO_RESPONSE_CODE, &status);
      if (status < 200 || status >= 300 || !t->download)
      {
        if (t->error_body->size() + n > 64 * 1024)
          return 0;
        t->error_body->insert(t->error_body->end(), data, data + n);
        return n;
    }
    if (t->download->size() + n > t->limit)
      return 0;  // abort: larger than any keyframe
    t->download->insert(t->download->end(), data, data + n);
    if (t->progress && !t->progress(t->download->size(), 0))
      return 0;
    return n;
    }
    catch (const std::exception&)
    {
      return 0;
    }
  }

  Result Request(const char* method, const std::string& url,
                 const std::vector<std::string>& headers, const std::vector<u8>* upload,
                 std::vector<u8>* download, std::function<bool(u64, u64)> progress) const
  {
    return Request(method, url, headers, upload, download, std::move(progress), &m_cancel);
  }

  static Result Request(const char* method, const std::string& url,
                        const std::vector<std::string>& headers, const std::vector<u8>* upload,
                        std::vector<u8>* download, std::function<bool(u64, u64)> progress,
                        const std::atomic<bool>* cancel, u64 limit = MAX_KEYFRAME_BYTES,
                        bool state_put = false)
  {
    Result result;
    if (Common::OfflineReplay())
    {
      result.error = "network off for file replay";
      result.final = true;
      return result;
    }
    CURL* curl = curl_easy_init();
    if (!curl)
    {
      result.error = "no HTTP client";
      return result;
    }
    curl_slist* list = nullptr;
    for (const std::string& h : headers)
      list = curl_slist_append(list, h.c_str());
    Transfer t;
    if (state_put)
    {
      // HTTP/2 can stream the body immediately. On HTTP/1.1 keep curl's
      // one-second Expect fallback beyond the entire checkpoint deadline.
      t.may_send = false;
      curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, &OnStateHeader);
      curl_easy_setopt(curl, CURLOPT_HEADERDATA, &t);
      list = curl_slist_append(list, "Expect: 100-continue");
      curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, static_cast<long>(CURL_HTTP_VERSION_1_1));
      curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, static_cast<long>(StateTransfer::MAX_TOTAL.count()));
      curl_easy_setopt(curl, CURLOPT_EXPECT_100_TIMEOUT_MS,
                       static_cast<long>(StateTransfer::MAX_TOTAL.count() + 1000));
    }
    std::vector<u8> error_body;
    t.curl = curl;
    t.upload = upload;
    t.download = download;
    t.error_body = &error_body;
    t.limit = limit;
    t.progress = std::move(progress);
    t.cancel = cancel;
    Common::ConfigureCurlTLS(curl);
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, &OnProgress);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &t);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, list);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 10000L);
    const bool probe = !upload && !download && std::string_view(method) == "GET";
    const auto remaining = StateTransfer::RemainingMs();
    if (probe)
    {
      const long cap = static_cast<long>(StateTransfer::PROBE_LIMIT.count());
      curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, remaining ? std::min(cap, remaining) : cap);
    }
    else if (remaining)
      curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, remaining);
    else if (std::string_view(method) == "DELETE")
      curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 10000L);
    // A transfer may take minutes on a slow link, but must not stall for 20 s.
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 20L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &OnWrite);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &t);
    if (std::string_view(method) == "PUT")
    {
      curl_easy_setopt(curl, CURLOPT_UPLOAD, 1L);
      curl_easy_setopt(curl, CURLOPT_READFUNCTION, &OnRead);
      curl_easy_setopt(curl, CURLOPT_READDATA, &t);
      curl_easy_setopt(curl, CURLOPT_INFILESIZE_LARGE,
                       static_cast<curl_off_t>(upload ? upload->size() : 0));
    }
    else if (std::string_view(method) != "GET")
    {
      curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method);
    }
    StateTransfer::BeginAttempt();
    const CURLcode code = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &result.status);
    curl_off_t bytes = 0;
    curl_off_t us = 0;
    if (StateTransfer::Deadline())
    {
      curl_easy_getinfo(curl, upload ? CURLINFO_SIZE_UPLOAD_T : CURLINFO_SIZE_DOWNLOAD_T, &bytes);
      curl_easy_getinfo(curl, CURLINFO_TOTAL_TIME_T, &us);
    }
    curl_slist_free_all(list);
    curl_easy_cleanup(curl);
    if (code != CURLE_OK)
    {
      result.error = curl_easy_strerror(code);
      // Aborts (the player gave up, emulation stopping, an oversized body) are not worth retrying.
      result.final = code == CURLE_WRITE_ERROR || code == CURLE_ABORTED_BY_CALLBACK ||
                     (cancel && cancel->load());
      if (result.status >= 200 && result.status < 300)
        result.status = 0;
    }
    else if (!(result.status >= 200 && result.status < 300) && !error_body.empty())
    {
      // YouGame's refusals are {"error": "...", "code": "..."}.
      picojson::value json;
      const std::string text(error_body.begin(), error_body.end());
      if (Json::ParseJson(text, &json) && json.is<picojson::object>())
      {
        const auto& o = json.get<picojson::object>();
        if (const auto it = o.find("error"); it != o.end() && it->second.is<std::string>())
          result.error = it->second.get<std::string>().substr(0, 200);
        if (const auto it = o.find("code"); it != o.end() && it->second.is<std::string>())
          result.code = it->second.get<std::string>().substr(0, 32);
      }
    }
    if (StateTransfer::Deadline())
    {
      const bool safe_code =
          !result.code.empty() && result.code.find_first_not_of("abcdefghijklmnopqrstuvwxyz_0123456789") ==
                                      std::string::npos;
      NOTICE_LOG_FMT(NETPLAY, "Drop-in state HTTP {} bytes={} ms={:.1f} MB/s={:.2f} status={} "
                     "curl={} remaining_ms={} code={} response_ms={}", probe ? "probe" : method, bytes, us / 1000.0,
                     us > 0 ? static_cast<double>(bytes) / us : 0.0, result.status,
                     static_cast<int>(code), StateTransfer::RemainingMs(),
                     safe_code ? result.code : "-", StateTransfer::ResponseMs());
    }
    return result;
  }

  TicketSource m_tickets;
  std::atomic<bool> m_cancel{false};
  std::mutex m_deletes_mutex;
  std::vector<std::thread> m_deletes;
};
}  // namespace

std::unique_ptr<KeyframeStore> MakeHttpKeyframeStore(TicketSource tickets)
{
  return std::make_unique<HttpKeyframeStore>(std::move(tickets));
}

std::unique_ptr<KeyframeStore> MakeKeyframeStore(TicketSource tickets)
{
  const std::string dir = Orca::GetEnv("ORCA_TEST_KEYFRAME_DIR");
  if (!dir.empty())
    return std::make_unique<LocalKeyframeStore>(dir);
  return MakeHttpKeyframeStore(std::move(tickets));
}

std::string LastRefusal()
{
  return t_last_refusal;
}
}  // namespace Orca::Net
