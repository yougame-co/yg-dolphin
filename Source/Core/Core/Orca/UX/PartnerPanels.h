// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <vector>

namespace Orca::UX
{
// Modules register permanent callbacks during UI initialization, before the first frame.
// Reinitializing the UI preserves draw order. Panels use TextEntry for keyboard and pad capture.
class PartnerPanels
{
public:
  using DrawCallback = void (*)();

  static PartnerPanels& Get()
  {
    static PartnerPanels panels;
    return panels;
  }

  void Register(DrawCallback draw)
  {
    if (draw && std::ranges::find(m_panels, draw) == m_panels.end())
      m_panels.push_back(draw);
  }

  // Video thread, inside the ImGui frame. Closed panels draw nothing.
  void Draw() const
  {
    for (const auto draw : m_panels)
      draw();
  }

private:
  std::vector<DrawCallback> m_panels;
};
}  // namespace Orca::UX
