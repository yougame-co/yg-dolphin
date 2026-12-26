// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include "Core/Orca/BrawlOnline/GameplayRegions.h"

TEST(BrawlOnlineRegions, ProjectPlusRestoresTaskUpdateId)
{
  const Rollback::RegionRing::Ranges stock{{0x8059C668, 4}};
  const Rollback::RegionRing::Ranges pplus{{0x8059C668, 4}, {0x8059C66C, 4}};
  EXPECT_EQ(Orca::BoMode::GameplayRegions(stock, "Project+:0123"), pplus);
  EXPECT_EQ(Orca::BoMode::GameplayRegions(stock, "Project+Ex:0123"), stock);
  EXPECT_EQ(Orca::BoMode::GameplayRegions(stock, ""), stock);
}
