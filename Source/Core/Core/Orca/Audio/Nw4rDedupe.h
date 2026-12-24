// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <deque>
#include <map>
#include <optional>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/Rollback/RegionRing.h"

namespace Orca::Audio
{
// One match on the CPU thread. History follows the corrected timeline, but the pool's
// allocation generations, like the voices themselves, never rewind.
class Nw4rDedupe
{
public:
  struct Sound
  {
    u32 id, object, handle;
    u64 generation;
    bool stream;
  };

  void Begin(int frame);
  void End();
  std::optional<Sound> Match(u32 id, u32 handle);
  void Reattaching(const Sound& sound) { m_match = sound; }
  void Attached(u32 id, u32 object, u32 handle, bool stream);
  bool Current(const Sound& sound) const;
  bool IgnoreStop(u32 object) const;
  std::optional<Sound> NextStop();

private:
  struct Pass
  {
    int frame = -1;
    std::vector<Sound> sounds;
  };
  std::array<Pass, Rollback::RegionRing::SLOTS> m_history;
  std::map<u32, u64> m_generation;
  std::vector<Sound> m_remaining;
  std::deque<Sound> m_stops;
  std::optional<Sound> m_match;
  Pass* m_pass = nullptr;
  bool m_rerun = false;
};
}  // namespace Orca::Audio
