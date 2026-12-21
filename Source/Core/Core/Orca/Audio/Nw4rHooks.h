// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <string_view>

#include "Common/CommonTypes.h"

namespace Core
{
class CPUThreadGuard;
class System;
}

namespace Orca::Audio
{
// nw4r ABI. The region document supplies every instruction site, including the target
// of each relative bl. Never install a partial table.
struct Nw4rTable
{
  enum Index : size_t { Wave, Sequence, Stream, Attach, Stop, Count };
  struct Site
  {
    u32 address = 0;
    u32 word = 0;
    bool operator==(const Site&) const = default;
  };
  static constexpr std::array<const char*, Count> KEYS{
      "waveAlloc", "seqAlloc", "streamAlloc", "setupAttach", "stop"};
  static constexpr std::array<std::string_view, Count> HOOKS{
      "Nw4rWave", "Nw4rSequence", "Nw4rStream", "Nw4rAttach", "Nw4rStop"};
  std::array<Site, Count> sites{};
  bool operator==(const Nw4rTable&) const = default;
};

namespace Nw4rHooks
{
bool Install(Core::System& system, const Nw4rTable& table);
void Uninstall(Core::System& system);
void BeginPass(int frame);
void EndPass();
// A guest Stop returns to this same loop top. Do not advance the scheduler until done.
bool RunStops(Core::System& system, u32 loop_top);

void Wave(const Core::CPUThreadGuard& guard);
void Sequence(const Core::CPUThreadGuard& guard);
void Stream(const Core::CPUThreadGuard& guard);
void Attach(const Core::CPUThreadGuard& guard);
void Stop(const Core::CPUThreadGuard& guard);
}  // namespace Nw4rHooks
}  // namespace Orca::Audio
