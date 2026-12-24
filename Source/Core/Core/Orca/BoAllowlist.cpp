// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BoAllowlist.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <optional>

namespace Orca::BoNet
{
std::string HostOfUrl(std::string_view text)
{
  if (const std::size_t scheme = text.find("://"); scheme != std::string_view::npos)
    text.remove_prefix(scheme + 3);
  text = text.substr(0, text.find_first_of("/?#"));
  if (const std::size_t at = text.rfind('@'); at != std::string_view::npos)
    text.remove_prefix(at + 1);
  if (text.starts_with('['))
  {
    const std::size_t close = text.find(']');
    text = close == std::string_view::npos ? std::string_view{} : text.substr(1, close - 1);
  }
  else if (std::count(text.begin(), text.end(), ':') == 1)
  {
    text = text.substr(0, text.find(':'));
  }
  while (text.ends_with('.'))
    text.remove_suffix(1);
  std::string host(text);
  for (char& c : host)
    c = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
  return host;
}

namespace
{
// A strict dotted quad: four decimal parts 0-255, no leading '+', no empty part.
std::optional<std::array<int, 4>> ParseIPv4(std::string_view s)
{
  std::array<int, 4> parts{};
  int part = 0;
  int digits = 0;
  int value = 0;
  for (const char c : s)
  {
    if (c >= '0' && c <= '9')
    {
      value = value * 10 + (c - '0');
      if (++digits > 3 || value > 255)
        return std::nullopt;
    }
    else if (c == '.')
    {
      if (digits == 0 || part == 3)
        return std::nullopt;
      parts[part++] = value;
      digits = value = 0;
    }
    else
    {
      return std::nullopt;
    }
  }
  if (digits == 0 || part != 3)
    return std::nullopt;
  parts[3] = value;
  return parts;
}

bool LanOctets(const std::array<int, 4>& a)
{
  return a[0] == 127 || a[0] == 10 || (a[0] == 172 && a[1] >= 16 && a[1] <= 31) ||
         (a[0] == 192 && a[1] == 168) || (a[0] == 169 && a[1] == 254) ||
         (a[0] == 100 && a[1] >= 64 && a[1] <= 127);
}

// An IPv6 literal of hex digits and colons (no zone, no embedded IPv4) in ::1, fc00::/7 or
// fe80::/10.
bool IsLocalOrLanIPv6(std::string_view s)
{
  if (s.find(':') == std::string_view::npos)
    return false;
  for (const char c : s)
  {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || c == ':'))
      return false;
  }
  if (s == "::1")
    return true;
  // The first group, as written (a leading "::" means it is 0: not local).
  const std::string_view first = s.substr(0, s.find(':'));
  if (first.empty() || first.size() > 4)
    return false;
  unsigned value = 0;
  for (const char c : first)
    value = value * 16 + static_cast<unsigned>(c <= '9' ? c - '0' : c - 'a' + 10);
  return (value & 0xfe00u) == 0xfc00u || (value & 0xffc0u) == 0xfe80u;
}
}  // namespace

bool IsLocalOrLanIPv4(std::uint32_t address_network_order)
{
  std::array<unsigned char, 4> bytes{};
  std::memcpy(bytes.data(), &address_network_order, bytes.size());
  return LanOctets({bytes[0], bytes[1], bytes[2], bytes[3]});
}

bool IsLocalOrLanHost(std::string_view host_or_url)
{
  const std::string host = HostOfUrl(host_or_url);
  if (host.empty())
    return false;
  if (host == "localhost")
    return true;
  if (const auto v4 = ParseIPv4(host))
    return LanOctets(*v4);
  return IsLocalOrLanIPv6(host);
}
}  // namespace Orca::BoNet
