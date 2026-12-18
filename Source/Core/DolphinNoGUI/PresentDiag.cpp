// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Common/OrcaPresentDiag.h"
#include "DolphinNoGUI/DiagOverrides.h"

#include <fmt/format.h>

#include "Core/Orca/UX/Overlay.h"
#include "Core/Orca/UX/TextEntry.h"

namespace Orca::PresentDiag
{
// First object in the NoGUI executable, ahead of the core libraries' static knob readers.
#if defined(__clang__) || defined(__GNUC__)
__attribute__((constructor(101))) static void BeforeStartup()
{
  ApplyOverrides();
}
#else
static const auto s_before_startup = (ApplyOverrides(), true);
#endif

Reporter::Reporter()
{
  std::string settings;
  for (const auto name : switches)
    settings += fmt::format(" {}={}", name, Setting(name, std::getenv(name.data())));
  fmt::print(stderr, "omc diagnostic: ORCA_DIAG_ENV_OVERRIDE enabled{}\n", settings);
  m_thread = std::thread([this, settings = std::move(settings)] {
    std::unique_lock lock(m_mutex);
    while (!m_wake.wait_for(lock, std::chrono::seconds(2), [this] { return m_stop; }))
    {
      const auto sample = window_sample.load();
      fmt::print(stderr,
                 "omc present diagnostic: vi={} hook={} attempt={} picture={} submitted={} "
                 "completed={} dropped={} no_drawable={} deferred={} drained={} fifo_ms={} "
                 "swap_ms={} acquire_ms={} pace_ms={} embedded={} requested={} parent={} "
                 "ordered={} focused={} occluded={} hidden={} surface={} window={}x{} "
                 "layer_hidden={} layer={}x{} ui_age_ms={} host_visible={} pad_captured={} "
                 "input_gate={} virtual_pad={} immediate_xfb={} vsync={} present_drawable={} "
                 "session={} hosted_pool={} activity={} cpu_qos={} room_qos={} controller_qos={} "
                 "dual={} ng={} read_wait={} idle_sleep={}{}\n",
                 fields.load(), boundaries.load(), attempts.load(), pictures.load(), submitted.load(),
                 displayed.load(), dropped.load(), no_drawable.load(), deferred.load(), drained.load(),
                 fifo.Milliseconds(), swap.Milliseconds(), acquire.Milliseconds(), pace.Milliseconds(),
                 embedded.load(), requested.load(), parent_visible.load(), ordered.load(),
                 focused.load(), occluded.load(), hidden.load(), surface.load(), window_w.load(),
                 window_h.load(), layer_hidden.load(), layer_w.load(), layer_h.load(),
                 sample ? static_cast<std::int64_t>((NowUs() - sample) / 1000) : -1,
                 UX::HostVisible(), UX::TextEntry::PadCaptured(), input_gate.load(),
                 virtual_pad.load(), immediate_xfb.load(), vsync.load(), present_drawable.load(),
                 session.load(), hosted_pool.load(), activity.load(), cpu_qos.load(), room_qos.load(),
                 controller_qos.load(), dual.load(), ng.load(), read_wait.load(), idle_sleep.load(),
                 settings);
      std::fflush(stderr);
    }
  });
}

Reporter::~Reporter()
{
  {
    std::lock_guard lock(m_mutex);
    m_stop = true;
  }
  m_wake.notify_one();
  m_thread.join();
}
}  // namespace Orca::PresentDiag
