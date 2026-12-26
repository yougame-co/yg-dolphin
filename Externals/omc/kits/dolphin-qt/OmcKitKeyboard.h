// Keyboard state for the embedded Windows render window.
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once

#include <array>
#include <atomic>

namespace OmcKitQt::detail
{
// Written by the Qt thread, read by Dolphin's pad and hotkey threads.
class Keyboard
{
public:
  const std::atomic<bool>& Key(unsigned scan) const { return m_down[scan]; }

  void SetKey(unsigned scan, bool down, bool repeat)
  {
    if (!scan || repeat)
      return;
    // Qt's Windows plugin prefixes extended keys with E0 (older Qt used
    // bit 8). DirectInput uses bit 7. Preserve the distinction between
    // arrows and the otherwise identical keypad scan codes.
    const bool extended = (scan & 0xff00) == 0xe000 || (scan & 0x100);
    m_down[(scan & 0x7f) | (extended ? 0x80 : 0)].store(down, std::memory_order_relaxed);
  }

  void Release()
  {
    for (auto& key : m_down)
      key.store(false, std::memory_order_relaxed);
  }

private:
  std::array<std::atomic<bool>, 256> m_down{};
};
}  // namespace OmcKitQt::detail
