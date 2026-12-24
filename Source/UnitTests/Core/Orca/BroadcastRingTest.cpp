// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstring>
#include <thread>
#include <gtest/gtest.h>
#include "Common/BroadcastRing.h"

TEST(BroadcastRing, FormatAndBounds)
{
  std::vector<u32> memory(Broadcast::SIZE / 4);
  Broadcast::Initialize(memory);
  EXPECT_TRUE(Broadcast::Valid(memory));
  EXPECT_FALSE(Broadcast::Valid({memory.data(), memory.size() - 1}));
  memory[3] = 1;
  EXPECT_FALSE(Broadcast::Valid(memory));
  EXPECT_EQ(Broadcast::Write(memory, false, {}, 0), 0u);
}

TEST(BroadcastRing, WrapAndNewestDropsStale)
{
  std::vector<u32> memory(Broadcast::SIZE / 4);
  Broadcast::Initialize(memory);
  std::vector<u8> frame(Broadcast::VIDEO_BYTES, 7);
  for (u32 i = 1; i <= 8; ++i)
    EXPECT_EQ(Broadcast::Write(memory, false, frame, i * 1000), i);
  Broadcast::Packet packet;
  EXPECT_FALSE(Broadcast::Read(memory, false, 1, &packet));
  EXPECT_TRUE(Broadcast::Read(memory, false, Broadcast::Load(memory, 64), &packet));
  EXPECT_EQ(packet.timestamp, 8000u);
  EXPECT_EQ(packet.bytes, frame);
  Broadcast::Store(memory, 64, Broadcast::MAX_TICKET);
  EXPECT_EQ(Broadcast::Write(memory, false, frame, 9000), 1u);
  EXPECT_TRUE(Broadcast::Read(memory, false, 1, &packet));
  EXPECT_EQ(packet.timestamp, 9000u);
  EXPECT_EQ(Broadcast::Distance(2, Broadcast::MAX_TICKET), 2u);
}

TEST(BroadcastRing, AudioIndependentAndPartialWriteRejected)
{
  std::vector<u32> memory(Broadcast::SIZE / 4);
  Broadcast::Initialize(memory);
  std::vector<u8> audio(Broadcast::AUDIO_BYTES, 4);
  const auto ticket = Broadcast::Write(memory, true, audio, 0x100000123ull);
  EXPECT_EQ(Broadcast::Load(memory, 64), 0u);
  Broadcast::Packet packet;
  ASSERT_TRUE(Broadcast::Read(memory, true, ticket, &packet));
  EXPECT_EQ(packet.timestamp, 0x100000123ull);
  EXPECT_EQ(packet.bytes, audio);
  Broadcast::Store(memory, Broadcast::Slot(true, ticket), ticket * 2 + 1);
  EXPECT_FALSE(Broadcast::Read(memory, true, ticket, &packet));
  EXPECT_EQ(packet.bytes, audio);  // Failure never exposes a partial packet.
}

TEST(BroadcastRing, ConcurrentOverwriteNeverAcceptsMixedPayload)
{
  std::vector<u32> memory(Broadcast::SIZE / 4);
  Broadcast::Initialize(memory);
  std::atomic<bool> done{false};
  std::thread writer([&] {
    std::vector<u8> audio(Broadcast::AUDIO_BYTES);
    for (int i = 1; i <= 3000; ++i)
    {
      std::fill(audio.begin(), audio.end(), static_cast<u8>(i));
      Broadcast::Write(memory, true, audio, i);
    }
    done.store(true, std::memory_order_release);
  });
  bool consistent = true;
  while (!done.load(std::memory_order_acquire))
  {
    Broadcast::Packet packet;
    const u32 ticket = Broadcast::Load(memory, 68);
    if (Broadcast::Read(memory, true, ticket, &packet))
      consistent &= std::all_of(packet.bytes.begin(), packet.bytes.end(),
          [&](u8 byte) { return byte == static_cast<u8>(packet.timestamp); });
  }
  writer.join();
  EXPECT_TRUE(consistent);
}

TEST(BroadcastRing, PaddedMappedRowsAreWrittenWithoutAnIntermediateFrame)
{
  std::vector<u32> memory(Broadcast::SIZE / 4);
  Broadcast::Initialize(memory);
  constexpr size_t stride = Broadcast::WIDTH * 4 + 64;
  std::vector<u8> mapped(stride * Broadcast::HEIGHT, 0xff);
  for (size_t row = 0; row < Broadcast::HEIGHT; ++row)
    std::fill_n(mapped.begin() + row * stride, Broadcast::WIDTH * 4, static_cast<u8>(row));
  const u32 ticket = Broadcast::Write(memory, false, mapped, 123, stride);
  ASSERT_NE(ticket, 0u);
  Broadcast::Packet packet;
  ASSERT_TRUE(Broadcast::Read(memory, false, ticket, &packet));
  EXPECT_EQ(packet.timestamp, 123u);
  ASSERT_EQ(packet.bytes.size(), Broadcast::VIDEO_BYTES);
  for (size_t row = 0; row < Broadcast::HEIGHT; ++row)
  {
    EXPECT_EQ(packet.bytes[row * Broadcast::WIDTH * 4], static_cast<u8>(row));
    EXPECT_EQ(packet.bytes[(row + 1) * Broadcast::WIDTH * 4 - 1], static_cast<u8>(row));
  }
  EXPECT_EQ(Broadcast::Write(memory, false, mapped, 123, Broadcast::WIDTH * 4 - 4), 0u);
  EXPECT_EQ(Broadcast::Write(memory, true, mapped, 123, stride), 0u);
}

// `broadcast on <w>x<h> <fps>`: a smaller frame is its slot's top-left with its size in the slot
// prefix (20/24); the slot, its byte count and its rows' pitch stay 1280x720's, so a reader
// without the size words sees the frame unscaled in the corner. What an earlier, bigger frame left
// outside it turns black; a slot that never held one is not touched.
TEST(BroadcastRing, SmallerFrameFillsTheTopLeftWithItsSize)
{
  std::vector<u32> memory(Broadcast::SIZE / 4);
  Broadcast::Initialize(memory);
  constexpr size_t row = Broadcast::VIDEO_ROW;
  const auto pixel = [&memory](u32 ticket, size_t x, size_t y) {
    return memory[(Broadcast::Slot(false, ticket) + Broadcast::SLOT_HEADER + y * row + x * 4) / 4];
  };
  // Three full frames fill every video slot with 0x11.
  const std::vector<u8> full(Broadcast::VIDEO_BYTES, 0x11);
  for (int i = 0; i < 3; ++i)
    ASSERT_NE(Broadcast::Write(memory, false, full, 1), 0u);
  Broadcast::Packet packet;
  ASSERT_TRUE(Broadcast::Read(memory, false, 3, &packet));
  EXPECT_EQ(packet.width, 1280u);
  EXPECT_EQ(packet.height, 720u);
  EXPECT_EQ(memory[(Broadcast::Slot(false, 3) + 20) / 4], 1280u);
  EXPECT_EQ(memory[(Broadcast::Slot(false, 3) + 24) / 4], 720u);

  // 960x540, its mapped rows padded: ticket 4 reuses ticket 1's slot.
  constexpr size_t stride = 960 * 4 + 32;
  std::vector<u8> small(stride * 540, 0xee);
  for (size_t y = 0; y < 540; ++y)
    std::fill_n(small.begin() + y * stride, 960 * 4, static_cast<u8>(0x40 + y % 64));
  const u32 ticket = Broadcast::WriteVideo(memory, small, stride, 960, 540, 99);
  ASSERT_EQ(ticket, 4u);
  const size_t slot = Broadcast::Slot(false, ticket);
  EXPECT_EQ(slot, Broadcast::Slot(false, 1));
  // What today's reader checks: the even guard, the whole slot's bytes, one frame.
  EXPECT_EQ(memory[slot / 4], ticket * 2);
  EXPECT_EQ(memory[(slot + 4) / 4], Broadcast::VIDEO_BYTES);
  EXPECT_EQ(memory[(slot + 16) / 4], 1u);
  EXPECT_EQ(memory[(slot + 20) / 4], 960u);
  EXPECT_EQ(memory[(slot + 24) / 4], 540u);
  ASSERT_TRUE(Broadcast::Read(memory, false, ticket, &packet));
  EXPECT_EQ(packet.timestamp, 99u);
  EXPECT_EQ(packet.width, 960u);
  EXPECT_EQ(packet.height, 540u);
  ASSERT_EQ(packet.bytes.size(), Broadcast::VIDEO_BYTES);
  for (const size_t y : {size_t{0}, size_t{1}, size_t{539}})
  {
    EXPECT_EQ(packet.bytes[y * row], static_cast<u8>(0x40 + y % 64));
    EXPECT_EQ(packet.bytes[y * row + 960 * 4 - 1], static_cast<u8>(0x40 + y % 64));
    // Right of it, opaque black: the full frame's 0x11 is gone, and none of the padding came
    // through.
    EXPECT_EQ(pixel(ticket, 960, y), Broadcast::OPAQUE_BLACK);
    EXPECT_EQ(pixel(ticket, 1279, y), Broadcast::OPAQUE_BLACK);
    EXPECT_EQ(packet.bytes[y * row + 960 * 4], 0);
    EXPECT_EQ(packet.bytes[(y + 1) * row - 1], 0xff);
  }
  // Below it, black.
  EXPECT_EQ(pixel(ticket, 0, 540), Broadcast::OPAQUE_BLACK);
  EXPECT_EQ(pixel(ticket, 1279, 719), Broadcast::OPAQUE_BLACK);
  for (size_t i = 540 * row; i < packet.bytes.size(); i += 4)
  {
    u32 word;
    std::memcpy(&word, packet.bytes.data() + i, 4);
    ASSERT_EQ(word, Broadcast::OPAQUE_BLACK) << i;
  }

  // Two more 960x540 frames take the other two slots; then 640x480 into the slot that held
  // 960x540: the strip between them is cleared, the rest stays black.
  ASSERT_EQ(Broadcast::WriteVideo(memory, small, stride, 960, 540, 100), 5u);
  ASSERT_EQ(Broadcast::WriteVideo(memory, small, stride, 960, 540, 101), 6u);
  std::vector<u8> vga(640 * 4 * 480, 0x22);
  ASSERT_EQ(Broadcast::WriteVideo(memory, vga, 640 * 4, 640, 480, 102), 7u);
  EXPECT_EQ(pixel(7, 639, 479), 0x22222222u);
  EXPECT_EQ(pixel(7, 640, 0), Broadcast::OPAQUE_BLACK);
  EXPECT_EQ(pixel(7, 959, 0), Broadcast::OPAQUE_BLACK);
  EXPECT_EQ(pixel(7, 0, 480), Broadcast::OPAQUE_BLACK);
  EXPECT_EQ(pixel(7, 959, 539), Broadcast::OPAQUE_BLACK);
  EXPECT_EQ(pixel(7, 1279, 719), Broadcast::OPAQUE_BLACK);
  // Back to 1280x720: the whole slot is the frame again.
  ASSERT_EQ(Broadcast::Write(memory, false, full, 103), 8u);
  ASSERT_TRUE(Broadcast::Read(memory, false, 8, &packet));
  EXPECT_EQ(packet.width, 1280u);
  EXPECT_EQ(packet.height, 720u);
  EXPECT_EQ(packet.bytes, full);
}

TEST(BroadcastRing, SmallerFrameInAFreshSlotAndOldWriters)
{
  std::vector<u32> memory(Broadcast::SIZE / 4);
  Broadcast::Initialize(memory);
  // A slot never written is the app's zeros: nothing to clear, and a writer before the size words
  // (0/0) reads as 1280x720.
  std::vector<u8> vga(640 * 4 * 480, 0x5a);
  ASSERT_EQ(Broadcast::WriteVideo(memory, vga, 640 * 4, 640, 480, 7), 1u);
  Broadcast::Packet packet;
  ASSERT_TRUE(Broadcast::Read(memory, false, 1, &packet));
  EXPECT_EQ(packet.width, 640u);
  EXPECT_EQ(packet.height, 480u);
  EXPECT_EQ(packet.bytes[479 * Broadcast::VIDEO_ROW + 639 * 4], 0x5a);
  EXPECT_EQ(packet.bytes[479 * Broadcast::VIDEO_ROW + 640 * 4], 0);
  const size_t slot = Broadcast::Slot(false, 1);
  memory[(slot + 20) / 4] = 0;
  memory[(slot + 24) / 4] = 0;
  ASSERT_TRUE(Broadcast::Read(memory, false, 1, &packet));
  EXPECT_EQ(packet.width, 1280u);
  EXPECT_EQ(packet.height, 720u);
}

TEST(BroadcastRing, SmallerFrameBounds)
{
  std::vector<u32> memory(Broadcast::SIZE / 4);
  Broadcast::Initialize(memory);
  std::vector<u8> frame(1281 * 4 * 721, 1);
  EXPECT_EQ(Broadcast::WriteVideo(memory, frame, 1281 * 4, 1281, 720, 0), 0u);
  EXPECT_EQ(Broadcast::WriteVideo(memory, frame, 1280 * 4, 1280, 721, 0), 0u);
  EXPECT_EQ(Broadcast::WriteVideo(memory, frame, 640 * 4, 0, 480, 0), 0u);
  EXPECT_EQ(Broadcast::WriteVideo(memory, frame, 640 * 4, 640, 0, 0), 0u);
  // Rows shorter than the frame's width, or a span that isn't exactly `height` rows.
  EXPECT_EQ(Broadcast::WriteVideo(memory, {frame.data(), 640 * 4 * 480}, 640 * 4 - 4, 640, 480, 0),
            0u);
  EXPECT_EQ(Broadcast::WriteVideo(memory, {frame.data(), 640 * 4 * 479}, 640 * 4, 640, 480, 0),
            0u);
  EXPECT_EQ(Broadcast::Load(memory, 64), 0u);
  EXPECT_NE(Broadcast::WriteVideo(memory, {frame.data(), 640 * 4 * 480}, 640 * 4, 640, 480, 0),
            0u);
}
