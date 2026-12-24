// The kit owns this binding for as long as the driver can call it.
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once

#include <optional>
#include <utility>

#include "OmcKit.h"

namespace OmcKit::detail
{
// Only the boundary's pending-load branch grants access, on this thread, for this
// port and this one call. In particular, a save or a nested hook cannot reload.
inline thread_local void* boundary_target = nullptr;
inline bool LoadAtBoundary(const RollbackPort& port, uint32_t frame)
{
  struct Scope
  {
    void* previous;
    ~Scope() { boundary_target = previous; }
  } scope{std::exchange(boundary_target, port.ctx)};
  return port.load && port.load(port.ctx, frame);
}

class RingPort
{
public:
  RollbackPort2 Bind(const StateRing& ring)
  {
    m_ring = ring;
    RollbackPort2 port{};
    port.ctx = this;
    port.begin = [](void* p, int depth) { Self(p).Begin(depth); };
    port.end = [](void* p) { Self(p).End(); };
    port.save = [](void* p, uint32_t frame) { Self(p).Save(frame); };
    port.load = [](void* p, uint32_t frame) {
      if (boundary_target != p)
        return false;
      boundary_target = nullptr;
      return Self(p).Load(frame);
    };
    port.resimulating = [](void* p, bool on) { Self(p).Run(on); };
    port.reset_pacing = [](void* p) {
      if (const auto reset = Self(p).m_ring.reset_pacing)
        reset();
    };
    port.max_states = ring.max_states;
    if (ring.step)
      port.step = [](void* p, uint32_t frame) { Self(p).m_ring.step(frame); };
    return port;
  }

private:
  static RingPort& Self(void* p) { return *static_cast<RingPort*>(p); }
  void Begin(int depth)
  {
    End();
    if (m_ring.begin)
      m_ring.begin(depth);
    if (m_ring.expand)
      m_ring.expand(depth + 2);
    m_active = true;
  }
  void End()
  {
    if (!m_active)
      return;
    Run(false);
    if (m_ring.end)
      m_ring.end();
    m_active = false;
  }
  void Save(uint32_t frame)
  {
    if (m_active && m_saved != frame)
    {
      m_ring.save(frame);
      m_saved = frame;
    }
  }
  bool Load(uint32_t frame)
  {
    if (!m_active)
      return false;
    if (m_ring.has && !m_ring.has(frame))
      return FailedLoad();
    m_saved.reset();
    int back = 0;
    if (m_ring.load_back)
    {
      // The newest slot cannot be loaded. Sparse saves and resimulation make
      // current_frame - frame unreliable, so ask for the tag AFTER this push.
      m_ring.save(m_ring.untagged);
      back = m_ring.slots_back(frame);
      if (back < 1 || (m_ring.max_states > 0 && back >= m_ring.max_states))
        return FailedLoad();
    }
    if (!m_batch && m_ring.resim_begin)
      m_ring.resim_begin();
    m_batch = true;
    const bool loaded = m_ring.load_back ? m_ring.load_back(back) : m_ring.load(frame);
    return loaded || FailedLoad();
  }
  bool FailedLoad()
  {
    if (m_batch)
      Run(false);  // also close an earlier batch when a second correction misses
    return false;
  }
  void Run(bool on)
  {
    m_saved.reset();
    m_batch = on;
    if (m_ring.resim_set)
      m_ring.resim_set(on);
  }

  StateRing m_ring{};
  std::optional<uint32_t> m_saved;
  bool m_active = false;
  bool m_batch = false;
};
}  // namespace OmcKit::detail
