// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <optional>

// Her input-delay profiles, copied unchanged from Brawl Online 0.2.53's
// core/include/BrawlOnline/Rollback/GameplaySession.h (Gprb::Session, lines 56-161), with her
// static_asserts, so the BO protocol modules (built standalone too) pick the delay her client
// picks.
// The Normal setting plays ProfileInputDelay(0, GameRoundTrip(control channel round trip)).
namespace Orca::BoProto::Delay
{
constexpr int DEFAULT_INPUT_DELAY = 2;
constexpr int MAX_INPUT_DELAY = 9;
constexpr double GAME_POLL_RTT_MS = 1000.0 * 1001.0 / 60000.0;
constexpr double GameRoundTrip(double control_rtt_ms)
{
  return control_rtt_ms < 0 ? control_rtt_ms : control_rtt_ms + GAME_POLL_RTT_MS;
}
constexpr int AutoInputDelay(double rtt_ms)
{
  if (rtt_ms < 0)
    return DEFAULT_INPUT_DELAY;
  return rtt_ms < 90 ? 1 : rtt_ms < 140 ? 2 : rtt_ms < 190 ? 3 : 4;
}
static_assert(AutoInputDelay(-1) == 2 && AutoInputDelay(0) == 1 && AutoInputDelay(89.9) == 1 &&
              AutoInputDelay(90) == 2 && AutoInputDelay(139.9) == 2 &&
              AutoInputDelay(140) == 3 && AutoInputDelay(189.9) == 3 &&
              AutoInputDelay(190) == 4 && AutoInputDelay(400) == 4);
static_assert(AutoInputDelay(GameRoundTrip(-1)) == 2 && AutoInputDelay(GameRoundTrip(30)) == 1 &&
              AutoInputDelay(GameRoundTrip(73)) == 1 && AutoInputDelay(GameRoundTrip(74)) == 2 &&
              AutoInputDelay(GameRoundTrip(90)) == 2);
constexpr double ROUND_TRIP_FRAME_MS = 2 * 1000.0 * 1001.0 / 60000.0;
constexpr int CeilFrames(double x)
{
  const int i = static_cast<int>(x);
  return x > i ? i + 1 : i;
}
constexpr int DelayForDepth(double rtt_ms, double depth)
{
  return std::clamp(CeilFrames(rtt_ms / ROUND_TRIP_FRAME_MS - 0.5 - depth), 1, MAX_INPUT_DELAY);
}
constexpr int ProfileInputDelay(int level, double rtt_ms)
{
  if (rtt_ms < 0)
    return DEFAULT_INPUT_DELAY;
  const int aggressive = DelayForDepth(rtt_ms, 3);
  const int normal = std::max(AutoInputDelay(rtt_ms), aggressive);
  if (level < 0)
    return std::min(aggressive, normal);
  if (level == 0)
    return normal;
  return std::clamp(std::min(normal + 1, DelayForDepth(rtt_ms, 0)), normal, MAX_INPUT_DELAY);
}
static_assert(ProfileInputDelay(0, 80) == 1 && ProfileInputDelay(0, 120) == 2 &&
              ProfileInputDelay(0, 150) == 3 && ProfileInputDelay(0, 200) == 4 &&
              ProfileInputDelay(0, 250) == 4 && ProfileInputDelay(0, 300) == 6);
static_assert(ProfileInputDelay(-1, 80) == 1 && ProfileInputDelay(-1, 150) == 1 &&
              ProfileInputDelay(-1, 151) == 2 && ProfileInputDelay(-1, 184) == 3 &&
              ProfileInputDelay(-1, 250) == 4 && ProfileInputDelay(-1, 251) == 5);
static_assert(ProfileInputDelay(1, 30) == 1 && ProfileInputDelay(1, 60) == 2 &&
              ProfileInputDelay(1, 100) == 3 && ProfileInputDelay(1, 150) == 4 &&
              ProfileInputDelay(1, 184) == 4 && ProfileInputDelay(1, 300) == 7);
static_assert(ProfileInputDelay(-1, -1) == 2 && ProfileInputDelay(1, -1) == 2);

// The Normal setting's delay at a game's start, from the control channel's measured round trip
// (negative: not measured yet, the default 2).
constexpr int NormalInputDelay(double control_rtt_ms)
{
  return ProfileInputDelay(0, GameRoundTrip(control_rtt_ms));
}
// Her setting ([Online] InputDelay, as her launcher stores it): a profile, 1-MAX_INPUT_DELAY
// frames, or DELAY_ZERO_FRAMES for 0 frames; 0 is Normal, the default. Copied with her
// static_asserts.
constexpr int DELAY_NORMAL = 0;
constexpr int DELAY_AGGRESSIVE = -1;
constexpr int DELAY_SMOOTH = -2;
constexpr int DELAY_ZERO_FRAMES = -3;
constexpr int MIN_DELAY_SETTING = DELAY_ZERO_FRAMES;
constexpr std::optional<int> DelayFramesFromSetting(int setting)
{
  if (setting == DELAY_ZERO_FRAMES)
    return 0;
  if (setting > 0 && setting <= MAX_INPUT_DELAY)
    return setting;
  return std::nullopt;
}
static_assert(DelayFramesFromSetting(DELAY_ZERO_FRAMES) == 0 && DelayFramesFromSetting(3) == 3 &&
              !DelayFramesFromSetting(DELAY_NORMAL) && !DelayFramesFromSetting(DELAY_SMOOTH) &&
              !DelayFramesFromSetting(MAX_INPUT_DELAY + 1));
constexpr int DelayLevel(int setting)
{
  return setting == DELAY_AGGRESSIVE ? -1 : setting == DELAY_SMOOTH ? 1 : 0;
}
constexpr const char* DelayLevelName(int level)
{
  return level < 0 ? "aggressive" : level > 0 ? "smooth" : "normal";
}

// Orca uses her base ping rule only (engine_frames = 0), including for
// GameCube pads. Keep the stock helper's engine argument and clamp.
constexpr int SettingInputDelay(double control_rtt_ms, int engine_frames, int level = 0)
{
  return std::clamp(ProfileInputDelay(level, GameRoundTrip(control_rtt_ms)) + engine_frames, 0,
                    MAX_INPUT_DELAY);
}
static_assert(SettingInputDelay(-1, 1) == 3 && SettingInputDelay(60, 1) == 2 &&
              SettingInputDelay(95, 0) == 2 && SettingInputDelay(127, 1) == 4 &&
              SettingInputDelay(500, 9) == MAX_INPUT_DELAY);
static_assert(SettingInputDelay(127, 1, -1) == 2 && SettingInputDelay(127, 1, 1) == 5 &&
              SettingInputDelay(-1, 1, -1) == 3);
}  // namespace Orca::BoProto::Delay
