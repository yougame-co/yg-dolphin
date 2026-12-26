// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include "Core/Rollback/AudioPause.h"

TEST(OrcaAudioPause, CarriesPartialPeriodsAcrossBursts)
{
  Rollback::AudioPause audio;
  EXPECT_FALSE(audio.Hold(0, 10));
  audio.SetRerun(true, 9);
  EXPECT_TRUE(audio.Hold(10, 10));
  audio.SetRerun(true, 11);
  audio.SetRerun(false, 12);
  EXPECT_FALSE(audio.Hold(20, 10));
  audio.SetRerun(true, 28);
  EXPECT_FALSE(audio.Hold(30, 10));
  EXPECT_TRUE(audio.Hold(40, 10));
  audio.SetRerun(false, 49);
  EXPECT_TRUE(audio.Hold(50, 10));
  EXPECT_FALSE(audio.Hold(60, 10));
  EXPECT_EQ(audio.rerun, 24);
  EXPECT_EQ(audio.paused, 30);
}
