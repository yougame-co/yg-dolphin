// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <string>

#include "Common/CommonTypes.h"

// Recorded by the normal local rollback writer. The worker removes local-only spans
// before compression. A reader checks the directory before touching emulation, then
// checks each offset again where the serializer actually consumes the field.
namespace Common
{
enum class JoinField : u32
{
  Selector,  // EXI, SI, HSP, disc, Wii Remote, IOS title
  Local,     // regenerated locally (including the complete IOSC table)
  Inactive,   // session-disallowed IOS devices never run a restore hook
  Handles,   // filesystem and descriptors must equal the origin
  Events,
  Gather,
};
struct JoinSpan
{
  JoinField field{};
  u32 offset = 0;
  u32 size = 0;
};
struct JoinLayout
{
  std::array<JoinSpan, 128> spans{};
  u32 count = 0;
  bool safe = true;
  bool synthetic = false;
  std::string disc;
  u64 mutations = 0;
};
}  // namespace Common
