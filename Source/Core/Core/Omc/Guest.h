// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// The game's memory, as the Open Match Contract code reads and writes it. The only file of the
// match code that touches Dolphin's memory interface.

#pragma once

#include <optional>
#include <string>

#include "Common/CommonTypes.h"

namespace Core
{
class System;
}

namespace Omc
{
class Guest
{
public:
  explicit Guest(Core::System& system) : m_system(system) {}

  // Guest (big-endian) order. False, and nothing copied, when the range is not all in MEM1 or MEM2.
  bool Read(u32 address, void* out, u32 size) const;
  bool Write(u32 address, const void* in, u32 size) const;

  u8 U8(u32 address) const;
  u16 U16(u32 address) const;
  u32 U32(u32 address) const;
  void Set8(u32 address, u8 value) const { Write(address, &value, 1); }
  void Set16(u32 address, u16 value) const;
  void Set32(u32 address, u32 value) const;
  // A pointer stored at `address`, when it points into memory.
  std::optional<u32> Ptr(u32 address) const;
  std::string Str(u32 address, u32 max) const;

  // libomc's callbacks; ctx is a const Guest*.
  static int ReadFn(void* ctx, u32 address, void* out, u32 size);
  static int WriteFn(void* ctx, u32 address, const void* in, u32 size);

private:
  Core::System& m_system;
};
}  // namespace Omc
