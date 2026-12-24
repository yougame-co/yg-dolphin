// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/Feed.h"

#include <algorithm>
#include <cstring>
#include <string_view>

#include "omc/brawl_pplus0.h"
#include "omc/hash.h"

namespace Omc
{
namespace
{
uint32_t Little(const uint8_t* p)
{
  return p[0] | (uint32_t{p[1]} << 8) | (uint32_t{p[2]} << 16) | (uint32_t{p[3]} << 24);
}

uint32_t Big(const uint8_t* p)
{
  return p[3] | (uint32_t{p[2]} << 8) | (uint32_t{p[1]} << 16) | (uint32_t{p[0]} << 24);
}
}  // namespace

bool FollowFeed::Fail(const char* why)
{
  if (m_error.empty())
    m_error = why;
  return false;
}

bool FollowFeed::Append(std::span<const uint8_t> bytes)
{
  if (m_ended || !m_error.empty())
    return Fail("data after end");
  if (bytes.size() > (8u << 20) - m_received)
    return Fail("live feed exceeds 8 MiB");
  m_received += bytes.size();
  m_pending.insert(m_pending.end(), bytes.begin(), bytes.end());
  std::span<const uint8_t> rest(m_pending);
  if (!m_header)
  {
    // Rooms writes this fixed header, including the JSON, once per live feed.
    constexpr std::string_view name = R"({"format":"file","name":"live.oml","first_frame":0})";
    if (rest.size() < 12)
      return true;
    if (std::memcmp(rest.data(), "YGRS", 4) || Little(rest.data() + 4) != 1 ||
        Little(rest.data() + 8) != name.size())
      return Fail("invalid live stream header");
    if (rest.size() < 12 + name.size())
      return true;
    if (std::memcmp(rest.data() + 12, name.data(), name.size()))
      return Fail("expected live.oml");
    rest = rest.subspan(12 + name.size());
    m_header = true;
  }
  while (rest.size() >= 32)
  {
    const auto* p = rest.data();
    const uint32_t size = Little(p + 20);
    if (std::memcmp(p, "YGRC", 4) || Little(p + 4) != m_sequence || Little(p + 8) != 1 ||
        size <= 128 || size > 65536)
      return Fail("bad live chunk or missing sequence");
    if (rest.size() < 32 + size)
      break;
    if (!Packet(rest.subspan(32, size)))
      return false;
    rest = rest.subspan(32 + size);
  }
  m_pending.erase(m_pending.begin(), m_pending.end() - rest.size());
  return true;
}

bool FollowFeed::Packet(std::span<const uint8_t> packet)
{
  // The site verifies the publisher signature and setup digest before relay.
  // Its chain commits to the unsigned packet (including the previous digest).
  const auto* p = packet.data();
  if (std::memcmp(p, "OML1", 4) || Big(p + 20) != m_sequence)
    return Fail("invalid OML1 sequence");
  if (std::memcmp(p + 4, m_prefix.data(), m_prefix.size()) ||
      (m_sequence && std::memcmp(p + 4, m_match.data(), m_match.size())))
    return Fail("wrong live match");
  if (std::memcmp(p + 32, m_previous.data(), m_previous.size()))
    return Fail("broken live packet hash chain");

  const uint32_t first = Big(p + 24);
  const uint32_t count = Big(p + 28);
  const auto payload = packet.subspan(64, packet.size() - 128);
  if (!m_sequence)
  {
    if (count || first != OMC_BPP0_START_FRAME || payload.size() <= 8)
      return Fail("invalid live start frame");
    const auto setup = payload.subspan(8);
    const auto decoded = std::make_unique<omc_bpp0_setup>();
    if (setup.size() > OMC_BPP0_MAX_SETUP ||
        omc_bpp0_setup_decode(decoded.get(), setup.data(), setup.size()) ||
        decoded->start_frame != first)
      return Fail("invalid Project+ setup");
    std::array<uint8_t, 4> ports{};
    int n = 0;
    uint8_t mask = 0;
    for (uint8_t i = 0; i < 4; ++i)
    {
      if (decoded->ports[i].state == 0)
      {
        ports[n++] = i;
        mask |= 1u << i;
      }
    }
    if (n != 2 || omc_bpp0_check(OMC_BPP0_1V1, setup.data(), setup.size(), nullptr, 0, mask))
      return Fail("unsupported Project+ singles setup");
    if (!m_record || omc_record_set_setup(m_record.get(), setup.data(), setup.size()) ||
        omc_record_input_format(m_record.get(), first, ports.data(), n, OMC_BPP0_PAD_BYTES) ||
        omc_record_set(m_record.get(), "no_pause", "1"))
      return Fail("could not store live setup");
    omc_record_set_start_l1(m_record.get(), (uint64_t{Big(p + 64)} << 32) | Big(p + 68));
    std::copy_n(p + 4, m_match.size(), m_match.begin());
  }
  else
  {
    constexpr size_t width = 2 * OMC_BPP0_PAD_BYTES;
    if (first != m_next || !count || count > UINT32_MAX - first ||
        payload.size() % width || count != payload.size() / width)
      return Fail("missing or invalid live input rows");
    for (uint32_t i = 0; i < count; ++i)
    {
      if (omc_record_add_input(m_record.get(), first + i, payload.data() + i * width))
        return Fail("could not store live inputs");
    }
  }
  omc_sha256(p, packet.size() - 64, m_previous.data());
  m_next = first + count;
  ++m_sequence;
  return true;
}

bool FollowFeed::End()
{
  // A player can quit before the first second of inputs: that is an end too, of no frames.
  if (!m_error.empty() || !m_pending.empty() || !m_sequence)
    return Fail("incomplete live feed at end");
  m_ended = true;
  return true;
}
}  // namespace Omc
