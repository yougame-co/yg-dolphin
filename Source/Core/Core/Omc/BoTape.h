// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <fstream>
#include <vector>

#include "Common/Logging/Log.h"
#include "Core/Omc/LoadWait.h"
#include "Core/Omc/Match.h"
#include "Core/Orca/BoProto/Types.h"
#include "Core/Rollback/Diag.h"
#include "Core/Rollback/RerunHide.h"
#include "Core/Rollback/SessionPort.h"
#include "omc/record.h"

namespace Omc
{
// Offline only. The record supplies the stage, fighters and barrier, the tape supplies BOTH
// seats' 64-byte game pads, including delay fill. No game socket or controller sampler.
class BoTape final : public Match
{
  using Clock = std::chrono::steady_clock;
  static constexpr int WINDOW = Orca::BoProto::PREDICTION_WINDOW;
  static constexpr int PAD_BYTES = Orca::BoProto::PAD_BYTES;
  static constexpr int MAX_FRAMES = 2 * 60 * 60 * 60;  // two hours at 60 Hz
  using Pair = std::array<std::array<u8, PAD_BYTES>, 2>;
  static_assert(sizeof(Pair) == 128 && OMC_BPP0_PAD_BYTES == PAD_BYTES);

public:
  BoTape(omc_record* setup, const std::string& path)
  {
    std::unique_ptr<omc_record, decltype(&omc_record_free)> owner(setup, omc_record_free);
    size_t size = 0;
    const u8* data = omc_record_setup(setup, &size);
    const auto depth = EnvVar("YG_BENCH");
    const auto [end, err] = std::from_chars(depth.data(), depth.data() + depth.size(), m_depth);
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto bytes = static_cast<std::streamoff>(file.tellg());
    if (!data || omc_bpp0_setup_decode(&m_setup, data, size) != 0 ||
        err != std::errc{} || end != depth.data() + depth.size() || m_depth < 1 || m_depth > WINDOW ||
        PlayedPorts(m_setup) != 3 || m_setup.ports[0].state || m_setup.ports[1].state ||
        m_setup.start_frame != OMC_BPP0_START_FRAME || bytes <= 0 ||
        bytes > static_cast<std::streamoff>(MAX_FRAMES * sizeof(Pair)) || bytes % sizeof(Pair) != 0)
    {
      Fail("expected an OMR setup, YG_BENCH=1..7 and a two-seat pad tape");
      return;
    }
    m_inputs.resize(bytes / sizeof(Pair));
    if (!file.seekg(0).read(reinterpret_cast<char*>(m_inputs.data()), bytes))
      Fail("short pad tape");
  }

private:
  bool Prepare(Core::System&, const Guest&, u32) override { return !m_finished; }
  bool AtStart(Core::System&, const Guest& g) override
  {
    const auto refused = WriteBarrier(g, m_setup);
    if (!refused.empty())
      Fail("incompatible setup");
    return !m_finished;
  }

  void NextFrame(Core::System& system, const Guest&) override
  {
    if (!m_ring)
    {
      if (Rollback::RingPort::Active())
        return Fail("another session owns the ring");
      m_ring = std::make_unique<Rollback::RingPort>(system, WINDOW, true);
      m_ring->AllowCopyOnWrite();
      m_ring->SetSpreadRerunLateness(false);
    }
    // Charge from immediately before Load through the last re-run, including intermediate
    // saves. The next first run's save belongs to that frame, outside the burst.
    if (m_frame == m_high && m_ring->Resimulating())
    {
      m_ms += std::chrono::duration<double, std::milli>(Clock::now() - m_start).count();
      m_ring->SetResimulating(false);
      ++m_bursts;
    }
    if (m_frame == static_cast<int>(m_inputs.size()))
    {
      if (!m_bursts)
        return Fail("tape ended before first rollback");
      NOTICE_LOG_FMT(ROLLBACK,
                     "BO tape frames {} depth {} rollbacks {} reruns {} hidden {} ms/rollback "
                     "{:.3f} ms/rerun {:.3f}",
                     m_frame, m_depth, m_bursts, m_bursts * m_depth,
                     Rollback::RerunHide::HiddenPasses(), m_ms / m_bursts,
                     m_ms / (m_bursts * m_depth));
      Rollback::Diag::LogSummary();
      Stop();
      return;
    }
    m_ticks[m_frame % m_ticks.size()] = LoadWait::WaitedTicks();
    if (!m_ring->Save(m_frame))
      return Fail("ring save");
    if (m_frame >= 300 && m_frame % 60 == 0 && m_frame != m_last_load)
    {
      m_last_load = m_frame;
      m_frame -= m_depth;
      m_start = Clock::now();
      if (!m_ring->Load(m_frame))
        return Fail("ring load");
      LoadWait::SetWaitedTicks(m_ticks[m_frame % m_ticks.size()]);
      m_ring->SetResimulating(true);
    }
    Rollback::RerunHide::SetRerunFollows(m_frame + 1 < m_high);
    m_ring->SetPads(m_frame, {});
    m_pads[0] = m_inputs[m_frame][0];
    m_pads[1] = m_inputs[m_frame][1];
    ++m_frame;
    m_high = std::max(m_high, m_frame);
  }

  void Stop()
  {
    m_ring.reset();
    End();
    m_finished = true;
  }
  void Fail(const char* reason)
  {
    ERROR_LOG_FMT(ROLLBACK, "BO tape failed: {}", reason);
    Stop();
  }
  void Left() override { Fail("left match before tape ended"); }

  std::vector<Pair> m_inputs;
  std::unique_ptr<Rollback::RingPort> m_ring;
  std::array<s64, WINDOW + 2> m_ticks{};
  int m_frame = 0, m_high = 0, m_last_load = -1, m_depth = 0, m_bursts = 0;
  Clock::time_point m_start{};
  double m_ms = 0;
};
}  // namespace Omc
