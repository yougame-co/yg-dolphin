// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "enet_inprocess.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

extern "C"
{
ENetSocket enet_native_socket_create(ENetSocketType);
int enet_native_socket_bind(ENetSocket, const ENetAddress*);
int enet_native_socket_get_address(ENetSocket, ENetAddress*);
int enet_native_socket_set_option(ENetSocket, ENetSocketOption, int);
int enet_native_socket_send(ENetSocket, const ENetAddress*, const ENetBuffer*, size_t);
int enet_native_socket_receive(ENetSocket, ENetAddress*, ENetBuffer*, size_t);
int enet_native_socket_wait(ENetSocket, enet_uint32*, enet_uint32);
void enet_native_socket_destroy(ENetSocket);
}

namespace
{
struct Datagram
{
  ENetAddress from;
  std::vector<enet_uint8> bytes;
};

struct Endpoint
{
  std::condition_variable ready;
  std::deque<Datagram> queue;
  size_t bytes = 0;
  bool wake_pending = false;
  bool closed = false;

  bool Readable() const { return wake_pending || !queue.empty(); }
};

// One lock covers port allocation, delivery and teardown. A sleeper retains its endpoint
// even if the port is closed and rebound while it sleeps.
std::mutex s_mutex;
std::map<enet_uint16, std::shared_ptr<Endpoint>> s_ports;
enet_uint16 s_next_port = 0;

// ENet creates one socket synchronously inside enet_host_create. Scope the request to
// that call on this thread, never to the whole process or to a particular IP address.
thread_local const ENetAddress* s_creating = nullptr;

// Reserve -2 through -65536 (the corresponding high values of UINT_PTR on Win64).
// Never alias ENET_SOCKET_NULL (-1), a Unix fd or a Windows kernel socket handle.
enet_uint16 Port(ENetSocket socket)
{
  if (socket >= static_cast<ENetSocket>(-65536) && socket <= static_cast<ENetSocket>(-2))
    return static_cast<enet_uint16>(~socket);
  return 0;
}

ENetSocket Open(enet_uint16 port)
{
  std::lock_guard lock(s_mutex);
  if (!port)
  {
    if (s_ports.size() == 65535)
      return ENET_SOCKET_NULL;
    do
    {
      ++s_next_port;
    } while (!s_next_port || s_ports.contains(s_next_port));
    port = s_next_port;
  }
  if (!s_ports.emplace(port, std::make_shared<Endpoint>()).second)
    return ENET_SOCKET_NULL;
  return ~static_cast<ENetSocket>(port);
}
}  // namespace

namespace ENetInProcess
{
ENetAddress Address(enet_uint16 port)
{
  return {ENET_HOST_TO_NET_32(0x7f000001), port};
}

ENetHost* CreateHost(enet_uint16 port, size_t peers, size_t channels)
{
  const auto address = Address(port);
  s_creating = &address;
  auto* host = enet_host_create(&address, peers, channels, 0, 0);
  s_creating = nullptr;
  return host;
}

ENetSocket CreateSocket(ENetAddress* bound)
{
  const auto socket = Open(0);
  *bound = Address(Port(socket));
  return socket;
}

bool IsSocket(ENetSocket socket)
{
  return Port(socket) != 0;
}

void Wakeup(ENetSocket socket)
{
  std::lock_guard lock(s_mutex);
  const auto it = s_ports.find(Port(socket));
  if (it == s_ports.end())
    return;
  // One service return drains all pending sends, even during a full receive queue.
  it->second->wake_pending = true;
  it->second->ready.notify_one();
}
}  // namespace ENetInProcess

ENetSocket enet_socket_create(ENetSocketType type)
{
  if (s_creating && type == ENET_SOCKET_TYPE_DATAGRAM)
    return Open(s_creating->port);
  return enet_native_socket_create(type);
}

int enet_socket_bind(ENetSocket socket, const ENetAddress* address)
{
  if (!Port(socket))
    return enet_native_socket_bind(socket, address);
  // Open already reserved the port atomically, before ENet could publish the host.
  return address && (!address->port || address->port == Port(socket)) ? 0 : -1;
}

int enet_socket_get_address(ENetSocket socket, ENetAddress* address)
{
  if (!Port(socket))
    return enet_native_socket_get_address(socket, address);
  *address = ENetInProcess::Address(Port(socket));
  return 0;
}

int enet_socket_set_option(ENetSocket socket, ENetSocketOption option, int value)
{
  if (!Port(socket))
    return enet_native_socket_set_option(socket, option, value);
  // Always nonblocking with a fixed receive budget, including after ENet sets its defaults.
  return 0;
}

int enet_socket_send(ENetSocket socket, const ENetAddress* address, const ENetBuffer* buffers,
                     size_t count)
{
  if (!Port(socket))
    return enet_native_socket_send(socket, address, buffers, count);
  if (!address)
    return -1;

  size_t size = 0;
  for (size_t i = 0; i < count; ++i)
  {
    if (buffers[i].dataLength > 65535 - size)
      return -1;
    size += buffers[i].dataLength;
  }

  std::lock_guard lock(s_mutex);
  if (!s_ports.contains(Port(socket)))
    return -1;
  const auto it = s_ports.find(address->port);
  if (it == s_ports.end())
    return static_cast<int>(size);  // UDP to a departed player.
  auto& dest = *it->second;
  // Bound tiny datagrams too. As with UDP, a full receive queue drops the new packet.
  if (dest.bytes + size > (1 << 22) || dest.queue.size() >= 65536)
    return static_cast<int>(size);

  auto& packet = dest.queue.emplace_back();
  packet.from = ENetInProcess::Address(Port(socket));
  packet.bytes.reserve(size);
  for (size_t i = 0; i < count; ++i)
  {
    const auto* data = static_cast<const enet_uint8*>(buffers[i].data);
    if (buffers[i].dataLength)
      packet.bytes.insert(packet.bytes.end(), data, data + buffers[i].dataLength);
  }
  dest.bytes += size;
  dest.ready.notify_one();
  return static_cast<int>(size);
}

int enet_socket_receive(ENetSocket socket, ENetAddress* address, ENetBuffer* buffers, size_t count)
{
  if (!Port(socket))
    return enet_native_socket_receive(socket, address, buffers, count);

  std::lock_guard lock(s_mutex);
  const auto it = s_ports.find(Port(socket));
  if (it == s_ports.end())
    return -1;
  auto& endpoint = *it->second;
  if (endpoint.wake_pending)
  {
    // Deliver the self-addressed zero byte expected by Common::ENet::InterceptCallback
    // before any queued datagram. Repeated wake-ups coalesce until this read.
    endpoint.wake_pending = false;
    if (address)
      *address = ENetInProcess::Address(Port(socket));
    for (size_t i = 0; i < count; ++i)
    {
      if (buffers[i].dataLength)
      {
        *static_cast<enet_uint8*>(buffers[i].data) = 0;
        return 1;
      }
    }
    return -2;
  }
  if (endpoint.queue.empty())
    return 0;
  const auto& packet = endpoint.queue.front();
  if (address)
    *address = packet.from;
  const size_t size = packet.bytes.size();
  size_t copied = 0;
  for (size_t i = 0; i < count && copied < size; ++i)
  {
    const size_t n = std::min(size - copied, buffers[i].dataLength);
    if (n)
      std::memcpy(buffers[i].data, packet.bytes.data() + copied, n);
    copied += n;
  }
  endpoint.bytes -= size;
  endpoint.queue.pop_front();
  return copied == size ? static_cast<int>(size) : -2;  // ENet drops truncated datagrams.
}

int enet_socket_wait(ENetSocket socket, enet_uint32* condition, enet_uint32 timeout)
{
  if (!Port(socket))
    return enet_native_socket_wait(socket, condition, timeout);

  std::unique_lock lock(s_mutex);
  const auto it = s_ports.find(Port(socket));
  if (it == s_ports.end())
    return -1;
  const auto endpoint = it->second;
  const auto requested = *condition;
  *condition = requested & ENET_SOCKET_WAIT_SEND;
  if (!*condition && timeout)
  {
    endpoint->ready.wait_for(lock, std::chrono::milliseconds(timeout), [&] {
      return endpoint->closed || ((requested & ENET_SOCKET_WAIT_RECEIVE) && endpoint->Readable());
    });
  }
  if (endpoint->closed)
    return -1;
  if (endpoint->Readable())
    *condition |= requested & ENET_SOCKET_WAIT_RECEIVE;
  return 0;
}

void enet_socket_destroy(ENetSocket socket)
{
  if (!Port(socket))
    return enet_native_socket_destroy(socket);

  std::lock_guard lock(s_mutex);
  const auto it = s_ports.find(Port(socket));
  if (it != s_ports.end())
  {
    it->second->closed = true;
    it->second->ready.notify_all();
    s_ports.erase(it);
  }
}
