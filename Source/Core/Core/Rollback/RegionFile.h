// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Core/Orca/Audio/Nw4rHooks.h"
#include "Core/Rollback/RegionRing.h"

namespace Orca
{
struct Profile;
}

namespace Rollback::RegionFile
{
// Copy guest-order bytes, returning false for unavailable memory. Called synchronously.
using Reader = std::function<bool(u32 address, void* out, u32 size)>;
struct Resolved
{
  RegionRing::Ranges set;
  RegionRing::Ranges exclude;
  std::optional<Orca::Audio::Nw4rTable> nw4r;
  bool operator==(const Resolved&) const = default;
};

// Check the document and static layout without reading memory. Returns the reason on failure.
std::optional<std::string> Validate(std::string_view json);

// Validate and resolve a JSON document against retail MEM1/MEM2. The result is (set minus
// removals, exclusions), each sorted and merged. Optional dump receives labeled .runs text.
std::optional<Resolved> Resolve(const Reader& read, std::string_view json,
                                std::string* error = nullptr, std::string* dump = nullptr);

// CPU thread, once at the start barrier after I/O settles. Load the active manifest's file,
// check the profile and live boundary word, and resolve using the actual RAM sizes.
// Optional labels correspond one-to-one to the resolved set, before exclusions.
// On failure (including no declaration) stay in whole-machine mode.
std::optional<Resolved> ResolveActive(Core::System& system, std::string* error = nullptr,
                                      std::string* dump = nullptr,
                                      std::vector<std::string>* labels = nullptr);

// Same checks for a session that uses a packaged profile without activating its patches.
std::optional<Resolved> ResolveProfile(Core::System& system, const Orca::Profile& profile,
                                       std::string_view id, std::string* error = nullptr,
                                       std::string* dump = nullptr,
                                       std::vector<std::string>* labels = nullptr);
}  // namespace Rollback::RegionFile
