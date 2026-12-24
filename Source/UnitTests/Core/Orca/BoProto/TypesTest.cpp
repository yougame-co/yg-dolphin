// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include "Core/Orca/BoProto/Types.h"

TEST(BoProtoTypes, PinnedProtocol)
{
  using namespace Orca::BoProto;
  EXPECT_EQ(sizeof(Pad), 64u);
  EXPECT_EQ(NETCODE_VERSION, 2u);
  EXPECT_EQ(START_GAME_FRAME, 120);
  EXPECT_EQ(PREDICTION_WINDOW, 7);
}
