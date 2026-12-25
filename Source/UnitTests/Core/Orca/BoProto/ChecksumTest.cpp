// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BoProto/Checksum.h"

#include <algorithm>
#include <bit>
#include <optional>
#include <gtest/gtest.h>
#include <zlib.h>

namespace
{
using u8 = std::uint8_t;
using u32 = std::uint32_t;

struct Image
{
  std::array<u8, 0x10000> mem1{};
  std::array<u8, 64> mem2{};

  const u8* Ptr(u32 at, u32 size) const
  {
    if (std::uint64_t{at - 0x80598000} + size <= mem1.size())
      return &mem1[at - 0x80598000];
    if (std::uint64_t{at - 0x901812a0} + size <= mem2.size())
      return &mem2[at - 0x901812a0];
    if (std::uint64_t{at - 0x80624780} + size <= 8)
      return &mem1[0xfff0 + (at - 0x80624780)];
    return nullptr;
  }
  std::optional<u32> U32(u32 at) const
  {
    const auto* p = Ptr(at, 4);
    if (!p)
      return {};
    return (u32{p[0]} << 24) | (u32{p[1]} << 16) | (u32{p[2]} << 8) | p[3];
  }
  std::optional<u32> Ptr32(u32 at) const
  {
    auto p = U32(at);
    return p && Ptr(*p, 1) ? p : std::nullopt;
  }
  void Write(u32 at, u32 value)
  {
    auto* p = const_cast<u8*>(Ptr(at, 4));
    ASSERT_NE(p, nullptr);
    for (int i = 0; i < 4; ++i)
      p[i] = static_cast<u8>(value >> (24 - 8 * i));
  }
  static std::span<const u8> Read(void* ctx, u32 at, u32 size)
  {
    const auto* p = static_cast<Image*>(ctx)->Ptr(at, size);
    return p ? std::span<const u8>(p, size) : std::span<const u8>{};
  }
};

#ifdef BO_CHECKSUM_ORACLE
namespace stock
{
using Guest = Image;
using FighterFields = std::array<std::array<u32, 6>, 4>;
constexpr int MAX_LOBBY_PLAYERS = 4;
namespace Addr
{
constexpr u32 OWNER_LEDGE_GRABS = 0x8f0;
constexpr u32 GAME_GLOBAL_PTR = 0x805a00e0, GG_MODE_MELEE = 8, MODE_MELEE_SIZE = 0x320;
constexpr u32 GAME_FRAME = 0x901812a0, MTRAND_DEFAULT_SEED = 0x805a00bc;
constexpr u32 MTRAND_OTHER_SEED = 0x805a0424, LIBC_RAND_NEXT = 0x8059ff58;
}
namespace Common
{
u32 StartCRC32() { return crc32(0, nullptr, 0); }
u32 UpdateCRC32(u32 crc, const u8* p, unsigned length) { return crc32(crc, p, length); }
}
// These diagnostics are written to FrameRecord but do not enter the digest.
bool IsGameSet(const Guest&) { return false; }
int RemainingFrames(const Guest&) { return 0; }
struct FrameRecord
{
  std::array<u32, 3> rng;
  FighterFields fighters;
  std::array<u32, 4> damage, stocks;
  u32 fighters_crc, game_set;
  int frames_left;
};
#include "StockChecksum.inc"
}  // namespace stock
#endif

TEST(BoSchedulerChecksum, SparseFightersAndMissingPointers)
{
  Image g;
  g.Write(0x901812a4, 120);
  g.Write(0x805a00bc, 0x01020304);
  g.Write(0x805a0424, 0x87654321);
  g.Write(0x8059ff58, 0x42);
  const auto verify = [&] {
    const auto actual = Orca::BoProto::FrameChecksum(Image::Read, &g);
#ifdef BO_CHECKSUM_ORACLE
    stock::FrameRecord rec{};
    EXPECT_EQ(actual.crc, stock::FrameChecksum(g, &rec));
    EXPECT_EQ(actual.fighters, rec.fighters);
    EXPECT_EQ(actual.fighters_crc, rec.fighters_crc);
#endif
    return actual;
  };
  const auto empty = verify();
  EXPECT_EQ(empty.crc, 771526281u);
  EXPECT_EQ(empty.fighters[2][0], 255u);
  g.Write(0x805a00e0, 0x80599000);
  g.Write(0x80599008, 0x80599100);
  g.Write(0x80599199, 0x03000000);
  g.Write(0x80599199 + 2 * 0x5c, 0x03000000);  // only ports 1 and 3 play
  g.Write(0x80624780, 0x8059a000);
  g.Write(0x80624784, 9);
  g.Write(0x8059a058, 3);
  g.Write(0x8059a00a, 0x01000000);
  g.Write(0x8059a028, 0x8059b000);
  g.Write(0x8059b000, 0x8059b100);
  g.Write(0x8059b124, 0x3f801234);
  g.Write(0x8059b134, 3);
  g.Write(0x8059a03c, 0x8059c000);
  g.Write(0x8059c060, 0x8059c100);
  g.Write(0x8059c1d8, 0x8059c200);
  g.Write(0x8059c20c, 0x8059c300);
  g.Write(0x8059c30c, 0x80000000);
  g.Write(0x8059c310, 0x3f800000);
  g.Write(0x8059c270, 0x8059c400);
  g.Write(0x8059c434, 41);
  g.Write(0x8059a244 + 0x58, 1);
  g.Write(0x8059a244 + 4, ~0u);
  g.Write(0x8059a488 + 0x58, 1);  // stale entry, beyond active count
  const auto populated = verify();
  EXPECT_EQ(populated.crc, 2591192917u);
  EXPECT_EQ(populated.fighters[3], (std::array<u32, 6>{1, 0x3f801234, 3, 0x80000000, 0x3f800000, 41}));
  EXPECT_EQ(populated.fighters[1][0], 255u);
  EXPECT_NE(populated.crc, empty.crc);
  g.Write(0x8059a244 + 4, 0);
  g.Write(0x8059a244 + 0x58, 3);  // duplicate
  EXPECT_EQ(verify().crc, populated.crc);
  g.Write(0x8059c20c, 0xfffffff4);  // invalid posture
  EXPECT_EQ(verify().fighters[3][3], 0u);
  for (u32 frame = 121; frame < 200; ++frame)
  {
    g.Write(0x901812a4, frame);
    g.Write(0x8059a00a, frame << 24);
    g.Write(0x8059ff58, frame * 0x1234567u);
    verify();
  }
}
}  // namespace
