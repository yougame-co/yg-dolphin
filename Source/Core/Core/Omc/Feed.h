// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "omc/record.h"

namespace Omc
{
// One Rooms live.oml segment. Only the emulator thread appends or reads rows.
// Pointers into Record() remain valid until the next Append.
class FollowFeed
{
public:
  using Prefix = std::array<uint8_t, 5>;  // /watch/ol + ten hex digits
  explicit FollowFeed(Prefix expected) : m_prefix(expected) {}
  bool Append(std::span<const uint8_t> bytes);
  bool End();
  const std::string& Error() const { return m_error; }
  bool Ended() const { return m_ended; }
  omc_record* Record() const { return m_sequence && m_error.empty() ? m_record.get() : nullptr; }
  uint32_t Next() const { return m_next; }

private:
  bool Packet(std::span<const uint8_t> packet);
  bool Fail(const char* why);
  const Prefix m_prefix;
  std::unique_ptr<omc_record, decltype(&omc_record_free)> m_record{omc_record_new(), omc_record_free};
  std::array<uint8_t, 16> m_match{};
  std::array<uint8_t, 32> m_previous{};
  std::vector<uint8_t> m_pending;
  std::string m_error;
  size_t m_received = 0;
  uint32_t m_sequence = 0;
  uint32_t m_next = 0;
  bool m_header = false;
  bool m_ended = false;
};

// A nonblocking drain on the CPU thread. An empty poll is not EOF.
class FeedInput
{
public:
  virtual ~FeedInput() = default;
  virtual std::string Poll(FollowFeed& feed) = 0;
};
class Match;
std::unique_ptr<Match> MakeFollowReplay(FollowFeed::Prefix prefix, std::unique_ptr<FeedInput> input,
                                       std::string proof);
}  // namespace Omc
