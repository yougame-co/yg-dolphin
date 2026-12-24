// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string_view>

namespace VideoCommon
{
// ORCA_BROADCAST_NOFLUSH: "1" defers the broadcast flush to the window present on every eligible
// backend, "0" never does. Unset (or anything else): on for D3D11 only, where bench run 6 measured
// ~0.35 ms of flush saved and no host p99 change (multiplayer-catalog-lead, 12-21).
constexpr bool BroadcastNoFlushRequested(std::string_view value, std::string_view backend)
{
  if (value == "1")
    return true;
  if (value == "0")
    return false;
  return backend == "D3D";
}

constexpr bool BroadcastWindowPresent(bool skip_window, bool test_target, bool headless,
                                      bool utility_drawing)
{
  return !skip_window && !test_target && !headless && utility_drawing;
}

// Metal, Vulkan and D3D12 submit even after a failed bind. D3D11 reports the outcome
// of DXGI Present. A GL context swap need not flush on a lost surface.
constexpr bool CanDeferBroadcastFlush(std::string_view backend, bool will_present)
{
  return will_present &&
         (backend == "Metal" || backend == "Vulkan" || backend == "D3D12" || backend == "D3D");
}

enum class PresentSubmission
{
  Submitted,
  SkippedOrFailed,
  DeviceLost,
};

constexpr bool NeedsBroadcastFlushFallback(PresentSubmission result)
{
  return result == PresentSubmission::SkippedOrFailed;
}

struct BroadcastPresentation
{
  bool capture;
  bool skip_window;
};

// The XFB belongs to emulation, not the surface. Empty, hidden and duplicate window frames
// still feed the sink. With no sink, keep the usual window path and duplicate-frame policy.
constexpr BroadcastPresentation ChooseBroadcastPresentation(bool active, bool has_xfb,
                                                            bool visible, int width, int height,
                                                            bool window_requested = true)
{
  return {active && has_xfb,
          !window_requested || (active && (!visible || width <= 0 || height <= 0))};
}
}  // namespace VideoCommon
