// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Build with Core/Omc/Feed.cpp and libomc (C++20). Run with
// Externals/omc/vectors/brawl-pplus@0/fox-marth.omr and optional output .oml.
// The fixture stands in for Rooms after signature verification. No keys or network.
#include "Core/Omc/Feed.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string_view>

#include "omc/hash.h"

namespace
{
using Bytes = std::vector<uint8_t>;
void Check(bool ok, const char* why)
{
  if (!ok)
  {
    std::fprintf(stderr, "FAIL: %s\n", why);
    std::exit(1);
  }
}

void Put(Bytes& b, size_t at, uint32_t v, bool little = false)
{
  for (size_t i = 0; i < 4; ++i)
    b[at + (little ? i : 3 - i)] = static_cast<uint8_t>(v >> (8 * i));
}
}  // namespace

int main(int argc, char** argv)
{
  Check(argc == 2 || argc == 3, "feed_test fox-marth.omr [fixture.oml]");
  std::ifstream file(argv[1], std::ios::binary);
  const Bytes omr(std::istreambuf_iterator<char>(file), {});
  const std::unique_ptr<omc_record, decltype(&omc_record_free)> r(
      omc_record_load(omr.data(), omr.size()), omc_record_free);
  uint32_t first, frames;
  uint64_t start;
  int ports;
  uint16_t width;
  Check(r && !omc_record_start_l1(r.get(), &start) &&
            !omc_record_inputs(r.get(), &first, &frames, nullptr, &ports, &width) &&
            ports == 2 && width == 64 && frames == 2057, "expected fox-marth.omr");

  constexpr Omc::FollowFeed::Prefix prefix{1, 2, 3, 4, 5};
  constexpr std::string_view name = R"({"format":"file","name":"live.oml","first_frame":0})";
  Bytes wire{'Y', 'G', 'R', 'S', 1, 0, 0, 0, static_cast<uint8_t>(name.size()), 0, 0, 0};
  wire.insert(wire.end(), name.begin(), name.end());
  std::array<uint8_t, 32> digest{};
  uint32_t seq = 0;
  auto packet = [&](uint32_t frame, uint32_t count, const Bytes& payload) {
    const size_t chunk = wire.size();
    wire.insert(wire.end(), {'Y', 'G', 'R', 'C'});
    wire.resize(chunk + 32);
    Put(wire, chunk + 4, seq, true);
    Put(wire, chunk + 8, 1, true);
    Put(wire, chunk + 20, static_cast<uint32_t>(128 + payload.size()), true);
    const size_t at = wire.size();
    wire.insert(wire.end(), {'O', 'M', 'L', '1'});
    wire.insert(wire.end(), prefix.begin(), prefix.end());
    wire.resize(at + 32);
    Put(wire, at + 20, seq++);
    Put(wire, at + 24, frame);
    Put(wire, at + 28, count);
    wire.insert(wire.end(), digest.begin(), digest.end());
    wire.insert(wire.end(), payload.begin(), payload.end());
    omc_sha256(wire.data() + at, wire.size() - at, digest.data());
    wire.resize(wire.size() + 64);
  };
  Bytes setup(8);
  Put(setup, 0, static_cast<uint32_t>(start >> 32));
  Put(setup, 4, static_cast<uint32_t>(start));
  size_t size;
  const auto* s = omc_record_setup(r.get(), &size);
  Check(s && size, "setup");
  setup.insert(setup.end(), s, s + size);
  packet(first, 0, setup);
  const size_t second = wire.size();
  for (uint32_t f = first; f < first + frames; f += 60)
  {
    Bytes rows;
    const auto n = std::min(60u, first + frames - f);
    for (uint32_t i = 0; i < n; ++i)
    {
      const auto* row = omc_record_input(r.get(), f + i);
      rows.insert(rows.end(), row, row + 128);
    }
    packet(f, n, rows);
  }
  for (size_t cut : {1u, 37u, 65536u})
  {
    Omc::FollowFeed feed(prefix);
    for (size_t i = 0; i < wire.size(); i += cut)
    {
      if (!feed.Append(std::span(wire).subspan(i, std::min(cut, wire.size() - i))))
        Check(false, feed.Error().c_str());
    }
    uint64_t actual;
    Check(feed.End() && feed.Next() == first + frames &&
              !omc_record_start_l1(feed.Record(), &actual) && start == actual &&
              omc_record_input_hash(feed.Record(), feed.Next() - 1) ==
                  omc_record_input_hash(r.get(), feed.Next() - 1), "rows, start and end");
  }
  for (size_t at : {second + 4, second + 32 + 18, second + 32 + 23, second + 32 + 27,
                    second + 32 + 31, second + 32 + 32})
  {
    Omc::FollowFeed feed(prefix);
    wire[at] ^= 1;
    Check(!feed.Append(wire) && !feed.End() && !feed.Record(), "corruption accepted");
    wire[at] ^= 1;
  }
  Omc::FollowFeed truncated(prefix);
  Check(truncated.Append(std::span(wire).first(wire.size() - 1)) && !truncated.End(), "truncation");
  if (argc == 3)
  {
    std::ofstream out(argv[2], std::ios::binary);
    out.write(reinterpret_cast<const char*>(wire.data()), wire.size());
    Check(out.flush().good(), "writing fixture");
  }
  std::puts("PASS: 2057 rows, arbitrary cuts, corruptions and truncation");
}
