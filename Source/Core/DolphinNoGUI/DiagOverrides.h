// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef ORCA_DIAG_ENV_OVERRIDE
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <string>
#include <string_view>

namespace Orca::PresentDiag
{
// Never dump the command line or environment. Show only short numeric settings or known modes,
// and only for the performance controls below. Other override values stay private.
inline constexpr std::string_view switches[] = {
    "YG_REGION_MODE", "YG_REGION_AUDIO_PAUSE", "YG_REGION_SOUND_DEDUPE", "YG_SD_PREFETCH",
    "YG_FIFO_FASTPATH", "YG_FIFO_BURST", "YG_DUAL_CORE", "ORCA_TEST_DUAL_CORE",
    "ORCA_DUALCORE_NG", "ORCA_DUALCORE_READWAIT", "ORCA_DUALCORE_STALL_GIVEUP",
#if defined(__APPLE__) && defined(__aarch64__)
    "ORCA_MAC_INTERACTIVE",
#endif
    "ORCA_GPU_IDLE_SLEEP", "ORCA_THREAD_QOS", "ORCA_HOLD_UNTHROTTLE", "YG_THROTTLE",
    "YG_TIMESYNC_FINE", "YG_HOLD_LOAD_S", "YG_RERUN_HIDE", "ORCA_EARLY_ROLLBACK",
    "ORCA_JITWARM", "ORCA_JITWARM_SEED", "ORCA_JITWARM_BUDGET_US", "YG_KEEPJIT",
    "ORCA_TEST_CPUCORE", "ORCA_SHADER_SEED", "ORCA_SHADER_WAIT_S", "ORCA_TEST_SHADER_WAIT_MS",
    "ORCA_TEST_JITWARM_SLOW_US", "ORCA_TEST_SKIP_RENDER", "ORCA_TEST_PRESENT",
    "ORCA_TEST_NET_DELAY_MS", "ORCA_TEST_FAST_UNTIL", "ORCA_TEST_NET_JITTER_MS",
    "OMC_DELAY", "ORCA_VIRTUAL_PAD_ONLY", "ORCA_NO_LOCAL_INPUT", "ORCA_TEST_NO_AFP",
    "ORCA_TEST_HOLD", "ORCA_TEST_FIGHT_HOLD", "YG_FRAMETIME", "YG_SNAPTIME",
    "ORCA_TEST_PERF", "ORCA_TEST_SLOW", "ORCA_PERF_AUTO", "ORCA_PRECISE_SPIN_US",
};

inline const char* Setting(std::string_view name, const char* value)
{
  if (!value)
    return "default";
  if (std::find(std::begin(switches), std::end(switches), name) == std::end(switches))
    return "set";
  const std::string_view v(value);
  if (v == "sync" || v == "off" ||
      (!v.empty() && v.size() <= 20 && v.find_first_not_of("0123456789.,x-") == v.npos))
    return value;
  return "set";
}

inline void ApplyOverrides()
{
  const char* raw = std::getenv("ORCA_TEST_COMMANDS");
  if (!raw)
    return;
  // setenv can invalidate getenv pointers. Copy first, including when the command overrides itself.
  const std::string copy(raw);
  std::string_view commands(copy);
  std::string remaining;
  bool consumed = false;
  bool replaced_commands = false;
  while (!commands.empty())
  {
    const auto space = commands.find_first_of(" \t\r\n");
    auto token = commands.substr(0, space);
    commands.remove_prefix(space == commands.npos ? commands.size() : space + 1);
    if (token.empty())
      continue;
    if (!token.starts_with("env:"))
    {
      if (!remaining.empty())
        remaining += ' ';
      remaining += token;
      continue;
    }
    consumed = true;
    token.remove_prefix(4);
    while (!token.empty())
    {
      const auto end = token.find(';');
      const auto pair = token.substr(0, end);
      token.remove_prefix(end == token.npos ? token.size() : end + 1);
      const auto eq = pair.find('=');
      const std::string name(pair.substr(0, eq));
      if (eq == pair.npos || !(name.starts_with("YG_") || name.starts_with("ORCA_")) ||
          name == "YG_" || name == "ORCA_" ||
          name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") !=
              name.npos)
      {
        std::fputs("ORCA_DIAG_ENV_OVERRIDE rejected invalid assignment\n", stderr);
        continue;
      }
      const std::string value(pair.substr(eq + 1));
#ifdef _WIN32
      const int result = _putenv_s(name.c_str(), value.c_str());
#else
      const int result = setenv(name.c_str(), value.c_str(), 1);
#endif
      replaced_commands |= !result && name == "ORCA_TEST_COMMANDS";
      std::fprintf(stderr, "ORCA_DIAG_ENV_OVERRIDE %s %s=%s\n", result ? "failed" : "applied",
                   name.c_str(), Setting(name, value.c_str()));
    }
  }
  // Existing consumers compare the entire value to "1" or "no_direct".
  if (consumed && !replaced_commands)
  {
#ifdef _WIN32
    _putenv_s("ORCA_TEST_COMMANDS", remaining.c_str());
#else
    if (remaining.empty())
      unsetenv("ORCA_TEST_COMMANDS");
    else
      setenv("ORCA_TEST_COMMANDS", remaining.c_str(), 1);
#endif
  }
}
}  // namespace Orca::PresentDiag
#endif
