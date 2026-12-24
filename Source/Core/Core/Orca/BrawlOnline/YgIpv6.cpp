// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// ORCA_BO_YOUGAME: the core's IPv6 probe (Online/Ipv6.h) with IPv6 off. The probe is the core's
// matchmaking server's, which this build never reaches: nothing here resolves a name, opens a
// socket or sends anything. GameBridge::Reset still calls StartDiscovery, and Online::Matchmaking
// still owns a Probe, so the header's functions are all defined, as "no IPv6".

#include "BrawlOnline/Online/Ipv6.h"

namespace Online::Ipv6
{
bool Enabled()
{
  return false;
}

void StartDiscovery()
{
}

std::optional<ENetAddress> Server(std::chrono::milliseconds)
{
  return std::nullopt;
}

std::optional<ENetAddress> LocalAddressToward(const ENetAddress&, std::string* why)
{
  if (why)
    *why = "IPv6 is off in this build";
  return std::nullopt;
}

std::optional<ENetAddress> ParseEndpoint(const std::string&)
{
  return std::nullopt;
}

std::string NewToken()
{
  return {};
}

std::string ProbeRequest(const std::string&)
{
  return {};
}

std::optional<ENetAddress> ParseProbeReply(const u8*, size_t)
{
  return std::nullopt;
}

Probe::~Probe()
{
  Close();
}

bool Probe::Open(const ENetAddress&, const ENetAddress&, const std::string&, std::string* why)
{
  if (why)
    *why = "IPv6 is off in this build";
  return false;
}

void Probe::Send()
{
}

std::optional<ENetAddress> Probe::Reply()
{
  return std::nullopt;
}

void Probe::Close()
{
  // Never opened: Open refuses.
  m_socket = ENET_SOCKET_NULL;
}
}  // namespace Online::Ipv6
