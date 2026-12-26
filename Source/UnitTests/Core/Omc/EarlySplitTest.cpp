// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include "Core/Rollback/EarlySplit.h"

using Rollback::EarlyAdmission;
using Rollback::FitsBefore;

TEST(OmcEarlySplit, OnlyDepthTwoWithRoomForAHiddenPassChanges)
{
  using enum EarlyAdmission;
  constexpr struct
  {
    double left_ms;
    int depth;
    double frame_ms;
    bool can_split;
    EarlyAdmission original;
    EarlyAdmission enabled;
  } cases[] = {
      {10, -1, 4.5, true, Wait, Wait},
      {10, 0, 4.5, true, Wait, Wait},
      {3.49, 1, 4.5, true, Wait, Wait},
      {3.5, 1, 4.5, true, Full, Full},
      {5.49, 2, 4.5, true, Wait, Wait},
      {5.5, 2, 4.5, true, Wait, Split},
      {7.99, 2, 4.5, true, Wait, Split},
      {7.99, 2, 4.5, false, Wait, Wait},
      {8, 2, 4.5, true, Full, Full},
      {8, 2, 4.5, false, Full, Full},
      {5.49, 2, 4, true, Wait, Wait},
      {5.5, 2, 4, true, Wait, Split},
      {5.5, 2, 3, true, Full, Full},  // A full burst always wins, even at the split threshold.
      {6.99, 2, 6, true, Wait, Wait},
      {7, 2, 6, true, Wait, Split},
      {11, 2, 6, true, Full, Full},
      {5.49, 3, 3, true, Wait, Wait},
      {5.5, 3, 3, true, Split, Split},
      {12.49, 3, 4.5, false, Wait, Wait},
      {12.5, 3, 4.5, false, Full, Full},
      {12.5, 3, 4.5, true, Full, Full},
      {6.99, 4, 6, true, Wait, Wait},
      {7, 4, 6, true, Split, Split},
      {5.5, 7, 3, true, Split, Split},
  };
  for (const auto& [left, depth, frame, can_split, original, enabled] : cases)
  {
    SCOPED_TRACE(testing::Message() << left << " ms, depth " << depth << ", frame " << frame
                                   << ", can split " << can_split);
    EXPECT_EQ(FitsBefore(left, depth, frame, can_split), original);
    EXPECT_EQ(FitsBefore(left, depth, frame, can_split, false), original);
    EXPECT_EQ(FitsBefore(left, depth, frame, can_split, true), enabled);
  }
}
