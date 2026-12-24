// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <mutex>
#include <optional>
#include <span>
#include <utility>

#include "Core/Omc/LocalPad.h"
#include "Core/Omc/OMC0/session.h"

namespace Omc
{
// A split freezes the pad at the deadline, then the game's bytes at
// the corrected boundary. A wait consumes neither. Ordinary reads still happen on every try.
class FrameInput
{
public:
  struct Sample
  {
    PadSource source = PadSource::None;
    GCPadStatus pad{};
    std::optional<GCPadStatus> raw;
  };
  using Bytes = std::array<u8, PAD_BYTES>;

  // CPU thread except for BuildSuggestion.
  bool Pending() const { return m_sample.has_value(); }

  template <typename Read>
  void Capture(Read read)
  {
    if (Pending())
      return;
    {
      // Close the slot before reading. Even a sampler read already in flight must
      // pass this lock to build a packet. Never hold it across the hardware read.
      std::lock_guard lock(m_sctx_lock);
      m_sctx.ok = 0;
      m_suspended = true;
    }
    m_sample = read();
  }

  template <typename Read, typename Encode>
  void Submit(omc0_session* session, int port, Read read, Encode encode)
  {
    if (!Pending())
    {
      if (const auto input = encode(read()))
        omc0_add_input(session, port, input->data());
      return;
    }
    if (!m_submitted)
      m_submitted = encode(*m_sample);
    if (m_submitted)
      omc0_add_input(session, port, m_submitted->data());
  }

  bool Advance(bool rolling_back)
  {
    if (rolling_back || !Pending())
      return false;
    m_submitted.reset();
    m_sample.reset();
    return true;
  }

  void Cancel(omc0_session* session)
  {
    if (m_submitted && session)
      omc0_cancel_input(session);
    m_submitted.reset();
    m_sample.reset();
  }

  // Called after updates and on forward advance. A wait still targets the frozen
  // frame. When the next slot opens, let the sampler forget changes it couldn't send.
  bool PrepareSuggestions(omc0_session* session)
  {
    if (Pending())
      return false;
    std::lock_guard lock(m_sctx_lock);
    omc0_suggest_prepare(session, &m_sctx);
    return std::exchange(m_suspended, false);
  }

  std::size_t BuildSuggestion(int port, const u8* input, std::span<u8> packet)
  {
    std::lock_guard lock(m_sctx_lock);
    return omc0_suggest_build(&m_sctx, port, input, packet.data(), packet.size());
  }

  u32 TakeSent()
  {
    std::lock_guard lock(m_sctx_lock);
    return std::exchange(m_sctx.sent, 0);
  }

private:
  std::mutex m_sctx_lock;
  omc0_suggest_ctx m_sctx{};
  bool m_suspended = false;
  std::optional<Sample> m_sample;
  std::optional<Bytes> m_submitted;
};
}  // namespace Omc
