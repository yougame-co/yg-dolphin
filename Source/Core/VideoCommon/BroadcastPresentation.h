// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string_view>

namespace VideoCommon
{
constexpr bool BroadcastNoFlushRequested(std::string_view value)
{
  return value == "1";
}

// PresentBackbuffer submits the command buffer on these backends even when BindBackbuffer
// failed. D3D11 can skip Present, and a GL context swap need not flush on a lost surface.
constexpr bool CanDeferBroadcastFlush(std::string_view backend, bool will_present)
{
  return will_present && (backend == "Metal" || backend == "Vulkan" || backend == "D3D12");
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
