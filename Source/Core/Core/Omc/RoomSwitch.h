// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "Core/Omc/Match.h"
#include "Core/Omc/TeamSetup.h"

namespace Omc
{
// A launch reserves one room. Changing rooms replaces this value on the CPU and finder
// threads, never the process environment or a declaration already frozen for an attempt.
struct HostedRoom
{
  std::string code;
  std::string pool;
  MeshDeclaration declaration{};
  LivePath path = LivePath::Standard;

  static HostedRoom Launch();
  static std::optional<HostedRoom> Parse(std::string_view arguments, std::string* code);
};

bool ValidPool(std::string_view pool);
unsigned DeclarationCount(std::string_view value);

// The app reserves a seat for either role. The welcome must place both this seat and
// the room owner in the destination roster. They can be different players.
struct RoomSwitch
{
  HostedRoom room;
  u64 generation = 0;
  std::chrono::steady_clock::time_point deadline;
  // The finder can drain the old connection while the CPU leaves the select screens. Only
  // after the CPU releases ready may it mint the next ticket (or report the CPU's refusal).
  std::string failure;
  std::string_view failure_check;  // Static diagnostic only, never part of the app reply.
  std::string fingerprint;
  std::atomic<bool> ready = false;
  // The window can fail a request before the CPU even takes it. Keep ownership until the
  // CPU has torn down that generation and settled any controller changes.
  enum class Outcome
  {
    Pending,
    Failed,
    Switched
  };
  std::atomic<Outcome> outcome = Outcome::Pending;
};
}  // namespace Omc

namespace Orca::Online
{
bool RoomSwitchPending();
std::shared_ptr<Omc::RoomSwitch> TakeRoomSwitch();
void AcknowledgeRoomFailure(const Omc::RoomSwitch& request);
bool FinishRoomSwitch(const Omc::RoomSwitch& request, std::string_view failure);
}  // namespace Orca::Online
