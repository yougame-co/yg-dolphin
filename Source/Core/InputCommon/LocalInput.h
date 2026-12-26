// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdlib>
#include <string_view>

namespace InputCommon
{
// A harness-only Mac launch. Select it once, before any native input backend starts.
constexpr bool BackgroundTestEnabled(const char* commands, const char* background)
{
  return commands && std::string_view(commands) == "1" && background &&
         std::string_view(background) == "1";
}

inline bool MacBackgroundTest()
{
#ifdef __APPLE__
  static const bool enabled = BackgroundTestEnabled(std::getenv("ORCA_TEST_COMMANDS"),
                                                     std::getenv("ORCA_TEST_BACKGROUND"));
  return enabled;
#else
  return false;
#endif
}

// Desktop agent copies take the app's virtual pad even while the window is unfocused.
inline bool VirtualPadOnly()
{
  if (MacBackgroundTest())
    return true;
  const char* value = std::getenv("ORCA_VIRTUAL_PAD_ONLY");
  return value && std::string_view(value) == "1";
}

// Agent/test copies receive pads through Orca's streams, without opening host input devices.
inline bool LocalInputDisabled()
{
  const char* value = std::getenv("ORCA_NO_LOCAL_INPUT");
  return (value && std::string_view(value) == "1") || VirtualPadOnly();
}
}  // namespace InputCommon
