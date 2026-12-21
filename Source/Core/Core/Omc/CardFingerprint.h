// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Which gameplay files the player's SD card has: two builds play each other only with the same ones.
// Menus, music and costumes don't count. Ported from Brawl Online's core.

#pragma once

#include <array>
#include <optional>
#include <string>

#include "Common/CommonTypes.h"

namespace Omc
{
using Fingerprint = std::array<u8, 32>;

// Reads every gameplay file: a few seconds.
std::optional<Fingerprint> CardFingerprint(const std::string& image_path);
}  // namespace Omc
