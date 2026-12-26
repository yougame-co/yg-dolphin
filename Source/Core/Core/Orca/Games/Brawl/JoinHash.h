// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>
#include <string>

#include "Common/CommonTypes.h"

namespace Orca::Brawl
{
// SHA-256 over P+'s effective gp-v29 ranges in guest address order. Empty on resolution failure.
std::string JoinHash(std::span<const u8> mem1, std::span<const u8> mem2);
}
