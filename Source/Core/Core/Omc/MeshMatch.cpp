// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/MeshMatch.h"

#include <algorithm>

#include "Core/Omc/YouGameMatch.h"
#include "omc/brawl_pplus0.h"

namespace Omc::YouGame
{
std::unique_ptr<MeshSession> MeshMatch::Open(LiveResults live, const Digest& fingerprint, u64 now,
                                             u32 frame_us, u8 prediction, u8 delay)
{
  if (std::exchange(m_taken, true))
    return {};
  // The finder holds this attempt's room until the report below is queued.
  live.OnReported([reported = reported](bool counted) { Reported(reported, counted); });
  const auto& rules = admission->Rules();
  const MeshDeclaration declared{rules.mode, rules.HelloRelease(), rules.k,
                                 rules.min,  rules.max_local,      rules.local_players};
  auto c = admission->Config();
  // Field 10, as TeamSetup::Admit checks: a pool's declared release ("" sends none), none in a
  // private launch. A peer whose own release differs, a kit's none included, refuses it at HELLO.
  // Two Orcas of different builds never get this far in a launch: HELLO binds all four seats to
  // one ticket, the ticket to one offer, and each Orca took that offer only for its own build.
  c.engine_release = rules.HelloRelease();
  c.build = "Orca";
  c.frame_us = frame_us;
  c.first_frame = OMC_BPP0_START_FRAME;
  c.hash_every = OMC_BPP0_EVERY;
  c.delay = delay;
  c.max_prediction = prediction;
  c.unix_time = now;
  std::ranges::copy(fingerprint, c.fingerprint);
  const bool dropped = void_all.load();
  if (!dropped)
  {
    auto session = MeshSession::Open(c, std::exchange(callbacks, {}), declared,
                                     [&](const Peers&) { return std::move(live); },
                                     admission->VoucherKeys());
    if (session)
      return session;
  }
  // Open takes the results only on success, and owns even a rejected link.
  void_all = true;
  omc_event_v4 refused{};
  refused.struct_size = sizeof refused;
  refused.type = dropped ? OMC_VOID_ALL_V4 : OMC_REJECTED;
  live.Event(refused);
  return {};
}
}  // namespace Omc::YouGame
