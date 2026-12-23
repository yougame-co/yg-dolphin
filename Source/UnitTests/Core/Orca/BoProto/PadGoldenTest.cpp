// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#ifdef BO_CHECKSUM_ORACLE
#include "Core/Orca/BoProto/Pads.h"

#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <picojson.h>

#include "Core/Omc/LocalPad.h"

namespace Omc
{
#include "GamePad.inc"
}

namespace Orca::BoProto
{
TEST(BoSchedulerPads, StockRecords)
{
  const auto* root = std::getenv("BO_GOLDEN_DIR");
  if (!root)
    GTEST_SKIP() << "Set BO_GOLDEN_DIR to the decoded captures";
  std::array<u8, 12> layout{};
  layout.fill(3);
  for (const char* run : {"room", "direct", "unranked", "rematch", "leave"})
  {
    std::ifstream in(std::filesystem::path(root) / run / "packets.jsonl");
    ASSERT_TRUE(in);
    int records = 0, messages = 0, packets = 0, prefixes = 0;
    std::string line;
    while (std::getline(in, line))
    {
      if (line.find("\"inputs\":") == std::string::npos)
        continue;
      picojson::value packet;
      ASSERT_TRUE(picojson::parse(packet, line).empty());
      bool counted = false;
      for (const auto& msg : packet.get("messages").get<picojson::array>())
      {
        if (msg.get("name").get<std::string>() != "Inputs")
          continue;
        ++messages;
        counted = true;
        int frame = static_cast<int>(msg.get("start_frame").get<double>());
        for (const auto& value : msg.get("inputs").get<picojson::array>())
        {
          const auto& hex = value.get<std::string>();
          ASSERT_EQ(hex.size(), 2 * PAD_BYTES);
          Pad pad{};
          const char* p = hex.data();
          for (auto& byte : pad)
          {
            const auto [end, error] = std::from_chars(p, p + 2, byte, 16);
            ASSERT_EQ(error, std::errc{});
            ASSERT_EQ(end, p + 2);
            p = end;
          }
          if (frame < 2)
          {
            ASSERT_EQ(pad, Pad{});
            ++prefixes;
          }
          GCPadStatus input{};
          input.button = (pad[2] << 8) | pad[3];
          input.stickX = static_cast<u8>(pad[0x30] + 128);
          input.stickY = static_cast<u8>(pad[0x31] + 128);
          input.substickX = static_cast<u8>(pad[0x32] + 128);
          input.substickY = static_cast<u8>(pad[0x33] + 128);
          input.triggerLeft = pad[0x34];
          input.triggerRight = pad[0x35];
          const auto sample = LocalInput(Omc::GamePad(input, layout));
          ASSERT_EQ(sample, pad) << run << " frame " << frame;
          ASSERT_EQ(NormalizePads(Pads{sample}, PadRules{3}, frame).slots[0], pad);
          ++records;
          ++frame;
        }
      }
      packets += counted;
    }
    EXPECT_GT(prefixes, 0);
    EXPECT_GT(records, 0);
    std::cout << run << " packets=" << packets << " input_messages=" << messages
              << " records=" << records << " delay_records=" << prefixes << '\n';
  }
}
}  // namespace Orca::BoProto
#endif
