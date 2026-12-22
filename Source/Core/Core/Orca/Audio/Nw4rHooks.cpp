// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Audio/Nw4rHooks.h"

#include <optional>

#include "Common/Logging/Log.h"
#include "Core/Core.h"
#include "Core/HLE/HLE.h"
#include "Core/Omc/Guest.h"
#include "Core/Orca/Audio/Nw4rDedupe.h"
#include "Core/PowerPC/Interpreter/Interpreter.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"

namespace Orca::Audio::Nw4rHooks
{
namespace
{
// nw4r::snd layout, as in GameplaySession.cpp. Only the ABI lives here.
constexpr u32 GENERAL_HANDLE = 8, TEMP_HANDLE = 12, ID = 0x78, PRIORITY_LINK = 0xb8;
constexpr u32 STREAM_MANAGER = 0x60, STOP_SLOT = 0x18;

struct Session
{
  Nw4rTable table;
  Nw4rDedupe history;
  std::optional<Rollback::RegionRing::Cpu> saved;
  u64 reattached = 0, stopped = 0, gone = 0;
  u32 player = 0;

  bool InManager(const Omc::Guest& g, u32 sound, u32 manager) const
  {
    if (!player)
      return false;
    const u32 root = player + manager + 8;
    auto node = g.Ptr(root);
    for (int n = 0; n < 256 && node && *node != root; ++n, node = g.Ptr(*node))
    {
      if (*node - PRIORITY_LINK == sound)
        return true;
    }
    return false;
  }

  bool Alive(const Omc::Guest& g, const Nw4rDedupe::Sound& sound) const
  {
    if (!history.Current(sound) || g.U32(sound.object + ID) != sound.id)
      return false;
    if (sound.stream)
      return InManager(g, sound.object, STREAM_MANAGER);
    return InManager(g, sound.object, 0x38) || InManager(g, sound.object, 0x88);
  }
};

// The CPU thread has one active HLE table, owned by the region port for this match.
std::optional<Session> s_session;

void Original(Core::System& system, u32 address, u32 word)
{
  auto& ppc = system.GetPPCState();
  ppc.pc = address;
  ppc.npc = address + 4;
  Interpreter::RunInterpreterOp(system.GetInterpreter(), UGeckoInstruction{word});
}

void Allocate(const Core::CPUThreadGuard& guard, Nw4rTable::Index index)
{
  auto& s = *s_session;
  auto& system = guard.GetSystem();
  auto& ppc = system.GetPPCState();
  const Omc::Guest g(system);
  const auto [address, expected] = s.table.sites[index];
  const u32 word = g.U32(address);
  if (word != expected)
    return Original(system, address, word);

  // detail_SetupSound: r27 = archive player, r28 = game handle, r8 = requested id.
  s.player = ppc.gpr[27];
  const auto match = s.history.Match(ppc.gpr[8], ppc.gpr[28]);
  if (!match)
    return Original(system, address, word);
  if (!s.Alive(g, *match))
  {
    // Already finished or recycled. Report no channel instead of starting it twice.
    ++s.gone;
    ppc.gpr[3] = 0;
    ppc.npc = address + 4;
    return;
  }

  // A free-slot table may choose a different handle this time. Release only a link
  // that still points back to this object. The game's success path installs the new one.
  const u32 sound = match->object;
  if (const auto old = g.Ptr(sound + GENERAL_HANDLE);
      old && *old != ppc.gpr[28] && g.U32(*old) == sound)
    g.Set32(*old, 0);
  g.Set32(sound + GENERAL_HANDLE, 0);
  s.history.Reattaching(*match);
  ++s.reattached;
  ppc.gpr[24] = sound;
  ppc.npc = s.table.sites[Nw4rTable::Attach].address;
}
}  // namespace

bool Install(Core::System& system, const Nw4rTable& table)
{
  if (s_session)
    return false;
  const Omc::Guest g(system);
  for (const auto& site : table.sites)
  {
    if (HLE::GetHookByAddress(site.address) || g.U32(site.address) != site.word)
    {
      WARN_LOG_FMT(ROLLBACK, "Region sound dedupe disabled: unavailable hook at {:08x}", site.address);
      return false;
    }
  }
  s_session.emplace().table = table;
  for (size_t i = 0; i < table.sites.size(); ++i)
    HLE::Patch(system, table.sites[i].address, table.HOOKS[i]);
  return true;
}

void Uninstall(Core::System& system)
{
  for (const auto name : Nw4rTable::HOOKS)
    HLE::UnPatch(system, name);
  NOTICE_LOG_FMT(ROLLBACK, "Region sound: re-attached {}, stopped {}, gone {}",
                 s_session->reattached, s_session->stopped, s_session->gone);
  s_session.reset();
}

void BeginPass(int frame)
{
  s_session->history.Begin(frame);
}

void EndPass()
{
  if (s_session)
    s_session->history.End();
}

bool RunStops(Core::System& system, u32 loop_top)
{
  if (!s_session)
    return false;
  auto& s = *s_session;
  auto& ppc = system.GetPPCState();
  if (s.saved)
  {
    s.saved->Restore(ppc);
    s.saved.reset();
  }
  const Omc::Guest g(system);
  while (const auto sound = s.history.NextStop())
  {
    const u32 object = sound->object;
    const auto vtable = g.Ptr(object);
    const auto stop = vtable ? g.Ptr(*vtable + STOP_SLOT) : std::nullopt;
    if (!stop || (*stop & 3) || !s.Alive(g, *sound))
    {
      ++s.gone;
      continue;
    }
    // Stop must not detach a handle that the corrected timeline has already repurposed.
    for (const u32 offset : {GENERAL_HANDLE, TEMP_HANDLE})
    {
      if (const auto handle = g.Ptr(object + offset); !handle || g.U32(*handle) != object)
        g.Set32(object + offset, 0);
    }
    s.saved.emplace().Save(ppc);
    ppc.gpr[3] = object;
    ppc.gpr[4] = 3;  // Fade over three sound frames to avoid a click.
    LR(ppc) = loop_top;
    ppc.npc = *stop;
    ++s.stopped;
    return true;
  }
  return false;
}

void Wave(const Core::CPUThreadGuard& guard)
{
  Allocate(guard, Nw4rTable::Wave);
}

void Sequence(const Core::CPUThreadGuard& guard)
{
  Allocate(guard, Nw4rTable::Sequence);
}

void Stream(const Core::CPUThreadGuard& guard)
{
  Allocate(guard, Nw4rTable::Stream);
}

void Attach(const Core::CPUThreadGuard& guard)
{
  auto& s = *s_session;
  const auto& ppc = guard.GetSystem().GetPPCState();
  const u32 sound = ppc.gpr[24];
  s.history.Attached(ppc.gpr[29], sound, ppc.gpr[28],
                     s.InManager(Omc::Guest(guard.GetSystem()), sound, STREAM_MANAGER));
}

void Stop(const Core::CPUThreadGuard& guard)
{
  auto& system = guard.GetSystem();
  auto& ppc = system.GetPPCState();
  auto& s = *s_session;
  const auto [address, expected] = s.table.sites[Nw4rTable::Stop];
  const u32 word = Omc::Guest(system).U32(address);
  if (word == expected && !s.saved && s.history.IgnoreStop(ppc.gpr[3]))
    ppc.npc = LR(ppc);
  else
    Original(system, address, word);
}
}  // namespace Orca::Audio::Nw4rHooks
