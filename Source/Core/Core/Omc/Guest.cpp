// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/Guest.h"

#include "Common/Swap.h"
#include "Core/HW/Memmap.h"
#include "Core/System.h"

namespace Omc
{
namespace
{
bool InMemory(const Memory::MemoryManager& memory, u32 address, u32 size)
{
  const u64 end = u64{address} + size;
  return (address >= 0x80000000 && end <= 0x80000000 + u64{memory.GetRamSizeReal()}) ||
         (address >= 0x90000000 && end <= 0x90000000 + u64{memory.GetExRamSizeReal()});
}
}  // namespace

bool Guest::Read(u32 address, void* out, u32 size) const
{
  const auto& memory = m_system.GetMemory();
  if (!InMemory(memory, address, size))
    return false;
  memory.CopyFromEmu(out, address, size);
  return true;
}

bool Guest::Write(u32 address, const void* in, u32 size) const
{
  auto& memory = m_system.GetMemory();
  if (!InMemory(memory, address, size))
    return false;
  memory.CopyToEmu(address, in, size);
  return true;
}

u8 Guest::U8(u32 address) const
{
  u8 v = 0;
  Read(address, &v, 1);
  return v;
}

u16 Guest::U16(u32 address) const
{
  u16 v = 0;
  Read(address, &v, 2);
  return Common::swap16(v);
}

u32 Guest::U32(u32 address) const
{
  u32 v = 0;
  Read(address, &v, 4);
  return Common::swap32(v);
}

void Guest::Set16(u32 address, u16 value) const
{
  const u16 v = Common::swap16(value);
  Write(address, &v, 2);
}

void Guest::Set32(u32 address, u32 value) const
{
  const u32 v = Common::swap32(value);
  Write(address, &v, 4);
}

std::optional<u32> Guest::Ptr(u32 address) const
{
  const u32 p = U32(address);
  return InMemory(m_system.GetMemory(), p, 4) ? std::optional(p) : std::nullopt;
}

std::string Guest::Str(u32 address, u32 max) const
{
  std::string out;
  for (u32 i = 0; i < max; ++i)
  {
    const u8 c = U8(address + i);
    if (c == 0)
      break;
    out += static_cast<char>(c);
  }
  return out;
}

int Guest::ReadFn(void* ctx, u32 address, void* out, u32 size)
{
  return static_cast<const Guest*>(ctx)->Read(address, out, size) ? 0 : 1;
}

int Guest::WriteFn(void* ctx, u32 address, const void* in, u32 size)
{
  return static_cast<const Guest*>(ctx)->Write(address, in, size) ? 0 : 1;
}
}  // namespace Omc
