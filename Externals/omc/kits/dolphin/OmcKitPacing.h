// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once

#include "OmcKit.h"

namespace OmcKit
{
// Keep driver configuration and ownership tied to the same fork declaration.
class Pacing
{
public:
  // Returns true once to report why the fork retains its limiter.
  bool Configure(const Options& options, omc_drv_config& config)
  {
    m_enabled = options.honours_pacing;
    config.pacing = m_enabled;
    if (m_enabled || m_reported)
      return false;
    m_reported = true;
    return true;
  }

  bool Owns(bool live_session) const { return m_enabled && live_session; }

private:
  bool m_enabled = false;
  bool m_reported = false;
};
}  // namespace OmcKit
