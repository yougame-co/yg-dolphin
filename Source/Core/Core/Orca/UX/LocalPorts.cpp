// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/UX/LocalPorts.h"

#include <algorithm>
#include <chrono>

#include <fmt/format.h>

#include "Common/Config/Config.h"
#include "Common/Logging/Log.h"
#include "Core/Config/MainSettings.h"
#include "Core/HW/SI/SI_Device.h"
#include "Core/NetPlayProto.h"
#include "Core/Omc/Match.h"
#include "Core/Omc/YouGameMatch.h"
#include "Core/Orca/Bridge.h"
#include "Core/Orca/Netplay.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Status.h"
#include "Core/Rollback/LinkSession.h"
#include "Core/Rollback/ReplayStream.h"
#include "InputCommon/ControlReference/ControlReference.h"
#include "InputCommon/LocalInput.h"
#ifdef ORCA_BRAWL_ONLINE
#include "Core/Orca/BrawlOnline/BoMode.h"
#endif

namespace Orca::UX::LocalPorts
{
std::vector<std::string> PortMap::Accept(const Snapshot& snapshot, double now_ms, bool report)
{
  m_seen = true;
  std::array<const StandardPad*, PORTS> local{}, remote{};
  for (const StandardPad& pad : snapshot.pads)
  {
    if (pad.index < 0 || pad.index >= PORTS)
      continue;
    auto& slot = pad.remote ? remote[pad.index] : local[pad.index];
    if (!slot)
      slot = &pad;
  }
  std::vector<std::string> refused;
  for (int p = 0; p < PORTS; ++p)
  {
    Port& port = m_ports[p];
    // Gone from this line: its missing grace starts now.
    if (port.present && !local[p] && !remote[p])
    {
      port.present = false;
      port.missing_since = now_ms;
    }
    if (local[p])
    {
      if (remote[p])
        refused.push_back(fmt::format("{} remote:{}", p + 1, remote[p]->id));
      port.holder = Holder{Holder::Kind::Local, 0, {}};
      port.pad = MapStandardPad(*local[p]);
      port.present = port.ever = true;
      continue;
    }
    if (!remote[p])
      continue;
    // A local pad keeps its slot through its missing grace too.
    if (port.holder.kind == Holder::Kind::Local)
    {
      if (port.present)
      {
        port.present = false;
        port.missing_since = now_ms;
      }
      if (now_ms - port.missing_since < MISSING_MS)
      {
        refused.push_back(fmt::format("{} remote:{}", p + 1, remote[p]->id));
        continue;
      }
    }
    port.holder = Holder{Holder::Kind::Remote, 0, remote[p]->id};
    port.pad = MapStandardPad(*remote[p]);
    port.present = port.ever = true;
  }
  // The owner's pads, numbered in port order among those still holding a port.
  int order = 0;
  for (int p = 0; p < PORTS; ++p)
  {
    if (HolderAt(p, now_ms).kind == Holder::Kind::Local)
      m_ports[p].holder.local = order++;
  }
  if (!report)
  {
    // Nobody hears it yet: a refusal still standing is reported on the first line once they do.
    m_refused.clear();
    return {};
  }
  std::vector<std::string> fresh;
  for (const std::string& line : refused)
  {
    if (std::ranges::find(m_refused, line) == m_refused.end())
      fresh.push_back(line);
  }
  m_refused = std::move(refused);
  return fresh;
}

Holder PortMap::HolderAt(int port, double now_ms) const
{
  if (port < 0 || port >= PORTS)
    return {};
  const Port& p = m_ports[port];
  if (p.present || (p.ever && now_ms - p.missing_since < MISSING_MS))
    return p.holder;
  return {};
}

std::optional<GCPadStatus> PortMap::Read(int port, double now_ms, bool* remote) const
{
  if (remote)
    *remote = false;
  if (port < 0 || port >= PORTS || !m_ports[port].ever)
    return std::nullopt;
  const Holder holder = HolderAt(port, now_ms);
  if (holder.kind == Holder::Kind::None)
    return NeutralPad();
  if (remote)
    *remote = holder.kind == Holder::Kind::Remote;
  return m_ports[port].pad;
}

std::string PortMap::SeatsLine(double now_ms) const
{
  std::string line = "orca seats";
  for (int p = 0; p < PORTS; ++p)
  {
    const Holder holder = HolderAt(p, now_ms);
    switch (holder.kind)
    {
    case Holder::Kind::Local:
      line += fmt::format(" {}=local:{}", p + 1, holder.local);
      break;
    case Holder::Kind::Remote:
      line += fmt::format(" {}=remote:{}", p + 1, holder.id);
      break;
    case Holder::Kind::None:
      line += fmt::format(" {}=none", p + 1);
      break;
    }
  }
  return line;
}

std::optional<std::string> PortMap::TakeSeatsChange(double now_ms)
{
  std::string line = SeatsLine(now_ms);
  if (line == m_reported)
    return std::nullopt;
  m_reported = line;
  return line;
}

namespace
{
std::mutex s_mutex;  // the map
// Held while a change is taken and printed, so two threads' reports never cross.
std::mutex s_report_mutex;
PortMap s_map;

double NowMs()
{
  return std::chrono::duration<double, std::milli>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

void PrintRefused(const std::vector<std::string>& refused)
{
  for (const std::string& line : refused)
  {
    Status::Line(fmt::format("orca localports refused {}", line));
    NOTICE_LOG_FMT(CONTROLLERINTERFACE, "Orca local ports: refused {} (a local pad holds it)", line);
  }
}
}  // namespace

bool Conflicts(const Launch& launch)
{
  return launch.netplay || launch.rollback || launch.mesh_or_direct || launch.pool ||
         launch.replay || launch.bo;
}

bool Offline()
{
  return !Conflicts({
      .netplay = Netplay::Active() || NetPlay::IsNetPlayRunning(),
      .rollback = Rollback::LinkSession::Active(),
      .mesh_or_direct = Omc::LiveRequested() || Omc::Match::Made(),
      .pool = Omc::YouGame::HostedPool(),
      .replay = Rollback::ReplayStream::ProductMode() || Omc::ReplayAsked(),
#ifdef ORCA_BRAWL_ONLINE
      .bo = BoMode::Enabled(),
#else
      .bo = false,
#endif
  });
}

bool Offered()
{
  // A session can open a room even if it has no peers yet. Never give its ports to the relay.
  return Bridge::Ready() && !SessionActive() && Offline();
}

bool Active()
{
  // Agreed only against an offer that listed it (Status::SetAppCaps), so Offered() held then.
  return Status::Cap(Status::LOCALPORTS_CAP);
}

void Accept(const Snapshot& snapshot)
{
  const bool active = Active();
  const double now = NowMs();
  std::lock_guard report(s_report_mutex);
  std::vector<std::string> refused;
  std::optional<std::string> seats;
  {
    std::lock_guard lock(s_mutex);
    refused = s_map.Accept(snapshot, now, active);
    if (active)
      seats = s_map.TakeSeatsChange(now);
  }
  PrintRefused(refused);
  if (seats)
    Status::Line(*seats);
}

std::optional<GCPadStatus> Pad(int port)
{
  if (port < 0 || port >= PORTS || !Active())
    return std::nullopt;
  const double now = NowMs();
  bool remote = false;
  std::optional<GCPadStatus> pad;
  {
    std::lock_guard lock(s_mutex);
    pad = s_map.Read(port, now, &remote);
  }
  // A seats line that changed with time (a missing pad's grace ended). Never waits on the stdin
  // thread's report: the next poll takes it.
  if (port == 0)
  {
    std::unique_lock report(s_report_mutex, std::try_to_lock);
    if (report.owns_lock())
    {
      std::optional<std::string> seats;
      {
        std::lock_guard lock(s_mutex);
        seats = s_map.TakeSeatsChange(now);
      }
      if (seats)
        Status::Line(*seats);
    }
  }
  if (!pad)
  {
    // Port 1 keeps Dolphin's own mapping until a pad takes slot 0; the others have no controller.
    if (port == 0)
      return std::nullopt;
    GCPadStatus none;
    none.isConnected = false;
    return none;
  }
  if (!remote && !ControlReference::GetInputGate() && !InputCommon::VirtualPadOnly())
    return NeutralPad();
  return pad;
}

void OnAppCaps()
{
  // Host thread only, like every caps line.
  static bool s_on = false;
  static std::array<SerialInterface::SIDevices, PORTS> s_before{};
  const bool on = Active();
  if (on == s_on)
    return;
  s_on = on;
  for (int p = 0; p < PORTS; ++p)
  {
    const auto& info = Config::GetInfoForSIDevice(p);
    if (on)
    {
      s_before[p] = Config::Get(info);
      // The run's own layer, never saved; the SI follows it at its next poll (SI.cpp UpdateDevices).
      Config::SetCurrent(info, SerialInterface::SIDEVICE_GC_CONTROLLER);
    }
    else
    {
      Config::SetCurrent(info, s_before[p]);
    }
  }
  NOTICE_LOG_FMT(CONTROLLERINTERFACE, "Orca local ports {}: the app's pads are ports 1-4 by slot",
                 on ? "on" : "off");
}

void ResetForTests()
{
  std::lock_guard lock(s_mutex);
  s_map = PortMap{};
}
}  // namespace Orca::UX::LocalPorts
