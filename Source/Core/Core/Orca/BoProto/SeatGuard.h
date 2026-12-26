// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// The bo backend's own stop for agents in a LIVE build (a technical stop, not
// just rules): an agent or test seat (Orca::AgentSeat) reaches only what a build without
// ORCA_BO_LIVE may reach (BoAllowlist.h: this machine, the local network, a stand-in on the
// tailnet), never Brawl Online's live servers or players. Everyone else is unaffected.

#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string_view>

#include "Core/Orca/BoAllowlist.h"

namespace Orca::BoProto
{
inline constexpr std::string_view AGENT_SEAT_REFUSED =
    "BO protocol: agent seat, live servers refused";

// A server named by host, "host:port" or URL. An empty host connects to nothing, so it passes.
inline bool LiveHostAllowed(bool agent_seat, std::string_view host_or_url)
{
  return !agent_seat || BoNet::HostOfUrl(host_or_url).empty() ||
         BoNet::IsLocalOrLanHost(host_or_url);
}

// A peer's IPv4 address as the socket holds it (network byte order).
inline bool LivePeerAllowed(bool agent_seat, std::uint32_t address_network_order)
{
  return !agent_seat || BoNet::IsLocalOrLanIPv4(address_network_order);
}

// The refusal, as BoMode's for her hosts by name: one plain line on stderr (the app's report
// carries stderr, never dolphin.log) and exit 3, before anything reaches her servers.
[[noreturn]] inline void ExitAgentSeatRefused(std::string_view what)
{
  std::fprintf(stderr, "Orca: %.*s (exit 3): %.*s\n", static_cast<int>(AGENT_SEAT_REFUSED.size()),
               AGENT_SEAT_REFUSED.data(), static_cast<int>(what.size()), what.data());
  std::fflush(nullptr);
  std::_Exit(3);
}
}  // namespace Orca::BoProto
