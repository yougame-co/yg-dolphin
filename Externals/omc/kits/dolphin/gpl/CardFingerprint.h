// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Which gameplay files the player's SD card has: two builds play each other only with the same ones.
// Menus, music and costumes don't count. Ported from Brawl Online's core, by way of Orca
// (Source/Core/Core/Omc/CardFingerprint at 4935a83f96). This header has no Dolphin types, so a game
// module includes it; the source reads the card Dolphin is configured with.

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>

namespace OmcKit::Card
{
using Fingerprint = std::array<uint8_t, 32>;

// Every gameplay file under `folder` of the card image at `image_path`, under omc_fp rules `rules` of
// profile `profile`: a few seconds. Nothing when the card can't be read whole.
std::optional<Fingerprint> CardFingerprint(const std::string& image_path, const char* folder,
                                           const char* profile, const char* rules);

// Dolphin's Wii SD card image (File::GetUserPath(F_WIISDCARDIMAGE_IDX)), as Orca reads it.
std::string WiiSdImagePath();
}  // namespace OmcKit::Card
