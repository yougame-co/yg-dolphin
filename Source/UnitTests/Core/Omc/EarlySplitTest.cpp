// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include "Core/Rollback/EarlySplit.h"

using Rollback::EarlyAdmission;
using Rollback::FitsBefore;

TEST(OmcEarlySplit, KeepsFullBurstBudgetForShallowAndNonSplittingCallers)
{
  EXPECT_EQ(FitsBefore(10, 0, 4.5, true), EarlyAdmission::Wait);
  EXPECT_EQ(FitsBefore(7.99, 2, 4.5, true), EarlyAdmission::Wait);
  EXPECT_EQ(FitsBefore(8, 2, 4.5, true), EarlyAdmission::Full);
  EXPECT_EQ(FitsBefore(12.49, 3, 4.5, false), EarlyAdmission::Wait);
  EXPECT_EQ(FitsBefore(12.5, 3, 4.5, false), EarlyAdmission::Full);
  EXPECT_EQ(FitsBefore(12.5, 3, 4.5, true), EarlyAdmission::Full);
}

TEST(OmcEarlySplit, RequiresRoomForLoadAndHiddenPass)
{
  EXPECT_EQ(FitsBefore(5.49, 3, 3, true), EarlyAdmission::Wait);
  EXPECT_EQ(FitsBefore(5.5, 3, 3, true), EarlyAdmission::Split);
  EXPECT_EQ(FitsBefore(5.5, 7, 3, true), EarlyAdmission::Split);
  EXPECT_EQ(FitsBefore(6.99, 4, 6, true), EarlyAdmission::Wait);
  EXPECT_EQ(FitsBefore(7, 4, 6, true), EarlyAdmission::Split);
}
