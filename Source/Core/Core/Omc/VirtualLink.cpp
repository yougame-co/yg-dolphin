// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/VirtualLink.h"

#include <cstdlib>
#include <cstring>
#include <string_view>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace Omc
{
bool VirtualLink::Enabled()
{
  const char* value = std::getenv("YG_VCLOCK");
  return value && std::string_view(value) == "1";
}

omc0_clock VirtualLink::Source() const
{
  const auto source = m_clock.Source();
  return {source.read, source.context};
}

void VirtualLink::Configure(omc0_config* config)
{
  // A test fixture confined to this loopback pair. No launcher identity or matchmaking.
  static constexpr char fixture[] = "omc virtual link";
  config->secret = fixture;
  config->secret_len = sizeof(fixture) - 1;
  config->name = "Test";
  config->equiv = "";
  config->send = Send;
  config->ctx = this;
}

void VirtualLink::Send(void* ctx, const void* data, std::size_t size)
{
  const auto* bytes = static_cast<const std::uint8_t*>(data);
  static_cast<VirtualLink*>(ctx)->m_outbound.emplace_back(bytes, bytes + size);
}

std::size_t VirtualLink::Read(void* ctx, std::uint8_t* data, std::uint32_t)
{
  auto& link = *static_cast<VirtualLink*>(ctx);
  if (link.m_next == link.m_inbound.size())
    return 0;
  const auto& packet = link.m_inbound[link.m_next++];
  std::memcpy(data, packet.data(), packet.size());
  return packet.size();
}

namespace
{
using Bytes = std::vector<std::uint8_t>;
constexpr std::uint32_t READY = 1U << 30;
constexpr std::uint32_t DONE = 1U << 31;
constexpr unsigned MAX_BYTES = 4 * 1024 * 1024;

#ifdef _WIN32
using Socket = SOCKET;
#else
using Socket = int;
#endif

bool Transfer(Socket fd, std::uint8_t* data, std::size_t size, bool writing)
{
#ifdef MSG_NOSIGNAL
  constexpr int send_flags = MSG_NOSIGNAL;
#else
  constexpr int send_flags = 0;
#endif
  while (size)
  {
#ifdef _WIN32
    auto* buffer = reinterpret_cast<char*>(data);
    const int length = static_cast<int>(size);  // Bounded by MAX_BYTES.
    const int rc = writing ? send(fd, buffer, length, send_flags) : recv(fd, buffer, length, 0);
    if (rc == SOCKET_ERROR && WSAGetLastError() == WSAEINTR)
#else
    const auto rc = writing ? send(fd, data, size, send_flags) : recv(fd, data, size, 0);
    if (rc < 0 && errno == EINTR)
#endif
      continue;
    if (rc <= 0)
      return false;
    data += rc;
    size -= rc;
  }
  return true;
}

template <typename T>
void Append(Bytes& data, T value)
{
  for (int i = sizeof(T) - 1; i >= 0; --i)
    data.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
}

template <typename T>
bool ReadNumber(Socket fd, T* value)
{
  std::uint8_t data[sizeof(T)];
  if (!Transfer(fd, data, sizeof(data), false))
    return false;
  *value = 0;
  for (auto byte : data)
    *value = (*value << 8) | byte;
  return true;
}
}  // namespace

std::unique_ptr<VirtualLink> VirtualLink::Open(unsigned port, unsigned seat, std::uint32_t rate,
                                              std::uint32_t seconds, unsigned mesh)
{
  if (!Enabled() || !port || port > 65535 || !rate || !seconds ||
      (mesh && (mesh < 2 || mesh > 4)) || seat >= (mesh ? mesh : 2))
    return nullptr;
  std::unique_ptr<VirtualLink> link(new VirtualLink(rate, seconds));
  link->m_mesh = mesh;
#ifdef _WIN32
  WSADATA data{};
  if (WSAStartup(MAKEWORD(2, 2), &data))
    return nullptr;
  const DWORD timeout = 30000;
  constexpr Socket invalid = INVALID_SOCKET;
#else
  const timeval timeout{30, 0};
  constexpr Socket invalid = -1;
#endif
  const Socket fd = link->m_fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd == invalid)
  {
#ifdef _WIN32
    WSACleanup();
#endif
    return nullptr;
  }
  const int one = 1;
  const auto option = [fd](int level, int name, const auto& value) {
    return setsockopt(fd, level, name, reinterpret_cast<const char*>(&value), sizeof(value));
  };
  if (option(SOL_SOCKET, SO_RCVTIMEO, timeout) ||
      option(SOL_SOCKET, SO_SNDTIMEO, timeout) || option(IPPROTO_TCP, TCP_NODELAY, one))
    return nullptr;
#ifdef SO_NOSIGPIPE
  if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)))
    return nullptr;
#endif
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<std::uint16_t>(port));
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)))
    return nullptr;
  Bytes hello{static_cast<std::uint8_t>(seat)};
  Append(hello, rate);
  Append(hello, seconds);
  if (!Transfer(fd, hello.data(), hello.size(), true))
    return nullptr;
  return link;
}

VirtualLink::~VirtualLink()
{
#ifdef _WIN32
  if (m_fd != INVALID_SOCKET)
  {
    closesocket(m_fd);
    WSACleanup();
  }
#else
  if (m_fd >= 0)
    close(m_fd);
#endif
}

void VirtualLink::SendTo(std::uint8_t peer, const void* data, std::size_t size)
{
  auto& packet = m_outbound.emplace_back(size + 1);
  packet[0] = peer;
  std::memcpy(packet.data() + 1, data, size);
}

std::size_t VirtualLink::ReadFrom(std::uint8_t* peer, void* data, std::size_t capacity)
{
  if (m_next == m_inbound.size())
    return 0;
  const auto& packet = m_inbound[m_next++];
  *peer = packet.front();
  if (packet.size() - 1 > capacity)
    return 0;
  std::memcpy(data, packet.data() + 1, packet.size() - 1);
  return packet.size() - 1;
}

bool VirtualLink::Step(omc0_session* session, bool done)
{
  if (m_partitioned)
    m_outbound.clear();
  const unsigned prefix = m_mesh ? 1 : 0;
  if (m_finished || m_outbound.size() > MAX_PACKETS || (m_mesh && m_next != m_inbound.size()))
    return false;
  Bytes bytes;
  Append(bytes, m_clock.Tick());
  const auto flags = (m_ready ? READY : 0) | (done ? DONE : 0);
  Append(bytes, static_cast<std::uint32_t>(m_outbound.size()) | flags);
  for (const auto& packet : m_outbound)
  {
    if (packet.empty() || packet.size() > OMC_PACKET + prefix ||
        bytes.size() + packet.size() > MAX_BYTES)
      return false;
    Append(bytes, static_cast<std::uint32_t>(packet.size()));
    bytes.insert(bytes.end(), packet.begin(), packet.end());
  }
  m_outbound.clear();
  std::uint64_t tick;
  std::uint32_t count;
  if (!Transfer(m_fd, bytes.data(), bytes.size(), true) || !ReadNumber(m_fd, &tick) ||
      !ReadNumber(m_fd, &count) || tick != m_clock.Tick() + 1)
    return false;
  const bool finished = (count & DONE) != 0;
  const bool ready = (count & READY) != 0;
  count &= ~(DONE | READY);
  if (count > MAX_PACKETS || (finished && !done) || (ready && !m_ready) || (!ready && m_both_ready))
    return false;
  m_inbound.clear();
  m_next = 0;
  std::size_t total = 0;
  for (std::uint32_t i = 0; i < count; ++i)
  {
    std::uint32_t size;
    if (!ReadNumber(m_fd, &size) || size <= prefix || size > OMC_PACKET + prefix ||
        (total += size) > MAX_BYTES)
      return false;
    auto& packet = m_inbound.emplace_back(size);
    if (!Transfer(m_fd, packet.data(), size, false) || (m_mesh && packet.front() >= m_mesh))
      return false;
  }
  if (!m_clock.Commit(tick))
    return false;
  m_both_ready = ready;
  m_finished = finished;
  if (m_mesh)
  {
    if (m_partitioned)
      m_inbound.clear();
    return true;
  }
  const omc0_link link{this, Send, Read, nullptr};
  // A poll is bounded. Drain the entire batch at this tick, even for a large burst.
  while (m_next < m_inbound.size())
    omc0_link_poll_clock(&link, session, 0, Source());
  return true;
}
}  // namespace Omc
