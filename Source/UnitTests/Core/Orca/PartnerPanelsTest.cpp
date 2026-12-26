// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include "Core/Orca/UX/PartnerPanels.h"

TEST(OrcaPartnerPanels, DrawsOncePerFrameInRegistrationOrder)
{
  Orca::UX::PartnerPanels panels;
  static int calls;
  calls = 0;
  panels.Draw();
  EXPECT_EQ(calls, 0);

  const auto first = [] { calls = calls * 10 + 1; };
  panels.Register(first);
  panels.Register([] { calls = calls * 10 + 2; });
  panels.Register(first);  // Reinitialize without drawing twice.
  panels.Draw();
  panels.Draw();
  EXPECT_EQ(calls, 1212);
}
