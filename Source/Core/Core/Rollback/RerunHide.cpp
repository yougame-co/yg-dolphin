// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/RerunHide.h"

#include <utility>

#include "Core/HW/Memmap.h"
#include "Core/Orca/Engine/Module.h"
#include "Core/Orca/Profile.h"
#include "Core/System.h"

namespace Rollback::RerunHide
{
bool Hider::Hide(Memory& memory, const Description* description)
{
  if (!description || !memory.Valid(description->m_root_pointer, 4))
    return false;
  const u32 root = memory.Read32(description->m_root_pointer);
  if (!root)
    return false;
  // Validate every complete record, including guards, before touching any guest byte.
  for (size_t i = 0; i < description->m_count; ++i)
  {
    const Field& field = description->m_edits[i];
    const u32 start = field.offset - field.require_previous_nonzero;
    if (u64{root} + start + field.stride > (u64{1} << 32) ||
        !memory.Valid(root + start, field.stride))
      return false;
  }

  Restore(memory);
  for (size_t i = 0; i < description->m_count; ++i)
  {
    const Field& field = description->m_edits[i];
    const u32 address = root + field.offset;
    const u8 before = memory.Read8(address);
    if ((field.require_previous_nonzero && !memory.Read8(address - 1)) ||
        (before & field.skip_if_set))
      continue;
    const u8 written = field.write.value_or(static_cast<u8>(before & ~field.clear_bits));
    if (before != written)
    {
      m_cleared[m_count++] = {address, before, written};
      memory.Write8(address, written);
    }
  }
  ++m_passes;
  return true;
}

void Hider::Restore(Memory& memory)
{
  for (size_t n = 0; n < m_count; ++n)
  {
    const Cleared& c = m_cleared[n];
    if (memory.Valid(c.address, 1) && memory.Read8(c.address) == c.written)
      memory.Write8(c.address, c.before);
  }
  m_count = 0;
}

namespace
{
class GuestMemory final : public Memory
{
public:
  explicit GuestMemory(::Memory::MemoryManager& memory) : m_memory(memory) {}
  bool Valid(u32 address, u32 size) const override
  {
    const u64 end = u64{address} + size;
    return (address >= 0x80000000 && end <= 0x80000000 + u64{m_memory.GetRamSizeReal()}) ||
           (address >= 0x90000000 && end <= 0x90000000 + u64{m_memory.GetExRamSizeReal()});
  }
  u8 Read8(u32 address) const override { return m_memory.Read_U8(address); }
  u32 Read32(u32 address) const override { return m_memory.Read_U32(address); }
  // Through CopyToEmu: copy-on-write pages open first and write marks see the write.
  void Write8(u32 address, u8 value) override { m_memory.Write_U8(value, address); }

private:
  ::Memory::MemoryManager& m_memory;
};

const Description* ActiveDescription()
{
  static const bool off = Orca::GetEnv("YG_RERUN_HIDE") == "0";
  auto* module = Orca::Engine::ActiveModule();
  return !off && module ? module->Describe().rerun_hide : nullptr;
}

Hider s_hider;
bool s_follows = false;
bool s_last_hidden = false;
}  // namespace

void SetRerunFollows(bool follows)
{
  s_follows = follows;
}

bool RerunFollows()
{
  return s_follows;
}

bool Enabled()
{
  return ActiveDescription() != nullptr;
}

bool ForcedOn()
{
  static const bool on = Orca::GetEnv("YG_RERUN_HIDE") == "1";
  return on;
}

void OnBoundaryStart(Core::System& system)
{
  if (s_hider.Pending() == 0)
    return;
  GuestMemory memory(system.GetMemory());
  s_hider.Restore(memory);
}

bool OnBoundaryEnd(Core::System& system, bool rerun)
{
  const bool follows = std::exchange(s_follows, false);
  s_last_hidden = false;
  if (!rerun || !follows)
    return false;
  const Description* description = ActiveDescription();
  if (!description)
    return false;
  GuestMemory memory(system.GetMemory());
  s_last_hidden = s_hider.Hide(memory, description);
  return s_last_hidden;
}

bool LastPassHidden()
{
  return s_last_hidden;
}

u64 HiddenPasses()
{
  return s_hider.Passes();
}
}  // namespace Rollback::RerunHide
