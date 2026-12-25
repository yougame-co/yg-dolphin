#pragma once
#include "policy.hpp"

namespace yglink {
// The local IPv4 the OS would use to reach `destination`. False when there is no route.
bool routed_ipv4(const Ipv4& destination, Ipv4* out);
// Whether `address` belongs to a VPN, tunnel, point-to-point or virtual adapter (or to no adapter
// this side can see): such an address is never offered.
bool virtual_interface(const Ipv4& address);
}  // namespace yglink
