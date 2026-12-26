// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/RerunHide.h"

#include <utility>

#include "Core/HW/Memmap.h"
#include "Core/Orca/Profile.h"
#include "Core/System.h"

namespace Rollback::RerunHide
{
bool Hider::Hide(Memory& memory)
{
  const u32 root = memory.Valid(SCENE_ROOT, 4) ? memory.Read32(SCENE_ROOT) : 0;
  if (root == 0 || !memory.Valid(root + LAYER_FLAGS, LAYER_STRIDE * LAYERS) ||
      !memory.Valid(root + ROOT_SHADOW, 1) || !memory.Valid(root + LAYER_COPY, 2 * LAYERS))
  {
    return false;
  }
  // A pass is hidden once between two restores; a second call would record the cleared values.
  Restore(memory);
  const auto clear = [&](u32 address, u8 bit) {
    const u8 b = memory.Read8(address);
    if (!(b & bit))
      return;
    const u8 written = static_cast<u8>(b & ~bit);
    m_cleared[m_count++] = {address, b, written};
    memory.Write8(address, written);
  };
  for (int k = 0; k < LAYERS; ++k)
  {
    clear(root + LAYER_FLAGS + LAYER_STRIDE * static_cast<u32>(k), LAYER_DRAW);
    const u32 copy = root + LAYER_COPY + 2 * static_cast<u32>(k);
    const u8 slot = memory.Read8(copy + 1);
    if (memory.Read8(copy) != 0 && static_cast<s8>(slot) >= 0)
    {
      m_cleared[m_count++] = {copy + 1, slot, NO_COPY};
      memory.Write8(copy + 1, NO_COPY);
    }
  }
  clear(root + ROOT_SHADOW, SHADOW_ON);
  ++m_passes;
  return true;
}

void Hider::Restore(Memory& memory)
{
  for (int n = 0; n < m_count; ++n)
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

Hider s_hider;
bool s_follows = false;
bool s_last_hidden = false;
bool s_bo = false;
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
  static const bool off = Orca::GetEnv("YG_RERUN_HIDE") == "0";
  if (off)
    return false;
  const Orca::Profile* profile = Orca::ActiveProfile();
  return profile && (profile->IsLauncher() ? profile->disc : profile->game_id) == "RSBE01";
}

bool ForcedOn()
{
  static const bool on = Orca::GetEnv("YG_RERUN_HIDE") == "1";
  return on;
}

void SetBoSession(bool on)
{
  s_bo = on;
}

void BoBoundaryStart(Core::System& system)
{
  if (s_hider.Pending() == 0)
    return;
  GuestMemory memory(system.GetMemory());
  s_hider.Restore(memory);
}

bool BoBoundaryEnd(Core::System& system, bool rerun, bool follows)
{
  static const bool off = Orca::GetEnv("YG_RERUN_HIDE") == "0";
  s_last_hidden = false;
  if (!rerun || !follows || off)
    return false;
  GuestMemory memory(system.GetMemory());
  s_last_hidden = s_hider.Hide(memory);
  return s_last_hidden;
}

void OnBoundaryStart(Core::System& system)
{
  if (s_bo)
    return;
  if (s_hider.Pending() == 0)
    return;
  GuestMemory memory(system.GetMemory());
  s_hider.Restore(memory);
}

bool OnBoundaryEnd(Core::System& system, bool rerun)
{
  if (s_bo)
    return false;
  const bool follows = std::exchange(s_follows, false);
  s_last_hidden = false;
  if (!rerun || !follows || !Enabled())
    return false;
  GuestMemory memory(system.GetMemory());
  s_last_hidden = s_hider.Hide(memory);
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
