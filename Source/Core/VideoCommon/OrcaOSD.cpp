// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Brawl Online builds only (ORCA_BRAWL_ONLINE): Orca's additions to the core's on-screen
// messages. Other builds have them in VideoCommon/OnScreenDisplay.cpp.

#include "VideoCommon/OrcaOSD.h"

#include <algorithm>
#include <mutex>
#include <string>
#include <utility>

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

namespace OSD
{
void DiscardTypedMessage(MessageType type)
{
  // The core has no removal of its own: a new, empty message of the type replaces the old one
  // (both go at the next DrawMessages, the empty one after its one frame).
  AddTypedMessage(type, {}, 0);
}

namespace
{
std::mutex s_host_overlay_mutex;
std::function<void()> s_host_overlay;
std::function<void()> s_host_overlay_release;
}  // namespace

void SetHostOverlay(std::function<void()> draw, std::function<void()> release)
{
  std::lock_guard lock{s_host_overlay_mutex};
  s_host_overlay = std::move(draw);
  s_host_overlay_release = std::move(release);
}

void DrawHostOverlay()
{
  std::lock_guard lock{s_host_overlay_mutex};
  if (s_host_overlay)
    s_host_overlay();
}

void DrawMessagesAndHostOverlay()
{
  std::lock_guard lock{s_host_overlay_mutex};
  if (s_host_overlay)
    s_host_overlay();
  else
    DrawMessages();
}

void ReleaseHostOverlay()
{
  std::lock_guard lock{s_host_overlay_mutex};
  if (s_host_overlay_release)
    s_host_overlay_release();
}

float MessagesBottom()
{
  // The core does not report it, so read it off the windows its DrawMessages made this frame:
  // "osd_0", "osd_1", ... one per message drawn, top to bottom. Like the other builds' value, it is
  // where a next message would start (the last one's bottom and the gap between messages), 0 when
  // none was drawn. Call it on the video thread, after DrawMessages in the same frame.
  if (!ImGui::GetCurrentContext())
    return 0.0f;
  // The core's gap between messages (its OnScreenDisplay.cpp WINDOW_PADDING).
  constexpr float WINDOW_PADDING = 4.0f;
  float bottom = 0.0f;
  for (int index = 0;; ++index)
  {
    const ImGuiWindow* const window = ImGui::FindWindowByName(fmt::format("osd_{}", index).c_str());
    if (!window || !window->Active)
      break;
    bottom = std::max(bottom, window->Pos.y + window->Size.y +
                                  WINDOW_PADDING * ImGui::GetIO().DisplayFramebufferScale.y);
  }
  return bottom;
}
}  // namespace OSD
