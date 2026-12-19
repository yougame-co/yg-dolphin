// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Audio/Nw4rDedupe.h"

#include <algorithm>

namespace Orca::Audio
{
void Nw4rDedupe::Begin(int frame)
{
  m_pass = &m_history[frame % m_history.size()];
  m_rerun = m_pass->frame == frame;
  if (m_rerun)
    m_remaining.swap(m_pass->sounds);
  else
    m_pass->sounds.clear();
  m_pass->frame = frame;
}

void Nw4rDedupe::End()
{
  for (const auto& sound : m_remaining)
  {
    if (!sound.stream)
      m_stops.push_back(sound);
  }
  m_remaining.clear();
  m_match.reset();
  m_pass = nullptr;
}

std::optional<Nw4rDedupe::Sound> Nw4rDedupe::Match(u32 id, u32 handle)
{
  // Prefer the original handle for repeated ids. The game's free-slot handle table can
  // also assign a different slot on the corrected run, so fall back to occurrence order.
  auto it = std::ranges::find_if(m_remaining, [&](const Sound& sound) {
    return sound.id == id && sound.handle == handle;
  });
  if (it == m_remaining.end())
    it = std::ranges::find(m_remaining, id, &Sound::id);
  if (it == m_remaining.end())
    return {};
  const auto sound = *it;
  m_remaining.erase(it);
  return sound;
}

void Nw4rDedupe::Attached(u32 id, u32 object, u32 handle, bool stream)
{
  if (!m_pass)
    return;
  const bool reused = m_match && m_match->object == object && m_match->id == id && Current(*m_match);
  const u64 generation = reused ? m_match->generation : ++m_generation[object];
  m_pass->sounds.push_back({id, object, handle, generation, stream});
  m_match.reset();
}

bool Nw4rDedupe::Current(const Sound& sound) const
{
  const auto it = m_generation.find(sound.object);
  return it != m_generation.end() && it->second == sound.generation;
}

bool Nw4rDedupe::IgnoreStop(u32 object) const
{
  if (!m_pass || !m_rerun)
    return false;
  // A rolled-back handle can still point into the future. Let the corrected pass
  // re-attach the object or retire it itself once it reaches that start.
  const auto same = [&](const Sound& s) { return s.object == object && Current(s); };
  return std::ranges::any_of(m_remaining, same) ||
         std::ranges::any_of(m_history, [&](const Pass& pass) {
           return pass.frame > m_pass->frame && std::ranges::any_of(pass.sounds, same);
         });
}

std::optional<Nw4rDedupe::Sound> Nw4rDedupe::NextStop()
{
  if (m_stops.empty())
    return {};
  const auto sound = m_stops.front();
  m_stops.pop_front();
  return sound;
}
}  // namespace Orca::Audio
