// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// A match against another build, through libomc's session (omc/session.h). Everything here runs on
// the CPU thread. The other build may be any: what comes from it is checked before the game gets it.

#include "Core/Omc/Match.h"

#include <algorithm>
#include <cstdio>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <picojson.h>

#include "Common/CommonFuncs.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/HttpRequest.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Common/Logging/LogManager.h"
#include "Common/StringUtil.h"
#include "Common/Version.h"
#include "Core/Config/GraphicsSettings.h"
#include "Core/Config/MainSettings.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/CPU.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/SI/SI.h"
#include "Core/HW/SI/SI_Device.h"
#include "Core/Omc/Archive.h"
#include "Core/Omc/Arrivals.h"
#include "Core/Omc/CupLive.h"
#include "Core/Omc/PadSampler.h"
#include "Core/Omc/CardFingerprint.h"
#include "Core/Omc/FrameInput.h"
#include "Core/Omc/Guest.h"
#include "Core/Omc/Hooks.h"
#include "Core/Omc/JoinPanel.h"
#include "Core/Omc/LeftText.h"
#include "Core/Omc/LoadWait.h"
#include "Core/Omc/LocalPad.h"
#include "Core/Omc/MatchSet.h"
#include "Core/Omc/MatchState.h"
#include "Core/Omc/MeshMatch.h"
#include "Core/Omc/MeshSession.h"
#include "omc/mesh.h"
#include "Core/Omc/PeerWait.h"
#include "Core/Omc/Picks.h"
#include "Core/Omc/QueueRules.h"
#include "Core/Omc/Records.h"
#include "Core/Omc/Results.h"
#include "Core/Omc/RoomSwitch.h"
#include "Core/Omc/SecondSeat.h"
#include "Core/Omc/SelectExit.h"
#include "Core/Omc/StageWait.h"
#include "Core/Omc/Signing.h"
#include "Core/Omc/TeamMenu.h"
#include "Core/Omc/TeamPads.h"
#include "Core/Omc/TeamRoom.h"
#include "Core/Omc/TimeSync2.h"
#include "Core/Omc/TimeTrim.h"
#include "Core/Omc/VirtualLink.h"
#ifdef ORCA_VCLOCK_TEST
#include "Core/Omc/VirtualScript.h"
#endif
#include "Core/Omc/YouGameMatch.h"
#include "Core/Orca/Audio/Nw4rHooks.h"
#include "Core/Orca/BootAudit.h"
#include "Core/Orca/Bridge.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/Engine/Module.h"
#include "Core/Orca/BroadcastTrace.h"
#include "Core/Orca/Games/Brawl/BrawlGame.h"
#include "Core/Orca/Games/Brawl/OnlineMenu.h"
#include "Core/Orca/Games/Brawl/PPlus/RankedPPlus.h"
#include "Core/Orca/Mod.h"
#include "Core/Orca/Perf.h"
#include "Core/Orca/Policy/CssRules.h"
#include "Core/Orca/PanicDiag.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/UX/ControllerSource.h"
#include "Core/Orca/UX/Overlay.h"
#include "Core/Orca/UX/PagePick.h"
#include "Core/Orca/UX/Probe.h"
#include "Core/Orca/UX/TextEntry.h"
#include "Core/Orca/VideoWait.h"
#include "Core/Orca/Status.h"
#include "Core/PowerPC/MMU.h"
#include "Core/Rollback/Cow.h"
#include "Core/Rollback/Diag.h"
#include "Core/Rollback/OnlineMatch.h"
#include "Core/Rollback/RerunHide.h"
#include "Core/Rollback/SessionPort.h"
#include "Core/System.h"
#include "Core/WiiRoot.h"
#include "Core/Omc/OMC0/session.h"
#include "Core/Omc/OMC0/udp.h"
#include "InputCommon/GCPadStatus.h"
#include "VideoCommon/OnScreenDisplay.h"
#include "VideoCommon/PerformanceMetrics.h"
#include "VideoCommon/VideoBackendBase.h"

namespace Omc
{
namespace
{
// CPU thread only. These host measurements never feed the virtual clock or the game.
// Time from the ready barrier to the result, excluding boot, menus and the virtual linger.
struct VirtualStats
{
  using Timer = std::chrono::steady_clock;
  Timer::time_point start{}, pass_start{};
  Timer::duration exchange{}, first_passes{}, reruns{};
  std::clock_t cpu_start{};
  DT sleep_start{};
  u64 updates = 0;
  u64 forward = 0;
  u64 limited = 0;

  void Begin(Core::System& system)
  {
    NOTICE_LOG_FMT(ROLLBACK, "omc: virtual settings: speed={} video={} vsync={} audio={}",
                   Config::Get(Config::MAIN_EMULATION_SPEED), g_video_backend->GetConfigName(),
                   Config::Get(Config::GFX_VSYNC), Config::Get(Config::MAIN_AUDIO_BACKEND));
    start = Timer::now();
    cpu_start = std::clock();
    sleep_start = system.GetPerfMetrics().GetThrottleSleep();
  }

  void EndPass(bool rerun)
  {
    const auto elapsed = Timer::now() - pass_start;
    if (rerun)
    {
      reruns += elapsed;
      return;
    }
    first_passes += elapsed;
    ++forward;
    if (!Core::GetIsThrottlerTempDisabled())
      ++limited;
  }

  void Log(u64 rerun_frames) const
  {
    if (!forward)
      return;
    const auto seconds = [](auto d) { return std::chrono::duration<double>(d).count(); };
    const double wall = seconds(Timer::now() - start);
    const double cpu = static_cast<double>(std::clock() - cpu_start) / CLOCKS_PER_SEC;
    const auto sleep = Core::System::GetInstance().GetPerfMetrics().GetThrottleSleep() - sleep_start;
    NOTICE_LOG_FMT(ROLLBACK,
                   "omc: virtual timing: {:.3f}s wall, {:.3f}s CPU ({:.1f}%), {} forward ({:.3f}s), "
                   "{} reruns ({:.3f}s), {:.2f} emulated fps, {} updates, {:.3f} ms exchange/forward, "
                   "{:.3f} ms throttle sleep total, {} forward without throttle override",
                   wall, cpu, 100 * cpu / wall, forward, seconds(first_passes), rerun_frames,
                   seconds(reruns), (forward + rerun_frames) / wall, updates,
                   1000 * seconds(exchange) / forward, 1000 * seconds(sleep), limited);
  }
};

constexpr u32 FRAME_US = 16683;
constexpr u32 PACKET_WAIT_US = 2000;
constexpr u64 LINGER_US = 1'000'000;
// How long a player away from a tournament set may take to come back. The organizer decides after it.
// The room names no time of its own.
constexpr u32 CUP_RETURN_MINUTES = 5;
constexpr u64 CUP_RETURN_US = CUP_RETURN_MINUTES * 60'000'000ull;
// How long a quit may wait for the other side's inputs: as long as a group's (MeshSession.h QuitWait)
// and as a silent link.
constexpr u64 QUIT_CONFIRM_US = 7'000'000;
// The waiting line's message type (VideoCommon/OrcaOSD.h in Brawl Online builds).
#ifdef ORCA_BRAWL_ONLINE
constexpr OSD::MessageType WAITING_MESSAGE = OSD::ORCA_JOIN;
#else
constexpr OSD::MessageType WAITING_MESSAGE = OSD::MessageType::OrcaJoin;
#endif
constexpr u64 WAITING_US = 5'000'000, WAITING_AFTER_US = 500'000;
// Holding for the other player's binding pick: this long with no pick of theirs, live or binding,
// and the match is given up (S32f: a stuck select ends with a line, never silence).
constexpr u64 PICKS_QUIET_US = 120'000'000;
constexpr u32 ALONE_FRAMES = 120;
// Project+'s overtime: a game level when the clock runs out gets 10 s more, again each time it is
// still level. Two seats that never touch each other stay level for ever, so after this many in a
// row with no stock or damage changing the match ends as a draw (18 x 10 s: 3 minutes of overtime).
constexpr std::size_t OVERTIME_LIMIT = 18;
constexpr u32 MEET_US = 30'000'000;  // for a player YouGame found, who is there now or never
constexpr int MAX_PACKETS = 200;  // read at once
constexpr u8 MAX_PREDICTION = 7;
constexpr const char* MODE = OMC_BPP0_1V1;
// OMC1 has no HELLO feature mask. Wait for a room-wide signal before sending custom layouts.
constexpr bool MESH_PAD_LAYOUTS = false;
constexpr int MESSAGE_MS = 8000;

using Cause = QueueRules::Cause;
using FollowUp = QueueRules::FollowUp;

// For the log: which panel answer ended a session.
constexpr const char* ChoiceName(JoinPanel::Choice choice)
{
  using enum JoinPanel::Choice;
  switch (choice)
  {
  case Find:
    return "Find a match";
  case Host:
    return "Host";
  case Join:
    return "Join";
  case SignOut:
    return "Sign out";
  case Cancel:
    return "Cancel";
  case Retry:
    return "Try again";
  case Leave:
    return "Leave";
  case Lobby:
    return "Back to lobby";
  default:
    return "other";
  }
}

template <auto Free>
struct Deleter
{
  template <typename T>
  void operator()(T* p) const
  {
    Free(p);
  }
};

using UdpPtr = std::unique_ptr<omc0_udp, Deleter<omc0_udp_free>>;
using RecordPtr = std::unique_ptr<omc_record, Deleter<omc_record_free>>;

// OMC1's input delay, by OMC0's rule (Live::SetDelay, Rollback::OnlineMatch::DelayForOneWay: half
// the round trip, held from the start), from the group's slowest link: the most of the remote
// peers' median round trips. Each seat picks its own. v4 lets the seats differ: a seat's delay only
// sets the frame its own inputs are for (session_v4_play.inc publish1), and its HELLO's field 7 is
// checked for range only (hello1), never against the others'.
struct MeshDelayPick
{
  u32 frames = 1;
  u32 rtt_us = 0;         // the slowest peer's round trip, 0 when no peer has one yet
  u8 peer = OMC_NO_PEER;  // that peer
  bool fixed = false;     // $OMC_DELAY's, not picked
};

// `fixed`: $OMC_DELAY, empty when unset; it wins, read as the session's open did (Live::Number). A
// peer with a round trip but no median yet counts its smoothed one; one with none (never measured,
// or gone stale: omc_get_status_v4 zeroes it) and this seat don't count.
MeshDelayPick PickMeshDelay(const omc_status_v4& status, const std::string& fixed)
{
  MeshDelayPick pick;
  const u8 peers = std::min<u8>(status.roster.n_peers, OMC_MAX_PEERS);
  for (u8 i = 0; i < peers; ++i)
  {
    const omc_peer_status_v4& peer = status.peers[i];
    if (i == status.local_peer || peer.rtt_us == 0)
      continue;
    const u32 rtt_us = peer.rtt_median_us ? peer.rtt_median_us : peer.rtt_us;
    if (pick.peer == OMC_NO_PEER || rtt_us > pick.rtt_us)
    {
      pick.rtt_us = rtt_us;
      pick.peer = i;
    }
  }
  pick.fixed = !fixed.empty();
  pick.frames = pick.fixed ?
                    static_cast<u32>(std::strtoul(fixed.c_str(), nullptr, 10)) :
                    static_cast<u32>(Rollback::OnlineMatch::DelayForOneWay(pick.rtt_us / 2000.0));
  return pick;
}

class Live final : public Match
{
  friend class LiveTest;

public:
  bool GuestLost() const override { return m_guest_lost; }
  bool HasMenu() const override { return m_menu; }
  bool KeepMatchMenu() const override
  {
    return (m_session || m_mesh) && !m_closed && !m_set.Ended();
  }
  bool Offline() const override { return !m_session && !m_mesh && !m_mesh_pending; }
  bool BlockStageMusic(const Guest& g) const
  {
    // Step 1 already hides the tiles, even if the trip to My Music never completes.
    return m_connected && !m_closed && !m_found && !m_record && !m_virtual && Waiting() &&
           CurrentScene(g, "scSelStage") && IsProjectPlus();
  }

  void FindFromMenu(OnlineSearch search = {}) override
  {
    if (!m_menu)
      return;
    {
      std::lock_guard lock(m_search_lock);
      m_search = std::move(search);
    }
    m_find_menu = true;
    m_casual_select = true;
  }

  // Started with no OMC_* variable: a build that declares the shared pool (YouGame::ArmedByBuild).
  static bool Armed()
  {
    return EnvVar("OMC_MENU").empty() && EnvVar("OMC_JOIN").empty() && EnvVar("OMC_HOST").empty() &&
           EnvVar("OMC_SECRET").empty();
  }

  // The sampler's thread reads members declared after it: stop it first.
  ~Live() override
  {
    m_sampler.Stop();
    StopSharingPads();
    Orca::UX::SetPadAssignment(Orca::UX::PadAssignment::Default);
  }

  void AppQuit()
  {
    // All of quitting's waits share this bound: the report, the room's leave and its close-1000
    // answered by the app (YouGame::FlushLeave), then the protocol writer. Past it the process
    // exits anyway.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    // No idle boundary will release the port. Drop all borrowed event/input storage and
    // callbacks before the session or the guest memory they refer to goes away.
    ResetForBoot();
    HideFightNames();
    m_events.clear();
    m_ran.reset();
    m_recovery = {};
    m_rollback.reset();
    m_waited_before_load.reset();
    m_waited = {};
    Hooks::Reset();
    Rollback::RerunHide::SetRerunFollows(false);
    m_port.reset();
    m_online = m_left_select = m_reached_menus = m_kept_save = false;
    m_game_set.reset();
    m_quit.reset();
    m_find_menu = m_casual_select = false;
    StopPicking();
    m_missed_pick = false;
    m_lobby = m_wait_lobby = m_room_gone = false;
    m_retry_room.clear();
    m_hint_until_us = 0;
    CancelAsk();
    // The finder can already own the next room before a boundary adopts its path. Retire
    // the request under the same lock as a welcome, even if the CPU never picked it up.
    if (!m_switch)
      m_switch = Orca::Online::TakeRoomSwitch();
    if (m_switch)
    {
      Orca::Online::FinishRoomSwitch(*m_switch, "refused");
      Orca::Online::AcknowledgeRoomFailure(*m_switch);
    }
    if (!Offline() || m_link.ctx || m_handoff || m_path == LivePath::HostedMesh || m_switch)
    {
      m_set.SendAbort();
      CloseSession("app quit", deadline);
    }
    m_switch.reset();
    m_restart = true;
  }

  explicit Live(LivePath path = LivePath::Standard)
      : m_path(path),
        m_menu(path == LivePath::HostedMesh ||
               (path == LivePath::Standard && !VirtualLink::Enabled() &&
                (!EnvVar("OMC_MENU").empty() || Armed()))),
        m_out(EnvVar("OMC_OUT"))
  {
  }

  void Start()
  {
    Orca::UX::SetPadAssignment(Orca::UX::PadAssignment::Menu);
    // The finder chooses its stdio transport once. Never start it on raw stdin
    // while the embedded frontend is still installing the bridge writer.
    m_wait_bridge = m_path == LivePath::HostedMesh && !Orca::Bridge::Ready();
    if (m_wait_bridge)
      return;
    m_l1_limit = 2;  // Keep every OMC0 checkpoint on the original bpp0 layout.
#ifdef ORCA_VCLOCK_TEST
    if (m_path == LivePath::Script)
    {
      NOTICE_LOG_FMT(ROLLBACK, "omc: launch path: vclock script");
      m_script = VirtualScript::Create();
      if (!m_script || m_out.empty() || !EnvVar("OMC_RECORD").empty() ||
          !EnvVar("OMC_MENU").empty() || !EnvVar("OMC_SECRET").empty() ||
          !EnvVar("OMC_MESH").empty() || !EnvVar("OMC_IDENTITY").empty() ||
          !EnvVar("OMC_TICKET").empty())
      {
        Fail("invalid offline script");
        return;
      }
      if (MeshRequested())
      {
        m_virtual = VirtualLink::Open(Number("YG_VCLOCK_PORT", 0), m_script->Seat(), 60000, 1001,
                                      m_script->Machines());
        if (!m_virtual)
        {
          Fail("cannot open the virtual mesh relay");
          return;
        }
        m_clock = m_virtual->Source();
        m_mesh_pending = true;
        Core::SetIsThrottlerTempDisabled(true);
      }
      else
      {
        m_record.reset(omc_record_new());
        m_record_ports = {0, 1};
        if (!m_script->FillPair(m_record.get()))
        {
          Fail("invalid OMC0 script");
          return;
        }
        if (const auto error = Open("", m_script->Seat() == 0))
        {
          Fail(error);
          return;
        }
      }
      m_reading = std::async(std::launch::async, [this] { return OwnFingerprint(); });
      return;
    }
#endif
    // A direct handoff never falls back to a finder or an unsigned virtual pair.
    if (m_path == LivePath::DirectMesh)
    {
      NOTICE_LOG_FMT(ROLLBACK, "omc: launch path: direct OMC1 mesh");
      if (VirtualLink::Enabled())
      {
        Fail("the virtual pair transport cannot carry a mesh");
        return;
      }
      if (Orca::Bridge::Ready() || EnvVar("YOUGAME_STDIO") == "1")
        YouGame::Start();
      m_room = EnvVar("OMC_ROOM");
      const auto rev = EnvVar("OMC_REV");
      if (!m_room.empty() || !rev.empty())
      {
        const auto end = rev.data() + rev.size();
        const auto parsed = std::from_chars(rev.data(), end, m_revision);
        if (parsed.ec != std::errc{} || parsed.ptr != end ||
            !VoidLines("admission", 0, m_room, m_revision))
        {
          Fail("invalid OMC1 room attempt");
          return;
        }
      }
      m_mesh_pending = true;
      m_reading = std::async(std::launch::async, [this] { return OwnFingerprint(); });
      return;
    }
    // A virtual pair is local and unsigned. Never start a finder or open a real socket for it.
    if (VirtualLink::Enabled())
    {
      if (EnvVar("OMC_RECORD").empty() || !EnvVar("OMC_MENU").empty() ||
          !EnvVar("OMC_SECRET").empty() || EnvVar("OMC_HOST").empty() == EnvVar("OMC_JOIN").empty())
      {
        Fail("YG_VCLOCK needs a recorded host/join pair");
        return;
      }
    }
    else
    {
      if (m_path == LivePath::HostedMesh)
        NOTICE_LOG_FMT(ROLLBACK, "omc: launch path: hosted OMC1 room finder");
      YouGame::Start();
      m_pool = YouGame::HostedPool();
      // The mesh finder requests its own seats bound to the ticket session.
      if (m_path != LivePath::HostedMesh)
        YouGame::PrepareSeat();
    }
    const bool matchmade = !m_menu && !EnvVar("OMC_SECRET").empty();
    // Armed by the build (no OMC_* variable): the game starts as it always does, the menu one press
    // away (Escape, or Z and Start) and named on the game's own Online page (OnlineMenu.cpp).
    if (m_menu && Armed())
    {
      JoinPanel::Arm();
      NOTICE_LOG_FMT(ROLLBACK, "omc: online menu armed, closed until Escape or Z and Start");
    }
    else if (m_menu)
      JoinPanel::Ask();
    else if (const char* error =
                 matchmade ? Open("", EnvVar("OMC_MACHINE") == "0", true) :
                             Open(EnvVar("OMC_JOIN"), EnvVar("OMC_JOIN").empty()))
    {
      Fail(error);
      return;
    }
    // Both sides must have the same gameplay files. Reading the card takes a few seconds.
    m_reading = std::async(std::launch::async, [this] { return OwnFingerprint(); });
  }

private:
  static u32 Number(const char* name, u32 otherwise)
  {
    const std::string value = EnvVar(name);
    return value.empty() ? otherwise : static_cast<u32>(std::strtoul(value.c_str(), nullptr, 10));
  }

  // Every match signs its result: as the player its launcher handed it (omc-client, whose ticket names
  // that player), else as the player YouGame names, else as this computer's guest.
  void Sign()
  {
    if (!m_me)
    {
      int handed = 1;
      m_me = Signing::Handed(OMC_BPP0_PROFILE, &handed);
      if (m_me)
        NOTICE_LOG_FMT(ROLLBACK, "omc: this match's result is signed as the player omc-client handed");
      else if (handed < 0)
        WARN_LOG_FMT(ROLLBACK, "omc: the seat omc-client handed doesn't check; not using it");
    }
    if (!m_me)
      m_me = YouGame::MatchSeat();
    if (!m_me)
    {
      const auto key = Signing::GuestKey(File::GetUserPath(D_USER_IDX) + "Omc/guest.key");
      m_me = key ? Signing::Guest(*key, OMC_BPP0_PROFILE, static_cast<u64>(std::time(nullptr))) :
                   nullptr;
      if (m_me)
        NOTICE_LOG_FMT(ROLLBACK, "omc: this match's result is signed as a guest");
      else
        WARN_LOG_FMT(ROLLBACK, "omc: no key here to sign this match's result");
    }
    // A matchmade match carries the matchmaker's signed ticket, so its receipt names who matched it.
    // YouGame's matches carry rooms' (the go's, on news.me) or none: never a session file's.
    if (m_me && m_me->ticket_len == 0 && !m_by_yougame)
    {
      const std::vector<u8> ticket = SessionTicket();
      if (!ticket.empty())
      {
        if (auto with = Signing::WithTicket(*m_me, ticket))
        {
          m_me = std::move(with);
          NOTICE_LOG_FMT(ROLLBACK, "omc: the result carries the matchmaker's ticket ({} bytes)",
                         ticket.size());
        }
      }
    }
    // The next match's.
    YouGame::PrepareSeat();
  }

  // Their seats, before the match counts. A wrong one only means no result; the match still plays.
  static void CheckTheirSeats(const omc0_peer_info& peer)
  {
    omc_identity them{};
    const bool shown = peer.identity &&
                       omc_identity_read(&them, peer.identity, peer.identity_len) == 0;
    switch (Signing::Check(shown ? &them : nullptr, OMC_BPP0_PROFILE,
                           static_cast<u64>(std::time(nullptr))))
    {
    case Signing::Seats::None:
      NOTICE_LOG_FMT(ROLLBACK, "omc: the other player shows no seat, so no signed result");
      break;
    case Signing::Seats::Wrong:
      WARN_LOG_FMT(ROLLBACK, "omc: the other player's seat doesn't check: no result will count");
      break;
    case Signing::Seats::Good:
      NOTICE_LOG_FMT(ROLLBACK, "omc: the other player's seat checks, {}",
                     them.seats[0].n_vouchers > 0 ? "with an account" : "as a guest");
      break;
    }
  }

  static std::vector<u8> FromHex(const std::string& hex)
  {
    std::vector<u8> out;
    if (hex.size() % 2 != 0)
      return out;
    for (std::size_t i = 0; i < hex.size(); i += 2)
    {
      char* end = nullptr;
      const std::string pair = hex.substr(i, 2);
      const unsigned long b = std::strtoul(pair.c_str(), &end, 16);
      if (end != pair.c_str() + 2)
        return {};
      out.push_back(static_cast<u8>(b));
    }
    return out;
  }

  // A matchmaker's go (omc-client -matchmade): OMC_SECRET (hex), OMC_MACHINE (0 hosts),
  // OMC_UDP_PORT, OMC_PEERS (comma separated, best first), OMC_RELAY, OMC_RELAY_KEY (hex) and
  // OMC_TICKET_ID (hex). Both sides send at once, which opens both routers; the relay carries it
  // when a direct path can't.
  const char* OpenMatchmade(std::vector<u8>* secret)
  {
    *secret = FromHex(EnvVar("OMC_SECRET"));
    const std::string machine = EnvVar("OMC_MACHINE");
    if (secret->size() < OMC_SECRET || (machine != "0" && machine != "1") ||
        EnvVar("OMC_UDP_PORT").empty())
      return "the matchmaker's go can't be read";
    SetUdp(omc0_udp_open(static_cast<u16>(Number("OMC_UDP_PORT", 0))));
    if (!m_udp)
      return "the port can't be opened";
    std::vector<std::string> peers;
    const std::string list = EnvVar("OMC_PEERS");
    for (std::size_t at = 0; at <= list.size();)
    {
      const std::size_t comma = std::min(list.find(',', at), list.size());
      if (comma > at)
        peers.push_back(list.substr(at, comma - at));
      at = comma + 1;
    }
    std::vector<const char*> addresses;
    for (const std::string& peer : peers)
      addresses.push_back(peer.c_str());
    const int n = static_cast<int>(std::min<std::size_t>(addresses.size(), 4));
    const bool direct = n > 0 && omc0_udp_peers(m_udp.get(), addresses.data(), n) == 0;
    bool relay = false;
    if (const std::string address = EnvVar("OMC_RELAY"); !address.empty())
    {
      const std::vector<u8> id = FromHex(EnvVar("OMC_TICKET_ID"));
      const std::vector<u8> key = FromHex(EnvVar("OMC_RELAY_KEY"));
      const int seat = machine == "0" ? 0 : 1;
      relay = omc0_udp_relay(m_udp.get(), address.c_str(), id.data(), id.size(), seat, key.data(),
                            key.size()) == 0;
    }
    if (!direct && !relay)
      return "the matchmaker's go has no way to reach the other player";
    NOTICE_LOG_FMT(ROLLBACK, "omc: matchmade as machine {}: {} direct address(es){}", machine,
                   direct ? n : 0, relay ? ", relay" : "");
    return nullptr;
  }

  // `join`: the other side's code, or with a link the one both have. `matchmade`: a matchmaker's go
  // in the environment instead. nullptr, or what is wrong.
  const char* Open(const std::string& join, bool host, bool matchmade = false, std::string room = {})
  {
    m_room = std::move(room);
    m_host = host;
    m_result_agreed = false;
    // A match by code, or a YouGame room (a friend's, a page's, an invite): the host's own Rules menu plays
    // when both builds can ("1v1-friends"). A queue (Find, or a launcher's matchmade go) plays MODE.
    m_code_modes = !matchmade && !m_queued;
    m_left_select = false;
    SelectExit::Stop();
    m_play = static_cast<u8>(Number("OMC_PORT", m_host ? 0 : 1));
    const std::string record = EnvVar("OMC_RECORD");
    if (!record.empty() && !LoadRecord(record))
      return "OMC_RECORD can't be played";

    m_code.fill(0);
    std::vector<u8> secret(OMC_SECRET);
    if (VirtualLink::Enabled())
    {
      m_virtual = VirtualLink::Open(Number("YG_VCLOCK_PORT", 0), host ? 0 : 1, 60000, 1001);
      if (!m_virtual)
        return "cannot open the virtual loopback relay";
      m_clock = m_virtual->Source();
      if (LastCheckpoint() < OMC_BPP0_START_FRAME || LastCheckpoint() % OMC_BPP0_EVERY)
        return "the virtual match needs a final checkpoint";
    }
    else if (matchmade)
    {
      if (const char* error = OpenMatchmade(&secret))
        return error;
    }
    else if (m_link.ctx)
    {
      if (omc0_code_secret(join.c_str(), secret.data()) != 0)
        return "that is not a join code";
    }
    else
    {
      SetUdp(m_host ? omc0_udp_host(static_cast<u16>(Number("OMC_HOST", 0)), nullptr,
                                   m_code.data()) :
                      omc0_udp_join(join.c_str()));
      if (!m_udp)
        return m_host ? "the port can't be opened" : "that is not a join code";
      std::memcpy(secret.data(), omc0_udp_secret(m_udp.get()), secret.size());
    }

    omc0_config config{};
    config.host = m_host;
    config.secret = secret.data();
    config.secret_len = secret.size();
    config.profile = OMC_BPP0_PROFILE;
    // Name, version and commit, written into every record.
    static const std::string build = "Orca " + std::string(Orca::Mod::EngineVersion()) + " " +
                                       Common::GetScmRevGitStr().substr(0, 10);
    config.build = build.c_str();
    config.input_bytes = OMC_BPP0_PAD_BYTES;
    config.first_frame = OMC_BPP0_START_FRAME;
    config.test_end_frame = m_test_end_frame = TestEndFrame();
    config.hash_every = OMC_BPP0_EVERY;
    config.frame_us = FRAME_US;
    m_delay = Number("OMC_DELAY", m_record ? 0 : 1);
    config.delay = static_cast<u8>(m_delay);
    config.max_prediction = MAX_PREDICTION;
    config.send = SendPacket;
    if (!m_virtual && PeerWait::On())
    {
      const auto carrier = !m_link.ctx ? PeerWait::Carrier::Udp :
                           m_link.room_relay ? PeerWait::Carrier::Relay : PeerWait::Carrier::Direct;
      m_peer_trace = std::make_unique<PeerWait::Trace>(carrier);
      // Only session sends use this callback. The sampler's suggestions bypass it.
      config.send = [](void* ctx, const void* packet, size_t len) {
        static_cast<Live*>(ctx)->m_peer_trace->Submitting(packet, len);
        SendPacket(ctx, packet, len);
      };
    }
    config.ctx = this;
    config.check = omc_bpp0_check;
    config.clean = omc_bpp0_clean;
    // Input suggestions (gap analysis §6): offered unless OMC_SUGGEST=0; used only when the other side offers them.
    // Recorded inputs arrive at the frame read. No wall-clock sampler on a virtual link.
    m_suggest = !m_virtual && EnvVar("OMC_SUGGEST") != "0";
    config.suggest = m_suggest ? 1 : 0;
    // Time sync v2 (TimeSync2.h): offered unless ORCA_TIMESYNC_V2=0, used only when the other side offers it
    // too. Otherwise TimeTrim, CatchUp and libomc's whole-frame wait, exactly as before.
    m_ts2_env = !EnvVar("ORCA_TIMESYNC_V2").empty();
    m_timesync2 = Omc::TimeSync2::OfferedFrom(EnvVar("ORCA_TIMESYNC_V2"));
    config.timesync2 = m_timesync2 ? 1 : 0;
    config.no_pause = PauseQueue() ? 1 : 0;
    // Test runs only: the ahead edge of v2's dead band (TimeSync2::AheadDeadUsFrom), read only with v2 offered.
    m_ts2_ahead_us = m_timesync2 ? Omc::TimeSync2::AheadDeadUsFrom(EnvVar("ORCA_TIMESYNC_V2_AHEAD_MS")) :
                                   Omc::TimeSync2::AHEAD_DEAD_US;
    config.meet_us = (m_link.ctx || matchmade) ? MEET_US : 0;
    // A YouGame match: the matchmaker's replay-equivalence group, or none (""). Else $OMC_EQUIV.
    if (m_link.ctx)
      config.equiv = m_equiv.c_str();
    if (m_virtual)
    {
      m_virtual->Configure(&config);
      m_session.reset(omc0_session_new(&config));
      if (!m_session)
        return "the virtual session cannot be opened";
      Core::SetIsThrottlerTempDisabled(true);
      return nullptr;
    }
    Sign();
    config.me = m_me.get();
    // Our seat declaration's digest and share flag (the Find ticket's, from YouGame's news), for the
    // other player's replay archive. Only with a key that signs: without one there is no receipt to
    // archive.
    m_token.clear();
    if (m_declaration && config.me)
      m_token = Archive::Token(*m_declaration);
    config.token = m_token.empty() ? nullptr : m_token.data();
    config.token_len = m_token.size();
    // After Sign(): a match opened as the game starts waits there for YouGame's answers.
    const char* const own = std::getenv("OMC_PLAYER_NAME");
    const bool blank = !own || std::strspn(own, " ") == std::strlen(own);
    const std::string player_name = blank ? YouGame::PlayerName() : "";
    if (m_set.Cup())
      config.name = m_set.CupName(m_host ? 0 : 1).c_str();
    else if (!player_name.empty())
      config.name = player_name.c_str();
    config.unix_time = static_cast<u64>(std::time(nullptr));
    m_session.reset(omc0_session_new(&config));
    if (!m_session && config.me)
    {
      WARN_LOG_FMT(ROLLBACK, "omc: this player can't sign the match's result");
      config.me = nullptr;
      m_session.reset(omc0_session_new(&config));
    }
    if (!m_session)
      return "the session can't be opened";
    m_own_name = SelectExit::MatchName(m_set.Cup() ? std::string_view(config.name) :
                                       blank ? std::string_view(player_name) : std::string_view(own));
    // Where the name this copy's hello carries came from, never the name itself: $OMC_PLAYER_NAME (the
    // app sets it), else the player's YouGame name, for a copy started on its own, else omc's "Player"
    // (session.c). A blank one gives its length, to tell it from an unset one.
    if (!blank)
      NOTICE_LOG_FMT(ROLLBACK, "omc: own name: from OMC_PLAYER_NAME ({} bytes)", std::strlen(own));
    else if (!player_name.empty())
      NOTICE_LOG_FMT(ROLLBACK, "omc: own name: from YouGame ({} bytes)",
                     player_name.size());
    else if (!own)
      NOTICE_LOG_FMT(ROLLBACK, "omc: own name: default (OMC_PLAYER_NAME unset)");
    else
      NOTICE_LOG_FMT(ROLLBACK, "omc: own name: default (OMC_PLAYER_NAME blank, {} bytes)",
                     std::strlen(own));
    // That there is one, never the code: whoever reads the log could join with it.
    if (m_host && !matchmade)
      NOTICE_LOG_FMT(ROLLBACK, "omc: this copy has a join code");
    return nullptr;
  }

  bool OpenMesh()
  {
#ifdef ORCA_VCLOCK_TEST
    if (m_script)
    {
      m_mesh = m_script->Open(*m_virtual, *m_fingerprint, FRAME_US, MAX_PREDICTION);
      return BindMesh();
    }
#endif
    auto launch = std::make_unique<omc_mesh_launch_v4>();
    const char* mesh = std::getenv("OMC_MESH");
    const char* ticket = std::getenv("OMC_TICKET");
    const char* identity = std::getenv("OMC_IDENTITY");
    if (!mesh || !ticket || !identity ||
        omc_mesh_launch_read_v4(mesh, ticket, identity, OMC_BPP0_PROFILE, launch.get()))
      return false;
    auto& c = launch->config;
    const std::string equiv = EnvVar("OMC_EQUIV");
    const auto& declared = m_room_declaration;
    c.equiv = equiv.c_str();
    // HELLO field 10: the launch's declared release ($OMC_ENGINE_RELEASE), none when it declares
    // none. Never this build's own version: a kit with no release refuses any field 10.
    c.engine_release = declared.release.c_str();
    c.build = "Orca";
    c.frame_us = FRAME_US;
    c.first_frame = OMC_BPP0_START_FRAME;
    c.hash_every = OMC_BPP0_EVERY;
    // 1 until the start's pick from the round trip (SetMeshDelay); $OMC_DELAY for the whole match.
    c.delay = static_cast<u8>(Number("OMC_DELAY", 1));
    c.max_prediction = MAX_PREDICTION;
    c.unix_time = static_cast<u64>(std::time(nullptr));
    std::copy(m_fingerprint->begin(), m_fingerprint->end(), c.fingerprint);
    omc_callbacks_v4 io{};
    io.struct_size = sizeof io;
    if ((!c.roster.policy.friends || !m_room.empty()) &&
        !omc_udp_mesh_v4(&c, launch->port, launch->routes, 1, &io))
    {
      m_mesh = MeshSession::Open(c, io, declared, [this](const Peers& peers) {
        return MakeLiveResults(peers, m_room, m_revision);
      });
    }
    omc_mesh_launch_clear_v4(launch.get());
    return BindMesh();
  }

  bool BindMesh()
  {
    if (!m_mesh)
      return false;
    m_host = m_mesh->Lineup().IsHost();
    m_l1_limit = m_mesh->Lineup().Roster().n_ports;
    if (m_virtual)
      return true;
    m_mesh_pads.emplace(m_mesh->Lineup());
    m_select.emplace(m_mesh->Lineup());
    return true;
  }

  // ---- its packets: through YouGame's link when there is one, else the socket ----

  static void SendPacket(void* live, const void* packet, std::size_t len)
  {
    const auto* const self = static_cast<const Live*>(live);
    // The pad sampler's thread sends suggestions too (SendSuggestion): one send at a time.
    std::lock_guard lock(self->m_send_lock);
    if (self->m_link.ctx)
      self->m_link.send(self->m_link.ctx, packet, len);
    else
      omc0_udp_send(self->m_udp.get(), packet, len);
  }

  // The socket, with a reader thread unless OMC_ARRIVAL_THREAD=0 (then it is read here, as before).
  void SetUdp(omc0_udp* udp)
  {
    m_sampler.Stop();  // its sends use the socket this frees
    m_arrivals.Stop();
    m_udp.reset(udp);
    if (m_udp && EnvVar("OMC_ARRIVAL_THREAD") != "0")
      m_arrivals.Start(m_udp.get());
  }

  // One packet and when it arrived: stamped by the reader thread, else the time it is read here.
  std::size_t ReadPacket(std::array<u8, OMC_PACKET>* packet, u32 wait_us, u64* arrived_us)
  {
    if (m_link.ctx)
    {
      const std::size_t n = m_link.read(m_link.ctx, packet->data(), wait_us);
      *arrived_us = NowUs();
      return n;
    }
    if (m_arrivals.Running())
    {
      std::optional<Omc::Arrival> a = m_arrivals.Queue().Pop(wait_us);
      if (!a)
        return 0;
      *packet = a->bytes;
      *arrived_us = a->at_us;
      std::lock_guard lock(m_send_lock);
      return omc0_udp_take(m_udp.get(), packet->data(), a->size, &a->from);
    }
    // Never wait while holding the send lock: the 1 kHz pad sampler sends under it too.
    const auto read_now = [&] {
      std::lock_guard lock(m_send_lock);
      return omc0_udp_read(m_udp.get(), packet->data(), 0);
    };
    std::size_t n = read_now();
    if (n == 0 && wait_us != 0)
    {
      std::this_thread::sleep_for(std::chrono::microseconds(wait_us));
      n = read_now();
    }
    *arrived_us = NowUs();
    return n;
  }

  void ReceivePackets(u32 wait_us)
  {
    if (m_virtual)  // Step drained this tick. A late-input poll must never advance time.
      return;
    const u64 poll = m_peer_trace && m_peer_trace->Waiting() ? NowUs() : 0;
    for (int left = MAX_PACKETS; left != 0 && ReceivePacket(wait_us) != Came::Nothing; --left)
      wait_us = 0;
    if (poll)
      m_peer_trace->Polled(poll, NowUs(), false);
    // Orca reads the socket itself, so it names the path (direct or relay) the way omc0_udp_poll would.
    if (!m_link.ctx && m_udp && m_session)
      omc0_udp_say_path(m_udp.get(), m_session.get());
  }

  enum class Came
  {
    Nothing,
    Junk,
    Theirs,
  };

  Came ReceivePacket(u32 wait_us)
  {
    std::array<u8, OMC_PACKET> packet;
    u64 arrived_us = 0;
    const std::size_t size = ReadPacket(&packet, wait_us, &arrived_us);
    if (size == 0)
      return Came::Nothing;
    const bool accepted = omc0_receive(m_session.get(), packet.data(), size, arrived_us) != 0;
    if (m_peer_trace)
      m_peer_trace->Received({packet.data(), size}, arrived_us, accepted,
                             omc0_get_input_window(m_session.get()).next_remote);
    if (!accepted)
      return Came::Junk;
    if (!m_link.ctx)
    {
      // The pad sampler's sends read the address this writes.
      std::lock_guard lock(m_send_lock);
      omc0_udp_accept(m_udp.get());
    }
    return Came::Theirs;
  }

  // ---- between matches ----

  void OnYouGame(const YouGame::News& news)
  {
    using Kind = YouGame::News::Kind;
    if (news.kind == Kind::Status && news.mode == OnlineMode::Cup)
      return JoinPanel::CupWaiting(news.text);
    if (news.kind == Kind::Failed && news.mode == OnlineMode::Cup)
    {
      m_cup_return_until = 0;
      m_cup_code.clear();
    }
    if (news.kind == Kind::VersionNotice)
      return JoinPanel::VersionNotice(news.text);
    if (news.kind == Kind::NewVersion)
    {
      if (!JoinPanel::NewVersion(news.text))
        Core::DisplayMessage(news.text, MESSAGE_MS);
      return;
    }
    // Searching again can't help: back to the menu the search came from, with the reason.
    const bool no_retry = YouGame::OutOfDate(news.refused) || news.refused == YouGame::APP_NOT_READY;
    if (news.kind == Kind::Failed && no_retry && !news.mesh &&
        (m_fighter_search || JoinPanel::SearchingFromMenu()))
    {
      const bool exit_select = m_fighter_search;
      m_paired = m_find = m_find_menu = m_wait_lobby = false;
      m_retry_room.clear();
      StopPicking();
      CloseSession("no online play for this copy");
      if (exit_select)
        SelectExit::Start();
      return JoinPanel::OnlineMenu(news.text);
    }
    if (news.paired && news.kind == Kind::Status)
    {
      StopPicking();
      m_paired = true;
      return JoinPanel::WaitForSearch(OnlineMode::Teams);
    }
    if (news.kind == Kind::Failed && news.mode == OnlineMode::Teams && !news.mesh &&
        news.refused == "unsupported_version")
    {
      const bool exit_select = m_fighter_search;
      m_paired = m_find = m_find_menu = false;
      StopPicking();
      CloseSession("2v2 needs an update");
      if (exit_select)
        SelectExit::Start();
      return JoinPanel::BackFromFighters(news.mode, {}, news.text);
    }
    if (news.paired && news.kind == Kind::Failed && !news.mesh)
    {
      m_paired = false;
      StopPicking();
      Core::DisplayMessage(news.text, MESSAGE_MS);
      return JoinPanel::BackFromFighters(OnlineMode::Teams);
    }
    if (news.kind == Kind::Status && m_wait_lobby && !m_session)
    {
      // Back in the lobby's room (WaitInRoom): its waiting panel, with Leave, stays. Without the
      // status's words, which can hold a sign-in code.
      NOTICE_LOG_FMT(ROLLBACK, "omc: waiting in the lobby");
      return;
    }
    if (news.kind == Kind::Status)
    {
      CloseSession("YouGame's status");
      // No session, and before the menus the game may ask its own question (a save file).
      JoinPanel::Wait({}, news.text, !m_reached_menus);
      return;
    }
    // A random 2v2 the game already has ends on its own: UpdateMesh sees the finder's void_all, says
    // why once and goes back to the fighters. This news can come before that (the pick) or after it.
    if (news.kind == Kind::Failed && news.mesh && m_menu && news.mode == OnlineMode::Teams)
      return;
    if (news.kind == Kind::Failed && !news.mesh &&
        JoinPanel::RefuseSearch(news.mode, news.refused, news.text))
    {
      const bool fighters = m_fighter_search;
      StopPicking();
      CloseSession("private search refused");
      if (fighters)
        SelectExit::Start();
      return;
    }
    // A cup search always ends at its code box, whatever page was open: the next match has a code too.
    if (news.kind == Kind::Failed && news.mode == OnlineMode::Cup && !news.mesh)
    {
      StopPicking();
      CloseSession("tournament search ended");
      return JoinPanel::BackFromFighters(OnlineMode::Cup, {}, news.text);
    }
    if (news.kind == Kind::Failed && news.queued && m_fighter_search && m_fighter_mode == news.mode)
    {
      // Found, but it never got here: the same fighters again, and a new search only when asked.
      m_fighter_search = false;
      m_fighter_pick.reset();
      JoinPanel::Close();
      Core::DisplayMessage(news.text, MESSAGE_MS);
      return;
    }
    if (news.kind == Kind::Failed)
    {
      StopPicking();
      m_wait_lobby = false;
      if (news.returning && m_lobby && !m_session && !m_message.empty())
      {
        // The room ended with the match. The panel keeps saying why the match did.
        NOTICE_LOG_FMT(ROLLBACK, "omc: the lobby's room is over ({})", news.text);
        m_retry_room.clear();
        if (!m_around_results || !m_ask)
          AskAgain();
        return;
      }
      if (m_around_results && m_ask && !m_session)
      {
        // Going back to the lobby after a match failed. The panel says so once the results are gone.
        m_retry_room = no_retry ? "" : news.room;
        m_message = news.text;
        return;
      }
      CloseSession("YouGame's search failed");
      m_retry_room = no_retry ? "" : news.room;
      if (m_retry_room.empty())
        JoinPanel::Ask(news.text);
      else
        JoinPanel::AskRetry(news.text);
      return;
    }
    if (news.kind == Kind::CodeNeeded)
      return YouGame::SetJoinCode(NewCode());
    const bool room_join = m_fighter_mode == OnlineMode::Room && TeamRoom::Private(news.mode);
    auto search_pick = m_fighter_search && (m_fighter_mode == news.mode || room_join) ?
                           m_fighter_pick :
                           std::nullopt;
    if (news.queued && news.mode == OnlineMode::Unranked)
      search_pick = m_search_start;
    m_search_start.reset();
    StopPicking();
    CloseSession("a new match");
    if (news.mesh)
    {
      m_cards = {};
      if (Info(news.mode).teams)
        SecondSeat::SetSearchPick(search_pick);
      m_online_mode = news.mode;
      m_handoff = news.mesh;
      m_paired = news.paired;
      const auto& grant = *m_handoff->admission;
      m_room = grant.Room();
      m_revision = grant.Revision();
      StopSharingPads();
      if (m_path == LivePath::Standard)
        m_team_pads.emplace(Config::GetLayer(Config::LayerType::Netplay));
      m_wait_lobby = false;
      m_lobby = YouGame::StartedByApp() && !news.queued;
      m_own_room = FromOwnMenu(news.mode);
      m_left_select = false;
      SelectExit::Stop();
      if (m_reading.valid())
        m_fingerprint = m_reading.get();
      if (!m_fingerprint || (m_team_pads && !m_team_pads->Active()))
      {
        m_handoff->void_all = true;
        if (auto lines = VoidLines("admission", 0, m_room, m_revision))
          YouGame::SayVoid(*lines);
        // No MeshMatch::Open, so no LiveResults reports this attempt: release its room here.
        YouGame::Reported(m_handoff->reported);
        return Fail(m_fingerprint ? "Could not connect all four controllers" :
                                    "OMC1 fingerprint unavailable");
      }
      // The delay: as OpenMesh's, until the start's pick (SetMeshDelay). The release: the pool's
      // declared one (MeshMatch::Open).
      const bool doubles = Info(news.mode).teams;
      if (doubles)
        JoinPanel::TeamLineup(&grant.Lineup(), m_handoff->names);
      m_mesh = m_handoff->Open(MakeLiveResults(grant.Lineup(), m_room, m_revision, doubles),
                               *m_fingerprint, std::time(nullptr), FRAME_US, MAX_PREDICTION,
                               static_cast<u8>(Number("OMC_DELAY", 1)));
      if (!BindMesh())
      {
        // Rooms voided it before it opened: Open reported the void (MeshMatch::Open). A friend
        // room's seat stays in the room, and there is nothing to leave; a queue room's leaves, as
        // after any void (LeavesRoomAfterMesh).
        if (m_handoff->room_stays && m_handoff->room_settles)
          return CloseSession("the room voided the match");
        return Fail(m_handoff->room_stays ? "the room voided the match" : "OMC1 admission failed");
      }
      return;
    }
    m_link = news.link;
    SecondSeat::SetSearchPick(search_pick, news.mode == OnlineMode::Ranked);
    m_me = news.me;
    m_queued = news.queued;
    m_online_mode = news.mode;
    // App invites carry the Unranked ticket mode but stay in a private room for rematches.
    const auto pairing = !news.queued && !news.room.empty() && news.mode == OnlineMode::Unranked ?
                             OnlineMode::Room : news.mode;
    if (!m_set.Begin(pairing, news.player, news.set, NowUs(), news.cup) ||
        (m_set.HasSet() && !m_me))
      return Fail(news.mode == OnlineMode::Cup ? "Couldn't confirm your tournament match. Try again." :
                                                "Ranked search expired. Try again.");
    m_by_yougame = true;
    m_declaration = news.declaration;
    m_lobby = YouGame::StartedByApp() && !news.queued && !news.room.empty();
    m_own_room = FromOwnMenu(news.mode);
    m_wait_lobby = false;
    m_equiv = news.equiv;
    // Rooms' player 0 hosts, so it plays P1 on both copies (QueueRules::Hosts).
    if (const char* error = Open(news.text, QueueRules::Hosts(news.player), false, news.room))
      Fail(error);
  }

  // Only its secret is used: the match goes over YouGame's link.
  static std::string NewCode()
  {
    std::array<char, OMC_CODE> code{};
    const UdpPtr udp(omc0_udp_host(0, nullptr, code.data()));
    return udp ? code.data() : "";
  }

  void CancelAsk()
  {
    if (std::exchange(m_ask, false))
      Orca::UX::Overlay().SetDepartedPlayer({});
  }

  // Leave the results and their controller to the player until they confirm or ask for the menu.
  // `code`: what the player typed for the mode. It waits here while they pick.
  void BeginFighters(OnlineMode mode, u8 results = SelectExit::OWN_PORT, std::string code = {})
  {
    m_fighter_mode = mode;
    m_fighter_code = std::move(code);
    auto& entry = m_fighter_entry.emplace();
    entry.deadline_us = NowUs() + SelectExit::Entry::TIMEOUT_US;
    entry.results = results;
    JoinPanel::Close();
  }

  void AfterMeshMatch()
  {
    // Only a public 2v2 returns to its own fighter screen. Private rooms keep their lobby.
    const bool teams = m_menu && m_online_mode == OnlineMode::Teams;
    const auto mode = m_online_mode;
    const bool paired = std::exchange(m_paired, false);
    CloseSession("mesh ended");
    if (paired)
      return JoinPanel::BackFromFighters(OnlineMode::Teams);
    if (m_menu && TeamRoom::Private(mode))
    {
      const auto room = TeamRoom::View();
      if (room.state == TeamRoom::State::Left || room.state == TeamRoom::State::Failed)
        return JoinPanel::BackFromFighters(mode);
      return JoinPanel::Wait({}, "Returning to room...");
    }
    if (teams)
      BeginFighters(OnlineMode::Teams, m_results);
    else
      m_ask = true;
  }

  void StopPicking()
  {
    JoinPanel::ShowSearchHint(false);
    g_fighter_input.Enable(false);
    if (m_fighter_entry)
      SelectExit::Stop();
    m_fighter_entry.reset();
    // Without that screen it is ReturnToP1's: a search pressed meanwhile still takes their fighter.
    if (m_fighter_mode)
      SecondSeat::PutBackBeforeSearch(false);
    m_fighter_mode.reset();
    m_fighter_code.clear();
    m_fighter_pick.reset();
    m_fighter_start.reset();
    m_fighter_search = false;
  }

  // PLAY ONLINE uses an ordinary local Versus screen. After pairing, BeginEntry still takes
  // both players through a fresh Group > Brawl exit, just like the other ways in.
  void PickBeforeSearch(Core::System& system)
  {
    if (!m_fighter_mode)
      return;
    if (!Offline() || m_found || m_find || m_find_menu)
      return StopPicking();
    const auto mode = *m_fighter_mode;
    const auto back = [&](std::string message = {}) {
      auto code = std::move(m_fighter_code);
      StopPicking();
      JoinPanel::BackFromFighters(mode, std::move(code), std::move(message));
    };
    if (m_fighter_entry)
    {
      const Core::CPUThreadGuard guard(system);
      Orca::UX::GuardMemory memory(guard);
      if (NowUs() >= m_fighter_entry->deadline_us)
        return back("Couldn't open character select. Try again.");
      const bool requested = m_fighter_entry->requested;
      const bool entered = m_fighter_entry->Advance(memory);
      if (!requested && m_fighter_entry->requested)
      {
        ForgetFriendSeats(Guest(system));
        if (Info(mode).players == 2)
          m_cards.Prepare(Guest(system), 0);
      }
      if (!entered)
        return;
      m_fighter_entry.reset();
      SecondSeat::PutBackBeforeSearch(true);
    }
    const Guest g(system);
    if (!CurrentScene(g, "scSelctCharacter"))
      return StopPicking();
    if (Info(mode).players == 2)
      m_cards.Frame(g);
    JoinPanel::ShowSearchHint(!m_fighter_search, mode);
    g_fighter_input.Enable(!m_fighter_search && !Orca::UX::TextEntry::Capturing());
    const SelectPanel own = ReadSelectPanel(g, 0);
    const bool placed = own.readable && own.kind == 1 && !own.in_hand && !own.flying &&
                        own.character != SecondSeat::NO_CHARACTER;
    g_fighter_input.Placed(placed);
    const u16 pressed = g_fighter_input.Take();
    if (SecondSeat::PuttingBack() && !(pressed & PAD_BUTTON_B))
    {
      if (pressed & PAD_BUTTON_START)
        m_fighter_start.emplace();  // Goes on once their fighter lies there.
      return;
    }
    if (pressed & PAD_BUTTON_B)
    {
      back();
      return SelectExit::Start();
    }
    const auto refuse = [&] {
      NOTICE_LOG_FMT(ROLLBACK, "omc: START refused: the card shows square {:#x} costume {}, {}",
                     own.character, own.costume, placed ? "down" : "not down");
      Core::DisplayMessage("Pick your fighter again first", MESSAGE_MS);
    };
    // Their fighter didn't get back there (above), so that START enters with nothing.
    if (!placed && m_fighter_start == SecondSeat::Choice{})
      refuse();
    // START can come in the frame a token lands or a costume turns, and SecondSeat::Frame notes that
    // pick later in this same boundary. So the press waits until the card has shown one pick for two
    // in a row. Lifting the token again, or a panel over the fighters, takes the press back.
    if (!placed || !g_fighter_input.Enabled() || g_fighter_input.Lifting())
      return m_fighter_start.reset();
    if (!m_fighter_start && !(pressed & PAD_BUTTON_START))
      return;
    const SecondSeat::Choice shown{own.character, own.costume};
    if (m_fighter_start != shown)
    {
      m_fighter_start = shown;
      return;
    }
    m_fighter_start.reset();
    if (!YouGame::ModeReady(mode))
    {
      back(mode == OnlineMode::Ranked ? "Ranked isn't available right now" : "Not ready yet");
      return SelectExit::Start();
    }
    const auto pick = SecondSeat::OwnToken(g);
    if (!pick)
      return refuse();
    g_fighter_input.Enable(false);
    m_fighter_pick = pick;
    m_fighter_search = true;
    JoinPanel::ShowSearchHint(false);
    JoinPanel::WaitForSearch(mode, m_fighter_code);
    FindFromMenu({mode, m_fighter_code});
    m_casual_select = false;  // Already plain Versus. No conversion from Casual.
  }

  // A signed report already belongs to the finder. Back dismisses the result,
  // never calls YouGame::Leave or starts a new search on top of that room.
  enum class SetPage { None, Result, Note, Left };
  void PendingResult(bool await_note)
  {
    const auto choice = JoinPanel::Take().choice;
    const bool overlay = YouGame::TakeOverlayLeave();
    // The next bracket match never waits for this one's answer: the finder keeps a cup's report by
    // itself. Menu leaves the set, then opens the way to the next code or takes up the Find.
    if (m_set.Cup() && (overlay || m_find || m_find_menu || choice != JoinPanel::Choice::None))
    {
      if (overlay)
      {
        m_find = m_find_menu = false;
        Orca::Status::Event("left");
      }
      m_set_page = SetPage::Left;
      return;
    }
    if ((await_note || m_set_page == SetPage::Note) && !overlay &&
        (m_find || m_find_menu || choice == JoinPanel::Choice::Find))
    {
      if (choice == JoinPanel::Choice::Find)
        m_find = true;
      m_set_page = SetPage::Left;
      return;
    }
    const bool searching = m_find || m_find_menu;
    m_find = m_find_menu = false;
    if (overlay)
      Orca::Status::Event("left");
    if (choice == JoinPanel::Choice::Offline && m_set_page == SetPage::Left && !overlay)
      JoinPanel::PendingOnline(false);
    else if (overlay || searching || choice != JoinPanel::Choice::None)
    {
      m_set_page = SetPage::Left;
      JoinPanel::PendingOnline();
    }
    else if (await_note)
    {
      if (m_set_page == SetPage::None)
        JoinPanel::ConfirmSet("Confirming set");
      m_set_page = SetPage::Note;
    }
    else if (m_set_page == SetPage::None && m_set.State() == MatchSet::Status::Pending &&
             (!m_over_us || NowUs() - *m_over_us >= LINGER_US))
    {
      m_set_page = SetPage::Result;
      JoinPanel::ConfirmSet(m_set.Score());
    }
  }

  void Menu(Core::System& system, bool results)
  {
    if (m_cup_return_until && NowUs() >= m_cup_return_until)
    {
      m_cup_return_until = 0;
      m_cup_code.clear();
      YouGame::Leave("tournament reconnect timed out");
      CloseSession("tournament reconnect timed out");
      return JoinPanel::BackFromFighters(OnlineMode::Cup, {}, "Couldn't reconnect. Check your match.");
    }
    if (m_cup_left_until && NowUs() >= m_cup_left_until)
    {
      m_cup_left_until = 0;
      JoinPanel::CupTooLate(std::exchange(m_cup_left_code, {}),
                            "Your time to come back ran out. The organizer will decide this match.");
    }
    if (m_set.HasSet())
    {
      const bool waiting = m_set.State() == MatchSet::Status::Pending;
      m_set.PollRoom(NowUs());
      // Only the part of the room's grace left after the usual peer ACK linger can delay us.
      const bool lingering = m_over_us && NowUs() - *m_over_us < LINGER_US;
      const bool await_note = !lingering && m_set.Ranked() && m_set_page != SetPage::Left &&
                              (m_set.State() == MatchSet::Status::Confirmed ||
                               m_set.State() == MatchSet::Status::Void) &&
                              YouGame::WaitingForSetNote(m_virtual ? omc0_now_us() : NowUs());
      if (waiting || await_note || m_set_page != SetPage::None)
        PendingResult(await_note);  // Honor Back even on the frame the final reply arrives.
      if (m_set.Ended())
      {
        // The finder retries the report even after the game link is released.
        if (lingering || (await_note && m_set_page == SetPage::Note))
          return;
        const bool cup_left = m_set.Cup() && m_set_page == SetPage::Left;
        if (m_set.State() == MatchSet::Status::Pending && !cup_left)
        {
          if (m_set_page == SetPage::Left && m_session)
          {
            auto pending = std::move(m_set);
            CloseSession("left the results");
            m_set = std::move(pending);
            m_set_page = SetPage::Left;
          }
          return;
        }
        const bool left = m_set_page == SetPage::Left;
        // An explanation can arrive during the normal linger, even after a local disconnect.
        const auto note = m_set.Ranked() ? m_set.ResultNote(YouGame::TakeSetNote(), left) :
                                           std::string{};
        const auto score = !note.empty() ? note : (m_set.BrokenOff() ? m_message : m_set.Score());
        const bool disconnected = note.empty() && m_set.Disconnected();
        const bool cup = m_set.Cup();
        const bool reconnect = cup && m_set.LinkLost() && !m_cup_code.empty();
        const bool come_back = m_set.BrokenOff() && !m_incompatible && !m_cup_code.empty();
        const bool confirmed = m_set.State() == MatchSet::Status::Confirmed;
        const bool find = left && m_find, find_menu = left && m_find_menu;
        m_find = m_find_menu = false;
        // The organizer's word can come before this side's finished report was made.
        if (m_set.State() == MatchSet::Status::Organizer)
          m_set.SendReport(m_me.get(), NowUs());
        YouGame::Leave(m_set.LinkLost() ? YouGame::SET_LINK_LOST : YouGame::MATCH_OVER);
        CloseSession("set ended");
        ClearSetTurn(disconnected && !cup);
        if (reconnect)
        {
          // One replacement search. The finder renews it, and only the new go restores the score.
          if (!m_cup_return_until)
            m_cup_return_until = NowUs() + CUP_RETURN_US;
          JoinPanel::WaitForSearch(OnlineMode::Cup, m_cup_code);
          return YouGame::FindMatch({OnlineMode::Cup, m_cup_code});
        }
        if (come_back)
          return OfferCupAgain(score);
        if (cup && confirmed)
          JoinPanel::ForgetCup();
        m_cup_code.clear();
        m_cup_return_until = 0;
        if (find || find_menu)
        {
          m_find = find;
          m_find_menu = find_menu;
          JoinPanel::Close();
          Core::DisplayMessage(score, MESSAGE_MS);
          return;
        }
        if (cup)
          return JoinPanel::OnlineMenu(score);
        if (left)
        {
          if (!JoinPanel::FinishPending(score))
            Core::DisplayMessage(score, MESSAGE_MS);
          return;
        }
        if (disconnected)
          JoinPanel::RankedDisconnected();
        else
          Core::DisplayMessage(score, MESSAGE_MS);
        BeginFighters(OnlineMode::Ranked, m_results);
        return;
      }
      // The native results wait for a fresh press. Keep the way on visible until
      // the player leaves them. Ranked never uses TellTheyAreReady below.
      if (results && m_over_us && CurrentScene(Guest(system), "scVsResult") &&
          !Orca::UX::TextEntry::Capturing())
      {
        const u64 now = NowUs();
        if (!m_told_results_us || now - m_told_results_us >= WAITING_US)
        {
          if (const auto hint = m_set.ResultsHint(); !hint.empty())
          {
            OSD::AddTypedMessage(WAITING_MESSAGE, hint, static_cast<u32>(WAITING_US / 1000 + 1500));
            m_told_results_us = now;
          }
        }
      }
      else if (std::exchange(m_told_results_us, 0))
      {
        OSD::DiscardTypedMessage(WAITING_MESSAGE);
      }
    }
    // The overlay can cancel a search or leave a lobby even with the panel closed. Drop any
    // pending match and automatic retry before consuming news for it. A random 2v2 still picking is
    // left as it is in a fight, by UpdateMesh: the others hear it, and the fighters come back.
    if (TeamRoom::TakeLeave())
    {
      StopPicking();
      m_find = m_find_menu = false;
      YouGame::Leave("left the private room");
      CloseSession("left the private room");
      return JoinPanel::BackFromFighters(OnlineMode::Room);
    }
    // News below can hand off a match on the very frame Cancel was pressed.
    const auto in_mesh = [this] {
      return m_mesh && m_handoff && !m_over_us &&
             (m_online_mode == OnlineMode::Teams || TeamRoom::Private(m_online_mode));
    };
    if (!in_mesh() && YouGame::TakeOverlayLeave())
    {
      if (!m_paired && m_fighter_search && m_fighter_mode == OnlineMode::Teams)
      {
        m_fighter_search = false;
        m_fighter_pick.reset();
        g_fighter_input.Enable(true);
      }
      else
        StopPicking();
      m_lobby = m_wait_lobby = m_room_gone = false;
      m_find = m_find_menu = false;
      m_retry_room.clear();
      m_set.SendAbort();
      m_cup_return_until = 0;
      m_cup_code.clear();
      YouGame::Leave("left from the overlay");
      CloseSession("left from the overlay");
      if (std::exchange(m_paired, false))
        JoinPanel::BackFromFighters(OnlineMode::Teams);
      else
        JoinPanel::Close();
      Orca::Status::Event("left");
      return;
    }
    // The search can outlive the screen it started on. Only lifting the token on
    // that screen takes back Start, never the trip through the menus after pairing. Nor does Orca
    // carrying their fighter to P1.
    if (m_search_start && !SelectExit::Active() && !SecondSeat::PuttingBack() &&
        CurrentScene(Guest(system), "scSelctCharacter"))
    {
      const auto own = ReadSelectPanel(Guest(system), 0);
      if (own.readable && own.kind == 1 && own.in_hand)
        m_search_start.reset();
    }
    m_around_results = results;
    for (const YouGame::News& news : YouGame::Take())
      OnYouGame(news);
    JoinPanel::Answer answer;
    if (m_session && m_closed && (!m_over_us || NowUs() - *m_over_us >= LINGER_US))
    {
      // From Find a match, and it never started or they quit: straight back into the same queue, the message
      // staying up while it searches.
      if (m_closed == FollowUp::Requeue)
      {
        NOTICE_LOG_FMT(ROLLBACK, "omc: {}: searching again",
                       m_end.receipt ? "the other player quit" : "the match never started");
        if (m_end.receipt)
          YouGame::Leave(YouGame::MATCH_OVER);  // a match that was played: a new search
        YouGame::Requeue();
        CloseSession("searching again");
        JoinPanel::Wait({}, m_message, !m_reached_menus);
        return;
      }
      // A friend's room whose match never connected: Try again there comes first.
      // Not one that closed for good: Try again there would fail the same way.
      const bool room_gone = std::exchange(m_room_gone, false);
      m_retry_room = !m_queued && !m_connected && !room_gone ? m_room : std::string();
      m_wait_lobby = m_wait_lobby && m_lobby && !room_gone;
      const std::string lobby_room = m_wait_lobby ? m_room : std::string();
      const bool departed = m_closed == FollowUp::OpponentLeft;
      const bool immediate = m_closed == FollowUp::OverResults || (departed && !results);
      // A room that closed for this player isn't the opponent leaving. The panel says it afterwards.
      const std::string notice = departed && results && !room_gone ? Them() : "";
      if (!m_end.stop_search)
        YouGame::Leave(YouGame::MATCH_OVER);
      CloseSession("the match is over");
      // The lobby stays open: this copy sits in its room again for the next friend, who meets it
      // there as any join does. Waiting only for the app's next join left both copies waiting.
      if (!lobby_room.empty())
        YouGame::WaitInRoom(lobby_room);
      if (immediate)
      {
        // Replace even a pending Escape or an open Keep playing page with the reason for the close.
        NOTICE_LOG_FMT(ROLLBACK, "omc: session closed after the match, opening the join panel");
        return AskAgain();
      }
      if (departed)
      {
        // A Keep playing page for this pairing is obsolete, but not what the player just chose on
        // it. Leave a pending Reopen alone.
        answer = JoinPanel::Take();
        if (answer.choice == JoinPanel::Choice::Offline)
          answer = {};  // Keep playing: nobody is left to play.
        if (answer.choice == JoinPanel::Choice::None && Orca::UX::TextEntry::Capturing())
          JoinPanel::Close();
        Orca::UX::Overlay().SetDepartedPlayer(notice);
      }
      m_ask = true;
    }
    if (answer.choice == JoinPanel::Choice::None)
      answer = JoinPanel::Take();
    if (answer.choice == JoinPanel::Choice::None)
      PickBeforeSearch(system);
    // Casual can finish opening behind the panel just as a pairing arrives.
    // Its Find is already satisfied. Starting over here would drop that peer.
    if (answer.choice == JoinPanel::Choice::None &&
        (std::exchange(m_find, false) || (m_find_menu.exchange(false) && !m_found)))
      answer.choice = JoinPanel::Choice::Find;
    if (answer.choice == JoinPanel::Choice::None)
    {
      if (m_ask && !results)
      {
        CancelAsk();
        AskAgain();
      }
      return;
    }
    CancelAsk();
    if (answer.choice == JoinPanel::Choice::Fighter)
    {
      if (PagePickBusy() || m_found)
        return JoinPanel::Close();
      if (!YouGame::ModeReady(answer.mode))
        return JoinPanel::BackFromFighters(answer.mode, std::move(answer.code), "Not ready yet");
      if (answer.mode == OnlineMode::Cup)
        return FindCup(std::move(answer.code));
      if ((answer.mode == OnlineMode::Room || answer.mode == OnlineMode::LocalTeams) &&
          !answer.code.empty())
      {
        StopPicking();
        JoinPanel::WaitForSearch(answer.mode, answer.code);
        YouGame::FindMatch({answer.mode, std::move(answer.code)});
        return;
      }
      if (TeamRoom::Private(answer.mode))
      {
        StopPicking();
        JoinPanel::WaitForSearch(answer.mode);
        YouGame::FindMatch({answer.mode, std::move(answer.code)});
        return;
      }
      return BeginFighters(answer.mode, SelectExit::OWN_PORT, std::move(answer.code));
    }
    // Use the same peer notification and cleanup as Leave in the overlay. Closing
    // the session here would skip the mesh's void and the return to fighter select.
    if (in_mesh() && (answer.choice == JoinPanel::Choice::Cancel ||
                      answer.choice == JoinPanel::Choice::Leave))
    {
      JoinPanel::Close();
      return Leave("quit", "You left the match");
    }
    if (answer.choice == JoinPanel::Choice::Cancel && m_paired)
    {
      m_paired = false;
      YouGame::Leave("cancelled the team search");
      CloseSession("cancelled the team search");
      return JoinPanel::BackFromFighters(OnlineMode::Teams);
    }
    if (answer.choice == JoinPanel::Choice::Cancel && JoinPanel::JoiningRoom())
    {
      YouGame::Leave("cancelled room join");
      CloseSession("cancelled room join");
      return JoinPanel::EnterRoomCode();
    }
    if (answer.choice == JoinPanel::Choice::Cancel && answer.from_game && m_fighter_search)
    {
      m_fighter_search = false;
      m_fighter_pick.reset();
      g_fighter_input.Enable(true);
    }
    else if (answer.choice != JoinPanel::Choice::Find || !m_fighter_search)
    {
      StopPicking();
    }
    const bool playing = m_connected && !m_closed;
    // This panel runs between matches. In a fight the normal quit and receipt rules apply.
    if (answer.choice == JoinPanel::Choice::Open && m_wait_lobby && !m_session)
      return JoinPanel::WaitLobby("Waiting for a friend...");
    if (answer.choice == JoinPanel::Choice::Open)
      return m_lobby ? JoinPanel::AskLobby({}, playing ? "Keep playing" : "Close", playing) :
                       JoinPanel::Ask({}, playing ? "Keep playing" : "Play offline", playing);
    if (answer.choice == JoinPanel::Choice::Offline)
    {
      if (answer.over && !playing)
        return JoinPanel::OnlineMenu({});
      JoinPanel::Close();
      if (CanShowMenuHint(system))
      {
        OSD::AddTypedMessage(WAITING_MESSAGE,
                             "Press Escape, or hold Z and Start, for the online menu", MESSAGE_MS);
        m_hint_until_us = NowUs() + MESSAGE_MS * 1000;
      }
      return;
    }
    // B in Coin Launcher opens a Quit/Don't Quit choice. Don't end a local game
    // or spend its coins on the player's behalf.
    if (answer.choice == JoinPanel::Choice::Find && CurrentScene(Guest(system), "scCoinShooter"))
      return JoinPanel::Ask("Go back to the main menu, then search again.");
    const std::string why =
        fmt::format("the player's choice in the panel: {}", ChoiceName(answer.choice));
    if (playing)
    {
      NOTICE_LOG_FMT(ROLLBACK, "omc: the player left the match ({})", why);
      Core::DisplayMessage("You left the match", MESSAGE_MS);
    }
    if (m_set.Cup() && !m_set.Ended() && answer.ClosesAfterLeave())
      return LeaveOpenCup(why);
    m_cup_return_until = 0;
    m_cup_code.clear();
    m_set.SendAbort();
    YouGame::Leave(why);
    CloseSession(why);
    if (answer.ClosesAfterLeave())
      return JoinPanel::Close();
    if (answer.choice == JoinPanel::Choice::SignOut)
    {
      YouGame::SignOut();
      JoinPanel::Ask("Signed out of YouGame");
    }
    else if (answer.choice == JoinPanel::Choice::Cancel)
      JoinPanel::Ask();
    else if (answer.choice == JoinPanel::Choice::Lobby && m_own_room)
    {
      // This game opened or joined the room itself: there is no page to go back to.
      m_lobby = m_wait_lobby = false;
      m_retry_room.clear();
      JoinPanel::OnlineMenu({});
    }
    else if (answer.choice == JoinPanel::Choice::Lobby)
      YouGame::QuitToApp();
    else if (answer.choice == JoinPanel::Choice::Find)
    {
      // Only a cache miss holds the finder before it can answer the panel.
      if (YouGame::CheckingFiles())
        JoinPanel::Wait({}, "Checking your game files...", !m_reached_menus);
      m_missed_pick = false;
      // The panel's own Find a match searches again in the mode last picked in the menu.
      OnlineSearch search;
      {
        std::lock_guard lock(m_search_lock);
        search = m_search;
      }
      m_search_start.reset();
      if (search.mode == OnlineMode::Unranked)
      {
        if (m_fighter_search)
          m_search_start = m_fighter_pick;
        else if (CurrentScene(Guest(system), "scSelctCharacter"))
          m_search_start = SecondSeat::OwnToken(Guest(system));
      }
      // Find over a previous pairing's select: leave its two cards behind as soon
      // as we have our token. A search from a fresh fighter screen stays there.
      if (!m_fighter_search && m_cards.HasSeat() && Info(search.mode).players == 2 &&
          CurrentScene(Guest(system), "scSelctCharacter") && !SelectExit::Active())
        SelectExit::Start();
      const auto& pick = search.mode == OnlineMode::Unranked ? m_search_start : m_fighter_pick;
      NOTICE_LOG_FMT(ROLLBACK, "omc: {} search starts with {}", Info(search.mode).name,
                     pick ? fmt::format("square {:#x} costume {}", pick->slot, pick->costume) :
                            "no fighter placed");
      YouGame::FindMatch(std::move(search));
    }
    else if (answer.choice == JoinPanel::Choice::Retry)
    {
      if (m_retry_room.empty())
        JoinPanel::Ask();
      else
        YouGame::RetryRoom(m_retry_room);
    }
    else if (const char* error = Open(answer.code, answer.code.empty()))
      Fail(error);
    else
      JoinPanel::Wait(m_code.data());
  }

  // A search, a lobby's wait or a match under way, which a Find a match would leave: the page's
  // queue pick is ignored then (Orca/UX/PagePick.h). CPU thread.
  bool PagePickBusy() const
  {
    return Orca::Online::RoomSwitchPending() || !Offline() || m_find || m_find_menu ||
           m_wait_lobby || YouGame::Searching();
  }

  // The page's queue pick (`embed queue casual`), judged at a boundary between matches: started as
  // the game's own Online -> Casual is (MenuEvents.cpp AnnounceOnlinePick, then FindFromMenu here,
  // which Menu takes) once the game is on its menus, where a player could pick it; dropped while a
  // search, a lobby's wait or a match (loading too) is under way. A local fight only waits. CPU
  // thread. In a running match NextFrame drops it.
  Orca::UX::PagePick::Outcome TakePagePick(const Guest& g)
  {
    const bool menus = m_menu && m_reached_menus && Waiting() && !InMatchScene(g);
    return Orca::UX::PagePick::Boundary(menus, PagePickBusy() || !Waiting());
  }

  // The code box's OK, for a first match or to come back to one.
  void FindCup(std::string code)
  {
    StopPicking();
    m_cup_left_until = 0;
    m_cup_left_code.clear();
    m_cup_code = std::move(code);
    JoinPanel::WaitForSearch(OnlineMode::Cup, m_cup_code);
    YouGame::FindMatch({OnlineMode::Cup, m_cup_code});
  }

  // This player left between two games of a tournament set, in the panel or with B on the fighters.
  // Its code stays in the box, to come back with. The abort tells the server it was on purpose.
  void LeaveOpenCup(const std::string& why)
  {
    m_set.SendAbort();
    YouGame::Leave(why);
    CloseSession(why);
    OfferCupAgain("You left the match");
  }

  // A tournament set broke off and is still open: its code waits in the box while they can come back.
  void OfferCupAgain(std::string_view what_happened)
  {
    m_cup_return_until = 0;
    m_cup_left_until = NowUs() + CUP_RETURN_US;
    m_cup_left_code = std::exchange(m_cup_code, {});
    JoinPanel::BackFromFighters(OnlineMode::Cup, m_cup_left_code,
                                QueueRules::ComeBackText(what_happened, CUP_RETURN_MINUTES));
  }

  // The page's rooms carry the queue's modes. Only the menu asks for a room, a friend or a tournament.
  static constexpr bool FromOwnMenu(OnlineMode mode)
  {
    return Info(mode).code != ModeCode::None || mode == OnlineMode::Cup;
  }

  void AskAgain() const
  {
    if (!m_retry_room.empty())
      JoinPanel::AskRetry(m_message);
    else if (m_wait_lobby)
      JoinPanel::WaitLobby(m_message + ". Waiting for a friend...");
    else if (m_lobby)
      JoinPanel::AskLobby(m_message);
    else if (YouGame::StartedByApp())
      JoinPanel::AskOver(m_message);
    else
      JoinPanel::Ask(m_message);
  }

  bool CanShowMenuHint(Core::System& system) const
  {
    const Core::CPUThreadGuard guard(system);
    const Orca::UX::GuardMemory memory(guard);
    return JoinPanel::CanShowHint(m_session || m_wait_lobby, Orca::UX::ReadSceneName(memory),
                                  Orca::UX::ReadSequenceName(memory), Hooks::GameHasOnlineEntry());
  }

  bool CanSendLeave(std::chrono::steady_clock::time_point deadline)
  {
    if (!m_host || !m_udp || omc0_udp_has_destination(m_udp.get()))
      return true;
    // While fingerprinting we have not polled yet. Stop the reader before checking both
    // queues so no packet can be stranded between recv and Push. Never wait for a guest
    // that has not sent us an address.
    m_arrivals.Stop();
    std::array<u8, OMC_PACKET> packet;
    for (size_t i = 0; i < ArrivalQueue::MOST + MAX_PACKETS; ++i)
    {
      if (std::chrono::steady_clock::now() >= deadline)
        break;
      size_t size;
      if (auto a = m_arrivals.Queue().Pop(0))
      {
        packet = a->bytes;
        size = omc0_udp_take(m_udp.get(), packet.data(), a->size, &a->from);
      }
      else
        size = omc0_udp_read(m_udp.get(), packet.data(), 0);
      if (!size)
        break;
      if (omc0_peer_hello(m_session.get(), packet.data(), size))
      {
        omc0_udp_accept(m_udp.get());
        return true;
      }
    }
    // The socket's last transient sender could be unauthenticated. Never answer it.
    return false;
  }

  // `why` is logged whenever a session closes, so a pairing that stalls or a match that ends says why.
  void CloseSession(std::string_view why,
                    std::optional<std::chrono::steady_clock::time_point> deadline = {})
  {
    m_cup_live.Stop();
    Orca::UX::SetPadAssignment(Orca::UX::PadAssignment::Menu);
    if (m_set.HasSet())
    {
      ClearSetTurn();
      JoinPanel::SetOpponent({});
    }
    m_set = {};
    m_set_page = SetPage::None;
    m_no_quit = false;
    if (m_session && !m_connected)
      NOTICE_LOG_FMT(ROLLBACK, "omc: the match's session closes before it connected ({})", why);
    else if (m_session)
      NOTICE_LOG_FMT(ROLLBACK, "omc: the match's session closes ({})", why);
    m_sampler.Stop();
    m_input.Cancel(m_session.get());
    if (m_session && !m_closed &&
        CanSendLeave(deadline.value_or(std::chrono::steady_clock::time_point::max())))
      omc0_leave(m_session.get(), "quit");
    if (m_mesh && !m_over_us)
      m_mesh->Leave(NowUs());
    // UDP sends synchronously. Keep the app's links alive until it takes the final packets.
    const bool farewell = deadline && (m_path == LivePath::HostedMesh || m_team_pads || m_switch);
    if (deadline && (m_link.ctx || m_handoff))
    {
      // A hosted room's farewell follows: these get half of the time left, so the room's leave
      // and close still go after them, within the same bound, however slow the app is.
      auto links = *deadline;
      if (farewell)
      {
        const auto now = std::chrono::steady_clock::now();
        links = std::min(links, now + (links - now) / 2);
      }
      YouGame::FlushLeave(links);
    }
    if (farewell)
    {
      // A pending invite, room or queued grant can still belong to the finder
      // while Live is offline. Drop queued grants before draining the writer.
      // The emulation stops, and an app quit ends the process right after: wait for the app to
      // take the room's leave and close-1000, after the report m_mesh->Leave made above (both
      // through the finder's FIFO).
      Orca::Online::TakePoolJoinRequest();
      YouGame::Leave(why);
      YouGame::FlushLeave(*deadline, true);
    }
    SayMatch(false);
    if (const auto audit = Orca::BootAudit::SessionAudit())
      audit->SetMatchActive(false);
    if (deadline)
      Orca::Status::DrainOutput(*deadline);
    if (m_peer_trace)
    {
      m_peer_trace->End(NowUs());
      m_peer_trace.reset();
    }
    m_session.reset();
    m_no_pause = false;
    m_test_end_frame = 0;
    m_mesh_pads.reset();
    m_mesh.reset();
    m_show_team_result = false;
    m_team_pads.reset();
    m_handoff.reset();
    m_l1_limit = 2;
    m_desync = false;
    m_quit_wait = {};
    m_start_holds = {};
    m_mesh_pending = false;
    m_select.reset();
    JoinPanel::TeamLineup(nullptr);
    SecondSeat::ClearTeam();
    SecondSeat::SetSearchPick(std::nullopt);
    SetUdp(nullptr);
    if (m_link.ctx)
      m_link.done(m_link.ctx);
    m_link = {};
    m_me = nullptr;
    CancelAsk();
    m_chose = m_offered = m_connected = m_started = m_early = m_queued = false;
    g_lift_press.Frame(false);
    m_online_mode = OnlineMode::Unranked;
    m_by_yougame = false;
    m_declaration.reset();
    EndEntry();
    m_closed.reset();
    m_player_quit = m_refused = m_incompatible = false;
    m_their_picks = {};
    m_pick_limit = PickLimit::Unknown;
    m_sent_live_us = 0;
    m_stage_wait.Reset();
    m_guest_proposal.reset();
    m_locked_layout.reset();
    m_send_back = 0;
    SecondSeat::SetStagePad(std::nullopt);
    HideFightNames();
    m_own_name.clear();
    m_their_name.clear();
    if (std::exchange(m_told_stage, std::nullopt))
      JoinPanel::StagePick({}, 0);
    m_told_fighter_seconds.reset();
    if ((std::exchange(m_told_ready_us, 0) | std::exchange(m_told_results_us, 0)) != 0)
      OSD::DiscardTypedMessage(WAITING_MESSAGE);
    m_equiv.clear();
    m_their_live.reset();
    m_sent_live.reset();
    m_next.reset();
    m_barrier.reset();
    m_over_us.reset();
  }

  // ---- input suggestions: the pad sampler ----

  // OMC_RECORD_LEAD=<file>: for a record made from timed pad samples (a tape), how long before each frame's read
  // its input change really happened, as "port frame microseconds" lines. The record's virtual pad then changes
  // that long before the read, the way a real pad does between frames, so the sampler can see it early. Without
  // the file a record's input changes exactly at the read, and suggestions gain nothing (an honest baseline).
  void LoadLeads()
  {
    m_leads.clear();
    const std::string path = EnvVar("OMC_RECORD_LEAD");
    if (path.empty())
      return;
    std::ifstream in(path);
    u32 port = 0, frame = 0, lead = 0;
    while (in >> port >> frame >> lead)
      m_leads[static_cast<u64>(port) << 32 | frame] = lead;
    NOTICE_LOG_FMT(ROLLBACK, "omc: record leads: {} changes from {}", m_leads.size(), path);
  }

  // The frame read, for the sampler: where the pad came from, that source's raw pad at the read, which buttons the
  // read's filters took away (the YouGame shortcut, a held Start), and whether a gate made it neutral. CPU thread.
  void PublishFrameRead(PadSource source, const std::optional<GCPadStatus>& raw, const GCPadStatus& pad,
                        const std::array<u8, OMC_BPP0_PAD_BYTES>& input, u32 quit_mask)
  {
    const auto neutral = [](const GCPadStatus& p) {
      return p.button == 0 && p.stickX == GCPadStatus::MAIN_STICK_CENTER_X &&
             p.stickY == GCPadStatus::MAIN_STICK_CENTER_Y &&
             p.substickX == GCPadStatus::C_STICK_CENTER_X &&
             p.substickY == GCPadStatus::C_STICK_CENTER_Y && p.triggerLeft == 0 && p.triggerRight == 0;
    };
    std::lock_guard lock(m_read_lock);
    m_frame_read.has = true;
    m_frame_read.source = source;
    m_frame_read.raw = raw;
    m_frame_read.cleared = raw ? static_cast<u16>(raw->button & ~pad.button) : 0;
    m_frame_read.gated = raw && neutral(pad) && !neutral(*raw);
    m_frame_read.quit_mask = quit_mask;
    m_frame_read.input = input;
  }

  // What the next frame read would give at this moment. The sampler's thread: it reads only the frame read's
  // published copy, the raw source through PeekPad (the app stream and the adapter, under their own locks; never
  // UpdateInput), and what the match set up before the sampler started.
  struct SampleFrom
  {
    int port = 0;
    std::array<u8, 12> layout{};
    const omc_record* record = nullptr;
    std::array<u8, 2> record_ports{};
    u32 delay = 0;
  };

  // The sampler must check the current chord too. Start can be pressed first, or
  // a lone Start can arrive between frame reads.
  static FrameInput::Bytes SessionPad(GCPadStatus pad, std::span<const u8, 12> layout, u32 quit_mask)
  {
    if ((pad.button & quit_mask) != quit_mask)
      pad.button &= ~PAD_BUTTON_START;
    return GamePad(pad, layout);
  }

  bool SampleLocalPad(const SampleFrom& from, Omc::PadSnapshot* out)
  {
    if (!from.record)
    {
      FrameRead read;
      {
        std::lock_guard lock(m_read_lock);
        read = m_frame_read;
      }
      // A gate holding the pad neutral, or a source that changes only at the frame read (Dolphin's own devices,
      // polled there): nothing new to say between frames.
      if (!read.has || read.gated)
        return false;
      std::optional<GCPadStatus> now = PeekPad(read.source);
      if (!now)
        return false;
      now->button &= static_cast<u16>(~read.cleared);
      const auto input = SessionPad(*now, from.layout, read.quit_mask);
      std::memcpy(out->bytes.data(), input.data(), input.size());
      out->size = static_cast<u8>(input.size());
      return true;
    }
    // The next read takes the record's input for frame (read + 1) + delay; before its lead it still shows the last.
    const u32 next = m_record_read.load() + 1 + from.delay;
    const u64 last_read = m_last_read_us.load();
    const auto lead = m_leads.find(static_cast<u64>(from.port) << 32 | next);
    const u64 now = NowUs(), due = last_read + FRAME_US;
    const bool changed = lead != m_leads.end() && now < due ? due - now <= lead->second : now >= due;
    const u8* input = omc_record_input(from.record, changed ? next : next - 1);
    if (!input)
      return false;
    input += from.port == from.record_ports[1] ? OMC_BPP0_PAD_BYTES : 0;
    std::memcpy(out->bytes.data(), input, OMC_BPP0_PAD_BYTES);
    out->size = OMC_BPP0_PAD_BYTES;
    return true;
  }

  void RefreshSuggestions()
  {
    if (m_input.PrepareSuggestions(m_session.get()))
      m_sampler.Reset();
  }

  void SendSuggestion(int port, const Omc::PadSnapshot& change)
  {
    std::array<u8, OMC_PACKET> packet;
    const auto n = m_input.BuildSuggestion(port, change.bytes.data(), packet);
    if (n)
      SendPacket(this, packet.data(), n);  // one send at a time with the session's (m_send_lock)
  }

  void StartSampler()
  {
    m_sampler.Stop();
    if (!m_suggest || !m_session)
      return;
    {
      std::lock_guard lock(m_read_lock);
      m_frame_read = {};
    }
    m_input.TakeSent();
    SampleFrom from;
    from.port = m_play;
    std::copy(std::begin(m_setup.pad_layout[m_play]), std::end(m_setup.pad_layout[m_play]), from.layout.begin());
    from.record = m_record.get();
    from.record_ports = m_record_ports;
    from.delay = m_delay;
    Omc::PadSampler::Options options;
    options.clock = [this] { return NowUs(); };
    m_sampler.Start([this, from](Omc::PadSnapshot* out) { return SampleLocalPad(from, out); },
                    [this, port = from.port](const Omc::PadSnapshot& change) { SendSuggestion(port, change); },
                    options);
  }

  bool LoadRecord(const std::string& path)
  {
    m_record.reset(omc_record_load_file(path.c_str()));
    u32 first = 0, count = 0;
    int n_ports = 0;
    u16 bytes = 0;
    u8 ports[OMC_MAX_PORTS] = {};
    if (!m_record ||
        omc_record_inputs(m_record.get(), &first, &count, ports, &n_ports, &bytes) != 0 ||
        n_ports != 2 || bytes != OMC_BPP0_PAD_BYTES || first != OMC_BPP0_START_FRAME || count == 0)
    {
      return false;
    }
    m_record_ports = {ports[0], ports[1]};
    LoadLeads();
    return m_play == ports[0] || m_play == ports[1];
  }

  // A record's own when there is one: its match was played with those files. OMC_OWN_FP=1 uses this
  // machine's files all the same.
  std::optional<Fingerprint> OwnFingerprint() const
  {
    if (!m_record || EnvVar("OMC_OWN_FP") == "1")
      return CardFingerprint(File::GetUserPath(F_WIISDCARDIMAGE_IDX));
    Fingerprint print{};
    const char* hex = omc_record_get(m_record.get(), "fingerprint");
    for (std::size_t i = 0; hex && i < print.size() && hex[2 * i] && hex[2 * i + 1]; ++i)
      print[i] = static_cast<u8>(std::strtoul(std::string(hex + 2 * i, 2).c_str(), nullptr, 16));
    return print;
  }

  void Fail(const char* why)
  {
    ERROR_LOG_FMT(ROLLBACK, "omc: {}", why);
    const bool cup = m_set.Cup();
    // CloseSession normally tells the peer "quit". A failed admission is
    // technical, even if we created the peer session before it failed.
    if (m_session && StartingRankedGame())
      omc0_leave(m_session.get(), "error");
    YouGame::Leave(why);
    CloseSession(why);
    if (cup && m_menu)
    {
      m_cup_return_until = 0;
      return JoinPanel::BackFromFighters(OnlineMode::Cup, std::move(m_cup_code), why);
    }
    if (m_menu)
      JoinPanel::Ask(fmt::format("Can't connect: {}", why));
    else
      m_finished = true;
  }

  // ---- the session ----

  // The app hears each change once: on as the match starts, over at its end or when its session
  // closes (Stop, quit, the other player gone).
  void SayMatch(bool on)
  {
    if (std::exchange(m_said_match, on) == on)
      return;
    if (on)
    {
      if (const auto audit = Orca::BootAudit::SessionAudit())
        audit->SetMatchActive(true);
    }
    YouGame::SayMatch(on);
  }

  // A rematch can fail on select before Prepare resets the previous game's flag.
  // START and the countdown are still before the first frame with player input.
  bool StartingRankedGame() const
  {
    return m_set.Ranked() && !m_set.Ended() && (Waiting() || !m_played_frame);
  }

  // The other build is gone, or never was one we can play.
  void Close(const std::string& message, Cause cause = Cause::GaveUp, bool opponent_left = false)
  {
    if (m_closed)
      return;
    m_cup_live.Stop();
    EndEntry();
    // A LEAVE or the silence timeout can beat the room's players update or the direct link's
    // peer_left. Once closed we won't hear that second signal. Check before MatchOver sets the time.
    const bool already_over = m_over_us.has_value();
    // On the select screens no match starts without them: back to the menu.
    if (Choosing())
    {
      m_left_select = true;
      SelectExit::Start();
    }
    if (m_mesh && !already_over)
    {
      // This can run in Idle during countdown or midway through a rollback plan.
      m_events.clear();
      m_recovery.next.reset();
      // A virtual clock drains even after void_all. A hosted seat stays in its room after a
      // close (w5x4k: a guest's leave stopped every other seat's emulator here): its game goes
      // on, out of the fight (LeaveAloneMatch) or the select (SelectExit), for the room's next
      // match, and Prepare starts nothing more on this session. Not on guest memory a failed
      // restore or barrier left half written (m_guest_lost): that emulator ends, as a void
      // one-shot attempt's does everywhere else.
      if (m_virtual || ((m_path == LivePath::HostedMesh || m_team_pads) && !m_guest_lost))
        End();
      else
        AbortAttempt();
    }
    if (StartingRankedGame() && (cause == Cause::GaveUp || cause == Cause::Incompatible))
    {
      m_set.StartFailed();
      if (m_over_us)
        m_over_us = NowUs();  // A rematch failure needs its own linger for the room reply.
    }
    // A peer can confirm our quit first. Only our own decision is a forfeit.
    if (cause == Cause::Quit && m_set.Ranked() && !m_set.Ended())
      m_set.SendAbort();
    m_set.Disconnect(opponent_left || cause == Cause::TheyLeft || cause == Cause::TheyQuit);
    if (cause == Cause::Quit && m_set.Cup())
      m_set.SendAbort();
    MatchOver(message, 0, cause);
    m_closed = QueueRules::OnClose(already_over, cause, m_end, opponent_left);
    m_player_quit = cause == Cause::Quit;
    m_incompatible = cause == Cause::Incompatible;
  }

  // Whether this seat leaves YouGame's room once its mesh session is over. A hosted friend room's
  // finder decides that itself (room_settles), unless this player quit or the group refused the
  // admission (m_refused). Any other hosted room, a queue's, is left after any close, however
  // this seat met the void (a timeout, a desync, a rejection, its own give-up, rooms' void with
  // room_stays): no finder waits there for rooms' lobby, as before 8b9rwcte. Never after a
  // normal end (w5x4e).
  bool LeavesRoomAfterMesh() const
  {
    if (m_team_pads && m_handoff && !m_handoff->room_settles)
      return true;  // A random menu match always leaves its assigned room, even after a receipt.
    if ((m_path != LivePath::HostedMesh && !m_team_pads) || m_player_quit || m_refused)
      return true;
    return m_closed && !(m_handoff && m_handoff->room_settles);
  }

  // On this player's select screens with the other player, no match loading or played.
  bool Choosing() const { return m_chose && Waiting() && !m_next; }

  // After a match, that the other player went is only for the panel.
  void MatchOver(const std::string& message, u32 different = 0, Cause cause = Cause::GaveUp)
  {
    Orca::UX::SetPadAssignment(Orca::UX::PadAssignment::Menu);
    NOTICE_LOG_FMT(ROLLBACK, "omc: {}", message);
    m_input.Cancel(m_session.get());
    HideFightNames();
    m_message = message;
    if (m_over_us)
      return;
    SayMatch(false);
    if (m_keep_every)
      m_out = Records::ForMatchEndingNow(m_room);
    omc0_stats stats{};
    if (m_session)
      omc0_get_stats(m_session.get(), &stats);
    if (m_mesh)
    {
      const auto group = m_mesh->Status().stats;
      stats.checks_equal = group.checks_equal;
      stats.rollbacks = group.rollbacks;
      stats.longest_rollback = group.longest_rollback;
      stats.rtt_us = group.rtt_us;
    }
    // Before its first checkpoint a match never started: no receipt, and from Find a match, back into
    // the queue.
    m_end = QueueRules::After(stats.checks_equal + different, m_queued && !m_set.HasSet(),
                              cause, m_missed_pick);
    if (m_queued)
    {
      // An early character proposal counts if we were waiting on them, but doesn't excuse
      // timing out on our own stage. A disconnect with no pick leaves the streak alone.
      if (cause == Cause::MissedPick)
        m_missed_pick = true;
      else if (m_picked.ready)
        m_missed_pick = false;
    }
    if (m_end.stop_search)
    {
      // Menu takes finder news before processing the close. Leave now to drop a pairing
      // already waiting there and fence late replies while the session lingers.
      m_find = m_find_menu = false;
      YouGame::Leave("two missed picks");
      m_message = "Search stopped: two picks timed out";
    }
    if (m_end.requeue)
      m_message = QueueRules::RequeueText(message);
    if (m_show_team_result)
      OSD::AddTypedMessage(WAITING_MESSAGE, m_message, MESSAGE_MS);
    else
      Core::DisplayMessage(m_message, MESSAGE_MS);
    NOTICE_LOG_FMT(ROLLBACK, "omc: checkpoints: {} compared, {} equal; end: {}",
                   stats.checks_equal + different, stats.checks_equal, message);
    NOTICE_LOG_FMT(ROLLBACK, "omc: {} rollbacks, {} frames at most; round trip {} us",
                   stats.rollbacks, stats.longest_rollback, stats.rtt_us);
    if (Orca::VideoWait::On())
    {
      NOTICE_LOG_FMT(ROLLBACK, "omc: video wait by cause: {}",
                     Orca::VideoWait::Summary(Orca::VideoWait::Read().Since(m_video_wait)));
    }
    // The "Diag passes" breakdown and the snapshot and port counters, for this match since its
    // Prepare (ResetSummary), as a replay's end and YG_EXIT_AFTER log them. Off for players.
    if (Rollback::Diag::SnapTime() || Orca::BroadcastTrace::On() || TestEndConfirmed())
      Rollback::Diag::LogSummary(true);
    else if (Orca::PanicDiag::InvalidWindow().Count())
      NOTICE_LOG_FMT(ROLLBACK, "omc: Diag for this match: {}",
                     Orca::PanicDiag::InvalidWindow().Summary());
#ifdef ORCA_VCLOCK_TEST
    if (m_script)
    {
      m_over_us = NowUs();
      // Only publish evidence for a terminal library event. Never send to the desktop.
      if (m_script_terminal && !m_desync)
      {
        const auto* record = m_mesh ? omc_session_record_v4(m_mesh->Handle()) :
                                      omc0_session_record(m_session.get());
        if (!m_script->Report(m_out, record, m_mesh.get(), stats.checks_equal))
          ERROR_LOG_FMT(ROLLBACK, "omc: invalid script evidence");
      }
      return;
    }
#endif
    if (m_mesh)
    {
      // One commit per mesh. Never invoke the legacy two-signer receipt path.
      m_over_us = NowUs();
      SecondSeat::ClearTeam();
      m_mesh_pads.reset();
      if (!m_out.empty() && m_mesh->Lineup().Policy().share_replay && m_mesh->Results().Verified())
      {
        // The session owns a const record. Annotate only Orca's copy.
        const auto* record = omc_session_record_v4(m_mesh->Handle());
        u8* data = nullptr;
        size_t size = 0;
        RecordPtr copy;
        if (record && !omc_record_save(record, &data, &size))
          copy.reset(omc_record_load(data, size));
        omc_free(data);
        if (!copy || !m_mesh->Results().WriteRecord(copy.get()) || !Records::Save(copy.get(), m_out))
          ERROR_LOG_FMT(ROLLBACK, "omc1: the match record could not be saved");
      }
      return;
    }
    NOTICE_LOG_FMT(ROLLBACK,
                   "omc: time sync: {} windows ({} slower, {} faster), mean {:.0f} us a frame; "
                   "ahead {:.2f}..{:.2f} frames; {} whole-frame waits",
                   m_trim.windows, m_trim.slower, m_trim.faster, m_trim.MeanUs(), m_trim.min_ahead,
                   m_trim.max_ahead, stats.waits);
    m_sampler.Stop();
    {
      omc0_suggest_stats sug{};
      if (m_session)
        omc0_get_suggest(m_session.get(), &sug);
      const u32 sent = m_input.TakeSent();
      const auto sampled = m_sampler.GetStats();
      NOTICE_LOG_FMT(ROLLBACK,
                     "omc: suggest: {} ({}), sent {} for {} local changes, received {}, used {}, helped {}, "
                     "hurt {}, judge off {} times; sampler {} samples, max gap {} us",
                     m_suggest ? "on" : "off", sug.negotiated ? "negotiated" : "not negotiated", sent,
                     sampled.changes, sug.received, sug.used, sug.helped, sug.hurt, sug.judge_off,
                     sampled.samples, sampled.max_gap_us);
    }
    NOTICE_LOG_FMT(ROLLBACK,
                   "omc: phase: {:+.2f} frames at the end, mean {:+.2f}, spread {:.2f} (sd over {} "
                   "windows)",
                   m_trim.last_ahead, m_trim.MeanAhead(), m_trim.SpreadAhead(), m_trim.windows);
    {
      omc0_slack slack{};
      if (m_session)
        omc0_get_slack(m_session.get(), &slack);
      NOTICE_LOG_FMT(ROLLBACK,
                     "omc: arrival slack: {} inputs, {:.1f}% late; p10 {:+.1f} p50 {:+.1f} p90 {:+.1f} "
                     "ms ({}; {} dropped)",
                     slack.n, slack.n ? 100.0 * slack.late / slack.n : 0.0,
                     omc0_slack_pct(&slack, 10) / 1000.0, omc0_slack_pct(&slack, 50) / 1000.0,
                     omc0_slack_pct(&slack, 90) / 1000.0,
                     m_arrivals.Running() ? "stamped on arrival" : "stamped when read",
                     m_arrivals.Queue().Dropped());
    }
    if (m_timesync2)
    {
      omc0_timesync2 ts{};
      if (m_session)
        omc0_get_timesync2(m_session.get(), &ts);
      NOTICE_LOG_FMT(ROLLBACK,
                     "omc: time sync v2: {}; offered, {}; ahead dead band {:.1f} ms; {} windows, {} frames without "
                     "their wait ({} dropped on late frames), {} backstop waits, last error {:+.2f} ms, re-run "
                     "lateness kept on the slow repayment {:.1f} ms",
                     m_ts2_env ? "on by env" : "on by default",
                     ts.negotiated ? "negotiated" : "not negotiated (the other side runs time trim: as before)",
                     m_ts2_ahead_us / 1000, m_ts2.Windows(), m_port ? m_port->SkipsApplied() : 0,
                     m_port ? m_port->SkipsDropped() : 0, ts.backstop_waits, m_ts2.LastErrorUs() / 1000,
                     ts.negotiated ? Omc::TimeSync2::KEEP_MS : 0.0);
    }
    else
    {
      NOTICE_LOG_FMT(ROLLBACK, "omc: time sync v2: switched off by env (ORCA_TIMESYNC_V2=0); not offered, time "
                               "trim as before");
    }
    if (m_port)
    {
      const auto& c = m_port->CatchUpLog();
      NOTICE_LOG_FMT(ROLLBACK,
                     "omc: catch-up: {} late re-runs spread (latest at most {:.1f} ms), {} frames "
                     "{:.2f} ms earlier on average (at most {:.1f}), {:.0f} ms dropped",
                     c.Bursts(), c.MaxLateMs(), c.Frames(), c.MeanMs(),
                     Rollback::CatchUp::STEP_MAX_MS, c.DroppedMs());
    }
    if (m_end.didnt_start)
      DidntStart(message);
    if (TestEndConfirmed())
      NOTICE_LOG_FMT(ROLLBACK, "omc: test end: result not reported (test)");
    // Before a match's setup there is nothing either side signed: the receipt is a match's.
    if (!m_end.receipt || (Waiting() && !m_next))
      NOTICE_LOG_FMT(ROLLBACK, "omc: no match had started, so there is no result to sign");
    else
      SendReceipt();
    m_over_us = NowUs();
    // This player has picked nothing for the next match yet. Kept, the last match's picks made a
    // rematch timeout read as if this side had pressed Start (both "in": the generic line, 12-11).
    m_picked = {};
    // An Escape from during the match isn't for now.
    if (m_menu)
      JoinPanel::Take();
    const omc_record* record = m_out.empty() ? nullptr : omc0_session_record(m_session.get());
    if (!record)
      return;
    const RecordPtr cut = m_quit ? BeforeQuit(record, *m_quit) : nullptr;
    if (!Records::Save(cut ? cut.get() : record, m_out))
      ERROR_LOG_FMT(ROLLBACK, "omc: the match record could not be saved");
  }

  // A launcher holding this computer's matchmaker socket (omc-client, refmm) puts the other player
  // back in its queue. Not on the side the other player left: their side says it. Nothing listens
  // for a join code (-2). YouGame's own queue hears it from YouGameMatch, when the link failed.
  void DidntStart(const std::string& why)
  {
    const int told = omc0_didnt_start(m_session.get(), why.c_str());
    if (told == 0)
      NOTICE_LOG_FMT(ROLLBACK, "omc: told the launcher the match didn't start");
    else if (told == -1)
      NOTICE_LOG_FMT(ROLLBACK, "omc: a checkpoint had passed: not didnt-start");
  }

  // The matchmaker's signed ticket in omc-client's session file (OMC_SESSION, "ticket": standard
  // base64), or empty.
  static std::vector<u8> SessionTicket()
  {
    const std::string session = EnvVar("OMC_SESSION");
    std::string text;
    if (session.empty() || !File::ReadFileToString(session, text))
      return {};
    picojson::value v;
    if (!picojson::parse(v, text).empty() || !v.is<picojson::object>() || !v.contains("ticket") ||
        !v.get("ticket").is<std::string>())
      return {};
    std::vector<u8> out;
    u32 bits = 0;
    int have = 0;
    for (const char c : v.get("ticket").get<std::string>())
    {
      int x;
      if (c >= 'A' && c <= 'Z')
        x = c - 'A';
      else if (c >= 'a' && c <= 'z')
        x = c - 'a' + 26;
      else if (c >= '0' && c <= '9')
        x = c - '0' + 52;
      else if (c == '+' || c == '-')
        x = 62;
      else if (c == '/' || c == '_')
        x = 63;
      else if (c == '=')
        break;
      else
        return {};
      bits = (bits << 6) | static_cast<u32>(x);
      have += 6;
      if (have >= 8)
      {
        have -= 8;
        out.push_back(static_cast<u8>(bits >> have));
      }
    }
    return out;
  }

  // A matchmaker's session file (omc-client's OMC_SESSION) may name its results log: the receipt
  // goes there too, as raw bytes to <results>/receipts.
  static void PostToMatchmaker(std::span<const u8> receipt)
  {
    const std::string session = EnvVar("OMC_SESSION");
    std::string text;
    if (session.empty() || !File::ReadFileToString(session, text))
      return;
    picojson::value v;
    if (!picojson::parse(v, text).empty() || !v.is<picojson::object>() || !v.contains("results") ||
        !v.get("results").is<std::string>())
      return;
    std::string url = v.get("results").get<std::string>();
    while (!url.empty() && url.back() == '/')
      url.pop_back();
    if (url.empty())
      return;
    url += "/receipts";
    std::thread([url, body = std::vector<u8>(receipt.begin(), receipt.end())] {
      Common::HttpRequest request(std::chrono::seconds(10));
      const Common::HttpRequest::Headers headers{{"Content-Type", "application/octet-stream"}};
      const auto response = request.Post(url, std::span<const u8>(body), headers);
      // HttpRequest only counts 200 as a reply; a log that answers 201 Created took it too.
      const s32 code = request.GetLastResponseCode();
      if (response || (code >= 200 && code < 300))
        NOTICE_LOG_FMT(ROLLBACK, "omc: signed result sent to the matchmaker's log");
      else
        WARN_LOG_FMT(ROLLBACK, "omc: the matchmaker's log didn't take the signed result ({})",
                     code);
    }).detach();
  }

  // Keep a confirmed test finish local, even when both seats signed a valid receipt.
  void ReportReceipt(std::span<const u8> bytes, auto send, auto post, auto publish) const
  {
    if (TestEndConfirmed())
      return;
    send(bytes);
    post(bytes);
    publish(bytes);
  }

  void SendReceipt()
  {
    std::size_t size = 0;
    const void* bytes = m_session ? omc0_session_receipt(m_session.get(), &size) : nullptr;
    omc_receipt receipt{};
    if (!bytes || omc_receipt_read(&receipt, bytes, size) != 0)
    {
      // Before its first checkpoint a match never started: nothing to sign, and no one's result.
      NOTICE_LOG_FMT(ROLLBACK, "omc: no signed result (no checkpoint yet, or no seat shown)");
      return;
    }
    // One receipt per match: the library gives the last match's again until the next one, so a leave
    // after the result would post it twice.
    std::array<u8, sizeof receipt.match> match{};
    std::memcpy(match.data(), receipt.match, match.size());
    if (m_receipt_match == match)
    {
      NOTICE_LOG_FMT(ROLLBACK, "omc: this match's signed result went out already");
      return;
    }
    m_receipt_match = match;
    NOTICE_LOG_FMT(ROLLBACK, "omc: signed result: kind {}, {} bytes", static_cast<int>(receipt.kind),
                   size);
    ReportReceipt({static_cast<const u8*>(bytes), size}, YouGame::SendResult, PostToMatchmaker,
                  [this](std::span<const u8> data) { PublishReplay(data); });
    if (!m_out.empty())
    {
      const std::string path = m_out + ".receipt";
      File::IOFile file(path, "wb");
      if (!file || !file.WriteBytes(bytes, size) || !file.Close())
      {
        const int err = errno;
        ERROR_LOG_FMT(ROLLBACK, "omc: could not save {} (errno {}: {})", path, err,
                      Common::StrerrorString(err));
      }
    }
  }

  // A verified, complete, public 1v1 match's replay, to the issuer's replays archive (Archive.h), on
  // a thread of its own. Skipped, with one line, unless both seats declared and the other player's
  // token shares it. Nothing here changes the match, its result or what the app hears.
  void PublishReplay(std::span<const u8> receipt)
  {
    Archive::Match match;
    match.verified = m_result_agreed;
    match.public_queue = PublicQueue();
    match.host = m_host;
    match.mine = m_declaration;
    match.theirs = TheirDeclaration();
    match.receipt.assign(receipt.begin(), receipt.end());
    if (const auto skip = Archive::Check(match))
      return Archive::Log(*skip);
    if (!m_me)
      return Archive::Log({Archive::Outcome::Skipped, "no session key"});
    match.session = m_me->session;
    match.record = Archive::Snapshot(omc0_session_record(m_session.get()));
    Archive::PublishLater(std::move(match));
  }

  // Whether the host's own Rules menu may decide: a match by code, an invite or a page's room. Never
  // one from the menu's DIRECT or ROOM, where the other game can be Brawl Online: standard rules.
  bool HostRules() const { return m_code_modes && Info(m_online_mode).code == ModeCode::None; }

  // A queue paired this match: Find a match, or a matchmaker's go that names no private room. Never
  // a join code, a friend's room or an invite (the kit's driver draws the same line).
  bool PublicQueue() const
  {
    const std::string mode =
        m_room_declaration.mode.empty() ? EnvVar("OMC_MODE") : m_room_declaration.mode;
    return !m_code_modes && mode != "friend" && mode != "room" && mode != "invite" &&
           mode != "private";
  }

  // The queues Brawl Online plays without pausing. A private match may negotiate plain 1v1
  // too, so this goes by how we met.
  bool PauseQueue() const
  {
    if (m_set.HasSet() || m_set.Unlimited())
      return m_set.HasSet();
    return PublicQueue() && !m_record && EnvVar("OMC_MODE") != "ranked" &&
           m_room_declaration.mode != "ranked";
  }

  // OMC0 START only. Both offered it, or theirs is a Brawl Online that plays so without saying.
  // Use the peer's build, never its name. Two Orcas both offer, and pause as before.
  static bool UseNoPause(const omc0_peer_info& peer, bool queue)
  {
    if (!queue || !peer.build || !peer.mode || std::string_view(peer.mode) != MODE)
      return false;
    // The OMC vectors use "Brawl Online v0.2.15". The Dolphin kit's PPOM example
    // uses "BO 0.2.58" (bo_session.md), and its boot example uses "BO omc.kit1".
    const std::string_view build = peer.build;
    if (peer.no_pause && !build.starts_with("Orca "))
      return true;
    return IsBrawlOnline(build);
  }

  static bool IsBrawlOnline(std::string_view build)
  {
    return build.starts_with("Brawl Online v") || build.starts_with("BO 0.") ||
           build == "BO omc.kit1";
  }

  // When the other side, already in, stops waiting for this player's fighter. Brawl Online: 60 s
  // after the first pick (SECOND_PICK_US in Externals/omc). Another Orca: PICKS_QUIET_US after this
  // player's last change (WaitForPicks). Any other program: unknown, and nothing is counted.
  enum class PickLimit
  {
    Unknown,
    FromFirstPick,
    FromLastChange,
  };
  static PickLimit PickLimitOf(const omc0_peer_info& peer)
  {
    const std::string_view build = peer.build ? peer.build : "";
    if (IsBrawlOnline(build))
      return PickLimit::FromFirstPick;
    return build == "Orca" || build.starts_with("Orca ") ? PickLimit::FromLastChange :
                                                           PickLimit::Unknown;
  }
  std::optional<u32> LastSecondsToPick(u64 now) const
  {
    if (m_pick_limit == PickLimit::FromFirstPick)
      return m_stage_wait.LastSeconds(now);
    if (m_pick_limit == PickLimit::FromLastChange)
      return m_stage_wait.LastSeconds(now, std::max(m_their_pick_us, m_sent_live_us) + PICKS_QUIET_US);
    return std::nullopt;
  }

  // The other player's 1v1 declaration, from the token in their HELLO. Null: they sent none.
  std::optional<Archive::Declaration> TheirDeclaration() const
  {
    omc0_peer_info peer{};
    if (!m_session || omc0_peer(m_session.get(), &peer) != 0 || !peer.token)
      return {};
    return Archive::FromToken({peer.token, peer.token_len});
  }

  // A pause screen's quit ends the match, each build in its own way: the record ends before it.
  static RecordPtr BeforeQuit(const omc_record* r, u32 quit)
  {
    RecordPtr out(omc_record_new());
    for (const char* key : {"contract", "profile", "mode", "build", "fingerprint", "no_pause"})
    {
      if (const char* value = omc_record_get(r, key))
        omc_record_set(out.get(), key, value);
    }
    std::size_t size = 0;
    if (const u8* setup = omc_record_setup(r, &size))
      omc_record_set_setup(out.get(), setup, size);
    u64 hash = 0;
    if (omc_record_start_l1(r, &hash) == 0)
      omc_record_set_start_l1(out.get(), hash);
    u32 first = 0, count = 0, frame = 0;
    int n_ports = 0;
    u16 bytes = 0;
    u8 ports[OMC_MAX_PORTS] = {};
    if (omc_record_inputs(r, &first, &count, ports, &n_ports, &bytes) == 0)
    {
      omc_record_input_format(out.get(), first, ports, n_ports, bytes);
      for (frame = first; frame < std::min(first + count, quit); ++frame)
        omc_record_add_input(out.get(), frame, omc_record_input(r, frame));
    }
    for (u32 i = 0; omc_record_hash_at(r, i, &frame, &hash) == 0 && frame < quit; ++i)
      omc_record_add_hash(out.get(), frame, hash);
    return out;
  }

  void OnEvent(const omc0_event& e)
  {
    switch (e.type)
    {
    case OMC0_CONNECTED:
    {
      omc0_peer_info peer{};
      omc0_peer(m_session.get(), &peer);
      if (m_test_end_frame != peer.test_end_frame)
      {
        NOTICE_LOG_FMT(ROLLBACK, "omc: test end frame mismatch (local {}, peer {}), early end disabled",
                       m_test_end_frame, peer.test_end_frame);
        m_test_end_frame = 0;
      }
      m_connected = true;
      m_pick_limit = PickLimitOf(peer);
      m_cup_return_until = 0;
      m_their_name = SelectExit::MatchName(m_set.Cup() ? m_set.CupName(m_host ? 1 : 0) :
                                                        peer.name ? peer.name : "");
      if (m_set.HasSet())
        JoinPanel::SetOpponent(ThemInLine());
      m_sent_live.reset();
      if (m_menu)
      {
        JoinPanel::Close();
        BeginEntry(false);
      }
      NOTICE_LOG_FMT(ROLLBACK, "omc: connected to {}", peer.build ? peer.build : "?");
      // Whether their hello named them (never the name): "default" is omc's "Player" or none.
      NOTICE_LOG_FMT(ROLLBACK, "omc: their name: {}",
                     m_their_name.empty() ? "default" : "given");
      CheckTheirSeats(peer);
      if (m_queued)
        YouGame::Connected();
      break;
    }
    case OMC0_REJECTED:
    {
      const std::string_view what = e.text ? e.text : "";
      Close(RefusedText(what), what == "engine-release" ? Cause::Incompatible : Cause::GaveUp);
      break;
    }
    case OMC0_PROPOSAL:
      // A pick for the match already set up, sent late, isn't for the next one.
      if (Waiting() && !m_next)
      {
        m_their_picks = DecodePicks({e.data, e.len});
        // A ready sender checks its exact bytes against SETUP. Never silently
        // substitute a different layout for it or write unchecked actions.
        if (m_their_picks.ready && !ValidLayout(m_their_picks.layout))
          return Leave("refused", "The other player's controls couldn't be used.");
        if (m_set.Ranked() && (e.len != 21 || !m_their_picks.ready ||
            !m_set.steps.Proposal(m_their_picks.character, m_their_picks.stage)))
          return Leave("error", "Game cancelled");
        m_their_pick_us = NowUs();
        if (!m_set.Ranked())
          m_stage_wait.Proposal(false, m_their_pick_us);
        if (m_their_picks.character != Picks{}.character)
          m_their_live = m_their_picks;
      }
      break;
    case OMC0_SELECT:
    {
      if (m_set.Ranked())
      {
        if (!m_next && !m_set.Ended())
          m_set.steps.Receive({e.data, e.len});
        break;
      }
      // Their pick as they choose (libomc's SELECT, 0.2): only shown, never binding. One that doesn't
      // read as the profile's picks is dropped.
      const Picks live = DecodePicks({e.data, e.len});
      if (live.character == Picks{}.character || !ValidLayout(live.layout))
        break;
      m_their_live = live;
      m_their_pick_us = NowUs();
      break;
    }
    case OMC0_SETUP:
      OnSetup(e);
      break;
    case OMC0_BARRIER:
      m_barrier = Decode(e);
      if (!m_barrier)
        Leave("error", "The other player's game sent a match start that can't be played");
      break;
    case OMC0_START:
    {
      omc0_peer_info peer{};
      omc0_peer(m_session.get(), &peer);
      const bool queue = PublicQueue();
      m_no_quit = m_set.HasSet();
      m_no_pause = m_record ? ReplayNoPause(m_record.get()) :
                              m_no_quit || UseNoPause(peer, PauseQueue());
      // START comes on both sides. Playback needs the rule: raw Start is in the inputs. This is
      // the player's own record only (Archive's shared copy takes named keys, not this one).
      if (omc_record* record = omc0_session_record(m_session.get()))
        omc_record_set(record, "no_pause", m_no_pause ? "1" : "0");
      NOTICE_LOG_FMT(ROLLBACK, "omc: pause rule: {}, opponent {}, queue {}",
                     m_no_pause ? "none" : "normal", peer.build ? peer.build : "?", queue ? "yes" : "no");
      m_started = true;
      m_result_agreed = false;
      if (m_set.Cup() && !m_closed)
        m_cup_live.Start(m_session.get(), m_play, m_set);
      SetDelay();
      SayMatch(true);
      StartSampler();
      break;
    }
    case OMC0_RESULT:
      m_cup_live.Finish(m_session.get());
#ifdef ORCA_VCLOCK_TEST
      m_script_terminal = true;
#endif
      m_result_agreed = true;
      if (TestEndConfirmed())
        NOTICE_LOG_FMT(ROLLBACK, "omc: test end at frame {} (confirmed)", m_test_end_frame);
      if (m_virtual)
      {
        omc0_stats stats{};
        omc0_get_stats(m_session.get(), &stats);
        m_virtual_stats.Log(m_rerun_frames);
        const u32 last = TestEndConfirmed() ?
                             m_test_end_frame - m_test_end_frame % OMC_BPP0_EVERY :
                             LastCheckpoint();
        const u32 expected = (last - OMC_BPP0_START_FRAME) / OMC_BPP0_EVERY + 1;
        if (stats.checks_equal == expected)
          NOTICE_LOG_FMT(ROLLBACK, "omc: virtual result: {} equal through frame {}", expected, last);
        else
          ERROR_LOG_FMT(ROLLBACK, "omc: incomplete virtual result: {} of {} equal", stats.checks_equal,
                        expected);
      }
      if (m_set.HasSet() || m_set.Unlimited())
      {
        if (m_set.FinishedGame(m_session.get(), static_cast<u8>(StageKind(m_setup))))
        {
          MatchOver(m_set.Score());
          m_set.SendReport(m_me.get(), NowUs());
          break;
        }
        if (m_set.HasSet())
          return Leave("error", m_set.Cup() ? "The game ended without a result" :
                                             "Set didn't count. Missing game result.");
      }
      // A draw is a result both games agree on too: say so in the log, the same as for a winner.
      if (DeadOvertimes() >= OVERTIME_LIMIT)
        NOTICE_LOG_FMT(ROLLBACK, "omc: Match over: both games agree on the result (a draw)");
      MatchOver(DeadOvertimes() >= OVERTIME_LIMIT ? "No contest: no winner after overtime" :
                                                     "Match over: both games agree on the result");
      break;
    case OMC0_DESYNC:
      m_cup_live.Stop();
      if (m_set.Cup())
      {
        m_set.Disconnect(true, true);
        Close("The games drifted apart. Reconnecting...", Cause::GaveUp);
        break;
      }
      if (m_set.Ranked())
      {
        if (StartingRankedGame())
          return Leave("error", "The games couldn't agree on the match start.");
        m_set.Desync(static_cast<u8>(StageKind(m_setup)));
        MatchOver(m_set.Ended() ? "Game cancelled" : "DESYNC DETECTED", e.mine != e.theirs);
        break;
      }
      // After a dead overtime, a peer without the draw rule plays on and calls it a desync.
      MatchOver(DeadOvertimes() >= OVERTIME_LIMIT ?
                    "No winner after overtime: the other player's game doesn't end it, so it doesn't count" :
                    "This match doesn't count: the two games drifted apart",
                e.mine != e.theirs);
      NOTICE_LOG_FMT(ROLLBACK, "omc: frame {}: {:016x} here, {:016x} there", e.frame, e.mine,
                     e.theirs);
      break;
    case OMC0_LEFT:
    {
      m_cup_live.Stop();
      // Link loss, a failed start and a deliberate departure have different room outcomes.
      const std::string_view why = e.text ? e.text : "";
      // Their game can't play this one (an omc kit's engine release, HELLO field 10): searching again would
      // pair the same two games, so the search ends here and says why (QueueRules::Cause::Incompatible).
      if (why == "engine-release")
      {
        Close(RefusedText(why), Cause::Incompatible);
        break;
      }
      if (why == "quit" && m_set.Cup())
        m_set.Disconnect(true);
      else if (why == "timeout" || why == "unreachable" || why == "drop" || why.empty())
        m_set.Disconnect(true, true);
      if (why == "quit" && InPlay())
      {
        const QuitBy who = WhoQuit();
        CloseOnQuit(who == QuitBy::None ? QuitBy::There : who);
        break;
      }
      // Received "picks" means a pick took too long: ours, the stage included, unless only theirs
      // was missing. A setup clears their picks, but it holds them.
      // Our own wait ends locally in Leave("picks") or "start". At the lobby limit,
      // neither ready counts against both. With both characters in, the stage is ours
      // to finish. Once Prepare starts we are past the select, even if a leave crosses it.
      bool mine_in = m_picked.ready, theirs_in = m_their_picks.ready || m_next != nullptr;
      if (why == "picks" && !m_next)
      {
        mine_in = PickDone(m_picked, m_their_picks, Picker(), m_host);
        theirs_in = PickDone(m_their_picks, m_picked, Picker(), !m_host);
      }
      const bool missed = m_queued && m_connected && BetweenMatches() &&
                          ((why == "picks" && (!mine_in || theirs_in)) ||
                           (why == "lobby" && (!m_picked.ready || m_their_picks.ready)));
      const bool lost = why == "unreachable" || why == "timeout" || why == "error" ||
                        (StartingRankedGame() && (why == "refused" || why == "load-here"));
      const bool cup_pick = m_set.Cup() && why == "picks";
      Close(cup_pick ? "Time to pick ran out" :
                       Omc::LeftText(why, Them(), mine_in, theirs_in, m_over_us || Choosing()),
            missed ? Cause::MissedPick : lost ? Cause::GaveUp : Cause::TheyLeft,
            why.empty() || why == "quit" || why == "timeout" || why == "drop");
      break;
    }
    default:
      break;
    }
  }

  // Who held the quit buttons, by the pads both sides ran on. Whose game closed first says nothing.
  enum class QuitBy
  {
    None,
    Here,
    There,
    Someone,  // nobody's pad shows them
  };

  // Their game can run our quit and leave before ours reaches that frame. We know what we sent.
  QuitBy WhoQuit() const
  {
    return m_quit_by == QuitBy::None && m_quit_sent ? QuitBy::Here : m_quit_by;
  }

  // Nothing has ended this match yet: a result on a KO stands whatever comes after it.
  bool InPlay() const { return m_session && DrivesPacing() && !m_over_us && !m_game_set; }

  static const char* QuitText(QuitBy who)
  {
    return who == QuitBy::Here  ? "You left the match" :
           who == QuitBy::There ? "The other player left the match" :
                                  "Match over: a player quit";
  }

  // Only the one who stayed in a shared-queue match searches again.
  Cause TheyQuitCause() const { return PauseQueue() ? Cause::TheyQuit : Cause::TheyLeft; }

  // Ours ends it, once nothing can take the quit back.
  void EndOnQuit()
  {
    if (QuitIsFinal())
      Leave("quit", QuitText(m_quit_by), m_quit_by == QuitBy::There ? TheyQuitCause() : Cause::Quit);
    else if (QuitWaitedOut())
    {
      NOTICE_LOG_FMT(ROLLBACK, "omc: the quit at {} was not confirmed for {} s", *m_quit,
                     QUIT_CONFIRM_US / 1'000'000);
      if (WhoQuit() == QuitBy::Here)
        Leave("quit", QuitText(QuitBy::Here));
      else
        Leave("timeout", Omc::LeftText("timeout", Them(), false, false, false));
    }
  }

  // No frame is asked for past a quit, so the session has no limit on this wait, and their other
  // packets keep the link alive. A new input of theirs starts it again, and so does a rollback that
  // takes the quit back. Never in a replay: nobody else plays there.
  bool QuitWaitedOut()
  {
    if (!m_quit || !m_session || m_record || m_closed || m_over_us)
    {
      m_quit_unconfirmed.reset();
      return false;
    }
    const u64 now = NowUs();
    const u32 theirs = omc0_get_input_window(m_session.get()).next_remote;
    if (!m_quit_unconfirmed || m_quit_unconfirmed->quit != *m_quit ||
        m_quit_unconfirmed->next_remote != theirs)
    {
      m_quit_unconfirmed = UnconfirmedQuit{*m_quit, theirs, now};
    }
    return now - m_quit_unconfirmed->since_us >= QUIT_CONFIRM_US;
  }

  // Their side ended a match that a player quit.
  void CloseOnQuit(QuitBy who)
  {
    m_closed_on_quit = true;
    Close(QuitText(who), who == QuitBy::Here  ? Cause::Quit :
                         who == QuitBy::There ? TheyQuitCause() :
                                                Cause::TheyLeft,
          true);
  }

  static std::string RefusedText(std::string_view what)
  {
    if (what == "fingerprint")
      return "Your game files are not the same as the other player's";
    return "The other player's game can't play against this version";
  }

  std::string Them() const { return SelectExit::Them(m_their_name); }
  // Them() inside a sentence: "the other player" when their game gave no name.
  std::string ThemInLine() const
  {
    const std::string them = Them();
    return them == "The other player" ? "the other player" : them;
  }

  // omc_bpp0_check has been over its rules.
  static std::unique_ptr<omc_bpp0_setup> Decode(const omc0_event& e)
  {
    auto setup = std::make_unique<omc_bpp0_setup>();
    if (omc_bpp0_setup_decode(setup.get(), e.data, e.len) != 0 ||
        !ValidStage(StageKind(*setup)))
    {
      return nullptr;
    }
    for (u32 port = 0; port < 4; ++port)
    {
      if (!ValidLayout(setup->pad_layout[port]) ||
          ((PlayedPorts(*setup) >> port & 1) && !ValidCharacter(setup->ports[port].character)))
        return nullptr;
    }
    return setup;
  }

  void OnSetup(const omc0_event& e)
  {
    // A new match's setup: the last one's sampler (it reads what the match set up) is gone first.
    m_sampler.Stop();
    m_next = Decode(e);
    if (!m_next || std::popcount(e.ports) != 1 || (m_picked.ready && !Plays(m_picked, *m_next, e)) ||
        (m_set.Cup() && (e.ports != (1u << (m_host ? 0 : 1)) ||
                         (Picker() == StagePicker::Random && !SetStage(StageKind(*m_next))))) ||
        (!m_host && Picker() == StagePicker::Guest &&
         (!m_picked.ready || m_picked.stage != StageKind(*m_next))) ||
        (m_set.Ranked() && (e.ports != (1u << (m_host ? 0 : 1)) ||
         !m_set.steps.Matches(m_next->ports[0].character, m_next->ports[1].character, StageKind(*m_next)))))
    {
      m_next.reset();
      Leave("error", "The other player's game sent a match that can't be played");
      return;
    }
    if (m_set.Ranked())
      ClearSetTurn();
    m_told_ready_us = 0;
    m_play = static_cast<u8>(std::countr_zero(e.ports));
    m_their_picks = {};
    m_stage_wait.Reset();
    m_early = false;
    m_barrier.reset();
    m_started = false;
  }

  // The character and controls this player picked. The stage is the host's to say.
  static bool Plays(const Picks& picked, const omc_bpp0_setup& setup, const omc0_event& e)
  {
    const int port = std::countr_zero(e.ports);
    return setup.ports[port].character == picked.character &&
           std::ranges::equal(setup.pad_layout[port], picked.layout);
  }

  void ApplyDelay()
  {
    const u32 frames = m_pool ? Orca::Online::PoolDelay(m_fallback_delay, m_auto_delay) :
                                m_fallback_delay;
    if (frames != m_delay && !omc0_set_delay(m_session.get(), static_cast<u8>(frames)))
      m_delay = frames;
  }

  // Hold the RTT pick for this match, including when switching back from a fixed profile.
  void SetDelay()
  {
    if (m_record || (!m_pool && !EnvVar("OMC_DELAY").empty()))
      return;
    omc0_stats stats{};
    omc0_get_stats(m_session.get(), &stats);
    // The median of the last few round trips, not the running average: that starts at the first one,
    // so a single late first sample (297 ms on a 33 ms link) would hold a high delay all match.
    const u32 rtt_us = stats.rtt_count ? stats.rtt_median_us : stats.rtt_us;
    m_auto_delay = static_cast<u32>(Rollback::OnlineMatch::DelayForOneWay(rtt_us / 2000.0));
    m_fallback_delay = Number("OMC_DELAY", m_auto_delay);
    ApplyDelay();
    std::string samples;
    for (u32 i = 0; i < stats.rtt_count; ++i)
      samples += fmt::format("{}{}", i ? " " : "", (stats.rtt_recent_us[i] + 500) / 1000);
    NOTICE_LOG_FMT(ROLLBACK,
                   "omc: input delay {} from round trip {} us (median of {}: [{}] ms; average {} us)",
                   m_delay, rtt_us, stats.rtt_count, samples, stats.rtt_us);
  }

  // OMC1, as its match starts (OMC_START, where OMC0's SetDelay runs): the pick from the slowest
  // peer's round trip (PickMeshDelay), held for the match. $OMC_DELAY keeps the delay the session
  // opened with (OpenMesh, OnYouGame).
  void SetMeshDelay()
  {
    const omc_status_v4 status = m_mesh->Status();
    const MeshDelayPick pick = PickMeshDelay(status, EnvVar("OMC_DELAY"));
    if (pick.fixed)
    {
      m_delay = pick.frames;
      NOTICE_LOG_FMT(ROLLBACK, "omc1: input delay {} (OMC_DELAY)", m_delay);
      return;
    }
    if (omc_set_delay_v4(m_mesh->Handle(), static_cast<u8>(pick.frames)) != 0)
    {
      WARN_LOG_FMT(ROLLBACK, "omc1: input delay {} could not be set; the session keeps its own",
                   pick.frames);
      return;
    }
    m_delay = pick.frames;
    // Every remote peer's median round trip, '-' for one with none.
    std::string medians;
    for (u8 i = 0; i < std::min<u8>(status.roster.n_peers, OMC_MAX_PEERS); ++i)
    {
      if (i == status.local_peer)
        continue;
      const omc_peer_status_v4& peer = status.peers[i];
      const u32 rtt_us = peer.rtt_median_us ? peer.rtt_median_us : peer.rtt_us;
      medians += fmt::format("{}{}:", medians.empty() ? "" : " ", i);
      medians += peer.rtt_us ? fmt::format("{}", (rtt_us + 500) / 1000) : "-";
    }
    if (pick.peer == OMC_NO_PEER)
      NOTICE_LOG_FMT(ROLLBACK, "omc1: input delay {}: no peer's round trip yet ([{}] ms)", m_delay,
                     medians);
    else
      NOTICE_LOG_FMT(ROLLBACK,
                     "omc1: input delay {} from the slowest peer's round trip {} us (peer {}; "
                     "medians [{}] ms)",
                     m_delay, pick.rtt_us, pick.peer, medians);
  }

  // "quit": this player chose to leave. Anything else: this side couldn't go on, unless `cause` says.
  void Leave(const char* why, const std::string& message, std::optional<Cause> cause = {})
  {
    if (m_closed || Offline())
      return;
    const Cause end = cause.value_or(std::string_view(why) == "quit" ? Cause::Quit : Cause::GaveUp);
    if (m_mesh)
    {
      m_events.clear();
      m_mesh->Leave(NowUs(), std::string_view(why) == "timeout");
    }
    else if (m_session)
    {
      // Queue the decision before telling the peer, whose room leave could otherwise arrive first.
      if (m_set.Ranked() && end == Cause::Quit)
        m_set.SendAbort();
      omc0_leave(m_session.get(), why);
    }
    Close(message, end);
  }

  u64 NowUs() const { return omc0_clock_now_us(m_clock); }

  // One barrier per regular session update, including a retry when prediction is blocked.
  // Never called from a pad poll, late-input refresh or rollback replay.
  bool BeginUpdate(u32 wait_us)
  {
    if (!m_virtual)
    {
      ReceivePackets(wait_us);
      return true;
    }
    const bool done = m_mesh ? (m_closed || m_mesh->LingerComplete(NowUs())) :
                               (m_over_us && NowUs() - *m_over_us >= LINGER_US);
    const auto start = std::chrono::steady_clock::now();
    if (!m_virtual->Step(m_session.get(), done))
    {
      Fail("virtual relay exchange failed");
      return false;
    }
    if (m_port)
    {
      m_virtual_stats.exchange += std::chrono::steady_clock::now() - start;
      ++m_virtual_stats.updates;
    }
    if (m_virtual->Finished())
    {
      m_finished = true;
      return false;
    }
    return true;
  }

  // Translate only the simulation operations. v4 owns control, checkpoints
  // and the unanimous GO. Both versions use the same rollback ring.
  void UpdateMesh(const Guest* game)
  {
    const bool dropped = !m_over_us && m_handoff && m_handoff->void_all;
    if (dropped && !m_game_set)
      return Leave("drop", m_handoff->DropMessage());
    if (!m_over_us && !dropped && YouGame::TakeOverlayLeave())
      return Leave("quit", "You left the match");
    // At game set, the final signature may already be in the link when the room
    // reports a departure. Let the session verify it before declaring a drop.
    const auto events = m_mesh->Update(NowUs(), game);
    if (dropped && !m_mesh->Results().Verified())
      return Leave("drop", m_handoff->DropMessage());
    for (const auto& e : events)
    {
      switch (e.type)
      {
      case OMC_CONNECTED:
        // This group event follows verification of every peer's HELLO.
        m_connected = true;
        if (m_handoff)
        {
          JoinPanel::Close();
          YouGame::Connected();
        }
        m_their_name = "the other players";
        if (m_virtual)
          NOTICE_LOG_FMT(ROLLBACK, "omc: virtual mesh connected, {} peers, {} ports",
                         m_mesh->Lineup().PeerCount(), m_l1_limit);
        else
          BeginEntry(true);
        break;
      case OMC_PEER_LINK_V4:
        NOTICE_LOG_FMT(ROLLBACK, "omc1: peer {} link {}", e.peer_id, e.link_state);
        break;
      case OMC_PEER_READY_V4:
        NOTICE_LOG_FMT(ROLLBACK, "omc1: peer {} ready", e.peer_id);
        break;
      case OMC_SETUP:
        m_next = std::make_unique<omc_bpp0_setup>();
        if (omc_bpp0_setup_decode(m_next.get(), e.data, e.len))
        {
          m_next.reset();
          GiveUp("invalid mesh setup");
          return;
        }
        break;
      case OMC_START:
        m_started = true;
        SetMeshDelay();
        SayMatch(true);
        break;
      case OMC_SAVE:
      case OMC_LOAD:
      case OMC_ADVANCE:
      {
        omc0_event op{};
        op.type = e.type == OMC_SAVE ? OMC0_SAVE : e.type == OMC_LOAD ? OMC0_LOAD : OMC0_ADVANCE;
        op.frame = e.frame;
        op.inputs = e.data;
        op.rolling_back = e.rolling_back;
        m_events.push_back(op);
        break;
      }
      case OMC_DESYNC:
        m_desync = true;
        ERROR_LOG_FMT(ROLLBACK, "omc1: desync peer {} frame {} local {:016x} remote {:016x}",
                      e.peer_id, e.frame, e.mine, e.theirs);
        break;
      case OMC_LEFT:
      case OMC_VOID_ALL_V4:
        if (m_mesh->Results().Verified())
          break;
        // The library's reason word (drop, timeout, desync, update_required...), never a key.
        WARN_LOG_FMT(ROLLBACK, "omc1: {} peer {} frame {} ({})",
                     e.type == OMC_LEFT ? "left," : "void_all,", e.peer_id, e.frame,
                     e.text && *e.text ? e.text : "no reason given");
#ifdef ORCA_VCLOCK_TEST
        m_script_terminal = e.type == OMC_VOID_ALL_V4;
        if (m_script && m_script_terminal)
          m_script->SetVoidPeer(e.peer_id);
#endif
        // LiveResults handles the diagnostic and its terminal event once. An admission reason
        // (LiveResults' "admission") is a refusal, as OMC_REJECTED.
        m_refused = e.admission_error || (e.text && std::string_view(e.text) == "update_required");
        Close(m_refused ? "The group could not agree on the match setup" :
              m_desync  ? "This match doesn't count: the games drifted apart" :
              m_handoff ? m_handoff->DropMessage() :
                          "This match doesn't count: a player disconnected");
        return;
      case OMC_REJECTED:
        ERROR_LOG_FMT(ROLLBACK, "omc: mesh rejected, peer {} admission error {}", e.peer_id,
                      e.admission_error);
        // A refused admission (update_required, a ticket, roster, release or fingerprint that
        // doesn't match) fails the same way on every attempt: the room's next offer would only
        // repeat it. v4 names the peer that sent or caused the first refusal this seat heard,
        // never this seat, so the refused seat can't be told from the others: this seat leaves
        // the room, as before 8b9rwcte, even a friend room's (LeavesRoomAfterMesh).
        m_refused = true;
        Close("The group could not agree on the match setup");
        return;
      case OMC_RESULT:
        if (!m_mesh->Results().Verified())
          return Close("This match doesn't count: invalid group receipt");
#ifdef ORCA_VCLOCK_TEST
        m_script_terminal = true;
#endif
        if (m_menu && !m_virtual && m_online_mode == OnlineMode::Teams && m_handoff)
        {
          const auto line = JoinPanel::TeamResultLine(m_mesh->Results().Verified(),
              m_handoff->admission->Verdict() == YouGame::TeamVerdict::Voided);
          if (!line.empty())
          {
            m_show_team_result = true;
            MatchOver(std::string(line));
            break;
          }
        }
        MatchOver("Match over: all players agree on the result");
        break;
      }
    }
  }

  // Outside the match's own frames.
  void Poll(u32 wait_us, const Guest* game = nullptr)
  {
    if (m_mesh_pending)
    {
      if (!m_virtual && m_reading.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        return;
      m_fingerprint = m_reading.get();
      m_mesh_pending = false;
      if (!m_fingerprint || !OpenMesh())
      {
        if (const auto lines = VoidLines("admission", 0, m_room, m_revision))
          YouGame::SayVoid(*lines);
        return Fail(m_fingerprint ? "OMC1 admission failed: the mesh didn't open" :
                                    "OMC1 admission failed: no card fingerprint");
      }
    }
    if (m_mesh)
    {
      if (m_virtual && !BeginUpdate(0))
        return;
      if (wait_us && !m_virtual)
        std::this_thread::sleep_for(std::chrono::microseconds(wait_us));
      if (!m_closed || m_virtual)
        UpdateMesh(game);
      return;
    }
    if (!m_session)
      return;
    if (!m_offered)
    {
      if (m_reading.valid())
      {
        if (!m_virtual && m_reading.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
          return;
        m_fingerprint = m_reading.get();
      }
      const char* mode = m_record ? omc_record_get(m_record.get(), "mode") : nullptr;
      if (!m_fingerprint)
        return Fail("the game's files can't be read");
      // In order: the first one both sides offer is the one they play.
      const bool friends = !mode && HostRules();
      // Join codes can also select standard 1v1. Offer before HELLO on both seats,
      // then use the feature only if the agreed mode is 1v1 (ChooseRules).
      if ((!mode || std::string_view(mode) == MODE) && omc0_offer_stage_hazards(m_session.get()))
        return Fail("Could not agree on stage rules");
      // A recorded-input pair must never upgrade an old recording. Ordinary
      // matches offer the rule on both seats, including rematches and friends.
      bool offer_memory = true;
      if (m_record)
      {
        size_t size = 0;
        const auto* bytes = omc_record_setup(m_record.get(), &size);
        const auto recorded = std::make_unique<omc_bpp0_setup>();
        if (!bytes || omc_bpp0_setup_decode(recorded.get(), bytes, size) ||
            omc_bpp0_start_memory(recorded.get()) < 0)
          return Fail("Could not read the recorded match start");
        offer_memory = omc_bpp0_start_memory(recorded.get()) == 1;
      }
      if ((offer_memory && omc0_offer_start_memory(m_session.get())) ||
          omc0_offer_pad_layouts(m_session.get()) ||
          (friends && omc0_offer_mode(m_session.get(), OMC_BPP0_FRIENDS, m_fingerprint->data()) != 0) ||
          omc0_offer_mode(m_session.get(), mode ? mode : MODE, m_fingerprint->data()) != 0)
        return Fail("the game's files can't be read");
      m_offered = true;
    }
    if (!BeginUpdate(wait_us))
      return;
    const u64 now = NowUs();
    if (!m_virtual && now - m_updated_us < FRAME_US)
      return;
    for (const omc0_event& e : Update(now))
      OnEvent(e);
  }

  std::span<const omc0_event> Update(u64 now)
  {
    m_updated_us = now;
    // Set expiry and room refusals are consumed by Menu, never during a fight.
    // During play and stalls Menu isn't running. Use the normal local quit path so the result
    // is settled and a deliberate leave never requeues or waits for another friend.
    if (m_session && !m_closed && m_set.State() != MatchSet::Status::Pending &&
        m_set_page != SetPage::Note && YouGame::TakeOverlayLeave())
    {
      m_lobby = m_wait_lobby = false;
      m_room_gone = true;
      Leave("quit", "You left the match");
      YouGame::Leave("left from the overlay");
      Orca::Status::Event("left");
      return {};
    }
    if (m_pool && m_started && m_session && !m_closed && !m_record)
      ApplyDelay();
    // libomc first: the other side's LEAVE (its reason, such as the lobby limit) can come in the
    // same moment as its link's close, and its words say more than "left" ([reference]).
    int n = 0;
    if (m_peer_trace && m_session)
      m_peer_trace->BeforeUpdate(omc0_get_input_window(m_session.get()).next_local);
    const omc0_event* events = m_session ? omc0_update(m_session.get(), now, &n) : nullptr;
    const std::span<const omc0_event> batch{events, static_cast<std::size_t>(n)};
    if (m_session && m_suggest && !m_quit)
      RefreshSuggestions();
    const bool told_why =
        std::ranges::any_of(batch, [](const omc0_event& e) { return e.type == OMC0_LEFT; });
    // YouGame's link said the other copy went (its Cancel, quit or crash): a match still being
    // played ends now rather than after libomc's 7 s of silence. From the game set on (a result
    // exchanged or agreed, the other copy closing its link once it has it) it is left to the
    // normal end, so a finished match is never turned into a leave.
    const bool peer_left = YouGame::TakePeerLeft();
    HearDeparture(peer_left, told_why, YouGame::TakeRoomClosed());
    // OnEvent handles the end in order (RESULT can precede LEFT in the same update).
    if (m_set.Cup() && !told_why &&
        !std::ranges::any_of(batch, [](const omc0_event& e) { return e.type == OMC0_DESYNC; }))
      m_cup_live.Capture(m_session.get());
    return batch;
  }

  // What YouGame said about the other player and the room since the last update.
  void HearDeparture(bool peer_left, bool told_why, const std::string& words)
  {
    if (peer_left && m_session && !m_closed && told_why)
    {
      // OMC0_LEFT closes it with the reason; what follows is as for a plain close here.
      NOTICE_LOG_FMT(ROLLBACK, "omc: their link closed with their reason: the reason is shown");
      m_wait_lobby = m_over_us || !m_game_set;
    }
    else if (peer_left && m_session && !m_closed)
    {
      if (m_over_us || !m_game_set)
      {
        // Their leave can be here already, held for a last input: then it says whether they quit.
        const char* reason = omc0_leave_reason(m_session.get());
        const bool quit = reason && std::string_view(reason) == "quit";
        if (!quit || m_set.Cup())
          m_set.Disconnect(true, !quit);
        QuitBy who = WhoQuit();
        if (who == QuitBy::None && quit)
          who = QuitBy::There;
        if (InPlay() && who != QuitBy::None)
          CloseOnQuit(who);
        else
          Close(Them() + " left", Cause::TheyLeft, true);
        m_wait_lobby = true;
      }
      else
        NOTICE_LOG_FMT(ROLLBACK, "omc: their link closed after the game set: the match ends as it was");
    }
    // The room closed for good (the host closed the lobby): the same, with the room's words.
    if (!words.empty() && m_session)
    {
      // Heard together with the player leaving too, which closed the match just above: Menu must not
      // go back to wait in a lobby that is gone.
      m_room_gone = true;
      if (m_closed)
        NOTICE_LOG_FMT(ROLLBACK, "omc: the room closed too");
      else if (m_over_us || !m_game_set)
      {
        m_set.Disconnect(true, true);
        Close(words, Cause::TheyLeft, true);
      }
      else
        NOTICE_LOG_FMT(ROLLBACK, "omc: the room closed after the game set: the match ends as it was");
    }
  }

  struct Stall
  {
    ~Stall()
    {
      if (told_us != 0 && picks)
        OSD::DiscardTypedMessage(WAITING_MESSAGE);
      else if (told_us != 0)
        Orca::UX::SetWaitLine({}, 0);
    }
    u64 since_us;
    u64 told_us = 0;
    bool picks = false;  // waiting for the other player's picks
  };

  // The game stands still for the other side, which the session gives a limit. Leaves when the player
  // presses Escape, or holds Z and Start.
  void StandStill(Stall* stall)
  {
    const u64 now = NowUs(), waited = now - stall->since_us;
    Orca::UX::RepresentDuringStall(static_cast<int>(waited / 1000));
    if (m_peer_trace && m_peer_trace->Waiting())
      m_peer_trace->Represented(now, NowUs());
    if (waited < WAITING_AFTER_US)
      return;
    if (m_menu)
      WatchMenuCombo();
    const JoinPanel::Choice choice = m_menu ? JoinPanel::Take().choice : JoinPanel::Choice::None;
    // The panel can still be open when their pick is taken back: its rows work here too.
    if (choice == JoinPanel::Choice::Leave)
    {
      JoinPanel::Close();
      return Leave("quit", "You left the match");
    }
    if (choice == JoinPanel::Choice::Offline)
      JoinPanel::Close();
    // An Escape from before the message doesn't count.
    if (stall->told_us != 0 &&
        (choice == JoinPanel::Choice::Open || choice == JoinPanel::Choice::Cancel))
    {
      return Leave("quit", "You left the match");
    }
    const u64 every = WAITING_US;
    if (now - stall->told_us >= every)
    {
      // One line, gone when the game goes on, lasting past the next one. In a match it goes under
      // the game's timer (the overlay's wait slot): Dolphin's top-left line ran across P+'s.
      const u32 ms = static_cast<u32>(every / 1000 + 1500);
      if (stall->picks)
        OSD::AddTypedMessage(WAITING_MESSAGE, SelectExit::WaitingText(Them(), m_menu), ms);
      else
        Orca::UX::SetWaitLine(m_menu ? fmt::format("Waiting for {} · Esc or hold Z+Start to leave",
                                                   ThemInLine()) :
                                       fmt::format("Waiting for {}", ThemInLine()),
                              ms);
      stall->told_us = now;
    }
  }

  // Holds the game until the other side is as far. False: it won't be.
  template <typename F>
  bool WaitFor(Core::System& system, F&& ready, bool picks = false, const Guest* game = nullptr)
  {
    Stall stall{NowUs()};
    stall.picks = picks;
    while (!ready())
    {
      if (Stopping(system))
        return false;
      StandStill(&stall);
      if (Offline() || m_closed || m_over_us)
        return false;
      if (picks && NowUs() - std::max(stall.since_us, m_their_pick_us) >= PICKS_QUIET_US)
      {
        NOTICE_LOG_FMT(ROLLBACK, "omc: no pick from the other player for {} s on the select",
                       PICKS_QUIET_US / 1'000'000);
        Leave("picks", Them() + (m_set.Cup() ? " didn't pick in time" : " didn't finish picking"),
              Cause::TheyLeft);
        return false;
      }
      if (m_reading.valid())
        m_reading.wait_for(std::chrono::microseconds(PACKET_WAIT_US));
      Poll(PACKET_WAIT_US, game);
    }
    system.GetCoreTiming().ResetThrottleToNow();
    return true;
  }

  // For the other player to finish picking. Someone still choosing isn't gone, so every pick of
  // theirs (a live one included) starts the limit again; two minutes with none and the match is given up
  // (BO, bb and .27 send no live picks, and a player resting on one square sends none).
  // libomc closes the session (OMC0_LEFT) sooner when their link goes quiet for 7 s or they back out.
  template <typename F>
  bool WaitForPicks(Core::System& system, F&& ready)
  {
    return WaitFor(system, std::forward<F>(ready), true);
  }

  static bool Stopping(Core::System& system)
  {
    // Qt pauses before asking whether to stop. Resume the same wait on cancel, without
    // resubmitting picks, a barrier or READY, or ending play during a stalled frame.
    auto& cpu = system.GetCPU();
    if (cpu.IsStepping() && !cpu.WaitForResume())
      return true;
    return Core::GetState(system) == Core::State::Stopping || cpu.GetState() == CPU::State::PowerDown;
  }

  // ---- the match's start ----

  bool Prepare(Core::System& system, const Guest& g, u32 stage_kind) override
  {
    if (const auto audit = Orca::BootAudit::SessionAudit(); audit && !audit->OnlineAllowed())
      return false;
    if (m_guest_lost || Orca::Online::RoomSwitchPending() || (m_mesh && m_over_us))
      return false;
    m_game_set.reset();
    m_played_frame = false;
    m_first_runs = 0;
    m_trim = {};
    m_ts2 = {};
    if (Orca::VideoWait::On())
      m_video_wait = Orca::VideoWait::Read();
    // Test only (Diag::SnapTime: YG_SNAPTIME=1, or ORCA_TEST_PERF, which the app passes only to
    // the copies it starts for tests): this match's window for the Diag summary MatchOver logs,
    // OMC0's and OMC1's alike.
    if (Rollback::Diag::SnapTime() || Orca::BroadcastTrace::On() || m_test_end_frame)
      Rollback::Diag::ResetSummary();
    else
      Orca::PanicDiag::ResetInvalidWindow();
    m_sudden_death.clear();
    m_overtime.clear();
    m_timers = {};
    m_said_stocks.reset();
    m_alone = 0;
    m_closed_on_quit = false;
    // A select the other player left starts no match of its own: the game's is quit (LeaveAloneMatch).
    m_online = (!Offline() && !m_closed) || std::exchange(m_left_select, false);
    if (Offline() || m_closed || m_found || m_set.Ended())
      return false;
    m_waited_before_load.reset();
    m_recovery = {};
    m_rollback.reset();
    m_over_us.reset();
    ClearSlow();
    m_quit.reset();
    m_quit_by = QuitBy::None;
    m_quit_held = 0;
    m_quit_sent = 0;
    m_quit_read = false;
    m_start_held = 0;
    m_quit_hint_until_us = 0;
    m_frame_differs = false;
    m_ran.reset();
    m_events.clear();
    m_new_frame = true;
    m_input.Cancel(m_session.get());
    m_picked = {};
    m_rules = {};
    m_shown.clear();
    if (!WaitFor(system, [&] { return m_connected; }) || m_found)
      return false;
    // START comes after stage construction. Freeze the HELLO result now.
    m_start_memory = !m_mesh && omc0_start_memory(m_session.get());
    if (m_mesh)
    {
      PortPicks picks;
      if (!stage_kind)
        stage_kind = SelectedStage(g);
      for (const auto& row : m_mesh->Lineup().LocalSeats())
      {
        const auto player = SelectedPlayer(g, row.port);
        auto& pick = picks[row.port];
        pick.ready = true;
        pick.character = player.character;
        pick.costume = player.costume;
        pick.layout = SelectedLayout(g, row.port, MESH_PAD_LAYOUTS);
        if (ValidStage(stage_kind))
          pick.stage = static_cast<u16>(stage_kind);
      }
#ifdef ORCA_VCLOCK_TEST
      if (m_script)
        picks = m_script->PicksFor(m_mesh->Lineup());
#endif
      if (!m_mesh->Propose(picks) ||
          !WaitFor(system, [&] { return m_next != nullptr; }, false, &g) || m_closed ||
          (!m_host && omc_accept_v4(m_mesh->Handle())))
        return GiveUp("the group could not set up this match");
      m_setup = *m_next;
      m_next.reset();
      SeatPlayers(g, GroupPorts());
      m_chose = false;
      if (m_menu && !m_virtual && m_online_mode == OnlineMode::Teams)
      {
        JoinPanel::TeamPort(nullptr);
        const auto stage = JoinPanel::TeamStageName(StageKind(m_setup));
        if (!stage.empty())
          Core::DisplayMessage(std::string(stage), 2500);
      }
      return true;
    }
    if (!(m_record ? SendRecordedSetup() : Pick(system, g, stage_kind)) ||
        !WaitForPicks(system, [&] { return m_next != nullptr; }))
    {
      return false;
    }
    // The guest is past its select screens with the host's setup in hand, so the match is loading now: from
    // here libomc gives the load 120 s (OMC0_LEFT load / load-here). Before this, a host already at the start
    // waits 90 s for it (OMC0_LEFT start / picks).
    if (!m_host && omc0_accept(m_session.get()) != 0 && m_set.Ranked())
      return GiveUp("the match setup could not be accepted");
    m_setup = *m_next;
    m_next.reset();
    if (m_record && omc_bpp0_start_memory(&m_setup) != static_cast<int>(m_start_memory))
      return GiveUp("the recorded start needs a compatible build");
    m_guest_proposal.reset();
    m_locked_layout.reset();
    SecondSeat::SetStagePad(std::nullopt);
    SeatPlayers(g);
    // That select ended. Until the next one, SelectExit would override the player's results pad
    // with neutral input even after the join panel closed.
    m_chose = false;
    // Whatever was pressed there isn't for after the match.
    if (m_menu)
      JoinPanel::Close();
    return true;
  }

  bool SendRecordedSetup()
  {
    if (!m_host)
      return true;
    std::size_t size = 0;
    const u8* setup = omc_record_setup(m_record.get(), &size);
    const u8 mine = static_cast<u8>(1 << m_play);
    const u8 all = static_cast<u8>(1 << m_record_ports[0] | 1 << m_record_ports[1]);
    // The recorded match's rules, so the barrier keeps them (a "1v1-friends" match plays its host's).
    auto recorded = std::make_unique<omc_bpp0_setup>();
    if (!setup || omc_bpp0_setup_decode(recorded.get(), setup, size) != 0)
      return false;
    if (Mode() == OMC_BPP0_FRIENDS)
    {
      m_rules.friends = true;
      std::copy(std::begin(recorded->set_rule), std::end(recorded->set_rule), m_rules.rule.begin());
      m_rules.items = recorded->set_rule[0x0C];
      m_rules.hazards = recorded->hazards_off;
    }
    else if (!recorded->hazards_off)
    {
      // Preserve a recorded game at the barrier. Never upgrade an old hazards-off game.
      if (Mode() != MODE || !omc0_stage_hazards(m_session.get()))
        return false;
      m_rules.stage_hazards = true;
    }
    return omc0_setup(m_session.get(), setup, size, mine, all & ~mine) == 0;
  }

  // Read the panel we advertised in our picks even if the host's SETUP has already arrived.
  // OnSetup takes the actual match input port (m_play) from that SETUP.
  u8 PickPort() const { return SecondSeat::SelectPorts(m_host).own; }

  StagePicker Picker() const
  {
    if (m_set.Cup() && m_set.LastWinner() < 0)
      return StagePicker::Random;
    return m_set.Unlimited() || m_set.Cup() ? PickerAfter(m_set.LastWinner()) : StagePicker::Both;
  }

  // This player's character and stage, as chosen on this machine's select screens.
  bool Pick(Core::System& system, const Guest& g, u32 stage_kind)
  {
    // The stage screen sends this player back first. Whatever got past it still doesn't play.
    if (!m_virtual && (m_send_back || SecondSeat::OwnWrong()))
      return GiveUp("your fighter had changed. Pick it again");
    Picks mine;
    const omc_bpp0_port player = SelectedPlayer(g, PickPort());
    if (!ValidCharacter(player.character))
      return m_set.Ranked() ? GiveUp("the selected fighter is unavailable") : false;
    mine.character = player.character;
    mine.costume = player.costume;
    mine.ready = true;
    if (stage_kind == 0)
      stage_kind = SelectedStage(g);
    if (ValidStage(stage_kind))
      mine.stage = static_cast<u16>(stage_kind);
    const auto picker = Picker();
    const bool both = picker == StagePicker::Both;
    if (const auto stage = m_stage_wait.Stage(both ? m_their_picks.stage : NO_STAGE))
    {
      mine.stage = *stage;
      NOTICE_LOG_FMT(ROLLBACK, "omc: no stage picked in time, so {} {:#x}",
                     m_their_picks.stage != NO_STAGE ? "theirs," : "a random one,", *stage);
    }
    // Test seats only: ORCA_TEST_STAGE=<hex stage kind> picks this player's stage, which counts when
    // this game hosts (with ORCA_TEST_DEV_GAME set on an online build).
    if (const char* test = std::getenv("ORCA_TEST_STAGE"); test && Orca::UX::TestKnobsAllowed())
    {
      const unsigned long kind = std::strtoul(test, nullptr, 16);
      if (ValidStage(static_cast<u32>(kind)))
      {
        mine.stage = static_cast<u16>(kind);
        NOTICE_LOG_FMT(ROLLBACK, "omc: test stage {:#x} (ORCA_TEST_STAGE)", mine.stage);
      }
    }
    if (m_set.Ranked())
    {
      mine = m_set.locked;
      if (!m_set.steps.FinalPick(&mine))
        return GiveUp("Ranked picks do not agree");
    }
    if (!PicksStage(picker, m_host))
      mine.stage = NO_STAGE;
    else if (picker != StagePicker::Both && mine.stage == NO_STAGE)
      return GiveUp("Pick a stage to start the next game.");
    mine.layout = m_locked_layout ? *m_locked_layout :
                                    SelectedLayout(g, PickPort(), omc0_pad_layouts(m_session.get()));
    m_picked = mine;
    // The host set the match up from the picks sent as this player left the character select.
    if (!m_host && m_next)
    {
      if (m_next->ports[m_play].character == mine.character &&
          std::ranges::equal(m_next->pad_layout[m_play], mine.layout))
        return true;
      Leave("error", "Your pick changed after the match was set up");
      return false;
    }
    const auto proposal = EncodePicks(mine, PickPort());
    if (omc0_propose(m_session.get(), proposal.data(), proposal.size()) != 0)
      return m_set.Ranked() ? GiveUp("the match picks could not be sent") : false;
    if (!m_host)
      return true;
    if (!WaitForPicks(system, [&] {
          return m_their_picks.ready &&
                 (picker != StagePicker::Guest || m_their_picks.stage != NO_STAGE);
        }))
      return false;
    Picks theirs = m_their_picks;
    theirs.costume = LoadableCostume(g, theirs.character, theirs.costume);
    // Two players with the same pick must still look different.
    if (theirs.character == mine.character && theirs.costume == mine.costume)
      theirs.costume = OtherCostume(g, theirs.character, theirs.costume);
    // Their stage can still come while this side waits for their picks.
    const bool random = both && mine.stage == m_stage_wait.Stage();
    const u16 host_stage = random ? *m_stage_wait.Stage(theirs.stage) : mine.stage;
    ChooseRules(g);
    const auto chosen = PickedStage(picker, host_stage, theirs.stage);
    if (!ValidStage(chosen))
      return GiveUp("Pick a stage to start the next game.");
    const auto setup = BuildSetup({mine, theirs}, chosen, m_rules);
    if (omc0_setup(m_session.get(), setup.data(), setup.size(), 1 << 0, 1 << 1) == 0)
      return true;
    // The mode's rules refused this host's own setup: say which, and let the guest go (LEAVE "refused").
    const std::string mode = Mode();
    const int field = omc_bpp0_check(mode.c_str(), setup.data(), setup.size(), nullptr, 0, 1 << 0 | 1 << 1);
    const std::string why = fmt::format("mode {} refuses its {}", mode, omc_bpp0_refusal(field));
    ERROR_LOG_FMT(ROLLBACK, "omc: the host's setup was refused: {}", why);
    Leave("refused", fmt::format("The match couldn't be set up ({})", why));
    return false;
  }

  // The mode both sides agreed on ("" before they meet).
  std::string Mode() const
  {
    omc0_peer_info peer;
    return m_session && omc0_peer(m_session.get(), &peer) == 0 && peer.mode ? peer.mode : "";
  }

  // Host: the rules this match plays (at the setup; the barrier applies the same again), and the lines
  // about them for this player's screen, each once a match.
  void ChooseRules(const Guest& g)
  {
    // Test seats only: ORCA_TEST_RULES=<stocks>,<minutes>,<items 0-5>,<hazards 0|1> sets this
    // game's own rules before the first match reads them, as its player would on the rules screen;
    // later matches read whatever the game holds then.
    static bool s_test_rules_set = false;
    if (const char* test = std::getenv("ORCA_TEST_RULES");
        test && !std::exchange(s_test_rules_set, true) && Orca::UX::TestKnobsAllowed())
    {
      unsigned stocks = 0, minutes = 0, items_set = 0, hazards_on = 0;
      if (std::sscanf(test, "%u,%u,%u,%u", &stocks, &minutes, &items_set, &hazards_on) == 4)
      {
        SetHostRulesForTest(g, static_cast<u8>(stocks), static_cast<u8>(minutes), static_cast<u8>(items_set),
                            hazards_on != 0);
        NOTICE_LOG_FMT(ROLLBACK, "omc: test rules {} (ORCA_TEST_RULES)", test);
      }
    }
    std::array<u8, 0x10> rule{};
    u8 items = 0, hazards = 0x20;
    const bool read = ReadHostRules(g, &rule, &items, &hazards);
    auto s = std::make_unique<omc_bpp0_setup>();
    std::vector<std::string> lines;
    m_rules = {};
    const auto mode = Mode();
    m_rules.stage_hazards = mode == MODE && omc0_stage_hazards(m_session.get());
    if (mode == OMC_BPP0_FRIENDS)
    {
      m_rules.friends = true;
      if (read)
      {
        omc_bpp0_friends_rules(s.get(), rule.data(), items, hazards);
        lines = RulesLeft(rule, items, hazards);
      }
      else
      {
        omc_bpp0_rules(s.get());
        lines.push_back("Your rules can't be read; playing the standard rules (4 stocks, 8 minutes, no items)");
      }
      std::copy(std::begin(s->set_rule), std::end(s->set_rule), m_rules.rule.begin());
      m_rules.items = s->set_rule[0x0C];
      m_rules.hazards = s->hazards_off;
    }
    else if (read && HostRules())
    {
      // By code with a build that plays only 1v1: say so when the host's own rules differ.
      auto standard = std::make_unique<omc_bpp0_setup>();
      omc_bpp0_rules(standard.get());
      const bool left = omc_bpp0_friends_rules(s.get(), rule.data(), items, hazards) != nullptr;
      if (left || std::memcmp(s->set_rule, standard->set_rule, sizeof s->set_rule) != 0 ||
          s->hazards_off != standard->hazards_off)
      {
        lines.push_back(Them() + "'s game plays the standard rules (4 stocks, 8 minutes, no items)");
      }
    }
    for (const std::string& line : lines)
    {
      if (std::find(m_shown.begin(), m_shown.end(), line) != m_shown.end())
        continue;
      m_shown.push_back(line);
      NOTICE_LOG_FMT(ROLLBACK, "omc: rules: {}", line);
      OSD::AddMessage(line, OSD::Duration::VERY_LONG, OSD::Color::YELLOW);
    }
  }

  void LayoutWriteFailed() override
  {
    if (m_set.Ranked())
      GiveUp("the match controls could not be applied");
  }

  bool AtStart(Core::System& system, const Guest& g) override
  {
    Orca::UX::SetPadAssignment(Orca::UX::PadAssignment::Match);
    if (m_mesh)
    {
      auto* session = m_mesh->Handle();
      if (m_host)
      {
        const auto barrier = m_mesh->Setup().CaptureBarrier(g);
        if (m_virtual && barrier.empty())
          ERROR_LOG_FMT(ROLLBACK, "omc: invalid loaded barrier, setup differences: {}",
                        SetupDifference(g, m_setup));
        if (omc_barrier_v4(session, barrier.data(), barrier.size()))
          return GiveUp("the group refused the loaded match");
      }
      bool wrote = false;
      if (!WaitFor(system, [&] { return omc_session_record_v4(session) != nullptr; }) ||
          m_closed || !m_mesh->ApplyBarrier(g, &wrote))
      {
        // A barrier refused after it began writing left this match's setup half written.
        m_guest_lost = m_guest_lost || wrote;
        return GiveUp("the loaded match differs");
      }
      size_t len = 0;
      const auto* bytes = omc_record_setup(omc_session_record_v4(session), &len);
      if (omc_bpp0_setup_decode(&m_setup, bytes, len))
        return GiveUp("invalid barrier");
      KeepResultsPorts(true);
      MatchState state;
      if (omc_ready_v4(session, ReadL1(g, &state)) ||
          !WaitFor(system, [&] { return m_started; }) || m_closed)
        return GiveUp("the group could not agree on the start");
      return true;
    }
    if (m_start_memory && m_seed_failed)
      return GiveUp("the match's start could not be prepared");
    if (m_host)
    {
      std::vector<u8> bytes(OMC_BPP0_MAX_SETUP);
      if (!ReadSetup(g, &m_setup, m_start_memory) ||
          omc_bpp0_add_value(m_setup.start, &m_setup.n_start, FEEDS_GPU, 1) != 0)
      {
        return GiveUp("the match's start can't be read");
      }
      // The rules the setup took, again: the start may change only what the mode lets it.
      ApplyRules(&m_setup, m_rules);
      bytes.resize(omc_bpp0_setup_encode(&m_setup, bytes.data(), bytes.size()));
      if (omc0_barrier(m_session.get(), bytes.data(), bytes.size()) != 0)
        return GiveUp("the match's start was refused");
    }
    else
    {
      if (!WaitFor(system, [&] { return m_barrier != nullptr; }))
        return GiveUp("the host never got to the match's start");
      m_setup = *m_barrier;
    }
    KeepResultsPorts(false);
    std::string skipped, refused;
    if (!WriteBarrier(g, m_setup, m_start_memory, &refused, &skipped))
      return GiveUp("the match's start values were refused");
    omc_bpp0_l1 l1;
    const u64 hash = ReadL1(g, &l1);
    NOTICE_LOG_FMT(ROLLBACK, "omc: at the start ({:016x}); refused: {}{}", hash,
                   refused.empty() ? "none" : refused,
                   skipped.empty() ? "" : "; menu task skipped: " + skipped);
    HoldLoadForTest(system);
    if (omc0_ready(m_session.get(), hash) != 0 ||
        !WaitFor(system, [&] { return m_started; }))
    {
      return GiveUp("the other side isn't at the same start");
    }
    return true;
  }

  // Test seats only: YG_HOLD_LOAD_S=<seconds> holds this game at the match's start, link alive, as a load
  // that doesn't finish would. libomc's load limit then ends it (OMC0_LEFT load / load-here).
  void HoldLoadForTest(Core::System& system)
  {
    const char* const env = std::getenv("YG_HOLD_LOAD_S");
    const long seconds = env ? std::strtol(env, nullptr, 10) : 0;
    if (seconds <= 0)
      return;
    NOTICE_LOG_FMT(ROLLBACK, "omc: holding the load {} s (YG_HOLD_LOAD_S)", seconds);
    const u64 until = NowUs() + static_cast<u64>(seconds) * 1'000'000;
    WaitFor(system, [&] { return NowUs() >= until; });
  }

  bool GiveUp(const char* why)
  {
    // An interrupted load is not a start failure. Preserve the session for AppQuit to send "quit".
    auto& system = Core::System::GetInstance();
    if (m_closed || Offline() || Core::GetState(system) == Core::State::Stopping ||
        system.GetCPU().GetState() == CPU::State::PowerDown)
      return false;
    ERROR_LOG_FMT(ROLLBACK, "omc: {}", why);
    Leave("error", fmt::format("The match was ended: {}", why));
    return false;
  }

  // ---- its frames ----

  void SelectSnapshots(const Guest& g)
  {
    const auto* profile = Orca::ActiveProfile();
    auto* module = Orca::Engine::ActiveModule();
    const char* reason;
    if (EnvVar("YG_REGION_MODE") == "0")
      reason = "YG_REGION_MODE=0";
    else if (!module || !profile)
      reason = "no active module or profile";
    else if (LoadWait::TimedOut() || !LoadWait::Settled(g))
      reason = "initial I/O did not settle";
    else
    {
      m_port->TryBeginRegionMode(*profile, module->Describe().rollback_regions);
      if (m_port->RegionMode())
      {
        if (!SaveRecoveryPoint(m_setup.start_frame))
        {
          WARN_LOG_FMT(ROLLBACK, "Using whole snapshots: no initial recovery point");
          m_port->EndRegionMode();
          return;
        }
        if (m_virtual)
        {
          m_recovery.fault = EnvVar("YG_TEST_REGION_FAIL");
          LoadWait::SetTimeoutForTest(m_recovery.fault == "timeout");
        }
      }
      return;
    }
    NOTICE_LOG_FMT(ROLLBACK, "Using whole snapshots for this session: {}", reason);
  }

  void NextFrame(Core::System& system, const Guest& g) override
  {
    // A match is running: the page's queue pick that came meanwhile is dropped, never kept for after
    // it (Orca/UX/PagePick.h).
    Orca::UX::PagePick::Boundary(false, true);
    if (!m_port)
    {
      if (m_virtual)
      {
        m_virtual->Ready();
        if (!WaitFor(system, [&] { return m_virtual->BothReady(); }))
        {
          End();
          return;
        }
      }
      const auto clock = m_virtual ? std::optional{m_virtual->Clock().Source()} : std::nullopt;
      m_port = std::make_unique<Rollback::RingPort>(system, MAX_PREDICTION, false, clock);
      if (m_mesh)
        m_port->UseExternalPacing();
      SelectSnapshots(g);
      if (!m_virtual)
        Core::SetIsThrottlerTempDisabled(false);
      else
        m_virtual_stats.Begin(system);
    }
    if (m_virtual && m_ran)
      m_virtual_stats.EndPass(m_port->Resimulating());
    if (m_ran)
    {
      Orca::Audio::Nw4rHooks::EndPass();
      m_played_frame = true;
      FrameRan(g);
    }
    // Check every deferred boundary before processing even the first queued save/load.
    // Another Wait at the loop top will clear the timeout flag.
    if (m_port->RegionMode() && LoadWait::TimedOut())
      RecoverWhole(m_recovery.first + static_cast<u32>(m_recovery.pads.size()), "I/O timeout");
    m_ran.reset();

    Stall stall{NowUs()};
    bool waited = false;
    while (true)
    {
      while (m_recovery.next || !m_events.empty())
      {
        // Keep libomc's event storage alive until the requested state exists again.
        if (m_recovery.next)
        {
          if (RebuildWhole(system))
            return;
          continue;
        }
        const omc0_event e = m_events.front();
        m_events.pop_front();
        if (RunEvent(system, e))
        {
          if (waited)
            m_port->ResetPacing();
          return;
        }
      }
      // A rollback that ended without a new frame.
      SetResimulating(system, false);
      if (m_mesh && m_quit)
      {
        const auto state = m_quit_wait.Check(m_mesh->Status(), *m_quit, NowUs());
        if (state == QuitWait::State::Timeout)
          Leave("timeout", "A player did not confirm the quit");
        else if (state == QuitWait::State::Confirmed)
          Leave("quit", "Match over: a player quit");
      }
      else
        EndOnQuit();
      if (Stopping(system))
      {
        if (m_peer_trace && waited)
          m_peer_trace->End(NowUs());
        return;  // AppQuit owns the final send. Do not poll another update from Idle.
      }
      if (m_closed || m_over_us)
      {
        // clientPause set only the quit bits. Now the record has been cut and the
        // session has ended, let the guest finish as on a pause-screen quit.
        if (m_no_pause && m_quit)
          RequestQuit(g);
        ClearSlow();
        m_input.Cancel(m_session.get());
        End();
        Idle(system, g, true);
        return;
      }
      // A Wait belongs to the regular update immediately following this poll only.
      m_early_decision = {};
      if (!m_new_frame)
      {
        if (m_peer_trace && !waited)
          m_peer_trace->Begin(omc0_get_input_window(m_session.get()), NowUs());
        waited = true;
        const auto held_from = SlowClock::now();
        {
          // Waiting for the other side is not this machine's work (Orca/Perf.h), and neither are
          // the sleeps and presents inside it.
          Orca::Perf::StepScope perf_scope;
          if (m_mesh && !m_virtual)
            std::this_thread::sleep_for(std::chrono::microseconds(PACKET_WAIT_US));
          else if (!m_virtual)
            WaitForUpdate();
        }
        const auto held = SlowClock::now() - held_from;
        m_slow_held += held;
        Orca::Perf::AddWait(std::chrono::duration_cast<std::chrono::nanoseconds>(held));
        StandStill(&stall);
      }
      else if (!m_virtual && !m_mesh && RollBackEarly(system))
      {
        continue;
      }
      // Nothing runs past a quit: the game takes the match down a few frames later.
      if (m_mesh)
      {
        if (m_closed)
          continue;
        if (m_new_frame && !m_quit && !m_game_set && !AddMeshInputs(g))
          continue;
        m_new_frame = false;
        if (m_virtual && !BeginUpdate(0))
        {
          End();
          return;
        }
        UpdateMesh(&g);
        continue;
      }
      if (!m_quit)
        AddInput(g);
      m_new_frame = false;
      if (!BeginUpdate(0))
      {
        m_input.Cancel(m_session.get());
        End();
        return;
      }
      const auto events = Update(NowUs());
      // Stop before save/load and emulation work, even when the packet starts a rollback.
      if (m_peer_trace && waited &&
          (m_closed || std::ranges::any_of(events, [](const omc0_event& e) {
             return e.type == OMC0_ADVANCE || e.type == OMC0_LEFT || e.type == OMC0_RESULT;
           })))
        m_peer_trace->End(NowUs());
      m_events.assign(events.begin(), events.end());
    }
  }

  // A wrong guess is put right as soon as the input is here, in the time the next frame waits for. An
  // update without inputs only rolls back. The next frame's input is read when it is due.
  bool RollBackEarly(Core::System& system)
  {
    if (!Rollback::CanRollBackEarly(system))
      return false;
    system.GetCoreTiming().SetEarlyPoll(
        [this] { return m_events.empty() && !m_port->Resimulating() && WrongFrames() > 0; },
        m_alive);
    static const bool early_deep = EnvVar("YG_EARLY_DEEP") != "0";
    std::function<void()> sample;
    if (early_deep && m_port->RegionMode() && Rollback::RerunHide::Enabled())
      sample = [this] {
        if (m_session && !m_closed && !m_over_us && !m_quit)
          m_input.Capture([this] { return SampleInput(); });
      };
    if (!Rollback::EarlyRollbackDue(system, [this] { return WrongFrames(); }, sample,
                                    PeerWait::On() ? &m_early_decision : nullptr))
      return false;
    const auto events = Update(NowUs());
    m_events.assign(events.begin(), events.end());
    return true;
  }

  int WrongFrames()
  {
    if (!m_session)
      return 0;
    ReceivePackets(0);
    omc0_stats stats{};
    omc0_get_stats(m_session.get(), &stats);
    return static_cast<int>(stats.wrong_frames);
  }

  // Before `frame` runs: it and the frames after it use the inputs that came since the update, which
  // saves another rollback.
  void TakeLateInputs(u32 frame)
  {
    if (m_mesh)
      return;
    ReceivePackets(0);
    omc0_refresh(m_session.get(), frame);
  }

  // Continuous time sync (TimeTrim.h): every WINDOW first runs, the next WINDOW frames get a little
  // longer when this side runs ahead of the other, a little shorter when behind. Pacing only.
  void TrimPace()
  {
    if (m_timesync2 && m_session)
    {
      omc0_timesync2 ts{};
      omc0_get_timesync2(m_session.get(), &ts);
      if (ts.negotiated)
      {
        PaceTimeSync2(ts);
        return;
      }
    }
    if (!m_session || ++m_first_runs % Omc::TimeTrim::WINDOW != 0)
      return;
    omc0_stats stats{};
    omc0_get_stats(m_session.get(), &stats);
    const double frame_us = m_virtual ? m_virtual->Clock().FrameUs() : FRAME_US;
    const double per_frame = Omc::TimeTrim::PerFrameUs(stats.frames_ahead, frame_us);
    m_trim.Add(stats.frames_ahead, per_frame);
    m_port->StretchPacing(std::chrono::microseconds{std::lround(per_frame)},
                          Omc::TimeTrim::WINDOW);
  }

  // Time sync v2 (TimeSync2.h), at every first run once both sides offered it: the window's trim, and a
  // whole frame without its wait when far behind. Its windows go into m_trim for the match-end lines.
  void PaceTimeSync2(const omc0_timesync2& ts)
  {
    const double frame_us = m_virtual ? m_virtual->Clock().FrameUs() : FRAME_US;
    const bool measured = ts.has_peer && ts.samples >= OMC0_TS2_SAMPLES;
    const double error_us = Omc::TimeSync2::ErrorUs(ts.local, ts.peer, frame_us);
    const int windows = m_ts2.Windows();
    m_ts2.SetAheadDeadUs(m_ts2_ahead_us);
    const Omc::TimeSync2::Step step = m_ts2.OnFirstRun(measured, error_us, frame_us);
    if (m_ts2.Windows() != windows)
      m_trim.Add(m_ts2.LastErrorUs() / frame_us, m_ts2.TrimUs());
    m_port->SetTimeSync2(true, Omc::TimeSync2::KEEP_MS);
    m_port->StretchPacing(std::chrono::microseconds{std::lround(step.trim_us)}, 1);
    if (step.skip)
      m_port->SkipWait();
  }

  // Only the first frame and corrected, confirmed prefixes are safe restart points.
  // Refresh the independent Whole image so a lost COW log needs only a short replay.
  bool SaveRecoveryPoint(u32 frame)
  {
    using Timer = std::chrono::steady_clock;
    const bool measure = Rollback::Diag::SnapTime();
    const auto start = measure ? Timer::now() : Timer::time_point{};
    const auto bytes = m_port->SaveRecoveryPoint(m_recovery.fault == "device" && frame >= 360);
    if (!bytes)
    {
      WARN_LOG_FMT(ROLLBACK, "omc: device save failed at recovery frame {}", frame);
      return false;  // Keep the last confirmed frame, wait count and entire replay prefix.
    }
    if (measure)
    {
      const double ms = std::chrono::duration<double, std::milli>(Timer::now() - start).count();
      if (!m_recovery.copies)
        m_recovery.start = start;
      const double seconds = std::chrono::duration<double>(start - m_recovery.start).count();
      NOTICE_LOG_FMT(ROLLBACK,
                     "omc: recovery frame {}, {} RAM bytes, {:.3f} ms, {:.3f} copies/s",
                     frame, *bytes, ms, seconds > 0 ? m_recovery.copies / seconds : 0.0);
      ++m_recovery.copies;
    }
    m_recovery.first = frame;
    m_recovery.waited = LoadWait::WaitedTicks();
    m_recovery.pads.clear();
    return true;
  }

  // Count only replay advances. The session may already have issued a new forward
  // frame in the same update, so its post-update cursor can be one frame too high.
  void BeginRollbackLog(u32 target)
  {
    if (m_rollback || !PeerWait::On())
      return;
    const auto depth = std::ranges::count_if(m_events, [](const omc0_event& e) {
      return e.type == OMC0_ADVANCE && e.rolling_back;
    });
    // RingPort::Load looks up this exact signed frame tag, never a nearby slot.
    const int tag = static_cast<int>(target);
    m_rollback = PeerWait::RollbackRow{m_early_decision, target, target + static_cast<u32>(depth),
                                      m_port->RegionMode() ? std::optional{tag} : std::nullopt,
                                      m_port->HasRegionFrame(tag)};
  }

  void EndRollbackLog(PeerWait::LoadResult result)
  {
    if (!m_rollback)
      return;
    m_rollback->result = result;
    PeerWait::NoteRollback(*m_rollback);
    m_rollback.reset();
  }

  // Standalone runs can have the ROLLBACK category off. Still leave one warning.
  static void WarnRestore(const std::string& line)
  {
    auto* const logs = Common::Log::LogManager::GetInstance();
    if (logs && logs->IsEnabled(Common::Log::LogType::ROLLBACK, Common::Log::LogLevel::LWARNING))
      WARN_LOG_FMT(ROLLBACK, "{}", line);
    else
      std::fprintf(stderr, "WARN %s\n", line.c_str());
  }

  void FailRollback(u32 frame, const char* reason)
  {
    WarnRestore(fmt::format("omc: rollback abort after {} at {}, recovery frame {}", reason, frame,
                            m_recovery.first));
    EndRollbackLog(PeerWait::LoadResult::Abort);
    m_events.clear();
    m_recovery = {};
    // Guest memory may be half restored: no further match on it, even a hosted seat's (Close).
    m_guest_lost = true;
    GiveUp("a rollback state could not be restored");
    // Closed already: end it here.
    if (m_closed && !m_virtual)
      AbortAttempt();
  }

  void RecoverWhole(u32 target, const char* reason)
  {
    if (!m_port->RegionMode() || !m_port->RecoverWhole() || target < m_recovery.first ||
        target - m_recovery.first > m_recovery.pads.size())
      return FailRollback(target, reason);

    WarnRestore(fmt::format("omc: switching to Whole after {} at {}, rebuilding from {}", reason,
                            target, m_recovery.first));
    LoadWait::SetWaitedTicks(m_recovery.waited);
    m_recovery.pads.resize(target - m_recovery.first);
    m_recovery.next = m_recovery.first;
  }

  // Replay only the passes that produced this timeline, without advancing libomc, resampling
  // inputs or reporting results twice. Recreate every possible outstanding rollback target.
  bool RebuildWhole(Core::System& system)
  {
    const u32 frame = *m_recovery.next;
    const size_t index = frame - m_recovery.first;
    if (m_recovery.pads.size() - index <= MAX_PREDICTION)
    {
      if (!m_port->Save(static_cast<int>(frame)))
      {
        FailRollback(frame, "Whole rebuild save failure");
        return false;
      }
      m_waited[frame % m_waited.size()] = LoadWait::WaitedTicks();
    }
    if (index == m_recovery.pads.size())
    {
      SetResimulating(system, false);
      m_port->ResetPacing();
      m_recovery = {};
      return false;
    }
    SetResimulating(system, true);
    Rollback::RerunHide::SetRerunFollows(index + 1 < m_recovery.pads.size());
    m_port->SetPads(static_cast<int>(frame), Orca::Net::Pads{});
    m_pads = m_recovery.pads[index];
    ++*m_recovery.next;
    return true;
  }

  // The session counts time in updates, one a frame. Waiting for the other side: sooner when
  // something came, else a frame later.
  void WaitForUpdate()
  {
    bool came = false;
    while (true)
    {
      const u64 since = NowUs() - m_updated_us;
      if (since >= FRAME_US || (came && since >= PACKET_WAIT_US))
        return;
      const u64 poll = m_peer_trace ? NowUs() : 0;
      came |= ReceivePacket(PACKET_WAIT_US) == Came::Theirs;
      if (m_peer_trace)
        m_peer_trace->Polled(poll, NowUs(), true);
    }
  }

  void SetResimulating(Core::System& system, bool resimulating)
  {
    m_port->SetResimulating(resimulating);
    if (resimulating || m_port->RegionMode() || !m_waited_before_load)
      return;
    // The schedule is the one from before the load: the frames may have waited longer this time.
    LoadWait::SkipOnSchedule(system, LoadWait::WaitedTicks() - *m_waited_before_load);
    m_waited_before_load.reset();
  }

  // True: a frame is to run.
  bool RunEvent(Core::System& system, const omc0_event& e)
  {
    const int frame = static_cast<int>(e.frame);
    switch (e.type)
    {
    case OMC0_SAVE:
    {
      TakeLateInputs(e.frame);
      omc0_stats stats{};
      if (m_mesh)
      {
        const auto group = m_mesh->Status().stats;
        stats.confirmed = group.confirmed;
        stats.frame = group.frame;
        stats.wrong_frames = group.wrong_frames;
      }
      else
        omc0_get_stats(m_session.get(), &stats);
      // Late inputs can confirm a frame whose previous predictions still need correcting.
      constexpr u32 checkpoint_interval = 120;
      const bool recovery = m_port->RegionMode() &&
                            e.frame >= m_recovery.first + checkpoint_interval &&
                            stats.confirmed >= e.frame && stats.frame - stats.wrong_frames >= e.frame;
      if (recovery)
      {
        system.GetCoreTiming().CheckEarlySample(DT::max());
        SaveRecoveryPoint(e.frame);
      }
      if (!m_events.empty() && m_events.front().rolling_back && stats.confirmed > e.frame)
        return false;
      // No CPU slice can interrupt a region save. Allow for it and the next pass.
      system.GetCoreTiming().CheckEarlySample(std::chrono::milliseconds{4});
      if (m_recovery.fault == "remap" && e.frame >= 240)
      {
        // Recreate the very same DBAT views, then touch two pages through the JIT mapping
        // without changing guest data. Both stores must fault before the next refresh.
        auto& memory = system.GetMemory();
        if (memory.GetLogicalBase() && !memory.HasPageTableMappings())
        {
          memory.UpdateDBATMappings(system.GetMMU().GetDBATTable());
          volatile u8* const ram = memory.GetLogicalBase() + 0x80000000u;
          const auto faults = Rollback::Cow::GetCounters().faults;
          ram[0] = ram[0];
          ram[Rollback::Cow::PageSize()] = ram[Rollback::Cow::PageSize()];
          NOTICE_LOG_FMT(ROLLBACK, "omc: same-layout DBAT remap, {} write faults",
                         Rollback::Cow::GetCounters().faults - faults);
        }
        m_recovery.fault = "load";
      }
      if ((m_recovery.fault == "save" && e.frame >= 300) ||
          (m_recovery.fault == "device" && e.frame >= 365))
        m_port->DropRegionTrackingForTest();
      if (m_recovery.fault == "reprotect" && e.frame >= 300)
        Rollback::Cow::FailNextReprotectForTest();
      if (!m_port->Save(frame))
        RecoverWhole(e.frame, "save failure");
      else if (!m_port->RegionMode())
        m_waited[e.frame % m_waited.size()] = LoadWait::WaitedTicks();
      return false;
    }
    case OMC0_LOAD:
      // Keep the original lookup through a Whole rebuild. Only the retry or an
      // abort can report its outcome, and neither starts a second diagnostic.
      BeginRollbackLog(e.frame);
      if (m_recovery.fault == "load" && e.frame >= 300)
        m_port->DropRegionTrackingForTest();
      if (!m_port->Load(frame))
      {
        // Retry this load from Whole before consuming any of its queued advances. A
        // failed restore (including the retry) discards the entire batch.
        m_events.push_front(e);
        RecoverWhole(e.frame, "load failure");
        return false;
      }
      EndRollbackLog(m_rollback && m_rollback->region_tag && !m_port->RegionMode() ?
                         PeerWait::LoadResult::WholeRecovery :
                         PeerWait::LoadResult::Exact);
      if (!m_port->RegionMode())
      {
        if (!m_waited_before_load)
          m_waited_before_load = LoadWait::WaitedTicks();
        LoadWait::SetWaitedTicks(m_waited[e.frame % m_waited.size()]);
      }
      TakeLateInputs(e.frame);
      return false;
    case OMC0_ADVANCE:
    {
      SetResimulating(system, e.rolling_back != 0);
      // A re-run that another re-run follows is never shown (Rollback/RerunHide.h).
      Rollback::RerunHide::SetRerunFollows(
          e.rolling_back != 0 &&
          std::any_of(m_events.begin(), m_events.end(), [](const omc0_event& next) {
            return next.type == OMC0_ADVANCE && next.rolling_back != 0;
          }));
      if (e.rolling_back)
        ++m_rerun_frames;
      else if (!m_mesh)
        TrimPace();
      if (!e.rolling_back)
      {
        // Only a new frame sends the input read last. While none runs, reads replace each other. The
        // marker outlasts the largest input delay (15) and the rollback window.
        constexpr u32 SENT_FRAMES = 30;
        static_assert(SENT_FRAMES > 15 + MAX_PREDICTION);
        m_quit_sent = m_quit_read ? SENT_FRAMES : m_quit_sent - (m_quit_sent != 0);
      }
      if (m_input.Advance(e.rolling_back != 0) && m_suggest)
        RefreshSuggestions();
      m_port->BeginSoundPass(frame);
      m_port->SetPads(frame, Orca::Net::Pads{});
      u32 n = 0;
      if (m_mesh)
      {
        const auto& roster = m_mesh->Lineup().Roster();
        for (const auto& row : std::span{roster.ports, roster.n_ports})
          std::memcpy(m_pads[row.port].data(), e.inputs + OMC_BPP0_PAD_BYTES * n++, OMC_BPP0_PAD_BYTES);
      }
      else
      {
        for (u32 port = 0; port < 4; ++port)
        {
          if (PlayedPorts(m_setup) >> port & 1)
            std::memcpy(m_pads[port].data(), e.inputs + OMC_BPP0_PAD_BYTES * n++, OMC_BPP0_PAD_BYTES);
        }
        // Now: without pausing, Start is taken out of these before the frame runs.
        const Guest g(system);
        m_quit_held = 0;
        for (u32 port = 0; port < 4; ++port)
        {
          if ((PlayedPorts(m_setup) >> port & 1) && HoldsQuit(g, m_pads[port]))
            m_quit_held |= 1u << port;
        }
      }
      if (m_port->RegionMode())
      {
        // A corrected pass replaces the old prediction and invalidates its suffix.
        if (e.frame < m_recovery.first || e.frame - m_recovery.first > m_recovery.pads.size())
        {
          m_ran.reset();
          FailRollback(e.frame, "invalid replay prefix");
          return false;
        }
        m_recovery.pads.resize(e.frame - m_recovery.first);
        m_recovery.pads.push_back(m_pads);
      }
      m_new_frame = m_new_frame || !e.rolling_back;
      m_ran = e.frame;
      if (m_virtual)
        m_virtual_stats.pass_start = std::chrono::steady_clock::now();
      if (!e.rolling_back && !m_record)
        NoteSlow(static_cast<int>(e.frame));
      return true;
    }
    default:
      OnEvent(e);
      return false;
    }
  }

  bool AddMeshInputs(const Guest& g)
  {
    for (const auto& row : m_mesh->Lineup().LocalSeats())
    {
#ifdef ORCA_VCLOCK_TEST
      if (m_script)
      {
        const auto input = m_script->Input(row.port, m_mesh->Status().stats.frame);
        if (omc_add_input_v4(m_mesh->Handle(), row.port, input.data(), input.size()))
          return GiveUp("could not add scripted input");
        continue;
      }
#endif
      auto pad = ReadLocalPad(nullptr, nullptr, row.local_seat);
      auto& held = m_start_holds[row.port];
      held = pad.button & PAD_BUTTON_START ? held + 1 : 0;
      if (held < START_HOLD && StartNeedsHold(g))
        pad.button &= ~PAD_BUTTON_START;
      const auto bytes = GamePad(pad, m_setup.pad_layout[row.port]);
      if (omc_add_input_v4(m_mesh->Handle(), row.port, bytes.data(), bytes.size()))
        return GiveUp("the local input could not be submitted");
    }
    return true;
  }

  FrameInput::Sample SampleInput()
  {
    m_last_read_us.store(NowUs());
    FrameInput::Sample sample;
    if (m_record)
    {
      omc0_stats stats{};
      omc0_get_stats(m_session.get(), &stats);
      m_record_read.store(stats.frame);
    }
    else
    {
      sample.pad = ReadLocalPad(&sample.source);
      if (m_suggest)
        sample.raw = PeekPad(sample.source);
    }
    if (m_peer_trace)
      m_peer_trace->Sampled(NowUs());
    return sample;
  }

  // Start alone does nothing in a match without pausing. Tell the player who pressed it how to
  // quit. Another press while the line shows changes nothing.
  void ShowQuitHint(PadSource source)
  {
    constexpr u32 SHOWN_MS = 2000;
    const u64 now = NowUs();
    if (now < m_quit_hint_until_us)
      return;
    m_quit_hint_until_us = now + SHOWN_MS * 1000;
    Orca::UX::StandardPad held;
    const auto device = Orca::UX::LastLocalDevice();
    double age_ms = 0;
    const auto pads = Orca::UX::LatestSnapshot(&age_ms);
    if (source == PadSource::App && device && device->source == Orca::UX::PadSource::Gamepad && pads)
    {
      for (const auto& pad : pads->pads)
      {
        if (pad.index == device->index && !pad.remote)
          held = pad;
      }
    }
    Orca::UX::ShowToast(fmt::format("Hold {} to quit", Orca::UX::QuitChordOn(held)), SHOWN_MS);
  }

  std::optional<FrameInput::Bytes> EncodeInput(const Guest& g, FrameInput::Sample sample)
  {
    auto& [source, pad, raw] = sample;
    if (!m_record)
    {
      m_start_held = (pad.button & PAD_BUTTON_START) != 0 ? m_start_held + 1 : 0;
      if (!m_no_pause && m_start_held < START_HOLD && StartNeedsHold(g))
        pad.button &= ~PAD_BUTTON_START;
      // OMC0's bpp0 cleaner maps every local controller to GameCube (type 0).
      // Filter each sample independently so adding L+R+A to a held Start still quits.
      if (m_no_quit)
        pad.button &= ~PAD_BUTTON_START;
      const u32 quit_mask = m_no_pause && !m_no_quit ? QuitButtons(g, 0) : 0;
      if (m_no_pause && m_start_held == 1 && (pad.button & quit_mask) != quit_mask)
        ShowQuitHint(source);
      const auto input = SessionPad(pad, m_setup.pad_layout[m_play], quit_mask);
      if (m_suggest)
        PublishFrameRead(source, raw, pad, input, quit_mask);
      m_quit_read = HoldsQuit(g, input);
      return input;
    }
    const u32 frame = m_record_read.load();
    // Input given now is played m_delay frames later. The last frames have none that late.
    const u8* input = nullptr;
    for (u32 ahead = m_delay + 1; !input && ahead-- != 0;)
      input = omc_record_input(m_record.get(), frame + ahead);
    if (!input)
      return std::nullopt;
    FrameInput::Bytes bytes;
    std::memcpy(bytes.data(), input + (m_play == m_record_ports[1] ? OMC_BPP0_PAD_BYTES : 0),
                bytes.size());
    return bytes;
  }

  void AddInput(const Guest& g)
  {
    m_input.Submit(m_session.get(), m_play, [this] { return SampleInput(); },
                   [this, &g](FrameInput::Sample sample) { return EncodeInput(g, sample); });
  }

  // The slow notice, the same as Orca's own online matches (Rollback::OnlineMatch::SlowPace): after ten
  // whole seconds in a row each under 45 fps, an on-screen line on both sides, again every minute while it
  // lasts. The side held on the other's inputs for a quarter of that time is the fast one. The app gets
  // "orca slow mine|theirs|over". The match plays on either way.
  using SlowPace = Rollback::OnlineMatch::SlowPace;
  using SlowClock = SlowPace::Clock;
  void NoteSlow(int frame)
  {
    const auto now = SlowClock::now();
    const SlowPace::Verdict verdict = m_slow_pace.Update(now, frame, m_slow_held);
    if (verdict == m_slow_shown)
    {
      if (verdict != SlowPace::Verdict::Normal && now - m_slow_shown_at >= std::chrono::minutes{1})
      {
        m_slow_shown_at = now;
        ShowSlow(verdict);
      }
      return;
    }
    m_slow_shown = verdict;
    m_slow_shown_at = now;
    const char* which = verdict == SlowPace::Verdict::Mine   ? "mine" :
                        verdict == SlowPace::Verdict::Theirs ? "theirs" :
                                                               "over";
    NOTICE_LOG_FMT(ROLLBACK, "omc: slow match: {} (under {} fps for {} s)", which, SlowPace::SLOW_FPS,
                   SlowPace::SLOW_FOR);
    Orca::Status::Line(fmt::format("orca slow {}", which));
    ShowSlow(verdict);
  }

  static void ShowSlow(SlowPace::Verdict verdict)
  {
    if (verdict == SlowPace::Verdict::Normal)
      return;
    OSD::AddMessage(verdict == SlowPace::Verdict::Mine ?
                        "Your computer is running this match slowly." :
                        "The other player's computer is running this match slowly.",
                    8000);
  }

  void ClearSlow()
  {
    if (m_slow_shown != SlowPace::Verdict::Normal)
      Orca::Status::Line("orca slow over");
    m_slow_pace.Clear();
    m_slow_held = {};
    m_slow_shown = SlowPace::Verdict::Normal;
  }

  void MeshFrameRan(const Guest& g, u32 frame)
  {
    auto* session = m_mesh->Handle();
    MatchState state;
    const u64 hash = ReadL1(g, &state);
    if (frame % OMC_BPP0_EVERY == 0 && omc_add_hash_v4(session, frame, hash))
    {
      GiveUp("checkpoint submission failed");
      return;
    }
    omc_frame_done_v4(session, frame);
    if (m_events.empty())
    {
      const auto adjustment = omc_take_pacing_us_at_v4(session, NowUs());
      m_port->StretchPacing(std::chrono::microseconds(adjustment), 1);
    }
    if ((m_quit && frame <= *m_quit) || (m_game_set && frame <= *m_game_set))
    {
      // v4 withdrew a speculative finish. Resume sampling after the replay.
      m_quit_wait = {};
      m_quit.reset();
      m_new_frame = true;
    }
#ifdef ORCA_VCLOCK_TEST
    if (m_script)
    {
      m_script->Observe(frame, state, *m_virtual);
      if (GameSetAt(frame == m_script->Last(), frame) && !m_mesh->Finish(state, frame, false))
        GiveUp("invalid scripted result");
      return;
    }
#endif
    if (MeshGameSet(g, state, frame))
    {
      if (!m_mesh->Finish(state, frame, DeadOvertimes() >= OVERTIME_LIMIT))
        GiveUp("invalid group result");
    }
    else if (!m_game_set && QuitRequested(g) && !m_quit)
      m_quit = frame;
  }

  // OMC1: whether this frame ends the match. Only the game decides that: its own game set
  // (rule+0x74, held through a tie's sudden death) or the overtime draw. In a Team Battle a
  // stock loss, a player out while a partner plays on, or a team's stocks never end it here.
  bool MeshGameSet(const Guest& g, const MatchState& state, u32 frame)
  {
    SayStocks(state, frame);
    return GameSetAt(IsOver(g, state.base, frame) || OvertimeDraw(state, frame), frame);
  }

  // Each change of the fighters' stocks, in port order, as a checkpoint frame read it. A frame
  // run on a wrong guess can show one that its re-run takes back on the next line.
  void SayStocks(const MatchState& state, u32 frame)
  {
    if (frame % OMC_BPP0_EVERY != 0)
      return;
    const u8 count = std::min<u8>(state.count, 4);
    std::array<u32, 4> stocks{};
    for (u8 i = 0; i < count; ++i)
      stocks[i] = state.Fighter(i).stocks;
    if (m_said_stocks == stocks)
      return;
    m_said_stocks = stocks;
    std::string text;
    for (u8 i = 0; i < count; ++i)
      text += fmt::format("{}{}", i ? " " : "", stocks[i]);
    NOTICE_LOG_FMT(ROLLBACK, "omc1: stocks at frame {}: {} (clock {}, game set {})", frame, text,
                   state.base.timer, state.base.game_set);
  }

  void HideFightNames()
  {
    if (std::exchange(m_showing_names, false))
      Orca::UX::Overlay().SetFightNames({});
  }

  // Only on the CPU thread at a running OMC0 frame boundary. No scene probes on re-runs.
  void UpdateFightNames(const Guest& g, bool ended)
  {
    if (Rollback::IsResimulating())
      return;
    // A frame already planned can still run after the match closed: it must not bring them back.
    if (ended || !m_session || !m_connected || m_closed || m_over_us || m_record ||
        !FightHudVisible(g))
    {
      return HideFightNames();
    }
    if (m_showing_names)
      return;

    // SETUP assigns m_play. Like ReadL1, index the two occupied ports in ascending order,
    // even if the guest's own controller is physically the first one.
    const u32 ports = PlayedPorts(m_setup);
    if (std::popcount(ports) != 2 || m_play >= 4 || !(ports & (1u << m_play)))
      return;
    const int own = m_play == std::countr_zero(ports) ? 0 : 1;
    std::array<std::string, 2> names;
    names[own] = m_own_name;
    names[1 - own] = m_their_name;
    Orca::UX::Overlay().SetFightNames(std::move(names));
    m_showing_names = true;
  }

  void FrameRan(const Guest& g)
  {
    const u32 frame = *m_ran;
    if (m_mesh)
      return MeshFrameRan(g, frame);
    // A tape can reach game set between checkpoints, including during a correction.
    // Observe every pass so a tie can still proceed to sudden death.
    MatchState state;
    const u64 hash = ReadL1(g, &state);
    const auto& l1 = state.base;
    // Without pausing a player can quit as the last KO lands. The KO wins on its own frame. A quit
    // before it stands: the game only runs on until that quit is confirmed (omc docs/INTEGRATE.md).
    const bool quit_before = m_no_pause && m_quit && *m_quit < frame && QuitRequested(g);
    const bool over =
        (IsOver(g, l1, frame) || (!m_record && OvertimeDraw(state, frame))) && !quit_before;
    if (m_record && over && omc0_record_game_set(m_session.get(), frame))
    {
      std::erase_if(m_events, [](const omc0_event& e) {
        return e.type == OMC0_SAVE || e.type == OMC0_ADVANCE;
      });
      m_input.Cancel(m_session.get());
    }

    const bool test_end = frame == m_test_end_frame && m_test_end_frame != 0;
    bool report_every_frame = !m_record;
#ifdef ORCA_VCLOCK_TEST
    report_every_frame |= m_script != nullptr;
#endif
    if (report_every_frame || test_end || frame % OMC_BPP0_EVERY == 0)
    {
#ifdef ORCA_VCLOCK_TEST
      if (m_script)
        m_script->Observe(frame, state, *m_virtual);
#endif
      // The pause screen stops the game's own count.
      if (l1.game_frame != frame && !std::exchange(m_frame_differs, true))
        WARN_LOG_FMT(ROLLBACK, "omc: the game is at {}, not {}", l1.game_frame, frame);
      const bool quit = !over && QuitRequested(g);
      UpdateFightNames(g, over || quit);
      if (frame % OMC_BPP0_EVERY == 0)
        omc0_add_hash(m_session.get(), frame, quit && !(m_no_pause && l1.game_set) ? 0 : hash);
      // Test seats only: every 20 s, how far the checkpoints got and what the game's own state says,
      // so a match that never ends shows whether the two sides still agree.
      if (!m_record && frame % (OMC_BPP0_EVERY * 40) == 0 && Orca::UX::TestKnobsAllowed())
      {
        omc0_stats stats{};
        omc0_get_stats(m_session.get(), &stats);
        NOTICE_LOG_FMT(ROLLBACK,
                       "omc: test progress: frame {}, {} checkpoints equal so far, confirmed {}; timer {}, "
                       "game set {}, stocks {}/{}, hash {:016x}",
                       frame, stats.checks_equal, stats.confirmed, l1.timer, l1.game_set,
                       l1.fighter[0].stocks, l1.fighter[1].stocks, hash);
      }
      if (quit && (!m_quit || frame <= *m_quit))
      {
        if (m_quit != frame)
          m_input.Cancel(m_session.get());
        m_quit = frame;
        m_quit_by = m_quit_held >> m_play & 1 ? QuitBy::Here :
                    m_quit_held               ? QuitBy::There :
                                                QuitBy::Someone;
      }
      else if (!quit && m_quit && frame <= *m_quit)
      {
        m_quit.reset();  // a rollback took it back
        m_quit_by = QuitBy::None;
      }
      // Propose the finish on N itself. omc0_finish holds the next advance, withdraws
      // the proposal on a correction and sends HASH before RESULT only once N is final.
      if (m_record && !test_end ? frame == LastCheckpoint() : GameSetAt(over || test_end, frame))
      {
        const omc_result result = Result(state, frame, hash);
        omc0_finish(m_session.get(), &result);
      }
    }
  }

  bool TestEndConfirmed() const
  {
    return m_test_end_frame && m_result_agreed && m_game_set == m_test_end_frame;
  }

  bool QuitIsFinal() const
  {
    if (!m_quit)
      return false;
    if (!m_session)
      return false;
    omc0_stats stats{};
    omc0_get_stats(m_session.get(), &stats);
    // Frames that ran on a wrong guess still have to run again, and that may take the quit back.
    return stats.confirmed > *m_quit && stats.frame - stats.wrong_frames > *m_quit;
  }

  // Up to a record's last checkpoint, whatever the game says.
  u32 LastCheckpoint() const
  {
#ifdef ORCA_VCLOCK_TEST
    if (m_script)
      return m_script->Last();
#endif
    u32 frame = 0;
    u64 hash = 0;
    const auto count = omc_record_hash_count(m_record.get());
    if (count > 0)
      omc_record_hash_at(m_record.get(), count - 1, &frame, &hash);
    return frame;
  }

  // Game set, but not a tie's: that goes on to sudden death.
  bool IsOver(const Guest& g, const omc_bpp0_l1& l1, u32 frame)
  {
    while (!m_sudden_death.empty() && m_sudden_death.back() >= frame)
      m_sudden_death.pop_back();  // a rollback took it back
    const size_t step = m_sudden_death.size();
    if (step == 0)
    {
      if (!l1.game_set || !SuddenDeathFollows(g))
        return l1.game_set;
    }
    else
    {
      const bool shown = SceneShowsGameSet(g);
      if (step == 3)
        return shown;
      if (shown != (step == 1))
        return false;
    }
    m_sudden_death.push_back(frame);
    NOTICE_LOG_FMT(ROLLBACK, "omc: {} at {}",
                   std::array{"a tie", "the tie's game set", "sudden death"}[step], frame);
    return false;
  }

  // Each time the clock runs out and the game gives the level players more time: the frame, and
  // the stocks and damage then. Both sides read the same game state on every frame, so they reach the
  // limit on the same frame; a rollback takes back what it re-runs.
  bool OvertimeDraw(const MatchState& state, u32 frame)
  {
    const auto& l1 = state.base;
    while (!m_overtime.empty() && m_overtime.back().frame >= frame)
      m_overtime.pop_back();
    const auto& before = m_timers[(frame - 1) % m_timers.size()];
    if (before.frame == frame - 1 && before.read && before.timer <= 1 && l1.timer > before.timer &&
        !l1.game_set && DeadOvertimes() < OVERTIME_LIMIT)
    {
      Overtime overtime{};
      overtime.frame = frame;
      for (u8 i = 0; i < state.count; ++i)
      {
        overtime.state[2 * i] = state.Fighter(i).stocks;
        overtime.state[2 * i + 1] = state.Fighter(i).damage;
      }
      m_overtime.push_back(overtime);
      NOTICE_LOG_FMT(ROLLBACK, "omc: overtime at {} ({} frames more), {} in a row with nothing changing",
                     frame, l1.timer, DeadOvertimes());
      if (DeadOvertimes() == OVERTIME_LIMIT)
        NOTICE_LOG_FMT(ROLLBACK, "omc: {} overtimes with no stock or damage changing: a draw at {}",
                       OVERTIME_LIMIT, frame);
    }
    m_timers[frame % m_timers.size()] = {frame, l1.timer, true};
    return DeadOvertimes() >= OVERTIME_LIMIT;
  }

  // The overtimes since a stock or damage last changed.
  std::size_t DeadOvertimes() const
  {
    std::size_t n = 0;
    for (auto it = m_overtime.rbegin(); it != m_overtime.rend() && it->state == m_overtime.back().state;
         ++it)
      ++n;
    return n;
  }

  // The match a draw ended still runs its overtime: once the result is in, the game quits it as its
  // pause screen would, and goes on as after any match.
  void QuitDrawnMatch(const Guest& g)
  {
    if (DeadOvertimes() >= OVERTIME_LIMIT && m_over_us && InFight(g) && !QuitRequested(g))
    {
      NOTICE_LOG_FMT(ROLLBACK, "omc: the drawn match's game quits");
      RequestQuit(g);
    }
  }

  // The frame that ends the match. A rollback can take that back.
  bool GameSetAt(bool over, u32 frame)
  {
    if (m_game_set && frame > *m_game_set)
      return false;
    m_game_set = over ? std::optional<u32>(frame) : std::nullopt;
    return m_game_set.has_value();
  }

  omc_result Result(const MatchState& state, u32 frame, u64 hash) const
  {
    omc_result r{};
    r.final_frame = frame;
    r.final_l1 = hash;
    if (m_record)
      return r;
    for (u32 port = 0; port < 4; ++port)
    {
      if (!(PlayedPorts(m_setup) >> port & 1))
        continue;
      const auto& f = state.Fighter(r.n_ports);
      omc_port_result& p = r.ports[r.n_ports++];
      p.port = static_cast<u8>(port);
      p.stocks = static_cast<u8>(std::min<u32>(f.stocks, 255));
      p.damage_bits = f.damage;
    }
    omc_bpp0_place(&r, DeadOvertimes() >= OVERTIME_LIMIT);
    return r;
  }

  // ---- after it ----

  // omc0_stats counts rollbacks, not re-run frames: those are counted here, at each re-run ADVANCE.
  SpeedFacts Speed() const override
  {
    SpeedFacts facts;
    facts.live = true;
    facts.over = m_closed || m_over_us.has_value();
    if (m_connected && !m_closed)
      facts.peers = m_mesh ? m_mesh->Lineup().PeerCount() - 1 : (m_session ? 1 : 0);
    facts.rerun_total = m_rerun_frames;
    return facts;
  }

  void Left() override
  {
    HideFightNames();
    if (!m_over_us)
    {
      if (m_set.Ranked() && !m_played_frame)
        Leave("error", "The match couldn't start.");
      else
        Leave("quit", "You left the match");
    }
  }

  // Without the other player there is no match: the game goes back to its menus, once the player
  // could read why.
  void LeaveAloneMatch(const Guest& g)
  {
    if (!m_online || !Waiting() || m_game_set || !InFight(g) || ++m_alone != ALONE_FRAMES)
      return;
    if (!QuitRequested(g))
      RequestQuit(g);
  }

  // The results this match ends on wait for each of its fighters (SelectExit::ResultsPorts). Kept
  // until the next match starts: after a group match the room's next offer comes while they show.
  void KeepResultsPorts(bool mesh)
  {
    m_results = SelectExit::ResultsPorts(mesh, PlayedPorts(m_setup));
  }

  // One deadline from connection, including any results, unlocks and retries.
  // SecondSeat confirms P2 only after online play. A local match's results
  // need both presses here, a group's every fighter of the last match (w5x4g).
  void BeginEntry(bool mesh)
  {
    // Keep the panel's confirm press out of the game until Advance chooses a pad.
    SelectExit::Start();
    auto& entry = m_found.emplace();
    entry.deadline_us = NowUs() + SelectExit::Entry::TIMEOUT_US;
    entry.results = mesh || !m_online ? m_results : SelectExit::OWN_PORT;
  }

  void EndEntry()
  {
    if (!m_found)
      return;
    SelectExit::Stop();
    if (m_found->next_prompt_us)
      OSD::DiscardTypedMessage(WAITING_MESSAGE);
    m_found.reset();
  }

  // The ports of this group's lineup, as bits.
  u8 GroupPorts() const
  {
    u8 ports = 0;
    for (u8 port = 0; port < 4; ++port)
      ports |= (m_mesh->Lineup().Port(port) != nullptr) << port;
    return ports;
  }

  // Stay in entry until the new select arrives. Leaving an old select on
  // the way there must not end this pairing or send the old picks.
  void FoundOpponent(Core::System& system)
  {
    // SI applies the temporary override asynchronously, including its unplug cooldown.
    // Keep polling the mesh during the wait. The ordinary entry deadline still applies.
    if (m_team_pads && !RoomPadsSettled(system, SerialInterface::SIDEVICE_GC_CONTROLLER))
      return;
    // The same for P3 and P4 of a game with friends at this computer: back to what the match has.
    if (m_unplugging)
    {
      const auto& si = system.GetSerialInterface();
      for (int port : {2, 3})
      {
        if (!si.DeviceSettled(port, Config::Get(Config::GetInfoForSIDevice(port))))
          return;
      }
      m_unplugging = false;
    }
    const Core::CPUThreadGuard guard(system);
    Orca::UX::GuardMemory memory(guard);
    auto& entry = *m_found;
    const u64 now = NowUs();
    const bool requested = entry.requested;
    const bool entered = entry.Advance(memory);
    if (!requested && entry.requested)
      ForgetFriendSeats(Guest(system));
    if (!requested && entry.requested && m_mesh)
      ClearCpuSeats(Guest(system), GroupPorts());
    else if (!requested && entry.requested && Info(m_online_mode).players == 2)
      m_cards.Prepare(Guest(system), PickPort());
    if (!std::exchange(entry.logged, true))
    {
      NOTICE_LOG_FMT(ROLLBACK, "omc: opponent connected on {}: {}", Orca::UX::ReadSceneName(memory),
                     entry.requested      ? "taking the Versus character select exit" :
                     SelectExit::Active() ? "pressing through to the main menu for Versus" :
                                            "waiting for the main menu for Versus");
      if (m_mesh && entry.results != SelectExit::OWN_PORT)
      {
        std::string ports;
        for (u32 port = 0; port < 4; ++port)
          ports += entry.results >> port & 1 ? fmt::format(" P{}", port + 1) : "";
        NOTICE_LOG_FMT(ROLLBACK, "omc1: the way out confirms the last results for{}", ports);
      }
    }
    if (entered)
    {
      EndEntry();
      if (!m_mesh)
        SecondSeat::RestoreSearchPick();
      Core::DisplayMessage(m_mesh ? fmt::format("Found {}", ThemInLine()) :
                                    SelectExit::FoundText(ThemInLine(), PickPort()),
                           MESSAGE_MS);
      return;
    }
    if (!entry.requested && !SelectExit::Active() && now >= entry.next_prompt_us)
    {
      OSD::AddTypedMessage(WAITING_MESSAGE, "Finish this screen to start the match", MESSAGE_MS);
      entry.next_prompt_us = now + WAITING_US;
    }
  }

  // A waiting panel leaves the pad to the game only before the game first reaches its menus, while
  // its boot can ask a question of its own (a first start's save file). From the main menu on, A
  // would pick or open things behind the panel, so the panel keeps the pad.
  void ReachMenus(const Guest& g)
  {
    if (!FirstMenuFrame(g, m_reached_menus))
      return;
    JoinPanel::ReachMenus();
    NOTICE_LOG_FMT(ROLLBACK, "omc: the game reached its menus");
  }

  // The app started this game for a tournament match: its code box opens by itself, once, on the
  // main menu or the fighter screen. The code can arrive before or after the game gets there.
  void OfferCupCode(const Guest& g)
  {
    if (m_offered_cup || !m_menu || !m_reached_menus || !YouGame::HasCupCode() ||
        Orca::UX::TextEntry::Capturing() || m_ask || m_paired || m_found || m_fighter_mode ||
        m_set.HasSet() || !Waiting() || PagePickBusy() || MatchScenePending(g))
      return;
    // Project+ also runs My Music in the main menu, on the way to a local match.
    const bool menu = CurrentScene(g, "muMenuMain") &&
                      !(IsProjectPlus() && g.U32(Orca::UX::RankedPPlus::MUSIC_SELECT));
    if (menu || CurrentScene(g, "scSelctCharacter"))
      m_offered_cup = JoinPanel::OfferCup();
  }

  // The first match start: the game finished writing a new save long ago (the menus come too
  // soon after the save question). Keep it so the next start doesn't ask; a clean shutdown is
  // the other safe point (Core::CleanUpWiiFileSystemContents).
  void KeepSaveAtFirstMatch(const Guest& g)
  {
    if (m_kept_save || (!InMatchScene(g) && !MatchScenePending(g)))
      return;
    m_kept_save = true;
    Core::KeepFirstSessionSave("first match start");
  }

  // No guest or SI changes while an old event can still load a snapshot. This runs only at a
  // waiting frame boundary, after the result linger and before consuming any more finder news.
  void LeaveForRoomSwitch()
  {
    m_switch_exit = {};
    m_switch_exit.results = m_results;
    m_switch_online = m_online;
    m_changing_pads = false;
    m_alive = std::make_shared<char>();
    m_events.clear();
    m_recovery = {};
    m_rollback.reset();
    m_early_decision = {};
    m_waited_before_load.reset();
    m_waited = {};
    m_ran.reset();
    m_port.reset();
    LoadWait::Reset();
    Rollback::RerunHide::SetRerunFollows(false);
    CloseSession("switching rooms");
    StopPicking();
    YouGame::SwitchRoom(m_switch);
    JoinPanel::Close();
    SelectExit::Stop();
    SecondSeat::ClearSteering();
    m_find = m_find_menu = m_casual_select = false;
    m_lobby = m_wait_lobby = m_room_gone = m_left_select = m_online = false;
    m_retry_room.clear();
    m_room.clear();
    m_revision = 0;
    m_message.clear();
    m_hint_until_us = m_their_pick_us = m_told_ready_us = m_told_results_us = 0;
    m_updated_us = 0;
    m_picked = {};
    m_rules = {};
    m_shown.clear();
    m_auto_delay = m_fallback_delay = m_delay = 0;
    m_trim = {};
    m_ts2 = {};
    m_end = {};
    m_result_agreed = false;
    m_receipt_match.reset();
    m_token.clear();
    m_game_set.reset();
    m_quit.reset();
    m_sudden_death.clear();
    m_overtime.clear();
    m_timers = {};
    m_said_stocks.reset();
    m_frame_read = {};
    m_code = {};
    m_host = true;
    m_code_modes = false;
    m_play = 0;
    m_first_runs = 0;
    m_rerun_frames = 0;
    m_last_read_us = 0;
    m_start_held = m_alone = 0;
    m_frame_differs = false;
    m_new_frame = true;
    m_results = SelectExit::ResultsPorts(false, 0);
    ClearSlow();
  }

  static bool IsProjectPlus()
  {
    const auto game = Orca::UX::BrawlGame::Identify(Orca::ActiveProfile());
    return game.id == Orca::UX::BrawlGame::BRAWL_REV2_PPLUS && Orca::UX::BrawlGame::On(game);
  }

  static void SetRoomPads(SerialInterface::SIDevices device)
  {
    for (int port : {2, 3})
    {
      const auto& info = Config::GetInfoForSIDevice(port);
      if (Config::Get(info) != device)
        Config::Set(Config::LayerType::Netplay, info, device);
    }
  }

  static bool RoomPadsSettled(Core::System& system, SerialInterface::SIDevices device)
  {
    const auto& si = system.GetSerialInterface();
    return si.DeviceSettled(2, device) && si.DeviceSettled(3, device);
  }

  void RestoreIdleRoom(Core::System& system, const Guest& g)
  {
    SelectExit::Stop();
    const bool four = m_path == LivePath::HostedMesh;
    if (m_changing_pads && Config::GetLayer(Config::LayerType::Netplay))
    {
      // SI may already have detached P3/P4. A replug must respect the same cooldown as
      // the forward change. Do not expose the menu or take another switch in between.
      const auto device = four ? SerialInterface::SIDEVICE_GC_CONTROLLER :
                                 SerialInterface::SIDEVICE_NONE;
      SetRoomPads(device);
      if (!RoomPadsSettled(system, device))
        return;
    }
    // The window can time out even before the CPU has checked the guest profile.
    if (!m_guest_lost && IsProjectPlus())
    {
      RestoreOwnSettings(g);
      ResetForBoot();
      ResetRoomSelection(g, four ? 4 : 2);
    }
    // Still on the finished match's results: its other fighters keep confirming them, since one
    // controller can't, and the panel opens after them as it does when an opponent leaves.
    if (m_switch_online && AroundResults(g))
    {
      m_online = m_ask = true;
      m_results = m_switch_exit.results;
    }
    m_changing_pads = false;
    Orca::Online::AcknowledgeRoomFailure(*m_switch);
    m_switch.reset();
  }

  bool RoomSwitchBusy(const Guest& g) const
  {
    return m_set.State() == MatchSet::Status::Pending || !Waiting() || InMatchScene(g) ||
           MatchScenePending(g);
  }

  void AdvanceRoomSwitch(Core::System& system, const Guest& g)
  {
    if (!m_switch)
    {
      m_switch = Orca::Online::TakeRoomSwitch();
      if (!m_switch)
        return;
      // A timed-out request can already be Failed. In that case acknowledge it
      // without tearing down the only room that can deliver the pending set.
      if (RoomSwitchBusy(g) && (Orca::Online::FinishRoomSwitch(*m_switch, "busy") ||
                                m_set.State() == MatchSet::Status::Pending))
      {
        Orca::Online::AcknowledgeRoomFailure(*m_switch);
        m_switch.reset();
        return;
      }
      LeaveForRoomSwitch();
    }
    if (m_switch->outcome == RoomSwitch::Outcome::Failed)
      return RestoreIdleRoom(system, g);
    if (m_switch->ready)
      return;

    const auto& room = m_switch->room;
    if (m_guest_lost)
    {
      m_switch->failure = "guest";
      m_switch->failure_check = "emulated game lost";
    }
    if (!m_switch->failure.empty())
    {
      m_switch->ready = true;
      return;
    }
    if (m_reading.valid())
    {
      if (m_reading.wait_for(std::chrono::seconds(0)) == std::future_status::timeout)
        return;
      m_fingerprint = m_reading.get();
    }
    if (!IsProjectPlus())
      m_switch->failure_check = "unsupported game profile";
    else if (!m_fingerprint)
      m_switch->failure_check = "missing card fingerprint";
    else if (!Config::GetLayer(Config::LayerType::Netplay))
      m_switch->failure_check = "missing netplay configuration";
    else if (!room.declaration.release.empty() &&
             room.declaration.release != Orca::Mod::EngineVersion())
      m_switch->failure_check = "engine release differs";
    if (!m_switch->failure_check.empty())
    {
      m_switch->failure = "unsupported";
      m_switch->ready = true;
      return;
    }

    const unsigned players = room.declaration.k;
    const auto device = players == 4 ? SerialInterface::SIDEVICE_GC_CONTROLLER :
                                       SerialInterface::SIDEVICE_NONE;
    if (!m_changing_pads)
    {
      if (CurrentScene(g, "scSelctCharacter"))
      {
        RestoreOwnSettings(g);
        ResetRoomSelection(g, players);
      }
      const Core::CPUThreadGuard guard(system);
      Orca::UX::GuardMemory memory(guard);
      if (!m_switch_exit.Advance(memory, false))
        return;
      RestoreOwnSettings(g);
      ResetForBoot();
      // Only change the temporary session layer. SI polls it and enforces the unplug cooldown.
      SetRoomPads(device);
      m_changing_pads = true;
    }
    if (!RoomPadsSettled(system, device))
      return;
    ResetRoomSelection(g, players);
    m_switch->fingerprint = Common::BytesToHexString(*m_fingerprint);
    m_switch->ready = true;
  }

  // Friends at this computer may play the game's own modes, never an online match. Once anything
  // online has begun, only this player's own pad counts until they are back in the main menu.
  bool PlaysLocally(const Guest& g)
  {
    if (!m_menu || m_virtual || m_record || m_restart || m_wait_bridge)
      return false;
    if (!Offline() || m_found || m_handoff || m_switch || Orca::Online::RoomSwitchPending())
    {
      m_after_online = true;
      return false;
    }
    if (m_after_online && CurrentScene(g, "muMenuMain"))
      m_after_online = false;
    return !m_after_online && !m_find && !m_find_menu && !m_casual_select && !m_fighter_mode &&
           !m_wait_lobby && !YouGame::Searching();
  }

  void StopSharingPads()
  {
    Orca::UX::SharePads(false);
    m_unplugging |= m_friend_pads.has_value();
    m_friend_pads.reset();
  }

  // Before everything else in Idle, so no way through it leaves a friend's pad on a match.
  void ShareLocalPads(const Guest& g)
  {
    if (!PlaysLocally(g))
      return StopSharingPads();
    Orca::UX::SharePads(true);
    const u8 ports = Orca::UX::SharedPorts();
    m_friends_played |= (ports & 0b1110) != 0;
    // P1 and P2 always have a controller. P3 and P4 are plugged in for the friends who need them.
    if (ports & 0b1100 && !m_friend_pads)
      m_friend_pads.emplace(Config::GetLayer(Config::LayerType::Netplay));
  }

  void ForgetFriendSeats(const Guest& g)
  {
    if (!std::exchange(m_friends_played, false))
      return;
    ClearFriendSeats(g);
    m_cards.BackToP1();
  }

  void Idle(Core::System& system, const Guest& g, bool boundary) override
  {
    ShareLocalPads(g);
    if (std::exchange(m_restart, false))
    {
      // Fingerprinting can outlive a short boot. Complete its access to the old record
      // here, never on the departing CPU thread.
      if (m_reading.valid())
        m_reading.wait();
      YouGame::Leave("new boot");
      m_record.reset();
      m_fingerprint.reset();
      m_virtual.reset();
      m_clock = {};
      Start();
      return;
    }
    if (m_wait_bridge)
    {
      Start();
      return;
    }
    // Match-off precedes the singles receipt. Finish the normal result and final ACKs
    // before releasing a deferred failure, without taking another menu pick or setup.
    if (const auto audit = Orca::BootAudit::SessionAudit(); audit && !m_said_match)
    {
      const bool lingering =
          m_over_us && !m_closed &&
          (m_mesh ? !m_mesh->LingerComplete(NowUs()) : NowUs() - *m_over_us < LINGER_US);
      if (!lingering)
        audit->SetMatchActive(false);
      if (audit->Finished() && !audit->OnlineAllowed())
      {
        if (lingering)
          Poll(0);
        return;
      }
    }
    // The page's queue pick (Orca/UX/PagePick.h), before a match's linger returns below: Menu
    // takes a started one in this same pass.
    if (boundary)
      TakePagePick(g);
    // Only between frames: it resets the rollback's state.
    if (boundary && m_port && !DrivesPacing())
    {
      LoadWait::SetTimeoutForTest(false);
      m_port.reset();
    }
    if (m_over_us && TestEndConfirmed() && !m_virtual)
    {
      // Keep acknowledging the peer's result even if our first ACK was lost. No
      // rematch or menu action during the linger. Finished() takes the normal host
      // stop path, including AppQuit's farewell and bounded transport drain.
      if (!m_closed)
        Poll(0);
      if (boundary && NowUs() - *m_over_us >= LINGER_US)
        m_finished = true;
      return;
    }
    if (m_mesh && m_virtual && m_over_us)
    {
      // No guest frames during the virtual signature linger. A partitioned
      // machine still exchanges empty batches until every peer has terminated.
      while (!m_finished)
        Poll(0);
      return;
    }
    // After success keep only transport work alive. Menu transitions, a
    // second setup or a local leave must not interrupt final ACK retries.
    if (m_mesh && m_over_us)
    {
      if (!m_closed)
        Poll(0);
      // The room may void a signed game during the final ACKs, including the last poll.
      if (m_show_team_result && m_handoff &&
          m_handoff->admission->Verdict() == YouGame::TeamVerdict::Voided)
      {
        m_show_team_result = false;
        m_message = JoinPanel::TeamResultLine(nullptr, true);
        OSD::AddTypedMessage(WAITING_MESSAGE, m_message, MESSAGE_MS);
      }
      if (boundary && (m_closed || m_mesh->LingerComplete(NowUs())))
      {
        if (!m_handoff)
          m_finished = true;
        else
        {
          // A hosted OMC1 room outlives a match that ended normally: rooms takes it back to
          // its lobby at a newer revision and offers the next match there (w5x4e: leaving here
          // split the lobby). Its receipt is already reported, so the finder ends the attempt
          // itself on that revision, never the room. In a friend room a void or a peer gone
          // (OMC_LEFT, OMC_VOID_ALL_V4, the finder's void_all) is reported, and the room is the
          // finder's to keep or leave (its ROOM_SETTLE): 8b9rwcte, this seat often hears a
          // guest's leave before the finder hears rooms' lobby without that guest. There only the
          // player's own quit or a refused admission leaves from here; a queue room's void leaves
          // here too.
          if (LeavesRoomAfterMesh())
            YouGame::Leave(m_closed ? "mesh ended" : YouGame::MATCH_OVER);
          AfterMeshMatch();
        }
      }
      return;
    }
    // Only a confirmed welcome commits the staged declaration. Until then m_path and
    // m_room_declaration still describe the idle configuration to restore on failure.
    if (m_switch && m_switch->outcome == RoomSwitch::Outcome::Switched)
    {
      m_path = m_switch->room.path;
      m_room_declaration = m_switch->room.declaration;
      m_changing_pads = false;
      m_switch.reset();
    }
    if (m_switch || Orca::Online::RoomSwitchPending())
    {
      // A singles result may still need to reply to a repeated final packet.
      if (m_session && m_over_us && NowUs() - *m_over_us < LINGER_US)
      {
        if (!m_closed)
          Poll(0);
        return;
      }
      if (boundary)
        AdvanceRoomSwitch(system, g);
      return;
    }
    // The pad thread still polls if a menu stops producing frame boundaries.
    if (m_found && NowUs() >= m_found->deadline_us)
      Leave(m_set.Ranked() ? "error" : "quit",
            m_set.Cup() ? "Couldn't open character select" :
                          "Couldn't open character select. Go back to the main menu and try again.");
    // Not while a match loads: that match needs its session.
    if (boundary && m_menu && Waiting() && !InMatchScene(g))
      Menu(system, AroundResults(g));
    if (boundary)
    {
      // A menu can disappear before the eight seconds are up. The same line is used for picks
      // once online, so release it before showing any waiting message.
      if (m_hint_until_us && (NowUs() >= m_hint_until_us || Orca::UX::TextEntry::Capturing() ||
                              !CanShowMenuHint(system)))
      {
        OSD::DiscardTypedMessage(WAITING_MESSAGE);
        m_hint_until_us = 0;
      }
      ReachMenus(g);
      KeepSaveAtFirstMatch(g);
      OfferCupCode(g);
      if (m_found)
        FoundOpponent(system);
      else if (!m_fighter_entry)
        SelectExit::Frame(g);
      // Back out of character select, there is no next match with this player.
      if (CurrentScene(g, "scSelctCharacter"))
      {
        m_chose = m_connected && Waiting() && !m_found;
        // The select Online -> Casual opened is Orca's queue select: one panel, no join.
        if (m_casual_select)
        {
          if (const auto pick = MakePlainVersusSelect(g))
          {
            NOTICE_LOG_FMT(ROLLBACK, "omc: Casual's select (pick {}) is the versus select", *pick);
            m_casual_select = false;
          }
        }
      }
      // Project+ also runs My Music in the main menu during a stage-select round trip.
      else if (CurrentScene(g, "muMenuMain") &&
               !(m_chose && IsProjectPlus() && g.U32(Orca::UX::RankedPPlus::MUSIC_SELECT)))
      {
        m_left_select = false;
        m_casual_select = false;
        // Join code or menu alike: the other side hears it now, not after its 60 s wait.
        if (std::exchange(m_chose, false))
        {
          if (m_set.Cup() && !m_set.Ended() && !m_closed && !Offline())
          {
            NOTICE_LOG_FMT(ROLLBACK, "omc: the player left the match (B on the fighters)");
            LeaveOpenCup("backed out of the fighters");
          }
          else
          {
            Leave("quit", m_mesh ? "You left the match" : "You left the other player");
          }
        }
      }
      if (m_chose && !m_mesh && !m_closed && CurrentScene(g, "scSelctCharacter"))
      {
        const SelectPanel own = ReadSelectPanel(g, PickPort());
        const bool out = own.readable && own.kind == 1 && !own.in_hand;
        g_lift_press.Frame(true, out, out && !own.flying, UnderBack(own));
      }
      else
      {
        g_lift_press.Frame(false);
      }
      if (!m_virtual && !m_mesh && !m_record && !m_found)
      {
        if (SendBackWrongFighter(g))
        {
          // Nothing goes out from this stage screen.
        }
        else if (m_set.Ranked())
        {
          if (m_session && m_connected && !m_closed && Waiting() && !m_next)
          {
            const auto error = m_set.Select(m_session.get(), g, PickPort(), NowUs(), Them(), &m_their_live);
            if (!error.empty())
              Leave(m_set.steps.DeclinedHere() ? "quit" : "error", error);
          }
        }
        else
        {
          TellTheyAreReady(g);
          HoldForPicks(system, g);
        }
        if (Orca::Online::RoomSwitchPending())
          return AdvanceRoomSwitch(system, g);
      }
    }
    // Every live match, by menu, join code or a matchmaker's go: one controller per side picks,
    // and the second seat shows the other player's pick.
    if (boundary && !m_virtual && m_mesh && m_connected && !m_closed && !m_found)
    {
      m_select->Drive(g, m_mesh->Previews(), m_online);
      if (m_menu && m_online_mode == OnlineMode::Teams && CurrentScene(g, "scSelStage"))
        JoinPanel::TeamPort(nullptr, JoinPanel::TeamStageLine(m_mesh->Lineup(),
                                                               m_mesh->Setup().FinalPicks()));
      else if (Info(m_online_mode).teams)
        JoinPanel::TeamPort(CurrentScene(g, "scSelctCharacter") ? &m_mesh->Lineup() : nullptr);
      u8 others = 0;
      for (u8 port = 0; port < 4; ++port)
      {
        if (m_mesh->Lineup().Port(port) && !m_select->LocalSeat(port))
          others |= 1 << port;
      }
      for (const auto& row : m_mesh->Lineup().LocalSeats())
      {
        if (row.local_seat == 0)
          SecondSeat::WatchOwn(g, row.port, others);
      }
      if (Waiting() && m_chose && !m_select->Restoring())
        PreviewMesh(g);
    }
    else if (boundary && !m_virtual && !m_record)
    {
      if (m_session && m_connected && !m_closed && !m_found && Waiting())
        m_cards.Frame(g);
      // The fighter screen before a search does the same by itself.
      if ((!m_connected || m_closed) && !m_found && !m_fighter_mode)
        SecondSeat::ReturnToP1(g);
      SecondSeat::Frame(g, m_connected && !m_closed && !m_found, m_online,
                        SecondSeat::SelectPorts(m_host), m_their_live, m_results, AgreedFighter(g));
      if (!m_found && !m_set.Ranked())
      {
        // Check this frame's token before the deadline presses START. While the guard
        // backs out of the stage screen its B is the only pad that may drive it.
        if (!m_mesh && !m_send_back)
          TimeStagePick(g);
        SendLivePick(g);
      }
    }
    // Their side can settle a quit before this game runs its frame. The fight is left then too, also
    // on a launch without the menu, where nobody else would end it.
    if (boundary && (m_menu || m_closed_on_quit) && !m_found)
      LeaveAloneMatch(g);
    if (boundary)
      QuitDrawnMatch(g);
    if (!m_virtual || (boundary && !m_finished))
      Poll(0);
    // A moment for the other side to hear the last of it.
    if (!m_virtual && boundary && m_record && m_over_us && NowUs() - *m_over_us >= LINGER_US)
      m_finished = true;
  }

  // B can cross the host's SETUP. Restore only a fighter we actually proposed for this
  // game, never a new choice supplied by the peer. The agreed costume may resolve a clash.
  std::optional<SecondSeat::Choice> AgreedFighter(const Guest& g) const
  {
    if (!m_guest_proposal || !m_next || m_host || m_closed || !CurrentScene(g, "scSelctCharacter"))
      return std::nullopt;
    const auto& player = m_next->ports[m_play];
    if (player.character != m_guest_proposal->character ||
        !std::ranges::equal(m_next->pad_layout[m_play], m_guest_proposal->layout))
      return std::nullopt;
    const auto slot = CharacterSlot(g, player.character);
    if (!slot || !SecondSeat::SquarePlace(*slot))
      return std::nullopt;
    return SecondSeat::Choice{*slot, CostumePlace(g, player.character, player.costume)};
  }

  // At the grid's edge below BACK: the first squares' upper half, on the left. BACK begins above 15,
  // and the hand moves 1 a frame.
  static bool UnderBack(const SelectPanel& own)
  {
    return own.hand && own.hand_x < -17.0f && own.hand_y > 13.0f &&
           !Orca::UX::Rules::CssHandOnBack(own.hand_target, own.hand_button);
  }

  // The other player left the character select (their Start): only this one's Start holds the
  // match. One line, again every WAITING_US and as their own token goes down or up, gone as this
  // select ends. Not while a pick of theirs is being put back (SecondSeat::OwnPick): it says what
  // to do, and there is nothing to do yet.
  void TellTheyAreReady(const Guest& g)
  {
    const u64 now = NowUs();
    auto seconds = m_stage_wait.FighterSeconds(now);
    if (!seconds)
      seconds = LastSecondsToPick(now);
    const bool theirs = m_their_picks.ready || m_next != nullptr;
    const bool picking =
        m_session && m_connected && !m_closed && CurrentScene(g, "scSelctCharacter").has_value();
    if ((!theirs && !seconds) || !picking)
    {
      m_told_fighter_seconds.reset();
      if (std::exchange(m_told_ready_us, 0) != 0)
        OSD::DiscardTypedMessage(WAITING_MESSAGE);
      return;
    }
    if (AgreedFighter(g))
    {
      if (!m_told_ready_us || now - m_told_ready_us >= WAITING_US)
      {
        Core::DisplayMessage("Match set. Using your locked fighter.", MESSAGE_MS);
        m_told_ready_us = now;
      }
      return;
    }
    if (SecondSeat::OwnRestoring())
      return;
    const bool down = SecondSeat::OwnTokenDown(ReadSelectPanel(g, PickPort()));
    if (m_told_ready_us != 0 && m_told_token_down == down && now - m_told_ready_us < WAITING_US &&
        m_told_fighter_seconds == seconds)
      return;
    if (m_told_ready_us == 0)
      NOTICE_LOG_FMT(ROLLBACK, "omc: the other player pressed Start; this player still picks");
    std::string line = theirs ? SelectExit::ReadyText(Them(), down) :
                               (down ? "Press START" : "Pick your fighter");
    if (seconds && *seconds)
      line += fmt::format(" ({})", *seconds);
    OSD::AddTypedMessage(WAITING_MESSAGE, line, static_cast<u32>(WAITING_US / 1000 + 1500));
    m_told_fighter_seconds = seconds;
    m_told_ready_us = now;
    m_told_token_down = down;
  }

  // The last look before a fighter counts, on a 1v1's stage screen before anything is sent. If the
  // select ended with a fighter this player didn't pick (SecondSeat::OwnWrong), nothing goes out:
  // B goes back to the fighters, where their own pick goes back down or they choose again.
  bool SendBackWrongFighter(const Guest& g)
  {
    const bool open = m_session && m_connected && !m_closed && Waiting() && !m_next && !m_early &&
                      CurrentScene(g, "scSelStage").has_value();
    if (!open)
    {
      if (std::exchange(m_send_back, 0))
        SecondSeat::SetStagePad(std::nullopt);
      return false;
    }
    if (!m_send_back)
    {
      if (!SecondSeat::OwnWrong())
        return false;
      WARN_LOG_FMT(ROLLBACK, "omc: P{} left the select with a fighter this player didn't pick: "
                             "nothing sent, back to the fighters", PickPort() + 1);
      SecondSeat::OwnAgain();
    }
    GCPadStatus back;
    back.button = SelectExit::Buttons(SelectExit::Screen::Stages, m_send_back++);
    SecondSeat::SetStagePad(back);
    return true;
  }

  // The stage screen while the other side has locked in: how long this player still has, then a
  // stage for them. As guest, the host's SETUP can come first and closes the screen at once.
  void TimeStagePick(const Guest& g)
  {
    const bool active = m_session && m_connected && !m_closed && Waiting();
    const bool setup = !m_host && m_next;
    const auto stage = active ? CurrentScene(g, "scSelStage") : std::nullopt;
    const u64 now = NowUs();
    const auto picker = Picker();
    const bool skip = !PicksStage(picker, m_host) && m_early && m_their_picks.ready;
    auto step = m_stage_wait.Frame(stage.has_value(), m_their_picks.ready, setup || skip,
                                   stage && SecondSeat::OverStage(g), now,
                                   stage ? StageCursor::Read(g, *stage) : std::nullopt);
    if (active && CurrentScene(g, "scSelctCharacter") && (setup || m_stage_wait.FighterSeconds(now)))
    {
      // B withdrew readiness, not the deadline. Never lock a hovering or restoring token, or
      // advance a guest with a different fighter from the one the host has already set up.
      const auto own = ReadSelectPanel(g, PickPort());
      const auto other = ReadSelectPanel(g, SecondSeat::SelectPorts(m_host).other);
      const bool placed = !SecondSeat::OwnWrong() && SecondSeat::OwnTokenDown(own) &&
                          SecondSeat::OwnTokenDown(other) &&
                          (!setup || SlotCharacter(g, own.character) == m_next->ports[m_play].character);
      step.pad = m_stage_wait.FighterPad(setup, placed, now);
    }
    SecondSeat::SetStagePad(step.pad);
    if (std::exchange(m_told_stage, step.seconds) == step.seconds)
      return;
    JoinPanel::StagePick(step.seconds ? Them() : std::string(), step.seconds.value_or(0));
  }

  // Each side's picks go to the other as it leaves the character select, and neither goes past the
  // stage select until the other's have come: then both copies load the match, or neither does.
  void HoldForPicks(Core::System& system, const Guest& g)
  {
    if (!m_session || !m_connected || m_closed || !Waiting() || m_next)
      return;
    const auto propose = [this](const Picks& picks) {
      const auto bytes = EncodePicks(picks, PickPort());
      if (omc0_propose(m_session.get(), bytes.data(), bytes.size()) != 0)
        return false;
      m_stage_wait.Proposal(true, NowUs());
      return true;
    };
    if (CurrentScene(g, "scSelctCharacter"))
    {
      // Back to choose again: what was sent no longer holds.
      if (std::exchange(m_early, false))
      {
        m_locked_layout.reset();
        Picks again = m_picked;
        again.ready = false;
        propose(again);
        m_picked = {};
      }
      return;
    }
    if (!CurrentScene(g, "scSelStage"))
      return;
    // The loser sends a single final proposal with a stage. Do not wait on the
    // other fighter here: their client may be waiting for our stage first.
    const auto picker = Picker();
    if (picker != StagePicker::Both && PicksStage(picker, m_host))
      return;
    if (!m_early)
    {
      const omc_bpp0_port player = SelectedPlayer(g, PickPort());
      if (!ValidCharacter(player.character))
        return;
      Picks mine;
      mine.character = player.character;
      mine.costume = player.costume;
      mine.ready = true;
      mine.layout = SelectedLayout(g, PickPort(), omc0_pad_layouts(m_session.get()));
      if (!propose(mine))
        return;
      m_picked = mine;
      m_locked_layout = mine.layout;
      if (!m_host)
        m_guest_proposal = mine;
      m_early = true;
    }
    // The host's SETUP can come with no PROPOSAL of its own, or in the same batch as it (OnSetup
    // clears their picks): the setup holds the picks too, so it ends the wait as well.
    WaitForPicks(system, [&] {
      return Orca::Online::RoomSwitchPending() || m_their_picks.ready || m_next != nullptr;
    });
    if (!m_their_picks.ready && m_next)
      NOTICE_LOG_FMT(ROLLBACK, "omc: the host's setup came before its picks; going on with the setup");
  }

  // This player's pick, as it changes on the character select, for the other side to show: libomc's
  // SELECT (0.2), the profile's picks with ready 0, hovering included. Builds before it skip the
  // packet, and it never binds: the match is still set up from the PROPOSALs sent as the select ends.
  void PreviewMesh(const Guest& g)
  {
    PortPicks picks;
    for (const auto& row : m_mesh->Lineup().LocalSeats())
    {
      const auto panel = ReadSelectPanel(g, row.port);
      if (!panel.readable || panel.kind != 1 || panel.flying)
        return;
      const auto character = SlotCharacter(g, panel.character);
      if (!character)
        return;
      auto& pick = picks[row.port];
      pick.ready = true;
      pick.character = *character;
      pick.costume = panel.in_hand ? 0 : CostumeFile(g, *character, static_cast<u8>(panel.costume));
      pick.layout = SelectedLayout(g, row.port, MESH_PAD_LAYOUTS);
    }
    m_mesh->Propose(picks, false);
  }

  void SendLivePick(const Guest& g)
  {
    const SelectPanel own = ReadSelectPanel(g, PickPort());
    if (!own.readable)
    {
      // Each select sends it again: the other side may have a new one since.
      m_sent_live.reset();
      return;
    }
    if (!m_session || !m_connected || m_closed || own.kind != 1 || own.flying)
      return;
    // The last opponent's fighter, one this player hasn't taken, or their own on its way back: no
    // pick of theirs yet. The select's first frames can show one before anything is put back.
    if (SecondSeat::OwnRestoring() || SecondSeat::OwnWrong())
      return;
    const auto character = SlotCharacter(g, own.character);
    if (!character)
      return;  // over no fighter, or Random: the game picks it as the select ends
    // The token down: the exact pick. In the hand over a fighter: that fighter, costume 0, as
    // Brawlback and Brawl Online send it.
    Picks live;
    live.character = *character;
    live.costume = own.in_hand ? 0 : CostumeFile(g, *character, static_cast<u8>(own.costume));
    live.layout = SelectedLayout(g, PickPort(), omc0_pad_layouts(m_session.get()));
    const std::pair sent{live.character, live.costume};
    if (m_sent_live == sent && m_sent_layout == live.layout)
      return;
    const auto picks = EncodePicks(live, PickPort());
    // Refused while a match is set up or played: tried again next frame.
    if (omc0_select(m_session.get(), picks.data(), picks.size()) != 0)
      return;
    m_sent_live = sent;
    m_sent_layout = live.layout;
    m_sent_live_us = NowUs();
    NOTICE_LOG_FMT(ROLLBACK, "omc: this player picked character {:#x} costume {}", live.character,
                   live.costume);
  }

  s64 m_revision = 0;
  bool m_mesh_pending = false;
  bool m_show_team_result = false;
  PickLimit m_pick_limit = PickLimit::Unknown;
  u64 m_sent_live_us = 0;  // when m_sent_live last changed
  bool m_desync = false;
  std::shared_ptr<YouGame::MeshMatch> m_handoff;
  std::optional<TeamPads> m_team_pads;
  std::optional<TeamPads> m_friend_pads;  // P3 and P4 for friends at this computer, offline
  bool m_unplugging = false;              // m_friend_pads just ended
  bool m_friends_played = false;          // their cards may still be on the select
  bool m_after_online = false;            // until the main menu
  std::unique_ptr<MeshSession> m_mesh;
  std::optional<MeshPads> m_mesh_pads;
  std::optional<SecondSeat::TeamSelect> m_select;
  std::array<u32, 4> m_start_holds{};
  bool m_restart = false;
  bool m_wait_bridge = false;
  LivePath m_path;
  MeshDeclaration m_room_declaration = LaunchDeclaration();
  std::shared_ptr<RoomSwitch> m_switch;
  SelectExit::Entry m_switch_exit;
  bool m_switch_online = false;  // m_online before the switch, for one that fails on the results
  bool m_changing_pads = false;
  const bool m_menu;
  bool m_host = true;
  std::string m_out;
  // The app started this copy with no OMC_OUT: m_out is each match's own (Records.h), in m_room's name.
  const bool m_keep_every = Records::KeepEveryMatch();
  std::string m_room;
  // The friend's room the last match failed to start in: the panel's Try again joins it again.
  std::string m_retry_room;
  // This match came from a friend's lobby in the app (a room, not Find a match): the panel offers
  // Back to lobby rather than Find a match (JoinPanel::AskLobby). Kept until the next match.
  bool m_lobby = false;
  // Its room came from this game's own menu, not from a lobby on the app's page.
  bool m_own_room = false;
  // The other player left a match in that lobby, which stays open: the panel waits there for the
  // next friend (JoinPanel::WaitLobby), this copy back in the lobby's room (YouGame::WaitInRoom).
  bool m_wait_lobby = false;
  u64 m_hint_until_us = 0;
  bool m_reached_menus = false;  // ReachMenus, CPU thread
  bool m_kept_save = false;      // KeepSaveAtFirstMatch, CPU thread
  bool m_offered_cup = false;    // OfferCupCode, CPU thread
  bool m_room_gone = false;  // the room closed for good under this session: no Try again there
  std::string m_message;  // the last match's end
  // Find a match found this match.
  // The mode this session was found in: Info(m_online_mode) has its set length.
  OnlineMode m_online_mode = OnlineMode::Unranked;
  MatchSet m_set;
  SetPage m_set_page = SetPage::None;
  bool m_paired = false;
  bool m_queued = false;
  bool m_missed_pick = false;  // survives automatic requeues only, until this player picks
  std::string m_equiv;  // a YouGame match's replay-equivalence group (News::equiv)
  QueueRules::End m_end{};  // set with m_over_us, kept if the session closes after the match
  // The match whose signed result went out last.
  std::optional<std::array<u8, 16>> m_receipt_match;
  // This copy's seat declaration (YouGame's news: Archive::FromMpTicket of the Find ticket), and the
  // HELLO token that tells the other player its digest and share flag, made at each Open.
  std::optional<Archive::Declaration> m_declaration;
  std::vector<u8> m_token;
  // This session's match came in YouGame's news (OnYouGame): its seat says which ticket it carries.
  bool m_by_yougame = false;
  // OMC0_RESULT came for the match now ending: both games finished and agree. Never on a desync or
  // a leave, so only such a match's replay can go to the public archive.
  bool m_result_agreed = false;
  u32 m_test_end_frame = 0;  // Our offer until CONNECTED, then the agreed cutoff or zero.
  u8 m_play = 0;  // the port played here
  bool m_pool = false;
  u32 m_auto_delay = 0;
  u32 m_fallback_delay = 0;
  u32 m_delay = 0;  // frames between an input and the frame that plays it
#ifdef ORCA_VCLOCK_TEST
  std::unique_ptr<VirtualScript> m_script;
  bool m_script_terminal = false;
#endif
  std::unique_ptr<VirtualLink> m_virtual;
  VirtualStats m_virtual_stats{};
  omc0_clock m_clock{};
  UdpPtr m_udp;
  // Receives m_udp on its own thread and stamps each packet as it arrives (Arrivals.h). Declared after
  // m_udp, so it stops before the socket goes.
  Omc::ArrivalReader m_arrivals;
  // Input suggestions: the sampler, the lock its sends share with the session's, the frame read's lock and time.
  Omc::PadSampler m_sampler;
  mutable std::mutex m_send_lock;  // the session's sends, its socket reads, and the sampler's sends: one at a time
  bool m_suggest = false;
  bool m_timesync2 = false;  // offered (TimeSync2.h): unless ORCA_TIMESYNC_V2=0
  bool m_ts2_env = false;    // ORCA_TIMESYNC_V2 was set (for the match-end line)
  double m_ts2_ahead_us = Omc::TimeSync2::AHEAD_DEAD_US;  // ORCA_TIMESYNC_V2_AHEAD_MS, test runs only
  struct FrameRead
  {
    bool has = false;
    PadSource source = PadSource::None;
    std::optional<GCPadStatus> raw;
    u16 cleared = 0;
    u32 quit_mask = 0;
    bool gated = false;
    std::array<u8, OMC_BPP0_PAD_BYTES> input{};
  };
  std::mutex m_read_lock;  // m_frame_read: the CPU thread writes it each frame read, the sampler copies it
  FrameRead m_frame_read;
  FrameInput m_input;
  std::atomic<u64> m_last_read_us{0};
  std::atomic<u32> m_record_read{0};
  std::map<u64, u32> m_leads;
  std::array<char, OMC_CODE> m_code{};  // the host's join code
  YouGameLinkCalls m_link;
  std::unique_ptr<PeerWait::Trace> m_peer_trace;
  std::shared_ptr<const omc_identity> m_me;
  RecordPtr m_record;
  std::array<u8, 2> m_record_ports{};
  std::unique_ptr<omc0_session, Deleter<omc0_session_free>> m_session;
  CupLive m_cup_live;
  std::future<std::optional<Fingerprint>> m_reading;
  std::optional<Fingerprint> m_fingerprint;
  bool m_ask = false;  // the panel is to open, once the results are gone
  bool m_around_results = false;  // AroundResults at this Menu
  // Tests only, where nobody can press "Find a match".
  bool m_find = EnvVar("OMC_FIND") == "1";
  // The game's Online -> Casual (FindFromMenu), from the game's thread.
  std::atomic<bool> m_find_menu = false;
  std::mutex m_search_lock;
  OnlineSearch m_search;  // what m_find_menu asked for
  std::string m_cup_code;  // CPU only, never written to disk or shown during a match
  u64 m_cup_return_until = 0;
  // After leaving a set that isn't over: its code, and until when the code box offers it.
  std::string m_cup_left_code;
  u64 m_cup_left_until = 0;
  // Set with m_find_menu; the next character select is made the versus select (CPU thread).
  std::atomic<bool> m_casual_select = false;
  std::optional<OnlineMode> m_fighter_mode;
  std::string m_fighter_code;
  std::optional<SecondSeat::Choice> m_fighter_pick;
  SinglesCards m_cards;
  std::optional<SecondSeat::Choice> m_fighter_start;  // what START was pressed over, one frame ago
  std::optional<SecondSeat::Choice> m_search_start;
  std::optional<SelectExit::Entry> m_fighter_entry;
  bool m_fighter_search = false;
  bool m_offered = false;
  bool m_chose = false;  // entered character select with this player for the upcoming match
  u64 m_updated_us = 0;
  bool m_connected = false;
  std::optional<SelectExit::Entry> m_found;  // connected until the new Versus select
  // The ports the last match's results wait on (KeepResultsPorts).
  u8 m_results = SelectExit::ResultsPorts(false, 0);
  std::optional<FollowUp> m_closed;  // set once when the session ends, consumed by Menu
  bool m_player_quit = false;  // m_closed by this player's own choice (Cause::Quit)
  bool m_refused = false;      // m_closed by a refused admission (OMC_REJECTED, update_required)
  bool m_incompatible = false;  // m_closed by Cause::Incompatible
  // A failed rollback restore or a refused barrier write left guest memory half written: this
  // emulator plays no further match (Close's AbortAttempt, hosted or not).
  std::atomic<bool> m_guest_lost = false;
  bool m_showing_names = false;
  std::string m_own_name;
  std::string m_their_name;  // as their game says, or empty
  bool m_code_modes = false;  // a match by code or a YouGame room: offers 1v1-friends first
  MatchRules m_rules;         // host: what this match's setup plays (ChooseRules)
  std::vector<std::string> m_shown;  // host: the rules lines on this player's screen this match
  bool m_early = false;  // this select's picks are sent
  u32 m_send_back = 0;   // frames SendBackWrongFighter has held the stage screen
  bool m_left_select = false;  // the other player went while this one was picking

  // The next match, then the running one.
  Picks m_picked, m_their_picks;
  std::optional<PadLayout> m_locked_layout;  // same proposal through the stage screen
  PadLayout m_sent_layout = DEFAULT_LAYOUT;
  std::optional<Picks> m_guest_proposal;  // survives a withdrawal that crosses SETUP
  std::optional<Picks> m_their_live;  // their last pick, ready or not, for the second seat
  u64 m_their_pick_us = 0;  // when the last pick of theirs, live or binding, came
  std::optional<u32> m_told_fighter_seconds;
  u64 m_told_ready_us = 0;    // last ready prompt (TellTheyAreReady)
  u64 m_told_results_us = 0;  // last results hint between two games of a set (Menu)
  bool m_told_token_down = false;  // and which of its two texts
  StageWait m_stage_wait;
  std::optional<u32> m_told_stage;  // the seconds shown on the stage screen (TimeStagePick)
  std::optional<std::pair<u8, u8>> m_sent_live;  // character and costume sent on this select
  std::unique_ptr<omc_bpp0_setup> m_next, m_barrier;
  bool m_started = false;
  bool m_played_frame = false;
  std::unique_ptr<Rollback::RingPort> m_port;
  struct Recovery
  {
    u32 first = 0;
    s64 waited = 0;
    std::vector<Pads> pads;
    std::optional<u32> next;  // Set only during reconstruction.
    std::chrono::steady_clock::time_point start{};
    u32 copies = 0;
    std::string fault;        // Recorded virtual pairs only.
  } m_recovery;
  Rollback::EarlyDecision m_early_decision;
  std::optional<PeerWait::RollbackRow> m_rollback;  // pending through a Whole retry
  std::shared_ptr<void> m_alive = std::make_shared<char>();  // for CoreTiming's early poll
  std::deque<omc0_event> m_events;  // not done yet; inputs are valid until the next update
  std::array<s64, MAX_PREDICTION + 1> m_waited{};  // LoadWait::WaitedTicks() at each save
  std::optional<s64> m_waited_before_load;
  std::optional<u32> m_ran;        // the frame that just ran
  u64 m_rerun_frames = 0;          // rollback re-runs so far, for this machine's speed
  u32 m_first_runs = 0;            // this match's first runs, for TrimPace's windows
  Omc::TimeTrimLog m_trim;         // what TrimPace did this match
  Omc::TimeSync2 m_ts2;            // time sync v2, once negotiated (PaceTimeSync2)
  Orca::VideoWait::Totals m_video_wait;  // test only: the waits for the video thread at the match's start
  bool m_new_frame = true;         // the last update had one
  std::optional<u32> m_game_set;
  // The frames of a tie, of the scene's game set after it, and of the sudden death's start.
  std::vector<u32> m_sudden_death;
  // When Project+'s overtime gave more time (stocks and damage in port order), and the
  // clock of the last frames run.
  struct Overtime
  {
    u32 frame = 0;
    std::array<u32, 8> state{};
  };
  std::vector<Overtime> m_overtime;
  // The stocks SayStocks last logged this match.
  std::optional<std::array<u32, 4>> m_said_stocks;
  struct TimerRead
  {
    u32 frame = 0;
    u32 timer = 0;
    bool read = false;
  };
  std::array<TimerRead, 2 * (MAX_PREDICTION + 1)> m_timers{};
  bool m_online = false;  // the match was started to play someone
  u32 m_alone = 0;        // frames of it without them
  bool m_closed_on_quit = false;  // their side ended it on a player's quit
  u32 m_start_held = 0;
  u64 m_quit_hint_until_us = 0;
  bool m_frame_differs = false;
  QuitWait m_quit_wait;
  std::optional<u32> m_quit;  // the frame after which a player quit from the pause screen
  QuitBy m_quit_by = QuitBy::None;
  struct UnconfirmedQuit
  {
    u32 quit;
    u32 next_remote;  // the first frame without their input
    u64 since_us;
  };
  std::optional<UnconfirmedQuit> m_quit_unconfirmed;
  u32 m_quit_held = 0;       // the ports whose pads hold the quit buttons in the frame that runs
  u32 m_quit_sent = 0;       // frames for which our own quit buttons, just sent, still count
  bool m_quit_read = false;  // the input read last holds them
  std::optional<u64> m_over_us;
  // The app was told a match is on (SayMatch).
  bool m_said_match = false;
  SlowPace m_slow_pace;
  SlowClock::duration m_slow_held{};
  SlowPace::Verdict m_slow_shown = SlowPace::Verdict::Normal;
  SlowClock::time_point m_slow_shown_at{};
};
}  // namespace

LiveResults MakeLiveResults(Peers peers, std::string room, s64 revision, bool doubles)
{
  return LiveResults(peers, std::move(room), revision, YouGame::SendResult, YouGame::SayVoid,
                     [doubles](const Peers& lineup, std::optional<u8> ready) {
                       if (ready)
                         JoinPanel::WaitRoster(lineup, *ready, doubles);
                       else
                         JoinPanel::Close();
                     });
}

// Active() is lazy and can first run on another thread. Shutdown must never start a finder.
static std::atomic<Live*> s_live;

bool Hooks::BlockStageMusic(Core::System& system)
{
  const Live* live = s_live.load();
  return live && live->BlockStageMusic(Guest(system));
}

Match* Match::CreateLive()
{
#ifdef ORCA_VCLOCK_TEST
  const bool script = !EnvVar("YG_VCLOCK_SCRIPT").empty();
#else
  constexpr bool script = false;
#endif
  auto* live = new Live(SelectLivePath(script));
  live->Start();
  s_live = live;
  return live;
}

void Match::OnEmulationStop()
{
  if (Match* match = Made())
    match->StopReplay();
  if (Live* live = s_live.load())
    live->AppQuit();
}
}  // namespace Omc
