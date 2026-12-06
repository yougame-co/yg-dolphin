// Which local address may be offered as a host candidate: the interface the OS routes the ICE
// server through, and never a VPN, tunnel or virtual adapter. No packet is sent (a UDP connect only
// asks the routing table). Addresses never leave this file except as the host candidate itself.
#include "netinfo.hpp"

#include <cstring>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <vector>
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace yglink {
bool routed_ipv4(const Ipv4& destination, Ipv4* out) {
  sockaddr_in to{};
  to.sin_family = AF_INET;
  to.sin_port = htons(3478);
  std::memcpy(&to.sin_addr, destination.data(), 4);
#ifdef _WIN32
  SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (s == INVALID_SOCKET) return false;
#else
  const int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (s < 0) return false;
#endif
  sockaddr_in local{};
  socklen_t length = sizeof local;
  const bool ok = connect(s, reinterpret_cast<const sockaddr*>(&to), sizeof to) == 0 &&
                  getsockname(s, reinterpret_cast<sockaddr*>(&local), &length) == 0 && local.sin_family == AF_INET;
#ifdef _WIN32
  closesocket(s);
#else
  close(s);
#endif
  if (ok) std::memcpy(out->data(), &local.sin_addr, 4);
  return ok;
}

bool virtual_interface(const Ipv4& address) {
#ifdef _WIN32
  ULONG size = 16 * 1024;
  std::vector<unsigned char> buffer;
  ULONG result = ERROR_BUFFER_OVERFLOW;
  for (int tries = 0; tries < 3 && result == ERROR_BUFFER_OVERFLOW; ++tries) {
    buffer.resize(size);
    result = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                  nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &size);
  }
  if (result != NO_ERROR) return true;  // unknown: never offer it
  for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()); a; a = a->Next) {
    for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
      const auto* sa = reinterpret_cast<const sockaddr_in*>(u->Address.lpSockaddr);
      if (sa->sin_family != AF_INET || std::memcmp(&sa->sin_addr, address.data(), 4) != 0) continue;
      return a->IfType == IF_TYPE_PPP || a->IfType == IF_TYPE_TUNNEL || a->IfType == IF_TYPE_PROP_VIRTUAL ||
             a->TunnelType != TUNNEL_TYPE_NONE;
    }
  }
  return true;
#else
  ifaddrs* list = nullptr;
  if (getifaddrs(&list) != 0) return true;
  bool found = false, isVirtual = true;
  static const char* const prefixes[] = {"utun", "tun", "tap", "ppp", "ipsec", "wg", "gif", "stf", "bridge",
                                         "vmnet", "vboxnet", "docker", "veth", "virbr", "zt", "tailscale"};
  for (ifaddrs* i = list; i && !found; i = i->ifa_next) {
    if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
    const auto* sa = reinterpret_cast<const sockaddr_in*>(i->ifa_addr);
    if (std::memcmp(&sa->sin_addr, address.data(), 4) != 0) continue;
    found = true;
    isVirtual = (i->ifa_flags & IFF_POINTOPOINT) != 0;
    for (const char* p : prefixes)
      if (std::strncmp(i->ifa_name, p, std::strlen(p)) == 0) isVirtual = true;
  }
  freeifaddrs(list);
  return !found || isVirtual;
#endif
}
}  // namespace yglink
