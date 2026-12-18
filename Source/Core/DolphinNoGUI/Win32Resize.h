// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// WM_SIZE can also arrive via DefWindowProc(WM_WINDOWPOSCHANGED) during the shutdown
// join. The sender may own the swap mutex or be destroying the presenter. Pass the
// owning pointer by reference so we don't even read it after the platform stops.
inline void ResizeWin32Surface(const auto* platform, const auto& presenter)
{
  if (platform && platform->IsRunning() && presenter)
    presenter->ResizeSurface();
}
