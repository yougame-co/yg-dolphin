// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/YouGameLink.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "Core/Omc/PeerWait.h"

namespace
{
// The section's layout, version 1 (YouGame's docs/NATIVE_NET_DIRECT.md). Little-endian.
constexpr uint32_t SLOTS = 256;
constexpr uint32_t STRIDE = 1280;
constexpr uint32_t MAX_PACKET = 1200;
constexpr uint32_t RING_SIZE = 128 + SLOTS * STRIDE;
constexpr uint32_t OUT_RING = 128;
constexpr uint32_t IN_RING = OUT_RING + RING_SIZE;
constexpr uint32_t SECTION_SIZE = IN_RING + RING_SIZE;
constexpr uint32_t CLOSED = 28;
constexpr uint32_t LINK_IDS = 32;
constexpr uint32_t LINK_STATES = 38;
constexpr int LINKS = 3;
// In a ring: what its writer has written, and what its reader has read.
constexpr uint32_t HEAD = 0;
constexpr uint32_t TAIL = 64;

uint32_t Load(const uint8_t* at)
{
  return reinterpret_cast<const std::atomic<uint32_t>*>(at)->load(std::memory_order_acquire);
}

void Store(uint8_t* at, uint32_t value)
{
  reinterpret_cast<std::atomic<uint32_t>*>(at)->store(value, std::memory_order_release);
}

uint16_t Load16(const uint8_t* at)
{
  uint16_t value;
  std::memcpy(&value, at, sizeof(value));
  return value;
}

#ifdef _WIN32
HANDLE AsHandle(uint64_t value)
{
  return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(value));
}
#else
bool IsSection(int fd)
{
  struct stat info;
  return fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_size == SECTION_SIZE &&
         fcntl(fd, F_SETFD, FD_CLOEXEC) == 0;
}

// Inherited pipes arrive blocking, and neither end may ever hold the game up.
bool IsPipe(int fd)
{
  struct stat info;
  return fstat(fd, &info) == 0 && S_ISFIFO(info.st_mode) &&
         fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) == 0 &&
         fcntl(fd, F_SETFD, FD_CLOEXEC) == 0;
}
#endif
}  // namespace

std::shared_ptr<YouGameChannel> YouGameChannel::Open(uint64_t section, uint64_t to_app,
                                                     uint64_t to_game)
{
#ifdef _WIN32
  if (section == 0 || to_app == 0 || to_game == 0)
    return nullptr;
#else
  // File descriptors the app gave this program at its start, never its own input or output.
  if (section < 3 || to_app < 3 || to_game < 3 || !IsSection(static_cast<int>(section)) ||
      !IsPipe(static_cast<int>(to_app)) || !IsPipe(static_cast<int>(to_game)))
  {
    return nullptr;
  }
  // Waking an app that has gone must fail, not end the game.
  std::signal(SIGPIPE, SIG_IGN);
#endif
  std::shared_ptr<YouGameChannel> channel(new YouGameChannel);
  channel->m_section = section;
  channel->m_to_app = to_app;
  channel->m_to_game = to_game;
#ifdef _WIN32
  channel->m_memory = static_cast<uint8_t*>(MapViewOfFile(
      AsHandle(section), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, SECTION_SIZE));
#else
  void* const mapped = mmap(nullptr, SECTION_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED,
                            static_cast<int>(section), 0);
  channel->m_memory = mapped == MAP_FAILED ? nullptr : static_cast<uint8_t*>(mapped);
#endif
  const uint8_t* const memory = channel->m_memory;
  if (!memory || std::memcmp(memory, "YGDL", 4) != 0 || Load(memory + 4) != 1 ||
      Load(memory + 8) != SLOTS || Load(memory + 12) != STRIDE || Load(memory + 16) != MAX_PACKET ||
      Load(memory + 20) != OUT_RING || Load(memory + 24) != IN_RING)
  {
    return nullptr;
  }
  channel->m_sent = Load(memory + OUT_RING + HEAD);
  channel->m_read = Load(memory + IN_RING + TAIL);
  return channel;
}

YouGameChannel::~YouGameChannel()
{
#ifdef _WIN32
  if (m_memory)
    UnmapViewOfFile(m_memory);
  CloseHandle(AsHandle(m_section));
  CloseHandle(AsHandle(m_to_app));
  CloseHandle(AsHandle(m_to_game));
#else
  if (m_memory)
    munmap(m_memory, SECTION_SIZE);
  for (const uint64_t fd : {m_section, m_to_app, m_to_game})
    close(static_cast<int>(fd));
#endif
}

YouGameChannel::State YouGameChannel::LinkState(uint16_t link) const
{
  if (Load(m_memory + CLOSED) != 0)
    return State::Closed;
  for (int i = 0; i < LINKS; ++i)
  {
    if (Load16(m_memory + LINK_IDS + 2 * i) != link)
      continue;
    const uint8_t state = m_memory[LINK_STATES + i];
    return state == 2 ? State::Up : state == 3 ? State::Closed : State::Connecting;
  }
  // Not listed yet. Whoever waits for it sets the time limit.
  return State::Connecting;
}

void YouGameChannel::Send(uint16_t link, const void* packet, size_t len)
{
  uint8_t* const ring = m_memory + OUT_RING;
  if (len == 0 || len > MAX_PACKET || m_sent - Load(ring + TAIL) >= SLOTS)
  {
    if (Omc::PeerWait::On() && len && len <= MAX_PACKET)
      Omc::PeerWait::NoteSend("ring_drop", packet, len);
    return;
  }
  uint8_t* const slot = ring + 128 + (m_sent % SLOTS) * STRIDE;
  const uint16_t header[4] = {static_cast<uint16_t>(len), link, 0, 0};
  std::memcpy(slot, header, sizeof(header));
  std::memcpy(slot + sizeof(header), packet, len);
  Store(ring + HEAD, ++m_sent);
  if (Omc::PeerWait::On())
    Omc::PeerWait::NoteSend("ring_publish", packet, len);
#ifdef _WIN32
  SetEvent(AsHandle(m_to_app));
#else
  // A full pipe already holds a wake for the app.
  const uint8_t wake = 1;
  [[maybe_unused]] const ssize_t written = write(static_cast<int>(m_to_app), &wake, sizeof(wake));
#endif
}

bool YouGameChannel::SendsDrained() const
{
  const uint8_t* const ring = m_memory + OUT_RING;
  return Load(m_memory + CLOSED) != 0 || Load(ring + TAIL) == Load(ring + HEAD);
}

size_t YouGameChannel::Read(uint16_t link, uint8_t* packet, uint32_t wait_us, bool mesh)
{
  if (mesh)
  {
    auto it = m_pending.find(link);
    if (it != m_pending.end())
    {
      auto& q = it->second;
      const size_t len = q.front().size();
      std::memcpy(packet, q.front().data(), len);
      q.pop_front();
      if (q.empty())
        m_pending.erase(it);
      return len;
    }
  }
  uint8_t* const ring = m_memory + IN_RING;
  const auto end = Clock::now() + std::chrono::microseconds(wait_us);
  while (true)
  {
    const uint32_t waiting = Load(ring + HEAD) - m_read;
    // More than the ring holds: the memory is damaged, and the app closes the channel over it.
    if (waiting != 0 && waiting <= SLOTS)
    {
      const uint8_t* const slot = ring + 128 + (m_read % SLOTS) * STRIDE;
      const size_t len = Load16(slot);
      const bool ours = Load16(slot + 2) == link && len != 0 && len <= MAX_PACKET;
      if (ours)
        std::memcpy(packet, slot + 8, len);
      else if (mesh && len && len <= MAX_PACKET)
      {
        const uint16_t other = Load16(slot + 2);
        if (LinkState(other) == State::Up &&
            (m_pending.size() < LINKS || m_pending.contains(other)))
        {
          auto& q = m_pending[other];
          if (q.size() >= SLOTS)
            q.pop_front();
          q.emplace_back(slot + 8, slot + 8 + len);
        }
      }
      Store(ring + TAIL, ++m_read);
      if (ours)
        return len;
      continue;
    }
    const auto left = std::chrono::duration_cast<std::chrono::microseconds>(end - Clock::now());
    if (left.count() <= 0)
      return 0;
#ifdef _WIN32
    WaitForSingleObject(AsHandle(m_to_game), static_cast<DWORD>((left.count() + 999) / 1000));
#else
    const int fd = static_cast<int>(m_to_game);
    fd_set pipes;
    FD_ZERO(&pipes);
    FD_SET(fd, &pipes);
    timeval timeout = {};
    timeout.tv_sec = static_cast<time_t>(left.count() / 1'000'000);
    timeout.tv_usec = static_cast<suseconds_t>(left.count() % 1'000'000);
    if (select(fd + 1, &pipes, nullptr, nullptr, &timeout) <= 0)
      continue;
    uint8_t wakes[256];
    // An ended pipe never waits again: the app's side is gone.
    if (read(fd, wakes, sizeof(wakes)) == 0)
      std::this_thread::sleep_for(std::min(left, decltype(left)(1000)));
#endif
  }
}

YouGameLink::YouGameLink(std::shared_ptr<YouGameChannel> channel, uint16_t id, bool mesh)
    : m_channel(std::move(channel)), m_id(id), m_mesh(mesh)
{
}

YouGameLinkCalls YouGameLink::Give(const std::shared_ptr<YouGameLink>& link)
{
  link->m_held = link;
  YouGameLinkCalls calls;
  calls.ctx = link.get();
  calls.send = [](void* ctx, const void* packet, size_t len) {
    auto* const self = static_cast<YouGameLink*>(ctx);
    self->m_channel->Send(self->m_id, packet, len);
  };
  calls.read = [](void* ctx, uint8_t* packet, uint32_t wait_us) {
    auto* const self = static_cast<YouGameLink*>(ctx);
    return self->m_channel->Read(self->m_id, packet, wait_us, self->m_mesh);
  };
  calls.done = [](void* ctx) {
    auto* const self = static_cast<YouGameLink*>(ctx);
    const std::shared_ptr<YouGameLink> held = std::move(self->m_held);
    self->m_finished = true;
  };
  return calls;
}
