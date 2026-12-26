// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <bit>
#include <span>

#include <gtest/gtest.h>
#include <imgui.h>

#include "TeamFixture.h"
#include "Common/ChunkFile.h"
#include "Common/Config/Config.h"
#include "Common/MsgHandler.h"
#include "Common/ScopeGuard.h"
#include "Core/ConfigManager.h"
#include "Core/HW/MMIO.h"
#include "Core/HW/SI/SI_DeviceGCController.h"
#include "Core/HW/SystemTimers.h"
#include "Core/Omc/Feed.h"
#include "Core/Orca/Bundle.h"
#include "Core/Orca/Games/Brawl/PPlus/RankedPPlus.h"
#include "Core/Orca/UX/ControllerSource.h"
#include "Core/Orca/UX/Controllers.h"
#include "Core/Orca/UX/DialogInput.h"
#include "Core/Orca/UX/Kit.h"
#include "Core/Orca/UX/UX.h"
#include "Core/Orca/UX/YgOrb.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/Rollback.h"
#include "InputCommon/ControlReference/ControlReference.h"
#include "UICommon/UICommon.h"
#include "VideoCommon/VideoEvents.h"
#include "omc/brawl_pplus0_addr.h"
#include "omc/hash.h"

// As in StandaloneRecords, supply the implementation here to drive the real CPU hooks with
// local test transports, without starting a finder or loading a disc.
#include "Core/Omc/Live.cpp"

namespace Omc
{
namespace
{
using namespace std::chrono_literals;
// TeamFixture.h's w5x4b knockouts. In LiveTest, a testing::Test, `Test::` names that class.
using Omc::Test::W5X4B_GAME_SET;
using Omc::Test::W5X4B_STOCKS;
using Omc::Test::W5x4bStocks;

// A 2v2 Project+ Team Battle in guest memory, where the bpp0 L1 reader, Match::ReadL1's
// four-fighter extension and BrawlMatch's sudden death checks look (brawl_pplus0_addr.h): the
// melee mode's clock switch, the scene "scMelee" and its rule (+0x74 game set, +0xE0 clock,
// +0x44 mode, +0xCC result), and four fighter entries, in an order other than the ports'.
class TeamBattleRam
{
public:
  explicit TeamBattleRam(Core::System& system, bool teams = true) : m_g(system)
  {
    m_g.Set32(OMC_BPP0_GLOBAL, GLOBAL);
    m_g.Set32(GLOBAL + 0x08, MODE);
    m_g.Set8(MODE + OMC_BPP0_MODE_TEAMS, teams);
    m_g.Set32(MODE + OMC_BPP0_MODE_TIMER, 8);  // a timed match: the L1 reads the clock
    m_g.Set32(OMC_BPP0_RULE_ROOT, MANAGER);     // BrawlMatch's scene manager too
    m_g.Set32(MANAGER + 4, SCENE);
    m_g.Set32(SCENE, NAME);
    m_g.Write(NAME, "scMelee", 8);
    m_g.Set32(SCENE + 0x54, RULE);
    m_g.Set32(RULE + 0x44, RULE_MODE);  // a plain stock match: kind 0, no special mode
    m_g.Set32(RULE + 0xCC, RESULT);
    m_g.Set8(RESULT + 2, teams);  // the result ranks teams
    m_g.Set32(OMC_BPP0_FT_ENTRIES, ENTRIES);
    m_g.Set32(OMC_BPP0_FT_ENTRIES + 4, teams ? 4 : 2);
    constexpr std::array<u8, 4> order{2, 0, 3, 1};
    for (u8 i = 0; i < 4; ++i)
    {
      const u32 entry = ENTRIES + i * OMC_BPP0_FT_ENTRY_SIZE;
      const u8 port = teams ? order[i] : i;
      m_g.Set32(entry + 0x04, i);  // in use
      m_g.Set32(entry + 0x28, OWNERS + 4 * port);
      m_g.Set32(OWNERS + 4 * port, Data(port));
      m_g.Set32(entry + 0x58, port);
    }
  }

  const Guest& G() const { return m_g; }

  void ShowFight(bool hud) const
  {
    // The match operator appears after the scene has loaded. Project+'s Code Menu HUD line.
    m_g.Set32(SCENE + 0x68, 0x80E03000);
    m_g.Set32(0x80E03000, 0x80E03100);
    constexpr char info[] = "StOperatorInfoMelee";
    m_g.Write(0x80E03100, info, sizeof(info));
    m_g.Set32(0x804E0004, 0x804E07D8);
    m_g.Set32(0x804E0ECC, hud);
  }

  // What the game holds once `frame` has run.
  void Frame(u32 frame, const std::array<u32, 4>& stocks, u32 clock, bool game_set) const
  {
    m_g.Set32(OMC_BPP0_GAME_FRAME + 4, frame);
    m_g.Set32(RULE + 0xE0, clock);
    m_g.Set8(RULE + 0x74, game_set);
    for (u8 port = 0; port < 4; ++port)
      m_g.Set32(Data(port) + 0x34, stocks[port]);
  }
  void Damage(u8 port, float percent) const
  {
    m_g.Set32(Data(port) + 0x24, std::bit_cast<u32>(percent));
  }
  // How many players, and how many teams, the result has in first place.
  void First(u8 players, u8 teams) const
  {
    m_g.Set8(RESULT + 0x0F, players);
    m_g.Set8(RESULT + 0x10, teams);
  }
  // The scene's own game set, which a sudden death takes back.
  void SceneGameSet(bool shown) const { m_g.Set8(SCENE + 0xD8, shown ? 0x80 : 0); }

private:
  static constexpr u32 GLOBAL = 0x80E00000, MODE = 0x80E00100, MANAGER = 0x80E00800,
                       SCENE = 0x80E00900, NAME = 0x80E00A00, RULE = 0x80E00B00,
                       RULE_MODE = 0x80E00C00, RESULT = 0x80E00D00, ENTRIES = 0x80E01000,
                       OWNERS = 0x80E02000, DATA = 0x80E02100;
  static constexpr u32 Data(u8 port) { return DATA + 0x40 * port; }
  Guest m_g;
};

// The scenes between matches where the game keeps them and the way out reads them: 0x805A0060 ->
// the scene manager, its scene at +4 and sequence at +0x10 (each -> its name), its exit code at
// +0x284 and step at +0x288; a main menu's "built" byte. In Brawl's view of memory, MEM1 at
// 0x80000000 through the BAT a Wii boot sets (CBoot::SetupBAT), as the CPU thread reads it.
class MenuRam
{
public:
  explicit MenuRam(Core::System& system) : m_system(system), m_g(system)
  {
    auto& ppc = system.GetPPCState();
    ppc.spr[SPR_DBAT0U] = 0x80001fff;
    ppc.spr[SPR_DBAT0L] = 0x00000002;
    system.GetMMU().DBATUpdated();
    ppc.msr.DR = 1;
    system.GetPowerPC().MSRUpdated();
    m_g.Set32(OMC_BPP0_RULE_ROOT, MANAGER);
    m_g.Set32(MANAGER + 4, SCENE);
    m_g.Set32(SCENE, SCENE_NAME);
    m_g.Set32(MANAGER + 0x10, SEQUENCE);
    m_g.Set32(SEQUENCE, SEQUENCE_NAME);
  }
  ~MenuRam()
  {
    auto& ppc = m_system.GetPPCState();
    ppc.spr[SPR_DBAT0U] = 0;
    ppc.spr[SPR_DBAT0L] = 0;
    ppc.msr.DR = 0;
    m_system.GetPowerPC().MSRUpdated();
    m_system.GetMMU().DBATUpdated();
  }
  MenuRam(const MenuRam&) = delete;
  MenuRam& operator=(const MenuRam&) = delete;

  const Guest& G() const { return m_g; }

  // `scene` of `sequence`, running. A main menu is built, with no keypad open.
  void Show(std::string_view scene, std::string_view sequence) const
  {
    Name(SCENE_NAME, scene);
    Name(SEQUENCE_NAME, sequence);
    m_g.Set32(MANAGER + 0x284, 0);
    m_g.Set32(MANAGER + 0x288, Orca::UX::FriendsMove::STEP_RUNNING);
    m_g.Set8(SCENE + Orca::UX::FriendsMove::MENU_BUILT, scene == "muMenuMain");
  }
  u32 ExitCode() const { return m_g.U32(MANAGER + 0x284); }

  void Fighter(bool in_hand, u8 port = 0, u32 character = 7, u32 costume = 3) const
  {
    constexpr u32 task = 0x80E13000;
    const u32 area = 0x80E14000 + 0x1000 * port;
    m_g.Set32(SCENE + 0x400, task);
    m_g.Set32(task + 0x44 + 4 * port, area);
    m_g.Set32(area + 0x1B4, 1);
    m_g.Set32(area + 0x1B8, character);
    m_g.Set32(area + 0x1BC, costume);
    m_g.Set8(area + 0x1F8, in_hand);
    m_g.Set8(area + 0x1F9, 0);
  }
  // What `port`'s hand points at. After Fighter.
  void Hand(u8 port, u32 target, u32 button, float x, float y) const
  {
    const u32 area = 0x80E14000 + 0x1000 * port, hand = 0x80E18000 + 0x100 * port;
    m_g.Set32(area + 0x1A8, hand);
    m_g.Set32(hand + 0x80, target);
    m_g.Set32(hand + 0xAC, button);
    m_g.Set32(hand + 0x90, std::bit_cast<u32>(x));
    m_g.Set32(hand + 0x94, std::bit_cast<u32>(y));
  }

private:
  void Name(u32 address, std::string_view name) const
  {
    std::array<char, 32> text{};
    std::copy(name.begin(), name.end(), text.begin());
    m_g.Write(address, text.data(), static_cast<u32>(text.size()));
  }

  static constexpr u32 MANAGER = 0x80E10000, SCENE = 0x80E11000, SCENE_NAME = 0x80E12000,
                       SEQUENCE = 0x80E12100, SEQUENCE_NAME = 0x80E12200;
  Core::System& m_system;
  Guest m_g;
};

// What Live's menu frames give each port, as the game reads its pads (Rollback::RawInputOverride).
struct PortPresses
{
  std::array<int, 4> presses{};  // A pressed after a let-go (or first)
  std::array<bool, 4> driven{};  // some frame had a pad from Orca: never the player's own
};

// Sets one environment variable for a scope ("" unsets it) and puts the old value back after.
class ScopedEnv
{
public:
  ScopedEnv(const char* name, const char* value) : m_name(name), m_old(EnvVar(name))
  {
    Set(value);
  }
  ~ScopedEnv() { Set(m_old.c_str()); }
  ScopedEnv(const ScopedEnv&) = delete;
  ScopedEnv& operator=(const ScopedEnv&) = delete;

private:
  void Set(const char* value) const
  {
#ifdef _WIN32
    _putenv_s(m_name, value);
#else
    if (*value)
      setenv(m_name, value, 1);
    else
      unsetenv(m_name);
#endif
  }

  const char* m_name;
  std::string m_old;
};

// A v4 status with `peers` peers, this seat `local`, and the given round trips (us): the median
// and the smoothed one, 0 for none.
omc_status_v4 MeshStatus(u8 peers, u8 local,
                         std::initializer_list<std::pair<u32, u32>> rtts)
{
  omc_status_v4 status{};
  status.struct_size = sizeof status;
  status.roster.n_peers = peers;
  status.local_peer = local;
  u8 i = 0;
  for (const auto& [median_us, smoothed_us] : rtts)
  {
    status.peers[i].rtt_median_us = median_us;
    status.peers[i].rtt_us = smoothed_us;
    ++i;
  }
  return status;
}

// The roster a hosted 2v2 binds: one seat a peer, `teams` by port.
Peers TeamLineup(const std::array<u8, 4>& teams, u8 local = 0)
{
  omc_roster_v4 r{};
  r.struct_size = sizeof(r);
  r.n_peers = r.n_ports = 4;
  r.policy.friends = 1;
  for (u8 i = 0; i < 4; ++i)
  {
    r.ports[i] = {i, i, 0, teams[i]};
    r.port_mask[i] = static_cast<u8>(1 << i);
  }
  return Peers::FromRoster(r, local).value();
}

class LiveTest : public testing::Test
{
public:
  static void PrepareHosted()
  {
    auto* active = s_live.load();
    ASSERT_NE(active, nullptr);
    if (active->m_wait_bridge)
    {
      auto& system = Core::System::GetInstance();
      active->Idle(system, Guest(system), false);
    }
    ASSERT_FALSE(active->m_wait_bridge);
    ASSERT_TRUE(active->m_pool);
    // The finder and CPU must see the same synthetic card.
    active->m_reading = std::async(std::launch::deferred, [] {
      return std::optional<Fingerprint>(Fingerprint{});
    });
  }

  static std::string PumpHosted()
  {
    auto* active = s_live.load();
    active->Menu(Core::System::GetInstance(), false);
    return active->m_retry_room;
  }

  // One emulated CPU, one SI bus and one Live for every admission in the loopback test.
  static void WithSwitchGame(const std::function<void()>& run)
  {
    auto& system = Core::System::GetInstance();
    const auto dir = File::CreateTempDir();
    ASSERT_FALSE(dir.empty());
    UICommon::SetUserDirectory(dir);
    Config::Init();
    SConfig::Init();
    Core::DeclareAsCPUThread();
    system.SetIsWii(true);
    system.GetMemory().Init();
    system.GetCPU().Init(PowerPC::CPUCore::Interpreter);
    system.GetCoreTiming().Init();
    Orca::Profile profile;
    profile.game_id = "PPLUS32";
    profile.disc = "RSBE01";
    profile.launcher_hash = "fixture";
    profile.revision = 2;
    Orca::SetActiveProfile(profile);
    Config::AddLayer(Orca::GenerateConfigLoader(profile));
    system.GetSerialInterface().Init();
    // The setup and stage-selection waits run on this thread, without a frontend to resume it.
    system.GetCPU().SetStepping(false);
    run();
    Match::OnEmulationStop();
    system.GetSerialInterface().Shutdown();
    Orca::SetActiveProfile(std::nullopt);
    system.GetCoreTiming().Shutdown();
    system.GetCPU().Shutdown();
    system.GetMemory().Shutdown();
    Core::UndeclareAsCPUThread();
    SConfig::Shutdown();
    Config::Shutdown();
    File::DeleteDirRecursively(dir);
  }

  static std::vector<u8> SnapshotSI()
  {
    auto& si = Core::System::GetInstance().GetSerialInterface();
    u8* ptr = nullptr;
    PointerWrap measure(&ptr, 0, PointerWrap::Mode::Measure);
    si.DoState(measure);
    std::vector<u8> state(reinterpret_cast<size_t>(ptr));
    ptr = state.data();
    PointerWrap write(&ptr, state.size(), PointerWrap::Mode::Write);
    si.DoState(write);
    EXPECT_TRUE(write.IsWriteMode());
    return state;
  }

  static void SwitchFrames(unsigned players, Omc::Test::SwitchStage stop)
  {
    auto& system = Core::System::GetInstance();
    auto& si = system.GetSerialInterface();
    auto* const seat = s_live.load();
    MenuRam menu(system);
    const auto& g = menu.G();
    const bool four = players == 4;
    const bool was_four = seat->m_path == LivePath::HostedMesh;
    // Snapshot the two-device boot before any switch. No physical input is polled here.
    static const auto singles = SnapshotSI();
    // Leave a rollback, the results and a dirty team select behind for the next reservation.
    seat->m_results = was_four ? 15 : 3;
    seat->m_online = true;
    seat->m_port = std::make_unique<Rollback::RingPort>(system, MAX_PREDICTION, false);
    seat->m_events.emplace_back();
    seat->m_recovery.next = 1;
    seat->m_retry_room = "oldone";
    seat->m_delay = 7;
    menu.Show("scVsResult", "sqVsMelee");
    seat->Idle(system, g, false);
    EXPECT_TRUE(seat->m_port);
    seat->Idle(system, g, true);
    ASSERT_TRUE(seat->m_switch);
    EXPECT_FALSE(seat->m_port);
    EXPECT_FALSE(Rollback::RingPort::Active());
    EXPECT_TRUE(seat->m_events.empty());
    EXPECT_FALSE(seat->m_recovery.next);
    EXPECT_TRUE(seat->m_retry_room.empty());
    EXPECT_EQ(seat->m_delay, 0u);
    if (!seat->m_switch->failure.empty())
      return;
    EXPECT_TRUE(SelectExit::Pad(1));
    EXPECT_EQ(SelectExit::Pad(3).has_value(), was_four);
    if (stop == Omc::Test::SwitchStage::Results)
      return;
    menu.Show("scSelctCharacter", "sqVsMelee");
    const u32 scene = g.U32(g.U32(OMC_BPP0_RULE_ROOT) + 4);
    constexpr u32 task = 0x80e14000, area = 0x80e15000;
    constexpr u32 global = 0x80e16000, select = 0x80e17000, match = 0x80e18000;
    g.Set32(0x805A00E0, global);
    g.Set32(global + 0x10, select);
    g.Set32(global + 8, match);
    g.Set8(select + 0x33, 1);
    g.Set8(match + 0x13, 1);
    for (u32 port = 0; port < 4; ++port)
    {
      const u32 player = select + 0xb8 + port * PLAYER_SIZE;
      g.Set8(player + 5, 2);
      g.Set8(player + 6, 1);
      g.Set8(player + 0x0b, 1);
      g.Set8(match + 0x98 + port * PLAYER_SIZE + 0x0b, 1);
    }
    g.Set32(scene + 0x400, task);
    g.Set32(task + 0x44, area);
    g.Set8(task + 0x5c8, 1);
    g.Set8(task + 0x5cb, 1);
    g.Set32(area + 0x1c0, 1);
    seat->Idle(system, g, true);
    EXPECT_EQ(g.U8(task + 0x5c8), 0);
    EXPECT_EQ(g.U8(task + 0x5cb), 0);
    EXPECT_EQ(g.U32(area + 0x1c0), 0u);
    if (stop == Omc::Test::SwitchStage::Characters)
      return;
    menu.Show("muMenuMain", "sqMenuMain");
    seat->Idle(system, g, true);
    EXPECT_FALSE(SelectExit::Active());
    si.ApplyDeviceChanges();
    if (!four && was_four)
    {
      EXPECT_FALSE(si.DeviceSettled(2, SerialInterface::SIDEVICE_NONE));
      if (stop == Omc::Test::SwitchStage::Unplugged)
        return;
      // Run the real unplug timer, without polling a physical controller.
      system.GetPPCState().downcount = -static_cast<int>(system.GetSystemTimers().GetTicksPerSecond());
      system.GetCoreTiming().Advance();
    }
    seat->Idle(system, g, true);
    ASSERT_TRUE(seat->m_switch->ready);
    EXPECT_EQ(seat->m_path, was_four ? LivePath::HostedMesh : LivePath::Standard);
    EXPECT_EQ(SnapshotSI() == singles, !four);
    EXPECT_EQ(g.U8(select + 0x33), 0);
    EXPECT_EQ(g.U8(match + 0x13), 0);
    for (unsigned port = 0; port < 4; ++port)
    {
      const u32 player = select + 0xb8 + port * PLAYER_SIZE;
      EXPECT_EQ(g.U8(player + 6), 2);
      EXPECT_EQ(g.U8(player + 0x0b), 0);
      EXPECT_EQ(g.U8(match + 0x98 + port * PLAYER_SIZE + 0x0b), 0);
      EXPECT_TRUE(si.DeviceSettled(port, port < players ? SerialInterface::SIDEVICE_GC_CONTROLLER :
                                                          SerialInterface::SIDEVICE_NONE));
      EXPECT_EQ(g.U8(OMC_BPP0_PAD_CONFIG + 0xb5 + port), port < players ? port : 0xff);
    }
    EXPECT_FALSE(seat->m_udp);
    EXPECT_FALSE(seat->m_arrivals.Running());
    EXPECT_TRUE(seat->Offline());
  }

  static void CheckFailedRoomSwitch(unsigned players, bool results)
  {
    auto& system = Core::System::GetInstance();
    auto& si = system.GetSerialInterface();
    auto* seat = s_live.load();
    ASSERT_TRUE(Orca::Online::RoomSwitchPending());
    MenuRam menu(system);
    const auto& g = menu.G();
    if (results)
      menu.Show("scVsResult", "sqVsMelee");
    seat->Idle(system, g, true);
    if (Orca::Online::RoomSwitchPending())
    {
      // The old layout is still reserved while SI detaches or waits to reattach.
      si.ApplyDeviceChanges();
      system.GetPPCState().downcount = -static_cast<int>(system.GetSystemTimers().GetTicksPerSecond());
      system.GetCoreTiming().Advance();
      si.ApplyDeviceChanges();
      seat->Idle(system, g, true);
    }
    ASSERT_FALSE(Orca::Online::RoomSwitchPending());
    EXPECT_FALSE(seat->m_switch);
    EXPECT_TRUE(seat->Offline());
    EXPECT_FALSE(seat->m_port);
    EXPECT_FALSE(SelectExit::Active());
    const auto room = YouGame::CommittedRoomForTests();
    EXPECT_EQ(room.path, players == 4 ? LivePath::HostedMesh : LivePath::Standard);
    EXPECT_EQ(room.path, seat->m_path);
    EXPECT_EQ(room.declaration.k, players);
    EXPECT_EQ(room.declaration.k, seat->m_room_declaration.k);
    EXPECT_EQ(room.declaration.minimum, seat->m_room_declaration.minimum);
    EXPECT_EQ(room.declaration.max_local, seat->m_room_declaration.max_local);
    EXPECT_EQ(room.declaration.seats, seat->m_room_declaration.seats);
    EXPECT_EQ(room.declaration.mode, seat->m_room_declaration.mode);
    EXPECT_EQ(room.declaration.release, seat->m_room_declaration.release);
    EXPECT_EQ(room.pool, players == 4 ? "omc-1:pplus-2v2" : "omc-0:pplus");
    for (unsigned i = 0; i < 4; ++i)
    {
      const auto device = i < players ? SerialInterface::SIDEVICE_GC_CONTROLLER :
                                        SerialInterface::SIDEVICE_NONE;
      EXPECT_TRUE(si.DeviceSettled(i, device));
      EXPECT_EQ(Config::Get(Config::GetInfoForSIDevice(i)), device);
      EXPECT_EQ(g.U8(OMC_BPP0_PAD_CONFIG + 0xb5 + i), i < players ? i : 0xff);
      EXPECT_FALSE(SecondSeat::Pad(i));
    }
    if (results)
    {
      EXPECT_TRUE(seat->m_online);
      // One controller can't confirm for the player who is gone: the second seat still does. The
      // panel waits for the results.
      EXPECT_EQ(seat->m_results, players == 4 ? 15 : 3);
      bool confirmed = false;
      for (int frame = 0; frame < 60; ++frame)
      {
        seat->Idle(system, g, true);
        if (players == 2)
          SecondSeat::OwnPad(GCPadStatus{.button = u16(frame == 30 ? PAD_BUTTON_A : 0)});
        const auto pad = SecondSeat::Pad(1);
        confirmed |= pad && (pad->button & PAD_BUTTON_A);
      }
      EXPECT_TRUE(confirmed);
      EXPECT_TRUE(seat->m_ask);
      menu.Show("muMenuMain", "sqMenuMain");
      seat->Idle(system, g, true);
      EXPECT_FALSE(seat->m_ask);
      EXPECT_FALSE(SecondSeat::Pad(1));
      JoinPanel::Close();
    }
    const auto select = g.U32(g.U32(0x805A00E0) + 0x10);
    const auto match = g.U32(g.U32(0x805A00E0) + 8);
    if (select && match)
    {
      EXPECT_EQ(g.U8(select + 0x33), 0);
      EXPECT_EQ(g.U8(match + 0x13), 0);
      for (u32 i = 0; i < 4; ++i)
      {
        EXPECT_EQ(g.U8(select + 0xb8 + i * PLAYER_SIZE + 0x0b), 0);
        EXPECT_EQ(g.U8(match + 0x98 + i * PLAYER_SIZE + 0x0b), 0);
      }
    }
  }

  static void CheckPlatformTimeout(const std::string& command)
  {
    auto& system = Core::System::GetInstance();
    auto* seat = s_live.load();
    omc0_config config{};
    config.profile = OMC_BPP0_PROFILE;
    config.build = "test";
    config.secret = "local fixture";
    config.secret_len = 13;
    config.frame_us = FRAME_US;
    config.hash_every = OMC_BPP0_EVERY;
    config.input_bytes = OMC_BPP0_PAD_BYTES;
    config.max_prediction = MAX_PREDICTION;
    config.send = [](void*, const void*, size_t) {};
    seat->m_session.reset(omc0_session_new(&config));
    ASSERT_TRUE(seat->m_session);
    seat->m_early = seat->m_connected = true;
    seat->m_port = std::make_unique<Rollback::RingPort>(system, MAX_PREDICTION, false);
    SelectExit::Start();
    Orca::Online::RequestRoomSwitch(command);
    ASSERT_TRUE(Orca::Online::RoomSwitchPending());
    // No CPU boundary and no finder switch yet. Use the real window deadline, twice.
    std::this_thread::sleep_for(15s);
    Orca::Online::ExpireRoomSwitch();
    Orca::Online::ExpireRoomSwitch();
    ASSERT_TRUE(Orca::Online::RoomSwitchPending());
    EXPECT_FALSE(seat->Offline());
    {
      MenuRam menu(system);
      menu.Show("scSelStage", "sqVsMelee");
      const auto start = std::chrono::steady_clock::now();
      seat->HoldForPicks(system, menu.G());
      EXPECT_LT(std::chrono::steady_clock::now() - start, 1s);
    }
    CheckFailedRoomSwitch(2, false);
  }

  // The switched guest keeps its real GameGlobal selection and match records. Give the
  // cold launch separate, zero-filled objects. Only populate the game's local pick and
  // costume tables, then let OnYouGame and the CPU setup hooks write both lineups.
  static void GuestSetup(Live& seat, unsigned players, bool cold, std::vector<u8>* snapshot)
  {
    auto& system = Core::System::GetInstance();
    MenuRam menu(system);
    menu.Show("scSelStage", "sqVsMelee");
    const Guest& g = menu.G();
    const u32 base = cold ? (players == 4 ? 0x80e26000 : 0x80e36000) : 0x80e16000;
    const u32 select = base + 0x1000, match = base + 0x2000;
    g.Set32(0x805A00E0, base);
    g.Set32(base + 8, match);
    g.Set32(base + 0x10, select);
    g.Set32(base + 0x14, base + 0x3000);
    g.Set32(base + 0x1c, base + 0x4000);
    g.Set32(base + 0x24, base + 0x5000);
    for (u8 i = 0; i < 4; ++i)
    {
      const u32 slot = 0x80585b00 + 16 * i;
      const u32 files = base + 0x6000 + 4 * i;
      g.Set8(slot, i);
      g.Set32(slot + 8, files);
      g.Set8(files + 2, 0x0c);
    }
    const bool mesh = players == 4;
    YouGame::News news{YouGame::News::Kind::Matched};
    std::unique_ptr<Omc::Test::MeshGroup> group;
    const Common::ScopeGuard close([&] {
      seat.RestoreOwnSettings(g);
      seat.ResetForBoot();
      seat.CloseSession("guest setup checked");
    });
    if (mesh)
    {
      group = Omc::Test::MakeAdmittedGroup(std::string(Orca::Mod::EngineVersion()), FRAME_US,
                                            MAX_PREDICTION, true, 1);
      ASSERT_TRUE(group);
      news.mesh = group->Handoff();
      ASSERT_TRUE(news.mesh);
      seat.OnYouGame(news);
      ASSERT_TRUE(seat.m_mesh);
      const auto deadline = std::chrono::steady_clock::now() + 5s;
      while (!group->Pump(seat.NowUs()) || !seat.m_connected)
      {
        seat.UpdateMesh(&g);
        ASSERT_FALSE(seat.m_closed);
        ASSERT_LT(std::chrono::steady_clock::now(), deadline);
        std::this_thread::sleep_for(1ms);
      }
      seat.EndEntry();
      group->ProposePicks();
      while (seat.m_mesh->Previews().size() != 3)
      {
        group->Pump(seat.NowUs());
        seat.UpdateMesh(&g);
        ASSERT_LT(std::chrono::steady_clock::now(), deadline);
      }
      g.Set8(select + 0xb8 + PLAYER_SIZE, 1);
      g.Set8(select + 0xb8 + PLAYER_SIZE + 5, 0);
    }
    else
    {
      // A hosted guest gets the host's SETUP before leaving the stage select.
      news.player = 1;
      news.text = Live::NewCode();
      news.link.ctx = &seat;
      news.link.send = [](void*, const void*, size_t) {};
      news.link.read = [](void*, u8*, u32) -> size_t { return 0; };
      news.link.done = [](void*) {};
      omc_key player{};
      ASSERT_EQ(omc_key_new(&player), 0);
      news.me = Signing::Guest(player, OMC_BPP0_PROFILE, std::time(nullptr));
      ASSERT_TRUE(news.me);
      seat.OnYouGame(news);
      ASSERT_TRUE(seat.m_session);
      seat.m_connected = true;
      const auto setup = BuildSetup({Picks{true, 0}, Picks{true, 1}}, 2);
      omc0_event event{};
      event.type = OMC0_SETUP;
      event.ports = 2;
      event.data = setup.data();
      event.len = setup.size();
      seat.OnEvent(event);
      ASSERT_TRUE(seat.m_next);
      g.Set8(select + 0xb8 + PLAYER_SIZE, 1);
    }
    ASSERT_FALSE(seat.m_host);
    seat.OnMatchSetup(system, g, 2);
    ASSERT_FALSE(seat.BetweenMatches());
    seat.OnStageCreate(g);
    ASSERT_EQ(std::popcount(PlayedPorts(seat.m_setup)), int(players));
    EXPECT_EQ(seat.m_l1_limit, players);
    EXPECT_EQ(g.U8(select + 0x33), mesh);
    EXPECT_EQ(g.U8(match + 0x13), mesh);
    const auto selected = ReadSelectedPlayers(g);
    snapshot->assign(selected.begin(), selected.end());
    for (u32 i = 0; i < 4; ++i)
    {
      const auto player = match + 0x98 + i * PLAYER_SIZE;
      for (u32 offset : {0, 1, 4, 5, 6, 7, 0x0b})
        snapshot->push_back(g.U8(player + offset));
    }
    for (u32 i = 0; i < sizeof(seat.m_setup.pad_layout); ++i)
      snapshot->push_back(g.U8(OMC_BPP0_PAD_CONFIG + i));
  }

  static void CompareGuestSetup(Live& switched, unsigned players)
  {
    std::vector<u8> actual, expected;
    ASSERT_NO_FATAL_FAILURE(GuestSetup(switched, players, false, &actual));
    const bool four = players == 4;
    const ScopedEnv pool("OMC_POOL", four ? "omc-1:pplus-2v2" : "omc-0:pplus");
    const ScopedEnv mode("OMC_MODE", four ? "2v2" : "1v1");
    const ScopedEnv count("OMC_K", four ? "4" : "2");
    Live cold(SelectLivePath(false));
    cold.Start();
    cold.m_reading = std::async(std::launch::deferred, [] {
      return std::optional<Fingerprint>(Fingerprint{});
    });
    ASSERT_EQ(cold.m_path, switched.m_path);
    ASSERT_NO_FATAL_FAILURE(GuestSetup(cold, players, true, &expected));
    ASSERT_EQ(actual.size(), expected.size());
    for (size_t i = 0; i < actual.size(); ++i)
      EXPECT_EQ(actual[i], expected[i]) << "guest setup byte " << i;
  }

  using Inbox = std::deque<std::vector<u8>>;
  static void OpenPair(Live* pair[2], Inbox inbox[2], const Fingerprint& fingerprint)
  {
    for (int i = 0; i < 2; ++i)
    {
      omc0_config c{};
      c.host = !i;
      c.profile = OMC_BPP0_PROFILE;
      c.build = "test";
      c.secret = "local fixture";
      c.secret_len = 13;
      c.first_frame = OMC_BPP0_START_FRAME;
      c.max_prediction = MAX_PREDICTION;
      c.input_bytes = OMC_BPP0_PAD_BYTES;
      c.hash_every = OMC_BPP0_EVERY;
      c.frame_us = FRAME_US;
      c.ctx = &inbox[1 - i];
      c.send = [](void* ctx, const void* data, size_t size) {
        const auto* bytes = static_cast<const u8*>(data);
        static_cast<Inbox*>(ctx)->emplace_back(bytes, bytes + size);
      };
      pair[i]->m_session.reset(omc0_session_new(&c));
      ASSERT_TRUE(pair[i]->m_session);
      ASSERT_EQ(omc0_offer_mode(pair[i]->m_session.get(), MODE, fingerprint.data()), 0);
    }
  }

  // The hosted finder supplied the match. Play the two OMC0 sessions in memory so we can
  // advance both clocks through the real lobby limit while the link stays healthy.
  static void MissHostedPick()
  {
    auto* const seat = s_live.load();
    ASSERT_NE(seat, nullptr);
    ASSERT_TRUE(seat->Offline());
    Live peer;
    Live* pair[]{&peer, seat};
    Inbox inbox[2];
    const Common::ScopeGuard close([&] {
      for (auto* side : pair)
        side->CloseSession("loopback finished");
    });
    ASSERT_NO_FATAL_FAILURE(OpenPair(pair, inbox, Fingerprint{}));
    seat->m_queued = true;
    const auto proposal = EncodePicks(Picks{true, 0}, 0);
    for (u64 tick = 1; tick < 2000 && !seat->m_closed; ++tick)
    {
      for (int i = 0; i < 2; ++i)
      {
        auto* session = pair[i]->m_session.get();
        const u64 now = tick * 100'000;
        for (const auto& packet : inbox[i])
          omc0_receive(session, packet.data(), packet.size(), now);
        inbox[i].clear();
        int count = 0;
        const auto* events = omc0_update(session, now, &count);
        for (const auto& event : std::span{events, static_cast<size_t>(count)})
        {
          if (i == 0 && event.type == OMC0_CONNECTED)
            ASSERT_EQ(omc0_propose(session, proposal.data(), proposal.size()), 0);
          if (i == 1)
          {
            if (event.type == OMC0_LEFT)
              ASSERT_STREQ(event.text, "lobby");
            seat->OnEvent(event);
          }
        }
      }
    }
    ASSERT_TRUE(seat->m_closed);
    ASSERT_TRUE(seat->m_their_picks.ready);
    ASSERT_TRUE(seat->m_over_us);
    *seat->m_over_us -= LINGER_US;
    seat->Menu(Core::System::GetInstance(), false);
    EXPECT_TRUE(seat->Offline());
  }

  static void CheckSwitchedSession(unsigned players, bool compare_boot)
  {
    auto* const seat = s_live.load();
    ASSERT_NE(seat, nullptr);
    ASSERT_FALSE(Orca::Online::RoomSwitchPending());
    ASSERT_TRUE(seat->m_switch);
    ASSERT_EQ(seat->m_switch->outcome, RoomSwitch::Outcome::Switched);
    auto& system = Core::System::GetInstance();
    seat->Idle(system, Guest(system), false);
    ASSERT_FALSE(seat->m_switch);
    ASSERT_EQ(seat->m_room_declaration.k, players);
    if (compare_boot)
      return CompareGuestSetup(*seat, players);
    if (players == 4)
    {
      Omc::Test::PlaySwitchedMesh(seat->m_mesh, [&] {
        ASSERT_TRUE(seat->BindMesh());
        EXPECT_EQ(seat->m_l1_limit, 4);
      });
      seat->CloseSession("loopback finished");
      return;
    }

    ASSERT_EQ(seat->m_l1_limit, 2);
    seat->BeginCountdown();
    Orca::Online::RequestRoomSwitch(
        "4 busy12 pool=omc-1:pplus-2v2 mode=2v2 release=0.9.82 k=4 min=4 maxlocal=1 seats=1");
    EXPECT_FALSE(Orca::Online::RoomSwitchPending());
    seat->End();
    Live peer;
    peer.m_l1_limit = 2;  // A fresh OMC0 launch.
    Live* pair[]{seat, &peer};
    Inbox inbox[2];
    const Common::ScopeGuard close([&] {
      for (auto* side : pair)
        side->CloseSession("loopback finished");
    });
    ASSERT_NO_FATAL_FAILURE(OpenPair(pair, inbox, *seat->m_fingerprint));
    // Independent fresh singles peer. Start agreement and each confirmed checkpoint must match.
    const auto setup = BuildSetup({Picks{true, 0}, Picks{true, 1}}, 2);
    const TeamBattleRam ram(Core::System::GetInstance(), false);
    std::array<bool, 2> started{};
    std::array<omc0_stats, 2> stats{};
    for (u64 tick = 1; tick < 240; ++tick)
    {
      for (int i = 0; i < 2; ++i)
      {
        auto* s = pair[i]->m_session.get();
        const u64 now = tick * FRAME_US;
        for (const auto& packet : inbox[i])
          omc0_receive(s, packet.data(), packet.size(), now);
        inbox[i].clear();
        if (started[i])
        {
          std::array<u8, OMC_BPP0_PAD_BYTES> pad{};
          ASSERT_EQ(omc0_add_input(s, i, pad.data()), 0);
        }
        int count = 0;
        const auto* events = omc0_update(s, now, &count);
        for (const auto& event : std::span{events, static_cast<size_t>(count)})
        {
          MatchState state;
          switch (event.type)
          {
          case OMC0_CONNECTED:
            if (!i)
              ASSERT_EQ(omc0_setup(s, setup.data(), setup.size(), 1, 2), 0);
            break;
          case OMC0_SETUP:
            if (i)
              break;
            ASSERT_EQ(omc0_barrier(s, event.data, event.len), 0);
            [[fallthrough]];
          case OMC0_BARRIER:
            ASSERT_EQ(omc_bpp0_setup_decode(&pair[i]->m_setup, event.data, event.len), 0);
            ram.Frame(119, {4, 4, 0, 0}, 1800, false);
            ASSERT_EQ(omc0_ready(s, pair[i]->ReadL1(ram.G(), &state)), 0);
            ASSERT_EQ(state.count, 2);
            ASSERT_TRUE(state.Fighter(0).found && state.Fighter(1).found);
            break;
          case OMC0_START:
            started[i] = true;
            break;
          case OMC0_ADVANCE:
            ram.Frame(event.frame, {4, 4, 0, 0}, 1919 - event.frame, false);
            if (event.frame % OMC_BPP0_EVERY == 0)
              ASSERT_EQ(omc0_add_hash(s, event.frame, pair[i]->ReadL1(ram.G(), &state)), 0);
            break;
          case OMC0_REJECTED:
          case OMC0_LEFT:
          case OMC0_DESYNC:
            FAIL() << "unexpected OMC0 event " << event.type;
          default:
            break;
          }
        }
        omc0_get_stats(s, &stats[i]);
      }
      if (stats[0].checks_equal >= 2 && stats[1].checks_equal >= 2)
        break;
    }
    for (int i = 0; i < 2; ++i)
    {
      EXPECT_TRUE(started[i]);
      EXPECT_GE(stats[i].checks_equal, 2u);
    }
  }

  static void LoseGuest() { s_live.load()->m_guest_lost = true; }

  // Each Live is one start of the game.
  static void CheckTheAppsCode()
  {
    namespace TE = Orca::UX::TextEntry;
    auto& system = Core::System::GetInstance();
    const MenuRam ram(system);
    std::unique_ptr<Live> game;
    Live* const before = s_live.load();
    const auto start = [&] {
      JoinPanel::Close();
      JoinPanel::Arm();
      game = std::make_unique<Live>();
      s_live = game.get();
    };
    const auto frame = [&](std::string_view scene, std::string_view sequence) {
      ram.Show(scene, sequence);
      for (int i = 0; i < 3; ++i)
        game->Idle(system, ram.G(), true);
      return JoinPanel::CodeForTests();
    };
    ImGuiContext* context = ImGui::CreateContext();
    const Common::ScopeGuard cleanup([&] {
      JoinPanel::Close();
      s_live = before;
      ImGui::DestroyContext(context);
    });
    auto& io = ImGui::GetIO();
    io.DisplaySize = {1280, 720};
    io.IniFilename = nullptr;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_RendererHasVtxOffset;
    io.Fonts->AddFontDefault();
    const auto draw = [] {
      ImGui::NewFrame();
      Orca::UX::Kit::BeginFrame();
      JoinPanel::Draw(true);
      ImGui::Render();
    };
    const auto press = [&](TE::Key key, bool released = true) {
      TE::ForgetPressesForTest();
      TE::PressFromPad(key, released);
      draw();
    };
    constexpr char FIGHTERS[] = "scSelctCharacter", VERSUS[] = "sqVsMelee";
    constexpr char MENU[] = "muMenuMain", MENUS[] = "sqMenuMain";
    const std::string first = "KFQBTXWZ", second = "MNPQRSTV";

    // The code came before the menus. The boot's own questions keep their pad.
    start();
    ASSERT_TRUE(game->m_menu);
    EXPECT_EQ(frame("scBoot", "sqBoot"), "");
    EXPECT_FALSE(TE::Capturing());
    EXPECT_EQ(frame(FIGHTERS, VERSUS), first);
    EXPECT_TRUE(TE::PadCaptured());  // START, A and B no longer reach the fighters.
    EXPECT_FALSE(YouGame::HasCupCode());
    EXPECT_EQ(JoinPanel::MessageForTests(), "");
    // Whatever was held, or pressed as it opened, is not for the box.
    draw();
    for (const auto key : {TE::Key::Enter, TE::Key::Escape, TE::Key::Backspace})
    {
      press(key, false);
      press(key);
    }
    EXPECT_EQ(JoinPanel::CodeForTests(), first);
    // The app forwards a key held since before as new presses, for as long as it is down.
    const auto opened = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() < opened + 1500ms)
    {
      TE::ForgetPressesForTest();
      TE::Press(TE::Key::Backspace, false);
      TE::Press(TE::Key::Enter, false);
      TE::Type(" ");
      draw();
      std::this_thread::sleep_for(30ms);
    }
    EXPECT_EQ(JoinPanel::CodeForTests(), first);
    std::this_thread::sleep_for(TE::SPACE_REPEAT + 50ms);
    press(TE::Key::Enter, false);  // a pad's button held on all this time
    press(TE::Key::Escape, false);
    EXPECT_EQ(JoinPanel::CodeForTests(), first);
    // B, then TOURNAMENT, still under the cursor.
    press(TE::Key::Escape);
    EXPECT_EQ(JoinPanel::CodeForTests(), "");
    EXPECT_TRUE(TE::Capturing());
    press(TE::Key::Enter);
    EXPECT_EQ(JoinPanel::CodeForTests(), first);
    // Once per start.
    JoinPanel::Close();
    EXPECT_EQ(frame(FIGHTERS, VERSUS), "");
    YouGame::CupCodeForTests(second);
    EXPECT_EQ(frame(FIGHTERS, VERSUS), "");
    EXPECT_EQ(frame(MENU, MENUS), "");
    EXPECT_FALSE(TE::Capturing());
    JoinPanel::TournamentForTests();
    EXPECT_EQ(JoinPanel::CodeForTests(), second);

    // No code from the app, not even with one kept from before: nothing opens. Then it comes.
    start();
    EXPECT_EQ(frame(MENU, MENUS), "");
    EXPECT_EQ(frame(FIGHTERS, VERSUS), "");
    EXPECT_EQ(frame(MENU, MENUS), "");
    EXPECT_FALSE(TE::Capturing());
    YouGame::CupCodeForTests(first);
    EXPECT_EQ(frame(MENU, MENUS), first);

    // Never over a match, its stage or its results. It waits for the fighters after them.
    start();
    EXPECT_EQ(frame(FIGHTERS, VERSUS), "");
    YouGame::CupCodeForTests(first);
    for (const auto* scene : {"scSelStage", "scMelee", "scVsResult", "scMemoryChange"})
      EXPECT_EQ(frame(scene, VERSUS), "") << scene;
    EXPECT_FALSE(TE::Capturing());
    EXPECT_EQ(frame(FIGHTERS, VERSUS), first);

    // Nor over an open panel, a pick for a search, a pairing or a set.
    start();
    EXPECT_EQ(frame(FIGHTERS, VERSUS), "");
    YouGame::CupCodeForTests(first);
    JoinPanel::Ask("You left the match");
    game->OfferCupCode(ram.G());
    EXPECT_EQ(JoinPanel::MessageForTests(), "You left the match");
    JoinPanel::Close();
    const auto refused = [&](auto& value, auto busy) {
      const auto old = std::exchange(value, busy);
      game->OfferCupCode(ram.G());
      value = old;
      return JoinPanel::CodeForTests().empty() && !TE::Capturing() && !game->m_offered_cup;
    };
    EXPECT_TRUE(refused(game->m_fighter_mode, OnlineMode::Unranked));
    EXPECT_TRUE(refused(game->m_paired, true));
    EXPECT_TRUE(refused(game->m_ask, true));
    EXPECT_TRUE(refused(game->m_find, true));
    EXPECT_TRUE(refused(game->m_wait_lobby, true));
    EXPECT_TRUE(refused(game->m_found, SelectExit::Entry{}));
    EXPECT_EQ(frame(FIGHTERS, VERSUS), first);

    // Space confirms the code. The Space that opened the box does not, however long it is held.
    const auto space = [&] {
      TE::Type(" ");
      draw();
    };
    draw();
    std::this_thread::sleep_for(1050ms);
    press(TE::Key::Escape);
    EXPECT_EQ(JoinPanel::CodeForTests(), "");
    std::this_thread::sleep_for(1050ms);
    space();
    EXPECT_EQ(JoinPanel::CodeForTests(), first);
    const auto down = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(500ms);  // a key's first repeat comes late
    while (std::chrono::steady_clock::now() < down + 1500ms)
    {
      space();
      std::this_thread::sleep_for(30ms);
    }
    EXPECT_EQ(JoinPanel::CodeForTests(), first);
    EXPECT_EQ(JoinPanel::Take().choice, JoinPanel::Choice::None);
    std::this_thread::sleep_for(TE::SPACE_REPEAT + 50ms);
    space();
    const auto answer = JoinPanel::Take();
    EXPECT_EQ(answer.choice, JoinPanel::Choice::Fighter);
    EXPECT_EQ(answer.code, first);
    EXPECT_EQ(answer.mode, OnlineMode::Cup);

    // A on OK searches with the code at once, and a search is left alone.
    start();
    YouGame::CupCodeForTests(first);
    EXPECT_EQ(frame(FIGHTERS, VERSUS), first);
    draw();
    std::this_thread::sleep_for(1050ms);
    press(TE::Key::Enter);
    game->Idle(system, ram.G(), true);
    EXPECT_EQ(game->m_cup_code, first);
    EXPECT_TRUE(JoinPanel::SearchingFromMenu());
    EXPECT_TRUE(YouGame::Searching());
    game->m_offered_cup = false;
    YouGame::CupCodeForTests(second);
    JoinPanel::Close();
    game->OfferCupCode(ram.G());
    EXPECT_EQ(JoinPanel::CodeForTests(), "");
    EXPECT_TRUE(YouGame::HasCupCode());
  }

  static void DropFingerprint()
  {
    auto* active = s_live.load();
    ASSERT_NE(active, nullptr);
    active->m_fingerprint.reset();
    active->m_reading = std::async(std::launch::deferred, [] {
      return std::optional<Fingerprint>();
    });
  }

protected:
  Core::System& system = Core::System::GetInstance();
  const bool was_wii = system.IsWii();
  std::string dir;
  std::unique_ptr<Live> live;
  Live* previous = nullptr;
  std::string reason;

  void Boot()
  {
    system.GetMemory().Init();
    system.GetCPU().Init(PowerPC::CPUCore::Interpreter);
    system.GetCoreTiming().Init();
  }

  void Shutdown()
  {
    Match::OnEmulationStop();
    system.GetCoreTiming().Shutdown();
    system.GetCPU().Shutdown();
    system.GetMemory().Shutdown();
  }

  void SetUp() override
  {
    dir = File::CreateTempDir();
    ASSERT_FALSE(dir.empty());
    UICommon::SetUserDirectory(dir);
    Config::Init();
    SConfig::Init();
    Core::DeclareAsCPUThread();
    system.SetIsWii(true);
    Boot();
    live = std::make_unique<Live>();
    previous = s_live.exchange(live.get());
  }

  void TearDown() override
  {
    Shutdown();
    s_live = previous;
    live.reset();
    SelectExit::Stop();  // It outlives the match that began it, and the next test's first frames.
    system.SetIsWii(was_wii);
    Core::UndeclareAsCPUThread();
    SConfig::Shutdown();
    Config::Shutdown();
    File::DeleteDirRecursively(dir);
  }

  omc0_config ConfigForPeer(bool host)
  {
    omc0_config c{};
    c.host = host;
    c.secret = "local fixture";
    c.secret_len = 13;
    c.profile = "test@0";
    c.build = "test";
    c.name = "fixture";
    c.input_bytes = OMC_BPP0_PAD_BYTES;
    c.hash_every = 60;
    c.frame_us = FRAME_US;
    c.max_prediction = MAX_PREDICTION;
    c.ctx = this;
    c.send = [](void* ctx, const void* data, size_t size) {
      const auto* p = static_cast<const char*>(data);
      if (size >= 32 && p[5] == 34)
        static_cast<LiveTest*>(ctx)->reason.assign(p + 24, size - 32);
    };
    return c;
  }

  void Open()
  {
    live->m_host = false;
    auto c = ConfigForPeer(false);
    live->m_session.reset(omc0_session_new(&c));
    ASSERT_TRUE(live->m_session);
    live->m_udp.reset(omc0_udp_open(0));
    ASSERT_TRUE(live->m_udp);
    live->m_offered = true;
    live->m_restart = false;
  }

  // A fresh session in the same game. The early proposal locks in a character, but both
  // players still have to finish the stage screen once the other proposal comes.
  void PickEnd(const char* why, bool mine, bool theirs, bool retry, bool queued = true,
               std::string_view expected = {})
  {
    SCOPED_TRACE(why);
    JoinPanel::Close();
    const Common::ScopeGuard close([] { JoinPanel::Close(); });
    Open();
    live->m_connected = true;
    live->m_queued = queued;
    live->m_picked.ready = live->m_early = mine;
    live->m_their_picks.ready = theirs;
    live->OnEvent({.type = OMC0_LEFT, .text = why});
    ASSERT_TRUE(live->m_closed);
    EXPECT_EQ(live->m_end.requeue, retry);
    EXPECT_FALSE(live->m_end.receipt);
    ASSERT_TRUE(live->m_over_us);
    *live->m_over_us -= LINGER_US;
    live->Menu(system, false);
    EXPECT_TRUE(live->Offline());
    const auto line = JoinPanel::MessageForTests();
    EXPECT_EQ(line.ends_with("Searching again..."), retry) << line;
    if (!expected.empty())
      EXPECT_EQ(line, expected);
    if (queued && !retry)
      EXPECT_EQ(line, "Search stopped: two picks timed out");
    else
      EXPECT_FALSE(line.starts_with("Search stopped"));
  }

  // Their game's "picks" with only their pick missing: it names them, and clears our count.
  void CheckTheirLatePick()
  {
    const std::string theirs = "Fleet 40 didn't finish picking in time. Searching again...";
    const std::string ours = "Fleet 40 stopped waiting for your pick. Searching again...";
    const auto end = [&](bool mine, u16 my_stage, bool their, u16 their_stage, const std::string& line) {
      live->m_their_name = "Fleet 40";
      live->m_picked.stage = my_stage;
      live->m_their_picks.stage = their_stage;
      PickEnd("picks", mine, their, true, true, line);
    };
    constexpr u16 STAGE = 0x01;
    // Our fighter in, theirs not: any number of them in a row.
    for (int i = 0; i < 3; ++i)
      end(true, NO_STAGE, false, NO_STAGE, theirs);
    // One of ours, then theirs, then one of ours: never two in a row.
    end(false, NO_STAGE, true, NO_STAGE, ours);
    end(true, NO_STAGE, false, NO_STAGE, theirs);
    end(false, NO_STAGE, true, NO_STAGE, ours);
    // Both fighters in and our stage chosen, theirs not.
    end(true, STAGE, true, NO_STAGE, theirs);
    // Both fighters in, the stage still ours to choose: that is our miss, and the second one stops.
    end(true, NO_STAGE, true, NO_STAGE, ours);
    live->m_picked.stage = live->m_their_picks.stage = NO_STAGE;
    PickEnd("picks", true, true, false);
  }

  void FindAgain()
  {
    JoinPanel::ChooseForTests(JoinPanel::Choice::Find);
    live->Menu(system, false);
  }

  // Time sync v2: Live's own PaceTimeSync2 on a port whose session clock the test sets.
  struct TestClock
  {
    std::uint64_t us = 0;
    static std::uint64_t Read(const void* self) { return static_cast<const TestClock*>(self)->us; }
  };

  // Drive two real OMC0 sessions over in-memory links. The input changes every
  // frame and arrives a tick after control packets, even on the proposed final frame.
  void PlayToTestEnd(const char* host, const char* guest, u32 expected, bool mismatch = false,
                     bool fail_audit = false, bool no_pause = false)
  {
    using namespace Common::Log;
    struct BaseLayer final : Config::ConfigLayerLoader
    {
      BaseLayer() : ConfigLayerLoader(Config::LayerType::Base) {}
      void Load(Config::Layer*) override {}
      void Save(Config::Layer*) override {}
    };
    struct Capture final : LogListener
    {
      std::array<std::string, 2> lines;
      size_t seat = 0;
      void Log(LogLevel, const char* text) override
      {
        // The audit worker logs independently of the two simulated CPU seats.
        if (Core::IsCPUThread())
          lines[seat] += text;
      }
    };
    Config::AddLayer(std::make_unique<BaseLayer>());
    LogManager::Init();
    const Common::ScopeGuard shutdown([] { LogManager::Shutdown(); });
    auto& logs = *LogManager::GetInstance();
    auto capture = std::make_unique<Capture>();
    auto* const output = capture.get();
    logs.RegisterListener(LogListener::LOG_WINDOW_LISTENER, std::move(capture));
    logs.EnableListener(LogListener::LOG_WINDOW_LISTENER, true);
    logs.EnableListener(LogListener::CONSOLE_LISTENER, false);
    logs.SetEnable(LogType::ROLLBACK, true);

    struct Link
    {
      Link* peer;
      std::deque<std::vector<u8>> packets, inputs;
      bool farewell = false;
    };
    Link links[2]{};
    TestClock clock;
    const TeamBattleRam ram(system);
    ram.First(1, 1);
    const ScopedEnv mark("ORCA_TEST_COMMANDS", "1"), delay("OMC_DELAY", "0");
    const ScopedEnv mode("OMC_MODE", no_pause ? "unranked" : "");
    constexpr u32 natural_end = 310;
    const bool early = expected < natural_end;
    // Construct both seats with the harness mark so each keeps its explicit output path.
    auto first = std::make_unique<Live>();
    auto other = std::make_unique<Live>();
    Live* seats[] = {first.get(), other.get()};
    const Common::ScopeGuard close([&] {
      for (auto* seat : seats)
        if (seat->m_session)
          seat->AppQuit();
    });
    for (size_t i = 0; i < 2; ++i)
    {
      Live& seat = *seats[i];
      const ScopedEnv end("ORCA_TEST_END_AT_FRAME", i ? guest : host);
      auto c = ConfigForPeer(i == 0);
      if (no_pause)
        c.build = "BO 0.2.64";
      c.first_frame = OMC_BPP0_START_FRAME;
      c.hash_every = OMC_BPP0_EVERY;
      c.timesync2 = seat.m_timesync2 = true;
      c.test_end_frame = seat.m_test_end_frame = TestEndFrame();
      // Exercise the real local receipt path for test finishes. Keep normal games offline.
      if (early)
      {
        omc_key player{};
        ASSERT_EQ(omc_key_new(&player), 0);
        c.unix_time = static_cast<u64>(std::time(nullptr));
        seat.m_me = Signing::Guest(player, c.profile, c.unix_time);
        ASSERT_TRUE(seat.m_me);
        c.me = seat.m_me.get();
        seat.m_out = fmt::format("{}/seat{}", dir, i);
      }
      links[i].peer = &links[1 - i];
      c.ctx = &seat;
      c.send = Live::SendPacket;
      seat.m_link.ctx = &links[i];
      seat.m_link.send = [](void* ctx, const void* data, size_t n) {
        auto& link = *static_cast<Link*>(ctx);
        const auto* bytes = static_cast<const u8*>(data);
        link.farewell |= n > 5 && bytes[5] == 34;  // LEAVE
        auto& queue = n > 5 && bytes[5] == 32 ? link.peer->inputs : link.peer->packets;
        queue.emplace_back(bytes, bytes + n);
      };
      seat.m_link.read = [](void* ctx, u8* data, u32) -> size_t {
        auto& packets = static_cast<Link*>(ctx)->packets;
        if (packets.empty())
          return 0;
        const size_t n = packets.front().size();
        std::memcpy(data, packets.front().data(), n);
        packets.pop_front();
        return n;
      };
      seat.m_link.done = [](void*) {};
      seat.m_clock = {&TestClock::Read, &clock};
      seat.m_host = i == 0;
      seat.m_setup.ports[2].state = seat.m_setup.ports[3].state = 3;
      seat.m_session.reset(omc0_session_new(&c));
      ASSERT_TRUE(seat.m_session);
      const Fingerprint fp{};
      ASSERT_EQ(omc0_offer_mode(seat.m_session.get(), MODE, fp.data()), 0);
      seat.m_offered = true;
      seat.m_port = std::make_unique<Rollback::RingPort>(system, MAX_PREDICTION, false);
    }

    // Both local seats share the test profile. Fail the warm read during play and observe
    // when the CPU releases the same callback that normally schedules the host stop.
    std::atomic<bool> release = false;
    std::atomic<bool> refused = false;
    std::shared_ptr<Orca::BootAudit::Audit> audit;
    const Common::ScopeGuard clear_profile([&] {
      if (audit)
        Orca::SetActiveProfile(std::nullopt);
    });
    if (fail_audit)
    {
      const std::string loader = dir + "/loader.dol";
      ASSERT_TRUE(File::WriteStringToFile(loader, "loader"));
      const std::vector<Orca::BootAudit::FileToVerify> files{
          {loader, Orca::HashFile(loader), "refused"}};
      using Orca::BootAudit::Audit;
      ASSERT_TRUE(Audit::Start(files, dir + "/cache")->Wait());
      audit = Audit::Start(files, dir + "/cache", [&](const std::string&,
                                                     const std::atomic<bool>& stop) {
        while (!release && !stop)
          std::this_thread::sleep_for(1ms);
        return "different";
      });
      ASSERT_TRUE(audit->CacheHit());
      Orca::Profile profile;
      profile.boot_audit = audit;
      Orca::SetActiveProfile(profile);
      audit->OnFailure([&] { refused = true; });
    }
    std::array<bool, 2> corrected{};
    for (int tick = 1; tick < 600; ++tick)
    {
      clock.us += FRAME_US;
      for (auto* seat : seats)
        seat->ReceivePackets(0);
      for (auto& link : links)
        link.packets.swap(link.inputs);
      for (size_t i = 0; i < 2; ++i)
      {
        output->seat = i;
        Live& seat = *seats[i];
        if (seat.m_over_us)
        {
          if (early && !seat.Finished())
            seat.Idle(system, ram.G(), true);
          continue;
        }
        auto* session = seat.m_session.get();
        if (seat.m_started)
        {
          std::array<u8, OMC_BPP0_PAD_BYTES> pad{};
          pad[0] = static_cast<u8>(tick);
          ASSERT_EQ(omc0_add_input(session, static_cast<int>(i), pad.data()), 0);
        }
        for (const auto& e : seat.Update(clock.us))
        {
          switch (e.type)
          {
          case OMC0_CONNECTED:
            seat.OnEvent(e);
            if (seat.m_host)
              ASSERT_EQ(omc0_setup(session, "test", 4, 1, 2), 0);
            break;
          case OMC0_SETUP:
            if (!seat.m_host)
              break;
            ASSERT_EQ(omc0_barrier(session, e.data, e.len), 0);
            [[fallthrough]];
          case OMC0_BARRIER:
            seat.BeginCountdown();  // Leave Waiting as a real setup does, so MatchOver signs.
            ASSERT_EQ(omc0_ready(session, 7), 0);
            break;
          case OMC0_ADVANCE:
            ASSERT_LE(e.frame, expected);
            corrected[i] |= e.frame == expected && e.rolling_back;
            ram.Frame(e.frame, {4, 3, 0, 0}, 2000 - e.frame, e.frame == natural_end);
            ram.Damage(0, e.inputs[0]);
            ram.Damage(1, e.inputs[OMC_BPP0_PAD_BYTES]);
            seat.m_ran = e.frame;
            seat.FrameRan(ram.G());
            seat.m_ran.reset();
            break;
          case OMC0_DESYNC:
          case OMC0_LEFT:
          case OMC0_REJECTED:
            FAIL() << "unexpected session event " << e.type << " at " << e.frame;
          default:
            seat.OnEvent(e);
            break;
          }
        }
      }
      if (audit && !release && seats[0]->m_started && seats[1]->m_started)
      {
        release = true;
        ASSERT_FALSE(audit->Wait());
        EXPECT_FALSE(audit->OnlineAllowed());
        EXPECT_FALSE(refused);
      }
      if (early ? seats[0]->Finished() && seats[1]->Finished() :
                  seats[0]->m_over_us && seats[1]->m_over_us)
        break;
    }
    for (size_t i = 0; i < 2; ++i)
    {
      SCOPED_TRACE(i);
      auto& seat = *seats[i];
      ASSERT_TRUE(seat.m_result_agreed);
      EXPECT_EQ(seat.Finished(), early);
      EXPECT_TRUE(corrected[i]);
      omc0_stats stats{};
      omc0_get_stats(seat.m_session.get(), &stats);
      EXPECT_EQ(stats.frame, expected + 1);
      EXPECT_GT(stats.confirmed, expected);
      EXPECT_EQ(stats.wrong_frames, 0u);
      EXPECT_EQ(stats.checks_equal, 7u);  // 120, 150, ... 300
      omc_result result{};
      const auto* record = omc0_session_record(seat.m_session.get());
      u32 frame = 0;
      u64 hash = 0;
      ASSERT_EQ(omc_record_hash_at(record, 6, &frame, &hash), 0);
      EXPECT_EQ(frame, 300u);
      ASSERT_EQ(omc_record_result(record, &result), 0);
      EXPECT_EQ(result.final_frame, expected);
      // The rule played, in the host's own recording and the guest's, cut before a quit too.
      const char* rule = no_pause ? "1" : "0";
      EXPECT_STREQ(omc_record_get(record, "no_pause"), rule);
      const auto cut = Live::BeforeQuit(record, 200);
      EXPECT_STREQ(omc_record_get(cut.get(), "no_pause"), rule);
      if (early)
      {
        const RecordPtr file(Records::Load(seat.m_out));
        ASSERT_TRUE(file);
        EXPECT_STREQ(omc_record_get(file.get(), "no_pause"), rule);
      }
      const auto& text = output->lines[i];
      const char* suppressed = "omc: test end: result not reported (test)";
      EXPECT_EQ(text.find(suppressed) != std::string::npos, early);
      EXPECT_EQ(text.find(suppressed), text.rfind(suppressed));
      std::vector<std::string_view> calls;
      const std::array<u8, 2> bytes{7, 42};
      const auto record_call = [&](std::string_view name, std::span<const u8> data) {
        EXPECT_TRUE(std::ranges::equal(data, bytes));
        calls.push_back(name);
      };
      seat.ReportReceipt(bytes, [&](auto data) { record_call("result", data); },
                         [&](auto data) { record_call("matchmaker", data); },
                         [&](auto data) { record_call("publish", data); });
      if (early)
        EXPECT_TRUE(calls.empty());
      else
        EXPECT_EQ(calls, (std::vector<std::string_view>{"result", "matchmaker", "publish"}));
      EXPECT_EQ(text.find("early end disabled") != std::string::npos, mismatch);
      EXPECT_EQ(text.find("omc: test end at frame") != std::string::npos, early);
      if (early)
      {
        std::string saved;
        ASSERT_TRUE(File::ReadFileToString(seat.m_out + ".receipt", saved));
        size_t size = 0;
        const void* receipt = omc0_session_receipt(seat.m_session.get(), &size);
        ASSERT_NE(receipt, nullptr);
        ASSERT_EQ(saved.size(), size);
        EXPECT_EQ(std::memcmp(saved.data(), receipt, size), 0);
        const auto line = fmt::format("omc: test end at frame {} (confirmed)", expected);
        EXPECT_NE(text.find(line), std::string::npos);
        EXPECT_EQ(text.find(line), text.rfind(line));
        for (const auto* summary : {"omc: checkpoints: 7 compared, 7 equal", "omc: catch-up:",
                                    "whole-frame waits", "omc: time sync v2:", "omc: suggest:",
                                    "omc: Diag for this match"})
          EXPECT_NE(text.find(summary), std::string::npos) << summary;
      }
      EXPECT_FALSE(links[i].farewell);
      if (audit && i == 0)
      {
        ASSERT_TRUE(release);
        EXPECT_FALSE(refused);
        clock.us += LINGER_US;
        seat.Idle(system, ram.G(), true);
        EXPECT_TRUE(refused);
        EXPECT_FALSE(seat.Prepare(system, ram.G(), 0));
        EXPECT_TRUE(seat.m_over_us);
      }
      seat.AppQuit();
      EXPECT_TRUE(links[i].farewell);
    }
  }

  Rollback::RingPort& UseTestClock(TestClock& clock)
  {
    live->m_port = std::make_unique<Rollback::RingPort>(
        system, MAX_PREDICTION, false, Rollback::SessionClock{&TestClock::Read, &clock, FRAME_US});
    live->m_ts2 = {};
    return *live->m_port;
  }
  void PaceTimeSync2(const omc0_timesync2& ts) { live->PaceTimeSync2(ts); }

  // The page's queue pick at a menu boundary (Live::TakePagePick), the game on its menus or not.
  Orca::UX::PagePick::Outcome TakePagePick(bool menus)
  {
    live->m_reached_menus = menus;
    return live->TakePagePick(Guest(system));
  }
  bool PagePickBusy() const { return live->PagePickBusy(); }
  // The game's Online -> Casual (FindFromMenu) asked for, and not taken by Menu yet.
  bool FindAsked() const { return live->m_find_menu; }
  void CheckTeamSearchPick(u8 port, bool picked)
  {
    const MenuRam ram(system);
    ram.Show("scSelctCharacter", "sqVsMelee");
    const Common::ScopeGuard cleanup([] { SecondSeat::SetSearchPick(std::nullopt); });
    const SecondSeat::Choice choice{7, 3};
    SecondSeat::SetSearchPick(picked ? std::optional(choice) : std::nullopt);
    SecondSeat::TeamSelect select(TeamLineup({0, 0, 1, 1}, port));
    ram.Fighter(false, port, 7, 0);  // Same fighter, wrong costume on the assigned port.
    bool lifted = false;
    for (int frame = 0; frame < 90; ++frame)
    {
      const auto pads = select.Frame(ram.G(), {}, false);
      if (!picked)
        ASSERT_FALSE(pads[port]);
      if (pads[port])
      {
        EXPECT_FALSE(pads[port]->button & PAD_BUTTON_START);
        lifted |= (pads[port]->button & PAD_BUTTON_B) != 0;
      }
    }
    EXPECT_EQ(lifted, picked);
    if (picked)
    {
      ram.Fighter(true, port);
      select.Frame(ram.G(), {}, false);
      ram.Fighter(false, port);
      for (int frame = 0; frame < 60; ++frame)
        select.Frame(ram.G(), {}, false);
      EXPECT_TRUE(SecondSeat::MatchesPick(ReadSelectPanel(ram.G(), port), choice));
      EXPECT_FALSE(select.Frame(ram.G(), {}, false)[port]);  // The player can change it again.
    }
  }

  // The game's two hands on a Versus select, as they stay between opponents.
  struct TwoHands
  {
    using Choice = SecondSeat::Choice;
    struct Hand
    {
      Choice token;
      bool in_hand = true, flying = false;
      float x = -2, y = -18;
      u16 held = 0;
    };
    const MenuRam& ram;
    std::array<Hand, 2> hands{};
    std::optional<Choice> started;  // the token START went in with
    bool hover_reserves = false;  // A lifted hand can still be over the previous costume.
    u32 hover_costume = 0;        // what a panel shows with its hand over a fighter
    u32 square = 0x08;            // one more square a hand can be over
    std::optional<int> stuck;     // this port's panel takes nothing from its controller
    u32 pushes = 0;               // frames that pushed its hand
    bool unreadable = false;      // P1's panel isn't there though the select is
    bool returns = false;         // Live's ReturnToP1, once the other player is gone

    void Put(int port, Choice token) { hands[port] = {token, false}; }
    void Lift(int port) { hands[port] = {}; }
    // The player's own A puts it down, on the port their controller drives now.
    void Pick(int port, Choice token)
    {
      PressA();
      Put(port, token);
    }
    static void PressA()
    {
      SecondSeat::OwnInput({});
      SecondSeat::OwnInput(GCPadStatus{.button = PAD_BUTTON_A});
    }
    void Show() const
    {
      for (u8 port = 0; port < 2; ++port)
      {
        const Hand& hand = hands[port];
        ram.Fighter(hand.in_hand, port, hand.token.slot, hand.token.costume);
        const u32 area = 0x80E14000 + 0x1000 * port, at = area + 0x800;
        ram.G().Set8(area + 0x1F9, hand.flying);
        ram.G().Set32(area + 0x1A8, at);
        ram.G().Set32(at + 0x80, !hand.in_hand ? 2 : hand.token.slot == SecondSeat::NO_CHARACTER ? 0 : 7);
        ram.G().Set32(at + 0x90, std::bit_cast<u32>(hand.x));
        ram.G().Set32(at + 0x94, std::bit_cast<u32>(hand.y));
      }
      if (unreadable)
        ram.G().Set32(0x80E13000 + 0x44, 0);
    }
    bool Taken(int port, Choice token) const
    {
      return (hover_reserves || !hands[1 - port].in_hand) && hands[1 - port].token == token;
    }
    void Press(int port, const GCPadStatus& pad)
    {
      if (stuck == port)
      {
        pushes += hands[port].in_hand && pad.stickX != GCPadStatus::MAIN_STICK_CENTER_X;
        return;
      }
      Hand& hand = hands[port];
      const u16 pressed = pad.button & ~std::exchange(hand.held, pad.button);
      const auto costume = [&](u32 from) {
        for (hand.token.costume = from % 16; Taken(port, hand.token);)
          hand.token.costume = (hand.token.costume + 1) % 16;
      };
      if (!hand.in_hand)
      {
        if (pressed & PAD_BUTTON_B)
          Lift(port);
        else if (pressed & PAD_BUTTON_X)
          costume(hand.token.costume + 1);
        return;
      }
      hand.x += (pad.stickX - GCPadStatus::MAIN_STICK_CENTER_X) / 127.0f * 0.6f;
      hand.y += (pad.stickY - GCPadStatus::MAIN_STICK_CENTER_Y) / 127.0f * 0.6f;
      hand.token = {};
      for (const u32 slot : {0x07u, 0x08u, 0x11u, 0x12u, square})
      {
        const auto at = SecondSeat::SquarePlace(slot).value();
        if (std::abs(hand.x - at.first) < 1.5f && std::abs(hand.y - at.second) < 1.4f)
          hand.token = {slot, hover_costume};
      }
      if ((pressed & PAD_BUTTON_A) && hand.token.slot != SecondSeat::NO_CHARACTER)
      {
        hand.in_hand = false;
        costume(0);
      }
    }
    void Play(int frames, bool connected, bool host = true)
    {
      for (int i = 0; i < frames && !started; ++i)
      {
        Show();
        if (returns && !connected)
          SecondSeat::ReturnToP1(ram.G());
        SecondSeat::Frame(ram.G(), connected, true, SecondSeat::SelectPorts(host), {});
        const int own = SecondSeat::LocalPort();
        SecondSeat::OwnInput({});
        const GCPadStatus pad = SecondSeat::OwnDrives() ? SecondSeat::OwnPad({}) : GCPadStatus{};
        if (connected && (pad.button & PAD_BUTTON_START))
          started = hands[own].in_hand ? Choice{} : hands[own].token;
        Press(own, pad);
        const auto other = SecondSeat::Pad(1 - own);
        if (connected || other)
          Press(1 - own, other.value_or(GCPadStatus{}));
      }
    }
    void Reopen(bool connected, bool host = true)
    {
      ram.Show("muMenuMain", "sqMenuMain");
      Play(3, connected, host);
      ram.Show("scSelctCharacter", "sqVsMelee");
    }
    // Out of the select as Live does it once a match closed there (Close) or the next one came
    // (BeginEntry): Orca holds B on P1, whoever's token lies there. As the select closes, that
    // token shows as down once more (r162's log).
    void WayOut()
    {
      const Hand lying = hands[0];
      SelectExit::Start();
      const auto frame = [&] {
        Show();
        SelectExit::Frame(ram.G());
        SecondSeat::Frame(ram.G(), false, true, SecondSeat::SelectPorts(true), {});
        Press(0, SelectExit::Pad(0).value_or(GCPadStatus{}));
      };
      for (int i = 0; i < 40; ++i)
        frame();
      EXPECT_TRUE(hands[0].in_hand);
      hands[0] = lying;
      hands[0].flying = false;
      hands[0].held = PAD_BUTTON_B;
      for (int i = 0; i < 3; ++i)
        frame();
      ram.Show("muMenuMain", "sqMenuMain");
      frame();
      EXPECT_FALSE(SelectExit::Active());
      hands[0].held = 0;
    }
    // A match from the select to its results and back, both cards as they were.
    void Match(bool host, bool back)
    {
      Scene("scSelStage", true, host);
      Scene("scVsResult", true, host);
      if (back)
      {
        ram.Show("scSelctCharacter", "sqVsMelee");
        Play(40, true, host);
      }
    }
    void Scene(const char* name, bool connected, bool host)
    {
      ram.Show(name, "sqVsMelee");
      Play(5, connected, host);
    }
  };

  void CheckCostumeOnSwap()
  {
    using Choice = SecondSeat::Choice;
    const MenuRam ram(system);
    const Common::ScopeGuard cleanup([] { SecondSeat::ClearSteering(); });
    constexpr Choice own{0x08, 0};
    for (const int old : {0, 1})
    {
      for (const Choice other : {Choice{0x12, 0}, Choice{0x08, 4}})
      {
        for (const bool finished : {false, true})
        {
          SCOPED_TRACE(fmt::format("from P{}, other {:#x}, finished {}", old + 1, other.slot,
                                   finished));
          TwoHands game{ram};
          ASSERT_NO_FATAL_FAILURE(FirstOpponent(game, old == 0, own, other));
          if (finished)
          {
            game.Match(old == 0, true);  // A normal rematch leaves the two tokens alone.
            EXPECT_EQ(game.hands[old].token, own);
            EXPECT_EQ(game.hands[1 - old].token, other);
          }
          game.WayOut();
          game.Reopen(true, old != 0);
          // The old token is up, but the hand has not moved away. No input or new preview.
          const auto at = SecondSeat::SquarePlace(own.slot).value();
          game.hands[old] = {own, true, false, at.first, at.second};
          game.hover_reserves = true;
          game.Play(120, true, old != 0);
          EXPECT_FALSE(SecondSeat::OwnRestoring());
          EXPECT_FALSE(game.hands[1 - old].in_hand);
          EXPECT_EQ(game.hands[1 - old].token, own);
        }
      }
    }
  }

  // A square of the middle column, where the old hand's own side changes as it crosses. Only a token
  // that really lies there with the wanted costume keeps it from the player.
  void CheckCostumeOnAMiddleSquare()
  {
    using Choice = SecondSeat::Choice;
    enum class Other
    {
      Hovers,          // over the square, and holds no costume
      HoversReserves,  // over the square, and holds the wanted one until it is clear
      NeverMoves,      // hovers and takes no input
      Holds,           // lies there with the wanted costume and stays
    };
    const MenuRam ram(system);
    const Common::ScopeGuard cleanup([] { SecondSeat::ClearSteering(); });
    for (const u32 square : {0x05u, 0x2cu})
    {
      for (const u32 wanted : {1u, 2u})
      {
        for (const Other other :
             {Other::Hovers, Other::HoversReserves, Other::NeverMoves, Other::Holds})
        {
          for (const int old : {0, 1})
          {
            SCOPED_TRACE(fmt::format("square {:#x}, wanted {}, other {}, from P{}", square, wanted,
                                     static_cast<int>(other), old + 1));
            const Choice own{square, wanted};
            TwoHands game{ram};
            game.square = square;
            ASSERT_NO_FATAL_FAILURE(FirstOpponent(game, old == 0, own, Choice{0x12, 0}));
            game.WayOut();
            game.Reopen(true, old != 0);
            const auto at = SecondSeat::SquarePlace(square).value();
            game.hands[old] = {own, other != Other::Holds, false, at.first, at.second};
            game.hover_reserves = other == Other::HoversReserves;
            game.hover_costume = game.hover_reserves ? wanted : 0;
            if (other == Other::NeverMoves || other == Other::Holds)
              game.stuck = old;
            game.Play(200, true, old != 0);
            EXPECT_FALSE(SecondSeat::OwnRestoring());
            EXPECT_FALSE(game.hands[1 - old].in_hand);
            // Held for good: the nearest free one, not a turn through all of them.
            EXPECT_EQ(game.hands[1 - old].token,
                      (Choice{square, other == Other::Holds ? wanted - 1 : wanted}));
            EXPECT_LE(game.pushes, 60u);
            if (!game.stuck)
            {
              EXPECT_NE(game.hands[old].token.slot, square);
            }
          }
        }
      }
    }
  }

  // Every way from one pairing into the next.
  enum class Between
  {
    MatchFinished,
    LeftOnFighters,
    LeftOnStages,
    LeftOnResults,
    StartTimedOut,  // r162: "stopped waiting for your pick", then found again by itself
    StageTimedOut,
    ThreeMinutes,  // P1's token still on its way as the link closes
    SearchCancelled,
    RematchRefused,
  };
  static constexpr std::array<const char*, 9> BETWEEN{
      "match finished",  "left on the fighters", "left on the stages",
      "left on results", "START timed out",      "stage timed out",
      "three minutes",   "search cancelled",     "rematch refused"};

  // Whatever ended the last pairing, wherever the next one seats this player: they play the fighter
  // they put down themselves, and START never goes in with another.
  void CheckOwnFighterAfter(Between between)
  {
    using Choice = SecondSeat::Choice;
    const MenuRam ram(system);
    const Common::ScopeGuard cleanup([&] {
      live->m_search_start.reset();
      SelectExit::Stop();
      SecondSeat::ClearSteering();
      JoinPanel::Close();
    });
    constexpr Choice OWN{0x08, 3}, OTHER{0x12, 0}, SAME_FIGHTER{0x08, 5}, NEXT{0x11, 2}, NEW{0x07, 1};
    for (int run = 0; run < 16; ++run)
    {
      const bool first = run & 1, second = run & 2, by_hand = run & 4, same = run & 8;
      const Choice other = same ? SAME_FIGHTER : OTHER;
      SCOPED_TRACE(fmt::format("{}: P{} then P{}, against {:#x}/{}{}",
                               BETWEEN[static_cast<int>(between)], first ? 1 : 2, second ? 1 : 2,
                               other.slot, other.costume, by_hand ? ", changed by hand" : ""));
      TwoHands game{ram};
      ASSERT_NO_FATAL_FAILURE(FirstOpponent(game, first, OWN, other));
      switch (between)
      {
      case Between::MatchFinished:
        game.Match(first, true);
        game.Play(40, false);
        FindAgain();
        game.WayOut();
        break;
      case Between::LeftOnFighters:
      case Between::StartTimedOut:
        game.WayOut();
        break;
      case Between::LeftOnStages:
      case Between::StageTimedOut:
        game.Scene("scSelStage", true, first);
        SelectExit::Start();
        game.Scene("scSelStage", false, first);
        ram.Show("scSelctCharacter", "sqVsMelee");
        game.Play(30, false);
        game.WayOut();
        break;
      case Between::LeftOnResults:
        game.Match(first, false);
        game.Scene("scVsResult", false, first);
        ram.Show("scSelctCharacter", "sqVsMelee");
        game.Play(40, false);
        game.WayOut();
        break;
      case Between::ThreeMinutes:
        game.hands[0].flying = true;
        game.Play(10, false);
        game.hands[0].flying = false;
        game.Play(30, false);
        game.WayOut();
        break;
      case Between::SearchCancelled:
        game.Play(40, false);
        FindAgain();
        JoinPanel::ChooseForTests(JoinPanel::Choice::Cancel);
        live->Menu(system, false);
        FindAgain();
        game.WayOut();
        break;
      case Between::RematchRefused:
        game.Match(first, true);
        game.WayOut();
        break;
      }
      if (by_hand)
      {
        JoinPanel::Close();
        live->m_search_start.reset();
        game.Reopen(false);
        game.Play(30, false);
        game.Lift(0);
        game.Play(10, false);
        game.Pick(0, NEW);
        game.Play(5, false);
        game.WayOut();
      }
      const Choice own = by_hand ? NEW : OWN;
      const auto started = NextOpponent(game, second, NEXT);
      if (started)
        EXPECT_EQ(*started, own);
      EXPECT_EQ(game.hands[second ? 0 : 1].token, own);
      EXPECT_FALSE(game.hands[second ? 0 : 1].in_hand);
      EXPECT_FALSE(SecondSeat::OwnRestoring());
      EXPECT_FALSE(SecondSeat::OwnWrong());
    }
  }

  // From a set's second game on both hands rest on their plates with the fighters down, and one A
  // there would make this player a CPU (SecondSeat::PlateGuard). Through the game's own read of the
  // pad.
  void CheckAMakesNoCpu()
  {
    using namespace Orca::UX;
    constexpr u32 PLATE = Rules::CSS_BUTTON_PLAYER_TYPE, NAME = Rules::CSS_BUTTON_NAME;
    constexpr u32 BUTTON = Rules::CSS_HAND_BUTTON, GRID = Rules::CSS_HAND_GRID;
    const bool gate = ControlReference::GetInputGate();
    const MenuRam ram(system);
    const auto& g = ram.G();
    const Common::ScopeGuard cleanup([gate] {
      JoinPanel::Close();
      StopControllerStream();
      Omc::Hooks::EnableForTests(false);
      ControlReference::SetInputGate(gate);
      SecondSeat::ClearSteering();
    });
    Omc::Hooks::EnableForTests(true);
    StopControllerStream();
    ControlReference::SetInputGate(true);
    JoinPanel::Close();
    SelectExit::Stop();
    DialogInput::ResetForTest();
    Snapshot pad{.session = "plates", .held = true, .pads = {{.seat = 0}}};
    const auto area = [](u32 port) { return 0x80E14000 + 0x1000 * port; };
    for (const bool host : {true, false})
    {
      const SecondSeat::Ports ports = SecondSeat::SelectPorts(host);
      const u8 own = ports.own, other = ports.other;
      SecondSeat::ClearSteering();
      SecondSeat::ForgetPickForTests();
      ram.Show("scSelctCharacter", "sqVsMelee");
      for (u8 port = 0; port < 4; ++port)
      {
        ram.Fighter(false, port, 0x08 + port, 0);
        ram.Hand(port, BUTTON, PLATE, -22.5f + 15.0f * port, -19.8f);
        g.Set32(0x80E18000 + 0x100 * port + 0xB0, port);
        g.Set32(area(port) + 0x1B4, port < 2 ? 1 : 0);
        g.Set32(area(port) + 0x200, 0);
      }
      const auto hand = [&](u32 target, u32 button, float y, u32 panel) {
        ram.Hand(own, target, button, -20.0f, y);
        g.Set32(0x80E18000 + 0x100 * own + 0xB0, panel);
      };
      // Frames with A up or down; whether the game got it down in the last one.
      const auto a = [&](bool down, int count = 1, bool connected = true) {
        std::optional<GCPadStatus> read;
        for (int i = 0; i < count; ++i)
        {
          SecondSeat::Frame(g, connected, true, ports, {});
          pad.pads.front().pressed[0] = down;
          ++pad.sequence;
          AcceptAppPads(pad);
          read = Rollback::RawInputOverride(SecondSeat::LocalPort());
        }
        return read && (read->button & PAD_BUTTON_A);
      };
      a(false, 200);  // past everything Orca does as a select opens
      ASSERT_EQ(SecondSeat::LocalPort(), own);
      for (const u32 panel : {u32{own}, u32{other}, 2u, 3u})
      {
        SCOPED_TRACE(fmt::format("P{} on P{}'s plate", own + 1, panel + 1));
        hand(BUTTON, PLATE, -19.8f, panel);
        a(false, 2);
        EXPECT_FALSE(a(true));
        // Held while the hand goes to the grid, it doesn't act there either.
        hand(GRID, 0, 3.0f, 0);
        EXPECT_FALSE(a(true, 5));
        a(false, 2);
        EXPECT_TRUE(a(true));
        a(false, 2);
        // A name button, its open list, and a CPU's plate, which leads back to a player.
        hand(BUTTON, NAME, -19.8f, panel);
        a(false, 2);
        EXPECT_TRUE(a(true));
        a(false, 2);
        hand(BUTTON, 0, -19.8f, panel);
        g.Set32(area(own) + 0x200, 1);
        a(false, 2);
        EXPECT_TRUE(a(true));
        g.Set32(area(own) + 0x200, 0);
        hand(BUTTON, PLATE, -19.8f, panel);
        const u32 kind = g.U32(area(panel) + 0x1B4);
        g.Set32(area(panel) + 0x1B4, 2);
        a(false, 2);
        EXPECT_TRUE(a(true));
        g.Set32(area(panel) + 0x1B4, kind);
        a(false, 2);
      }
      // This player's own empty card opens with it, but one blank for a moment is open already.
      hand(BUTTON, PLATE, -19.8f, own);
      g.Set32(area(own) + 0x1B4, 0);
      a(false);
      EXPECT_FALSE(a(true));
      a(false, 10);
      EXPECT_TRUE(a(true));
      g.Set32(area(own) + 0x1B4, 1);
      a(false, 2);
      // Everything but A goes on over the plate.
      GCPadStatus rest;
      rest.button = PAD_BUTTON_A | PAD_BUTTON_B | PAD_BUTTON_START | PAD_BUTTON_X | PAD_TRIGGER_Z;
      rest.stickY = 255;
      const GCPadStatus kept = SecondSeat::OwnPlates(rest);
      EXPECT_EQ(kept.button, rest.button & ~PAD_BUTTON_A);
      EXPECT_EQ(kept.stickY, rest.stickY);
      SecondSeat::OwnPlates({});
      // Over nothing just above the plates: only a stick that could take the hand onto one counts.
      hand(0, 0, -17.0f, 0);
      SecondSeat::Frame(g, true, true, ports, {});
      EXPECT_TRUE(SecondSeat::OwnPlates(GCPadStatus{.button = PAD_BUTTON_A}).button & PAD_BUTTON_A);
      SecondSeat::OwnPlates({});
      EXPECT_FALSE(SecondSeat::OwnPlates(GCPadStatus{.button = PAD_BUTTON_A, .stickY = 0}).button);
      SecondSeat::OwnPlates({});
      // Without an opponent the plates are the player's: offline Versus keeps its CPUs.
      hand(BUTTON, PLATE, -19.8f, 0);
      SecondSeat::ClearSteering();
      SecondSeat::Frame(g, false, false, ports, {});
      EXPECT_FALSE(SecondSeat::NearPlates());
      EXPECT_TRUE(SecondSeat::OwnPlates(GCPadStatus{.button = PAD_BUTTON_A}).button & PAD_BUTTON_A);
    }
  }

  // A seat left a CPU is the player's again when a pairing begins, with their fighter, and never
  // comes back as one between a set's games.
  void CheckNoCpuComesBack()
  {
    const MenuRam ram(system);
    const auto& g = ram.G();
    constexpr u32 global = 0x80e16000, select = 0x80e17000, records = select + 0xb8;
    g.Set32(0x805A00E0, global);
    g.Set32(global + 0x10, select);
    const Common::ScopeGuard cleanup([&] {
      live->EndEntry();
      SelectExit::Stop();
      SecondSeat::ClearSteering();
      JoinPanel::Close();
    });
    const auto record = [&](u32 port, u8 fighter, u8 state) {
      const u32 at = records + port * PLAYER_SIZE;
      g.Set8(at, fighter);
      g.Set8(at + 1, state);
      g.Set8(at + 5, 3);
      g.Set8(at + 7, 9);
    };
    for (const int first : {-1, 0, 1})  // -1: not seated against anybody yet
    {
      for (const u8 next : {u8{0}, u8{1}})
      {
        SCOPED_TRACE(fmt::format("P{} to P{}", first + 1, next + 1));
        live->m_cards = {};
        WriteSelectedPlayers(g, {});
        if (first >= 0)
          live->m_cards.Prepare(g, static_cast<u8>(first));
        record(0, 0x08, 1);
        record(1, 0x09, 1);
        ram.Show("muMenuMain", "sqMenuMain");
        live->m_online_mode = OnlineMode::Unranked;
        live->m_host = next == 0;
        live->BeginEntry(false);
        live->FoundOpponent(system);
        const u32 local = records + next * PLAYER_SIZE, other = records + (1 - next) * PLAYER_SIZE;
        // P2 at the first pairing: the CPU there was the opponent of a game against it.
        const bool theirs = first >= 0 || next == 0;
        EXPECT_EQ(g.U8(local + 1), theirs ? 0 : 3);
        const u8 fighter = first == 1 ? 0x09 : 0x08;
        EXPECT_EQ(g.U8(local), theirs ? fighter : SecondSeat::NO_CHARACTER);
        if (theirs)
        {
          EXPECT_EQ(g.U8(local + 5), 3);
          EXPECT_EQ(g.U8(local + 7), next);
        }
        EXPECT_EQ(g.U8(other + 1), 3);
        live->EndEntry();
      }
    }
    // Before a match's setup, which keeps these records for the next select.
    for (u32 port = 0; port < 4; ++port)
      record(port, 0x08, 1);
    SeatPlayers(g);
    for (u32 port = 0; port < 4; ++port)
    {
      EXPECT_EQ(g.U8(records + port * PLAYER_SIZE), 0x08);
      EXPECT_EQ(g.U8(records + port * PLAYER_SIZE + 1), port < 2 ? 0 : 1);
      EXPECT_EQ(g.U8(records + port * PLAYER_SIZE + 7), port < 2 ? port : 9);
    }
    record(1, 0x08, 3);  // an empty seat stays empty
    SeatPlayers(g);
    EXPECT_EQ(g.U8(records + PLAYER_SIZE + 1), 3);
  }

  // The same in a group (OMC1), on whichever seat this machine has. Its controller is read through
  // that seat's own guard.
  void CheckAMakesNoCpuInAGroup()
  {
    using namespace Orca::UX;
    constexpr u32 PLATE = Rules::CSS_BUTTON_PLAYER_TYPE, NAME = Rules::CSS_BUTTON_NAME;
    constexpr u32 BUTTON = Rules::CSS_HAND_BUTTON, GRID = Rules::CSS_HAND_GRID;
    const bool gate = ControlReference::GetInputGate();
    const MenuRam ram(system);
    const auto& g = ram.G();
    const Common::ScopeGuard cleanup([gate] {
      JoinPanel::Close();
      StopControllerStream();
      Omc::Hooks::EnableForTests(false);
      ControlReference::SetInputGate(gate);
      SecondSeat::ClearSteering();
    });
    Omc::Hooks::EnableForTests(true);
    StopControllerStream();
    ControlReference::SetInputGate(true);
    JoinPanel::Close();
    SelectExit::Stop();
    DialogInput::ResetForTest();
    SecondSeat::ClearSteering();
    Snapshot pad{.session = "group plates", .held = true, .pads = {{.seat = 0}}};
    const auto area = [](u32 port) { return 0x80E14000 + 0x1000 * port; };
    for (u8 own = 0; own < 4; ++own)
    {
      SCOPED_TRACE(fmt::format("P{}", own + 1));
      SecondSeat::TeamSelect select(TeamLineup({0, 0, 1, 1}, own));
      ram.Show("scSelctCharacter", "sqVsMelee");
      for (u8 port = 0; port < 4; ++port)
      {
        ram.Fighter(false, port, 0x08 + port, 0);
        ram.Hand(port, BUTTON, PLATE, -22.5f + 15.0f * port, -19.8f);
        g.Set32(0x80E18000 + 0x100 * port + 0xB0, port);
        g.Set32(area(port) + 0x200, 0);
      }
      const auto hand = [&](u32 target, u32 button, float y, u32 panel) {
        ram.Hand(own, target, button, -20.0f, y);
        g.Set32(0x80E18000 + 0x100 * own + 0xB0, panel);
      };
      const auto a = [&](bool down, int count = 1) {
        std::optional<GCPadStatus> read;
        for (int i = 0; i < count; ++i)
        {
          pad.pads.front().pressed[0] = down;
          ++pad.sequence;
          AcceptAppPads(pad);
          select.Drive(g, {}, true);
          read = Rollback::RawInputOverride(own);
        }
        EXPECT_TRUE(read);
        return read && (read->button & PAD_BUTTON_A);
      };
      a(false, 10);
      for (u32 panel = 0; panel < 4; ++panel)
      {
        SCOPED_TRACE(fmt::format("on P{}'s plate", panel + 1));
        hand(BUTTON, PLATE, -19.8f, panel);
        a(false, 2);
        EXPECT_FALSE(a(true));
        // Held while the hand goes to the grid, it doesn't act there either.
        hand(GRID, 0, 3.0f, 0);
        EXPECT_FALSE(a(true, 5));
        a(false, 2);
        EXPECT_TRUE(a(true));
        a(false, 2);
        hand(BUTTON, NAME, -19.8f, panel);
        a(false, 2);
        EXPECT_TRUE(a(true));
        a(false, 2);
      }
      // This player's own empty card still opens with it.
      hand(BUTTON, PLATE, -19.8f, own);
      g.Set32(area(own) + 0x1B4, 0);
      a(false, 10);
      EXPECT_TRUE(a(true));
      a(false, 2);
    }
  }

  // A CPU from an offline game doesn't begin a group's select as one (the way there takes it out),
  // and none comes back after a group's match.
  void CheckNoCpuInAGroup()
  {
    const MenuRam ram(system);
    const auto& g = ram.G();
    constexpr u32 global = 0x80e16000, select = 0x80e17000, records = select + 0xb8;
    g.Set32(0x805A00E0, global);
    g.Set32(global + 0x10, select);
    const auto group = Omc::Test::MakeMeshGroup("2+2");
    ASSERT_TRUE(group);
    const Common::ScopeGuard cleanup([&] {
      live->EndEntry();
      live->CloseSession("test done");
      SelectExit::Stop();
      SecondSeat::ClearSteering();
      JoinPanel::Close();
    });
    live->m_mesh = group->TakeFirst();
    ASSERT_TRUE(live->BindMesh());
    const auto seat = [&](u32 port, u8 state) {
      const u32 at = records + port * PLAYER_SIZE;
      g.Set8(at, 0x08 + port);
      g.Set8(at + 1, state);
      g.Set8(at + 7, 9);
    };
    const auto kind = [&](u32 port) { return g.U8(records + port * PLAYER_SIZE + 1); };
    const auto fighter = [&](u32 port) { return g.U8(records + port * PLAYER_SIZE); };

    for (u32 port = 0; port < 4; ++port)
      seat(port, port == 2 ? 0 : 1);  // P3 was a player's
    ram.Show("muMenuMain", "sqMenuMain");
    live->m_online_mode = OnlineMode::PrivateTeams;
    live->BeginEntry(true);
    live->FoundOpponent(system);
    EXPECT_EQ(ram.ExitCode(), 1u);  // on the way to the select
    EXPECT_EQ(kind(0), 0);
    EXPECT_EQ(fighter(0), 0x08);
    EXPECT_EQ(g.U8(records + 7), 0);
    for (const u32 port : {1u, 3u})
    {
      EXPECT_EQ(kind(port), 3) << "port " << port;
      EXPECT_EQ(fighter(port), SecondSeat::NO_CHARACTER) << "port " << port;
    }
    EXPECT_EQ(kind(2), 0);
    EXPECT_EQ(fighter(2), 0x0a);
    live->EndEntry();

    // Before a match's setup every seat of the group, with its fighter, and no other.
    for (u32 port = 0; port < 4; ++port)
      seat(port, 1);
    SeatPlayers(g, 0b1101);
    for (u32 port = 0; port < 4; ++port)
    {
      EXPECT_EQ(kind(port), port == 1 ? 1 : 0) << "port " << port;
      EXPECT_EQ(fighter(port), 0x08 + port) << "port " << port;
    }
  }

  // Friends at this computer in the game's own Versus, through the game's own read of the pads.
  // From the moment something online begins until the main menu, only this player's own pad counts.
  void CheckFriendsAtThisComputer()
  {
    using namespace Orca::UX;
    const bool gate = ControlReference::GetInputGate();
    const MenuRam ram(system);
    const auto& g = ram.G();
    // A started game has this layer. Without it P3 and P4 can't be plugged in.
    struct Session final : Config::ConfigLayerLoader
    {
      Session() : ConfigLayerLoader(Config::LayerType::Netplay) {}
      void Load(Config::Layer*) override {}
      void Save(Config::Layer*) override {}
    };
    Config::AddLayer(std::make_unique<Session>());
    const Common::ScopeGuard cleanup([&] {
      live->EndEntry();
      live->CloseSession("checked");
      live->StopSharingPads();
      JoinPanel::Close();
      SelectExit::Stop();
      StopControllerStream();
      Omc::Hooks::EnableForTests(false);
      ControlReference::SetInputGate(gate);
      SecondSeat::ClearSteering();
      Config::RemoveLayer(Config::LayerType::Netplay);
    });
    Omc::Hooks::EnableForTests(true);
    StopControllerStream();
    ControlReference::SetInputGate(true);
    JoinPanel::Close();
    SelectExit::Stop();
    DialogInput::ResetForTest();
    SecondSeat::ClearSteering();
    ASSERT_TRUE(live->HasMenu());
    live->m_restart = false;
    Snapshot pads{.session = "friends", .held = true};
    for (int i = 0; i < 2; ++i)
      pads.pads.push_back({.index = i, .seat = i});
    // The ports that get D-pad up, which the second seat never presses, when `pad` does: bits.
    const auto presses = [&](int pad, bool boundary = true) {
      u8 out = 0;
      for (const bool down : {true, false})
      {
        std::ranges::find(pads.pads, pad, &StandardPad::index)->pressed[12] = down;
        ++pads.sequence;
        AcceptAppPads(pads);
        live->Idle(system, g, boundary);
        for (int port = 0; port < 4; ++port)
        {
          const auto read = Rollback::RawInputOverride(port);
          out |= (read && (read->button & PAD_BUTTON_UP)) << port;
        }
      }
      return out;
    };
    const auto device = [](int port) { return Config::Get(Config::GetInfoForSIDevice(port)); };
    const auto base = std::array{device(2), device(3)};

    // Two of them. The second one's first press is still the only player's.
    ram.Show("muMenuMain", "sqMenuMain");
    presses(0);
    ram.Show("scSelctCharacter", "sqVsMelee");
    for (int port = 0; port < 4; ++port)
      ram.Fighter(true, port, 7, 0);
    EXPECT_EQ(presses(0), 0b0001);
    presses(1);
    EXPECT_EQ(presses(0), 0b0001);
    EXPECT_EQ(presses(1), 0b0010);
    EXPECT_EQ(device(2), base[0]);
    // In the fight as well, and between frames.
    ram.Show("scMelee", "sqVsMelee");
    EXPECT_EQ(presses(1), 0b0010);
    EXPECT_EQ(presses(1, false), 0b0010);

    // Two more, plugged in later.
    ram.Show("scSelctCharacter", "sqVsMelee");
    for (int i = 2; i < 4; ++i)
      pads.pads.push_back({.index = i, .seat = i});
    presses(2);
    presses(3);
    for (int pad = 0; pad < 4; ++pad)
      EXPECT_EQ(presses(pad), 1 << pad) << "pad " << pad;
    EXPECT_EQ(device(2), SerialInterface::SIDEVICE_GC_CONTROLLER);
    EXPECT_EQ(device(3), SerialInterface::SIDEVICE_GC_CONTROLLER);

    // An opponent. From the first moment, on the select, on the stages and in the match.
    Open();
    const auto alone = [&](const char* where) {
      SCOPED_TRACE(where);
      for (int pad = 1; pad < 4; ++pad)
      {
        EXPECT_FALSE(presses(pad) & 0b1110) << "pad " << pad;
        EXPECT_EQ(SharedPorts(), 0);
      }
      EXPECT_FALSE(SharedPad(1) || SharedPad(2) || SharedPad(3));
      EXPECT_EQ(device(2), base[0]);
      EXPECT_EQ(device(3), base[1]);
    };
    alone("a session");
    live->m_connected = true;
    alone("on the fighters");
    ram.Show("scSelStage", "sqVsMelee");
    alone("on the stages");
    live->CloseSession("they left");
    ASSERT_TRUE(live->Offline());
    live->m_connected = false;
    ram.Show("scVsResult", "sqVsMelee");
    alone("the results after it");
    JoinPanel::Close();

    // The main menu, and friends play on.
    ram.Show("muMenuMain", "sqMenuMain");
    presses(0);
    presses(1);
    ram.Show("scSelctCharacter", "sqVsMelee");
    EXPECT_EQ(presses(0), 0b0001);
    EXPECT_EQ(presses(1), 0b0010);

    // A search, and the fighter screen before one, are this player's alone too.
    live->m_fighter_mode = OnlineMode::Unranked;
    live->ShareLocalPads(g);
    EXPECT_EQ(SharedPorts(), 0);
    live->m_fighter_mode.reset();
    live->m_find = true;
    live->ShareLocalPads(g);
    EXPECT_EQ(SharedPorts(), 0);
    live->m_find = false;
  }

  // A friend's card from a game at this computer is nobody's once a search begins, and this
  // player's own fighter is still P1's.
  void CheckNoFriendsCardGoesOnline()
  {
    const MenuRam ram(system);
    const auto& g = ram.G();
    constexpr u32 global = 0x80e16000, select = 0x80e17000, records = select + 0xb8;
    g.Set32(0x805A00E0, global);
    g.Set32(global + 0x10, select);
    const Common::ScopeGuard cleanup([&] {
      live->StopPicking();
      SelectExit::Stop();
      SecondSeat::ClearSteering();
      JoinPanel::Close();
    });
    const auto seat = [&] {
      for (u32 port = 0; port < 4; ++port)
      {
        g.Set8(records + port * PLAYER_SIZE, 0x08 + port);
        g.Set8(records + port * PLAYER_SIZE + 1, 0);
        g.Set8(records + port * PLAYER_SIZE + 7, port);
      }
    };
    const auto kind = [&](u32 port) { return g.U8(records + port * PLAYER_SIZE + 1); };
    const auto fighter = [&](u32 port) { return g.U8(records + port * PLAYER_SIZE); };
    // Their last online match had them on P2.
    seat();
    live->m_cards.Prepare(g, 1);
    seat();
    live->m_friends_played = true;
    ram.Show("muMenuMain", "sqMenuMain");
    live->BeginFighters(OnlineMode::Unranked);
    live->PickBeforeSearch(system);
    EXPECT_EQ(ram.ExitCode(), 1u);  // on the way to the select
    EXPECT_EQ(kind(0), 0);
    EXPECT_EQ(fighter(0), 0x08);
    for (u32 port = 1; port < 4; ++port)
    {
      EXPECT_EQ(kind(port), 3) << "port " << port;
      EXPECT_EQ(fighter(port), SecondSeat::NO_CHARACTER) << "port " << port;
    }
    EXPECT_FALSE(live->m_friends_played);
  }

  // The player's press by the game's own read of their pad (Rollback::RawInputOverride): it stores
  // the fighter it puts down. One for a panel doesn't, nor a button still held as the panel closes.
  void CheckPlacingThroughThePad()
  {
    using namespace Orca::UX;
    using Choice = SecondSeat::Choice;
    const bool gate = ControlReference::GetInputGate();
    const MenuRam ram(system);
    const Common::ScopeGuard cleanup([gate] {
      JoinPanel::Close();
      StopControllerStream();
      Omc::Hooks::EnableForTests(false);
      ControlReference::SetInputGate(gate);
      SecondSeat::ClearSteering();
    });
    // The game's read goes the way it goes in a match, from the app's pads to the store.
    Omc::Hooks::EnableForTests(true);
    ASSERT_TRUE(Omc::Hooks::Enabled());
    StopControllerStream();  // The first pads in choose the source again.
    ControlReference::SetInputGate(true);
    JoinPanel::Close();
    SelectExit::Stop();
    DialogInput::ResetForTest();
    SecondSeat::ClearSteering();
    Snapshot pad{.session = "fighters", .held = true, .pads = {{.seat = 0}}};
    const auto frames = [&](int count, bool a, bool in_hand, u32 slot) {
      for (int i = 0; i < count; ++i)
      {
        pad.pads.front().pressed[0] = a;
        ++pad.sequence;
        AcceptAppPads(pad);
        Rollback::RawInputOverride(0);
        ram.Fighter(in_hand, 0, slot, 0);
        SecondSeat::Frame(ram.G(), false, false, SecondSeat::SelectPorts(true), {});
      }
    };
    ram.Show("muMenuMain", "sqMenuMain");
    frames(2, false, true, SecondSeat::NO_CHARACTER);
    ram.Show("scSelctCharacter", "sqVsMelee");
    frames(30, false, true, 0x08);
    frames(2, true, true, 0x08);
    frames(2, true, false, 0x08);
    EXPECT_EQ(SecondSeat::OwnToken(ram.G()), (Choice{0x08, 0}));
    frames(2, false, false, 0x08);

    // A on "Find a match", held as the panel goes, while the token goes up and another comes down.
    JoinPanel::WaitForSearch();
    ASSERT_TRUE(TextEntry::PadCaptured());
    frames(2, false, false, 0x08);
    frames(5, true, true, 0x12);
    JoinPanel::Close();
    ASSERT_FALSE(TextEntry::PadCaptured());
    frames(5, true, true, 0x12);
    frames(5, true, false, 0x12);
    EXPECT_FALSE(SecondSeat::OwnToken(ram.G()));

    // Let go, picked up, and put down by the player: theirs. A button counts as let go once it was
    // up for LET_GO of real time (PadKeys::Hide).
    frames(5, false, true, 0x12);
    std::this_thread::sleep_for(TextEntry::LET_GO + 50ms);
    frames(1, false, true, 0x12);
    frames(2, true, true, 0x12);
    frames(2, true, false, 0x12);
    EXPECT_EQ(SecondSeat::OwnToken(ram.G()), (Choice{0x12, 0}));
  }

  // Should an A ever go unseen, the guard asks once more, and the second try counts if the player's
  // stick moved the token there. With their controller at rest no number of tries does.
  void CheckUnseenPressIsNoTrap()
  {
    using Choice = SecondSeat::Choice;
    const MenuRam ram(system);
    const Common::ScopeGuard cleanup([] { SecondSeat::ClearSteering(); });
    JoinPanel::Close();
    constexpr Choice OWN{0x08, 3}, OTHER{0x12, 0}, NEW{0x07, 1};
    for (const bool host : {false, true})
    {
      SCOPED_TRACE(host ? "P1" : "P2");
      const int own = host ? 0 : 1;
      TwoHands game{ram};
      ASSERT_NO_FATAL_FAILURE(FirstOpponent(game, host, OWN, OTHER));
      const auto place = [&](bool moved = true) {
        game.Lift(own);
        game.Play(20, true, host);
        if (moved)
          SecondSeat::OwnInput(GCPadStatus{.stickX = 255});
        game.Put(own, NEW);
        game.Play(400, true, host);
      };
      for (int i = 0; i < 5; ++i)
      {
        place(false);
        EXPECT_EQ(game.hands[own].token, OWN);
        EXPECT_FALSE(SecondSeat::OwnRestoring());
      }
      place();
      EXPECT_EQ(game.hands[own].token, OWN);
      EXPECT_FALSE(SecondSeat::OwnRestoring());
      place();
      EXPECT_EQ(game.hands[own].token, NEW);
      EXPECT_FALSE(SecondSeat::OwnRestoring());
      EXPECT_FALSE(SecondSeat::OwnWrong());
    }
  }

  enum class NoteEnd { Arrives, Timeout, Back, Search, SocketClosed };

  void CheckRankedNoteGrace(NoteEnd end)
  {
    TestClock clock{2'000'000};
    const Common::ScopeGuard cleanup([&] {
      YouGame::SetNoteForTests({});
      live->m_clock = {};
      live->m_find = live->m_find_menu = false;
      live->CloseSession("end of note test");
      ClearSetTurn();
      JoinPanel::Close();
    });
    Open();
    live->m_clock = {&TestClock::Read, &clock};
    live->m_over_us = 1;  // The peer ACK linger ended before Rooms decided.
    live->m_connected = true;
    auto& set = live->m_set;
    ASSERT_TRUE(set.Begin(OnlineMode::Ranked, 1,
                          R"({"id":"00112233445566778899aabbccddeeff","winsRequired":2,"bestOf":3,"expires":5400000})",
                          clock.us));
    omc_receipt receipt{};
    receipt.kind = OMC_COMPLETE;
    receipt.signed_by = 3;
    receipt.count = 1;
    receipt.n_ports = receipt.result.n_ports = 2;
    receipt.ports[1].port = receipt.ports[1].machine = receipt.result.ports[1].port = 1;
    receipt.result.ports[0].placement = 2;
    receipt.result.ports[1].placement = 1;
    ASSERT_TRUE(set.Game(receipt, 1));
    set.Disconnect(true);
    ASSERT_TRUE(set.Disconnected());
    set.Reply(R"({"t":"set-result","id":"00112233445566778899aabbccddeeff","status":"void"})",
              clock.us);
    RankedSetNote note{"00112233445566778899aabbccddeeff", false,
                       RankedSetNote::Reason::None, clock.us};
    YouGame::SetNoteForTests(note);
    const int leaves = YouGame::LeaveCallsForTests();
    JoinPanel::Close();
    clock.us += 50'000;  // The deadline starts on receipt, not this first menu poll.
    live->Menu(system, true);
    ASSERT_TRUE(set.HasSet());
    EXPECT_EQ(YouGame::LeaveCallsForTests(), leaves);
    clock.us += 50'000;
    switch (end)
    {
    case NoteEnd::Arrives:
      note.Read(R"({"t":"set-note","id":"00112233445566778899aabbccddeeff","rated":true,"reason":"left","left":0})");
      YouGame::SetNoteForTests(note);
      break;
    case NoteEnd::Timeout:
      clock.us = note.result_us + 499'999;
      live->Menu(system, true);
      ASSERT_TRUE(set.HasSet());
      ++clock.us;
      break;
    case NoteEnd::Back:
      JoinPanel::ChooseForTests(JoinPanel::Choice::Cancel);
      break;
    case NoteEnd::Search:
      live->m_find_menu = true;
      break;
    case NoteEnd::SocketClosed:
      note.result_us = 0;
      YouGame::SetNoteForTests(note);
      break;
    }
    live->Menu(system, true);
    EXPECT_FALSE(set.HasSet());
    EXPECT_TRUE(live->Offline());
    EXPECT_EQ(YouGame::LeaveCallsForTests(), leaves + 1);
    EXPECT_TRUE(YouGame::TakeSetNote().id.empty());
    EXPECT_EQ(live->m_find_menu.load(), end == NoteEnd::Search);
    EXPECT_EQ(live->m_fighter_mode.has_value(), end != NoteEnd::Search && end != NoteEnd::Back);
    EXPECT_EQ(CurrentSetTurn().kind == SetTurn::Kind::Disconnected, end != NoteEnd::Arrives);
    if (end == NoteEnd::Back)
      EXPECT_EQ(JoinPanel::MessageForTests(), "DISCONNECTED");
  }

  void CheckBackWhileConfirming(bool overlay)
  {
    TestClock clock{2'000'000};
    const Common::ScopeGuard cleanup([&] {
      live->m_clock = {};
      live->CloseSession("end of set test");
      JoinPanel::Close();
    });
    Open();
    live->m_clock = {&TestClock::Read, &clock};
    live->m_over_us = 1;
    live->m_connected = true;
    constexpr char grant[] =
        R"({"id":"00112233445566778899aabbccddeeff","winsRequired":2,"bestOf":3,"expires":5400000})";
    auto& set = live->m_set;
    ASSERT_TRUE(set.Begin(OnlineMode::Ranked, 1, grant, clock.us));
    omc_receipt receipt{};
    receipt.kind = OMC_COMPLETE;
    receipt.signed_by = 3;
    receipt.n_ports = receipt.result.n_ports = 2;
    receipt.ports[1].port = receipt.ports[1].machine = receipt.result.ports[1].port = 1;
    receipt.result.ports[0].placement = 2;
    receipt.result.ports[1].placement = 1;
    for (u32 count : {1u, 2u})
    {
      receipt.count = count;
      ASSERT_TRUE(set.Game(receipt, 1));
    }
    omc_key player{};
    ASSERT_EQ(omc_key_new(&player), 0);
    live->m_me = Signing::Guest(player, OMC_BPP0_PROFILE, 100);
    ASSERT_FALSE(set.Report(live->m_me.get(), clock.us).empty());
    const int leaves = YouGame::LeaveCallsForTests();
    JoinPanel::Close();
    live->Menu(system, true);
    EXPECT_EQ(JoinPanel::MessageForTests(), "Confirming set  2 - 0");
    clock.us += 30'000'000;
    live->Menu(system, true);
    EXPECT_EQ(JoinPanel::MessageForTests(), "Confirming set  2 - 0");
    if (overlay)
    {
      YouGame::OverlayLeaveForTests();
      live->Update(clock.us);  // the pad poll must leave the request for Menu
    }
    else
      JoinPanel::ChooseForTests(JoinPanel::Choice::Cancel);  // B on Back
    live->Menu(system, true);
    EXPECT_TRUE(live->Offline());
    const MenuRam ram(system);
    ram.Show("muMenuMain", "sqMenuMain");
    EXPECT_TRUE(live->RoomSwitchBusy(ram.G()));
    EXPECT_EQ(JoinPanel::MessageForTests(), "Waiting for your last set to be confirmed.");
    JoinPanel::ChooseForTests(JoinPanel::Choice::Offline);
    live->Menu(system, false);
    EXPECT_FALSE(Orca::UX::TextEntry::Capturing());
    JoinPanel::PlayOnline();
    EXPECT_EQ(JoinPanel::MessageForTests(), "Waiting for your last set to be confirmed.");
    for (const auto mode : {OnlineMode::Ranked, OnlineMode::Unranked, OnlineMode::Teams,
                            OnlineMode::Direct, OnlineMode::Room})
    {
      live->m_search = {mode, {}};
      FindAgain();
      EXPECT_FALSE(live->m_fighter_mode);
      EXPECT_EQ(YouGame::LeaveCallsForTests(), leaves);
      EXPECT_EQ(set.State(), MatchSet::Status::Pending);
      EXPECT_TRUE(set.Abort().empty());
      EXPECT_EQ(set.Games(), (std::vector<u8>{1, 1}));
    }
    if (overlay)
    {
      JoinPanel::ChooseForTests(JoinPanel::Choice::Offline);
      live->Menu(system, false);
    }
    set.Reply(R"({"t":"set-result","id":"00112233445566778899aabbccddeeff","status":"confirmed","winner":1,"games":[1,1]})",
              clock.us);
    live->Menu(system, false);
    EXPECT_EQ(YouGame::LeaveCallsForTests(), leaves + 1);
    EXPECT_FALSE(live->RoomSwitchBusy(ram.G()));
    if (overlay)
    {
      EXPECT_FALSE(Orca::UX::TextEntry::Capturing());
      JoinPanel::PlayOnline();
      EXPECT_TRUE(JoinPanel::MessageForTests().empty());
    }
    else
    {
      EXPECT_EQ(JoinPanel::MessageForTests(), "You won the set  2 - 0");
    }
    EXPECT_FALSE(live->m_fighter_mode);  // no forced return to Ranked
  }

  // A cup set won 2 - 0, its report sent and the server's answer still to come.
  void FinishCupSet(TestClock& clock)
  {
    Open();
    live->m_clock = {&TestClock::Read, &clock};
    live->m_over_us = 1;
    live->m_connected = true;
    constexpr char grant[] =
        R"({"id":"00112233445566778899aabbccddeeff","winsRequired":2,"bestOf":3,"expires":5400000})";
    ASSERT_TRUE(live->m_set.Begin(OnlineMode::Cup, 1, grant, clock.us, R"({"games":[1]})"));
    omc_receipt receipt{};
    receipt.kind = OMC_COMPLETE;
    receipt.signed_by = 3;
    receipt.count = 1;
    receipt.n_ports = receipt.result.n_ports = 2;
    receipt.ports[1].port = receipt.ports[1].machine = receipt.result.ports[1].port = 1;
    receipt.result.ports[0].placement = 2;
    receipt.result.ports[1].placement = 1;
    ASSERT_TRUE(live->m_set.Game(receipt, 1));
    omc_key player{};
    ASSERT_EQ(omc_key_new(&player), 0);
    live->m_me = Signing::Guest(player, OMC_BPP0_PROFILE, 100);
    ASSERT_FALSE(live->m_set.Report(live->m_me.get(), clock.us).empty());
    live->m_cup_code = "KFQBTXWZ";
  }

  // A cup's next match never waits for the last one's answer. Back opens the way to the next code,
  // and a Find asked for on that page is taken up.
  void CheckLeavingAConfirmingCupMatch(bool find)
  {
    TestClock clock{2'000'000};
    const Common::ScopeGuard cleanup([&] {
      live->m_clock = {};
      live->m_find = live->m_find_menu = false;
      live->CloseSession("end of cup test");
      JoinPanel::Close();
    });
    ASSERT_NO_FATAL_FAILURE(FinishCupSet(clock));
    JoinPanel::Close();
    live->Menu(system, true);
    EXPECT_EQ(JoinPanel::MessageForTests(), "Confirming set  2 - 0");
    const int leaves = YouGame::LeaveCallsForTests();
    if (find)
      live->m_find_menu = true;
    else
      JoinPanel::ChooseForTests(JoinPanel::Choice::Cancel);  // B on Back
    live->Menu(system, true);
    EXPECT_EQ(YouGame::LeaveCallsForTests(), leaves + 1);
    EXPECT_TRUE(live->Offline());
    EXPECT_FALSE(live->m_set.HasSet());
    EXPECT_TRUE(live->m_cup_code.empty());
    EXPECT_EQ(live->m_find_menu.load(), find);
    // Never the locked "Waiting for your last set to be confirmed."
    EXPECT_EQ(JoinPanel::MessageForTests(), find ? "" : "Confirming set  2 - 0");
  }

  // The code box has the last code in it, and START searches with it.
  void StartWithTheCode(const std::string& code = "KFQBTXWZ")
  {
    ASSERT_EQ(JoinPanel::CodeForTests(), code);
    live->FindCup(JoinPanel::CodeForTests());
    EXPECT_EQ(live->m_cup_code, code);
    EXPECT_TRUE(JoinPanel::SearchingFromMenu());
  }

  void CleanCup()
  {
    live->CloseSession("end of cup test");
    live->m_cup_code.clear();
    live->m_cup_left_code.clear();
    live->m_cup_return_until = live->m_cup_left_until = 0;
    live->CancelAsk();
    live->m_clock = {};
    YouGame::CupCodeForTests({});
    JoinPanel::ForgetCup();
    JoinPanel::Close();
    SelectExit::Stop();
  }

  // The last code stays in the box however its match or search stopped.
  void CheckTheCupCodeStays()
  {
    const MenuRam ram(system);
    ram.Show("muMenuMain", "sqMenuMain");
    const Common::ScopeGuard cleanup([&] { CleanCup(); });
    enum class Stop { Cancel, Over, NoReturn, TooLate, Organizer };
    for (const Stop stop : {Stop::Cancel, Stop::Over, Stop::NoReturn, Stop::TooLate, Stop::Organizer})
    {
      SCOPED_TRACE(static_cast<int>(stop));
      CleanCup();
      TestClock clock{10'000'000};
      live->m_clock = {&TestClock::Read, &clock};
      live->FindCup("KFQBTXWZ");
      const char* line = "";
      if (stop == Stop::Cancel)
      {
        JoinPanel::ChooseForTests(JoinPanel::Choice::Cancel);
        live->Menu(system, false);
        EXPECT_FALSE(Orca::UX::TextEntry::Capturing());
      }
      else if (stop == Stop::Over)
      {
        line = "The organizer will decide this match.";
        YouGame::News news{YouGame::News::Kind::Failed, line};
        news.mode = OnlineMode::Cup;
        news.refused = "cup_over";
        live->OnYouGame(news);
      }
      else if (stop == Stop::NoReturn)
      {
        line = "Couldn't reconnect. Check your match.";
        live->m_cup_return_until = clock.us;
        live->Menu(system, false);
      }
      else if (stop == Stop::TooLate)
      {
        line = CUP_TOO_LATE;
        live->OfferCupAgain("Fleet 40 left");
        clock.us += CUP_RETURN_US;
        live->Menu(system, false);
      }
      else
      {
        ASSERT_NO_FATAL_FAILURE(FinishCupSet(clock));
        live->m_set.Reply(R"({"t":"set-result","id":"00112233445566778899aabbccddeeff","status":"organizer"})",
                          clock.us);
        live->Menu(system, false);
        EXPECT_FALSE(live->m_set.HasSet());
        EXPECT_EQ(JoinPanel::MessageForTests(), "The organizer will decide this match.");
      }
      if (*line)
        EXPECT_EQ(JoinPanel::MessageForTests(), line);
      else
        JoinPanel::TournamentForTests();
      StartWithTheCode();
    }
  }

  // Confirmed: the old code is gone. The same two can meet again later in the bracket, in a game
  // never closed in between, and only the new code counts.
  void CheckTheNextCupCode(bool from_app)
  {
    SCOPED_TRACE(from_app ? "from the app" : "typed");
    const MenuRam ram(system);
    ram.Show("muMenuMain", "sqMenuMain");
    TestClock clock{2'000'000};
    CleanCup();
    const Common::ScopeGuard cleanup([&] { CleanCup(); });
    live->FindCup("KFQBTXWZ");
    ASSERT_NO_FATAL_FAILURE(FinishCupSet(clock));
    live->m_set.Reply(R"({"t":"set-result","id":"00112233445566778899aabbccddeeff","status":"confirmed","winner":1,"games":[1,1]})",
                      clock.us);
    live->Menu(system, false);
    EXPECT_FALSE(live->m_set.HasSet());
    EXPECT_EQ(JoinPanel::MessageForTests(), "You won the set  2 - 0");
    JoinPanel::TournamentForTests();
    EXPECT_EQ(JoinPanel::CodeForTests(), "");
    JoinPanel::Close();
    if (from_app)
    {
      YouGame::CupCodeForTests("MNPQRSTV");
      JoinPanel::TournamentForTests();
    }
    else
    {
      JoinPanel::BackFromFighters(OnlineMode::Cup, "MNPQRSTV");
    }
    StartWithTheCode("MNPQRSTV");
    JoinPanel::ChooseForTests(JoinPanel::Choice::Cancel);
    live->Menu(system, false);
    JoinPanel::TournamentForTests();
    StartWithTheCode("MNPQRSTV");
  }

  // A new code from the app wins over one whose match never got its result, and stays from then on.
  void CheckTheAppsCupCodeWins()
  {
    const Common::ScopeGuard cleanup([&] { CleanCup(); });
    CleanCup();
    live->FindCup("KFQBTXWZ");
    YouGame::CupCodeForTests("MNPQRSTV");
    JoinPanel::Close();
    JoinPanel::TournamentForTests();
    EXPECT_EQ(JoinPanel::CodeForTests(), "MNPQRSTV");
    JoinPanel::Close();  // backed out without a search
    JoinPanel::TournamentForTests();
    StartWithTheCode("MNPQRSTV");
  }

  // However a cup search ends, the code box is there at once, its code in it.
  void CheckCupSearchEndsAtTheCodeBox()
  {
    const Common::ScopeGuard cleanup([] { JoinPanel::Close(); });
    for (const bool waiting : {true, false})
    {
      SCOPED_TRACE(waiting ? "waiting page" : "no page");
      live->m_cup_code = "KFQBTXWZ";
      if (waiting)
        JoinPanel::WaitForSearch(OnlineMode::Cup, "KFQBTXWZ");
      else
        JoinPanel::Close();
      YouGame::News news{YouGame::News::Kind::Failed, "You won this match."};
      news.mode = OnlineMode::Cup;
      news.refused = "cup_over";
      live->OnYouGame(news);
      EXPECT_EQ(JoinPanel::MessageForTests(), "You won this match.");
      EXPECT_TRUE(Orca::UX::TextEntry::Capturing());
      EXPECT_TRUE(live->m_cup_code.empty());
      EXPECT_EQ(JoinPanel::CodeForTests(), "KFQBTXWZ");
    }
    JoinPanel::WaitForSearch(OnlineMode::Cup, "KFQBTXWZ");
    EXPECT_TRUE(JoinPanel::RefuseSearch(OnlineMode::Cup, "cup_early", "This match isn't open yet."));
    EXPECT_EQ(JoinPanel::CodeForTests(), "KFQBTXWZ");
  }

  void CheckDeadlineChecksCurrentFighter()
  {
    using Choice = SecondSeat::Choice;
    const MenuRam ram(system);
    TestClock clock{STAGE_PICK_US + 1};
    const Common::ScopeGuard cleanup([&] {
      live->m_clock = {};
      live->m_connected = false;
      SecondSeat::ClearSteering();
    });
    constexpr Choice OWN{0x08, 3}, OTHER{0x12, 0}, STRAY{0x11, 2};
    TwoHands game{ram};
    ASSERT_NO_FATAL_FAILURE(FirstOpponent(game, false, OWN, OTHER));
    Open();
    live->m_clock = {&TestClock::Read, &clock};
    live->m_connected = true;
    live->m_their_picks.ready = true;
    live->m_stage_wait.Proposal(true, 1);
    live->m_stage_wait.Proposal(false, 1);
    ram.Show("scSelStage", "sqVsMelee");
    game.Play(3, true, false);

    // B has just returned. On the first frame at zero, P2 shows a token we never placed.
    ram.Show("scSelctCharacter", "sqVsMelee");
    game.Put(1, STRAY);
    game.Show();
    live->Idle(system, ram.G(), true);
    ASSERT_TRUE(SecondSeat::OwnWrong());
    EXPECT_FALSE(SecondSeat::OwnPad({}).button & PAD_BUTTON_START);
    EXPECT_FALSE(live->m_early);

    // The correct token settles. As in RawInputOverride, only the real pad goes to OwnInput.
    game.Put(1, OWN);
    game.Show();
    live->Idle(system, ram.G(), true);
    ASSERT_FALSE(SecondSeat::OwnWrong());
    SecondSeat::OwnInput({});
    ASSERT_EQ(SecondSeat::OwnPad({}).button, PAD_BUTTON_START);
    EXPECT_EQ(SecondSeat::OwnToken(ram.G()), std::optional(OWN));
    ram.Show("scSelStage", "sqVsMelee");
    EXPECT_FALSE(live->SendBackWrongFighter(ram.G()));
    EXPECT_EQ(live->m_send_back, 0u);

    // No stored pick: only a real START may take the token. The expired clock
    // must leave it unclaimed even after the card has settled.
    SecondSeat::ClearSteering();
    SecondSeat::ForgetPickForTests();
    ram.Show("scSelctCharacter", "sqVsMelee");
    for (int i = 0; i < 60; ++i)
    {
      game.Show();
      SecondSeat::Frame(ram.G(), true, false, SecondSeat::SelectPorts(false), {});
      live->TimeStagePick(ram.G());
      SecondSeat::OwnInput({});
      EXPECT_FALSE(SecondSeat::OwnPad({}).button & PAD_BUTTON_START) << i;
      EXPECT_FALSE(SecondSeat::OwnToken(ram.G())) << i;
    }
    ASSERT_TRUE(SecondSeat::OwnWrong());
    SecondSeat::OwnInput(GCPadStatus{.button = PAD_BUTTON_START});
    EXPECT_EQ(SecondSeat::OwnToken(ram.G()), std::optional(OWN));
  }

  // The last look before a fighter counts: START got through with one this player didn't pick.
  // Nothing is sent, and the stage screen goes back to the fighters.
  void CheckWrongFighterIsNotSent()
  {
    using Choice = SecondSeat::Choice;
    const MenuRam ram(system);
    const Common::ScopeGuard cleanup([&] {
      live->m_connected = false;
      SelectExit::Stop();
      SecondSeat::ClearSteering();
    });
    constexpr Choice OWN{0x08, 3}, OTHER{0x12, 0}, NEXT{0x11, 2};
    TwoHands game{ram};
    ASSERT_NO_FATAL_FAILURE(FirstOpponent(game, false, OWN, OTHER));
    Open();
    ASSERT_EQ(live->PickPort(), 1);
    live->m_connected = true;
    ram.Show("scSelStage", "sqVsMelee");
    game.Play(3, true, false);
    EXPECT_FALSE(live->SendBackWrongFighter(ram.G()));

    // Back on the fighters, another one is down before the select has settled.
    const auto slip = [&] {
      ram.Show("scSelctCharacter", "sqVsMelee");
      game.Put(1, NEXT);
      game.Play(5, true, false);
      EXPECT_TRUE(SecondSeat::OwnWrong());
      ram.Show("scSelStage", "sqVsMelee");
    };
    slip();
    bool back = false;
    for (int i = 0; i < 40; ++i)
    {
      EXPECT_TRUE(live->SendBackWrongFighter(ram.G()));
      game.Show();
      SecondSeat::Frame(ram.G(), true, true, SecondSeat::SelectPorts(false), {});
      ASSERT_TRUE(SecondSeat::OwnDrives());
      const u16 buttons = SecondSeat::OwnPad(GCPadStatus{.button = PAD_BUTTON_A}).button;
      EXPECT_EQ(buttons & ~PAD_BUTTON_B, 0);
      back |= buttons == PAD_BUTTON_B;
    }
    EXPECT_TRUE(back);
    EXPECT_FALSE(live->m_early);

    // The fighters again: the player's own goes back down, and the next look lets it through.
    ram.Show("scSelctCharacter", "sqVsMelee");
    EXPECT_FALSE(live->SendBackWrongFighter(ram.G()));
    game.Play(400, true, false);
    EXPECT_EQ(game.hands[1].token, OWN);
    EXPECT_FALSE(SecondSeat::OwnWrong());
    ram.Show("scSelStage", "sqVsMelee");
    game.Play(3, true, false);
    EXPECT_FALSE(live->SendBackWrongFighter(ram.G()));

    // Past the stage screen it still isn't played.
    slip();
    EXPECT_FALSE(live->Pick(system, ram.G(), 1));
    EXPECT_FALSE(live->m_picked.ready);
  }

  // The seats change with the last opponent's token on this player's new port, and they touch the
  // stick while the select still comes up. That fighter is never shown to the new opponent as their
  // pick, only their own, once it lies there. A fighter they hover over is shown as before.
  void CheckStrayFighterIsNotShown()
  {
    using Choice = SecondSeat::Choice;
    constexpr u32 SQUARES = 0x80585B00, SQUARE_SIZE = 0x10;
    constexpr std::array<u32, 4> USED{0x07, 0x08, 0x11, 0x12};
    const MenuRam ram(system);
    const auto& g = ram.G();
    for (const u32 slot : USED)
      g.Set8(SQUARES + slot * SQUARE_SIZE, static_cast<u8>(slot == 0x12 ? 0x13 : slot));
    const Common::ScopeGuard cleanup([&] {
      live->m_connected = live->m_host = false;
      live->m_sent_live.reset();
      SecondSeat::ClearSteering();
      for (const u32 slot : USED)
        g.Set8(SQUARES + slot * SQUARE_SIZE, 0);
    });
    constexpr Choice OWN{0x08, 3}, STRAY{0x12, 5};
    const auto shown = [&](Choice pick) {
      const u8 character = SlotCharacter(g, pick.slot).value();
      return std::pair{character, CostumeFile(g, character, static_cast<u8>(pick.costume))};
    };
    for (const bool host : {false, true})
    {
      for (const int touch : {-1, 0, 8, 19})
      {
        SCOPED_TRACE(fmt::format("P{}, stick at frame {}", host ? 1 : 2, touch));
        TwoHands game{ram};
        ASSERT_NO_FATAL_FAILURE(FirstOpponent(game, !host, OWN, STRAY));
        const int own = host ? 0 : 1;
        ASSERT_EQ(game.hands[own].token, STRAY);
        Open();
        live->m_host = host;
        live->m_connected = true;
        live->m_sent_live.reset();
        ASSERT_EQ(live->PickPort(), own);
        SecondSeat::SetSearchPick(OWN);
        game.Reopen(true, host);
        SecondSeat::RestoreSearchPick();
        int own_since = 0;
        for (int i = 0; i < 700 && own_since < 60; ++i)
        {
          game.Show();
          SecondSeat::Frame(g, true, true, SecondSeat::SelectPorts(host), {});
          live->SendLivePick(g);
          ASSERT_NE(live->m_sent_live, std::optional(shown(STRAY))) << i;
          GCPadStatus player;
          if (i == touch)
            player.stickX = 255;
          SecondSeat::OwnInput(player);
          const auto pad = SecondSeat::OwnDrives() ? SecondSeat::OwnPad(player) : player;
          game.Press(own, pad);
          game.Press(1 - own, SecondSeat::Pad(1 - own).value_or(GCPadStatus{}));
          own_since = !game.hands[own].in_hand && game.hands[own].token == OWN ? own_since + 1 : 0;
        }
        EXPECT_EQ(own_since, 60);
        EXPECT_EQ(live->m_sent_live, std::optional(shown(OWN)));
      }
    }
  }

  // START on the fighter screen before a search, in the very frame the pick changes. Live runs the
  // search before the second seat's notes: a snapshot taken at the press would be the pick before.
  void CheckStartAsThePickChanges()
  {
    using Choice = SecondSeat::Choice;
    const MenuRam ram(system);
    const Common::ScopeGuard cleanup([&] {
      live->StopPicking();
      SecondSeat::ClearSteering();
      JoinPanel::Close();
      SelectExit::Stop();
      live->FindFromMenu({});
      ClearFind();
    });
    constexpr Choice OWN{0x08, 3}, TURNED{0x08, 4}, OTHER{0x12, 0}, NEXT{0x11, 2};
    // One frame as Live::Idle runs it, then the game's read of the controller.
    const auto frame = [&](TwoHands& game, u16 buttons, u8 stick = 128) {
      game.Show();
      live->PickBeforeSearch(system);
      SecondSeat::Frame(ram.G(), false, true, SecondSeat::SelectPorts(true), {});
      const GCPadStatus pad{.button = buttons, .stickX = stick};
      SecondSeat::OwnInput(pad);
      return g_fighter_input.Read(pad).button;
    };
    const auto open = [&](TwoHands& game) {
      ClearFind();
      live->StopPicking();
      JoinPanel::Close();
      live->BeginFighters(OnlineMode::Unranked);
      live->m_fighter_entry.reset();
      for (int i = 0; i < 30; ++i)
        frame(game, 0);
      EXPECT_FALSE(FindAsked());
    };
    // The search starts one frame after the press's own, once, with `pick`.
    const auto searches = [&](TwoHands& game, Choice pick, u16 held) {
      frame(game, held);
      EXPECT_FALSE(FindAsked());
      frame(game, 0);
      EXPECT_TRUE(FindAsked());
      EXPECT_EQ(live->m_fighter_pick, std::optional(pick));
      ClearFind();
      for (int i = 0; i < 10; ++i)
      {
        frame(game, i == 5 ? PAD_BUTTON_START : 0);
        EXPECT_FALSE(FindAsked()) << i;
      }
    };
    const auto never = [&](TwoHands& game) {
      for (int i = 0; i < 10; ++i)
      {
        frame(game, 0);
        EXPECT_FALSE(FindAsked()) << i;
        EXPECT_FALSE(live->m_fighter_pick) << i;
      }
    };
    // As P2 before: this player's old token still lies there, and P1 showed the opponent's.
    for (const bool flies : {false, true})
    {
      for (const u16 held : {u16(0), u16(PAD_BUTTON_START)})
      {
        SCOPED_TRACE(fmt::format("{}{}", flies ? "flight" : "landing", held ? ", START held" : ""));
        TwoHands game{ram};
        ASSERT_NO_FATAL_FAILURE(FirstOpponent(game, false, OWN, OTHER));
        open(game);
        game.Lift(0);
        for (int i = 0; i < 5; ++i)
          frame(game, 0);
        if (flies)
        {
          frame(game, PAD_BUTTON_A);
          game.Put(0, NEXT);
          game.hands[0].flying = true;
          frame(game, 0);
          frame(game, PAD_BUTTON_START);
          game.hands[0].flying = false;
        }
        else
        {
          frame(game, PAD_BUTTON_A | PAD_BUTTON_START);
          game.Put(0, NEXT);
        }
        ASSERT_EQ(game.hands[1].token, OWN);
        searches(game, NEXT, held);
      }
    }
    {
      SCOPED_TRACE("costume button and START");
      TwoHands game{ram};
      ASSERT_NO_FATAL_FAILURE(FirstOpponent(game, true, OWN, OTHER));
      open(game);
      frame(game, PAD_BUTTON_X | PAD_BUTTON_START);
      game.Put(0, TURNED);
      searches(game, TURNED, 0);
    }
    for (const bool host : {false, true})
    {
      SCOPED_TRACE(host ? "START alone, P1 before" : "START alone, P2 before");
      TwoHands game{ram};
      ASSERT_NO_FATAL_FAILURE(FirstOpponent(game, host, OWN, OTHER));
      open(game);
      frame(game, PAD_BUTTON_START);
      searches(game, OWN, 0);
    }
    for (const bool lifted : {false, true})
    {
      SCOPED_TRACE(lifted ? "B lifts it right after START" : "B right after START");
      TwoHands game{ram};
      ASSERT_NO_FATAL_FAILURE(FirstOpponent(game, true, OWN, OTHER));
      open(game);
      frame(game, PAD_BUTTON_START);
      EXPECT_EQ(frame(game, PAD_BUTTON_B), PAD_BUTTON_B);
      if (lifted)
        game.Lift(0);
      never(game);
    }
    {
      SCOPED_TRACE("nothing stored, the player's own card");
      SecondSeat::ClearSteering();
      SecondSeat::ForgetPickForTests();
      TwoHands game{ram};
      game.Put(0, OWN);
      game.Reopen(false);
      open(game);
      EXPECT_FALSE(SecondSeat::OwnToken(ram.G()));
      frame(game, PAD_BUTTON_START);
      searches(game, OWN, 0);
    }
    for (const bool a_seen : {true, false})
    {
      SCOPED_TRACE(a_seen ? "nothing stored, their card" : "nothing stored, their card, A unseen");
      SecondSeat::ClearSteering();
      SecondSeat::ForgetPickForTests();
      TwoHands game{ram};
      game.Reopen(true, false);
      game.Put(0, OTHER);
      game.Play(60, true, false);
      game.Lift(1);
      open(game);
      for (int i = 0; i < 3; ++i)
      {
        frame(game, PAD_BUTTON_START);
        never(game);
      }
      // One placement of their own, and they get on.
      game.Lift(0);
      for (int i = 0; i < 5; ++i)
        frame(game, 0, a_seen ? 128 : 255);
      frame(game, a_seen ? PAD_BUTTON_A : 0);
      game.Put(0, NEXT);
      for (int i = 0; i < 3; ++i)
        frame(game, 0);
      frame(game, PAD_BUTTON_START);
      searches(game, NEXT, 0);
    }
  }

  // The next opponent, by a search (Live::OnYouGame's part of it) or by the same room. `theirs`
  // goes down later. Returns what START went in with, if it did by itself.
  std::optional<SecondSeat::Choice> NextOpponent(TwoHands& game, bool host, SecondSeat::Choice theirs)
  {
    JoinPanel::Close();
    SecondSeat::SetSearchPick(std::exchange(live->m_search_start, std::nullopt));
    game.started.reset();
    game.Reopen(true, host);
    SecondSeat::RestoreSearchPick();  // As Live does, once on the new select.
    game.Play(150, true, host);
    if (!game.started)
      game.Put(host ? 1 : 0, theirs);
    game.Play(500, true, host);
    return std::exchange(game.started, std::nullopt);
  }

  // The first opponent: this player placed `own` before, and sits on P1 (host) or P2.
  void FirstOpponent(TwoHands& game, bool host, SecondSeat::Choice own, SecondSeat::Choice theirs)
  {
    JoinPanel::Close();
    live->m_search_start.reset();
    live->m_search = {};
    SecondSeat::ClearSteering();
    game.Reopen(false);
    game.Play(30, false);
    game.Pick(0, own);
    game.Play(5, false);
    EXPECT_FALSE(NextOpponent(game, host, theirs));
    ASSERT_EQ(game.hands[host ? 0 : 1].token, own);
    ASSERT_EQ(game.hands[host ? 1 : 0].token, theirs);
  }

  void CheckOwnTagInTheNextSearch()
  {
    const MenuRam ram(system);
    const auto& g = ram.G();
    constexpr u32 global = 0x80e16000, select = 0x80e17000, records = select + 0xb8;
    constexpr u32 untagged = 0xffffffff;
    g.Set32(0x805A00E0, global);
    g.Set32(global + 0x10, select);
    const auto tag = [](u32 port) { return 0x80e14000 + port * 0x1000 + 0x1c8; };
    const auto panel = [&](u8 port, u32 id) {
      ram.Fighter(false, port, 8, 0);  // same fighter and costume cannot establish tag ownership
      g.Set32(tag(port) - 0x18, port);
      g.Set32(tag(port), id);
    };
    const Common::ScopeGuard cleanup([&] {
      live->EndEntry();
      SecondSeat::ClearSteering();
    });
    for (const auto mode : {OnlineMode::Unranked, OnlineMode::Ranked, OnlineMode::Direct, OnlineMode::Room})
    {
      for (u8 first = 0; first < 2; ++first)
      {
        const u8 next = 1 - first;
        live->m_online_mode = mode;
        live->m_host = next == 0;
        live->m_cards = {};
        WriteSelectedPlayers(g, {});
        live->m_cards.Prepare(g, first);
        ram.Show("scSelctCharacter", "sqVsMelee");
        panel(first, 19);
        panel(next, 37);
        live->m_cards.Frame(g);
        EXPECT_EQ(g.U32(tag(first)), untagged);  // no known local tag yet
        EXPECT_EQ(g.U32(tag(next)), untagged);
        panel(first, 5);  // a new local selection
        live->m_cards.Frame(g);
        g.Set8(records + first * PLAYER_SIZE + 0x18, 5);
        g.Set16(records + first * PLAYER_SIZE + 0x0c, 'L');
        g.Set8(records + next * PLAYER_SIZE + 0x18, 37);
        g.Set16(records + next * PLAYER_SIZE + 0x0c, 'R');
        ram.Show("muMenuMain", "sqMenuMain");
        live->BeginEntry(false);
        live->FoundOpponent(system);
        EXPECT_EQ(g.U8(records + next * PLAYER_SIZE + 0x18), 5);
        EXPECT_EQ(g.U16(records + next * PLAYER_SIZE + 0x0c), 'L');
        EXPECT_EQ(g.U8(records + first * PLAYER_SIZE + 0x18), 120);
        EXPECT_EQ(g.U16(records + first * PLAYER_SIZE + 0x0c), 0);
        ram.Show("scSelctCharacter", "sqVsMelee");
        live->FoundOpponent(system);
        panel(first, 5);
        panel(next, 37);
        live->m_cards.Frame(g);
        EXPECT_EQ(g.U32(tag(first)), untagged);
        EXPECT_EQ(g.U32(tag(next)), 5u);
        // Conflicting backing data must never become our tag on the return trip.
        g.Set8(records + next * PLAYER_SIZE + 0x18, 37);
        live->m_cards.Prepare(g, first);
        live->m_cards.Frame(g);
        EXPECT_EQ(g.U32(tag(first)), untagged);
        EXPECT_EQ(g.U32(tag(next)), untagged);
      }
    }
  }

  void CheckDepartedCard()
  {
    const MenuRam ram(system);
    const auto& g = ram.G();
    constexpr u32 global = 0x80e16000, select = 0x80e17000, records = select + 0xb8;
    constexpr u32 alt = 0x901c4618;
    g.Set32(0x805A00E0, global);
    g.Set32(global + 0x10, select);
    const Common::ScopeGuard cleanup([&] {
      live->EndEntry();
      SelectExit::Stop();
      SecondSeat::ClearSteering();
      JoinPanel::Close();
    });
    for (const auto mode : {OnlineMode::Unranked, OnlineMode::Ranked, OnlineMode::Direct, OnlineMode::Room})
    {
      for (u8 first = 0; first < 2; ++first)
      {
        for (u8 next = 0; next < 2; ++next)
        {
          SCOPED_TRACE(fmt::format("{} P{} to P{}", Info(mode).name, first + 1, next + 1));
          live->m_cards = {};
          WriteSelectedPlayers(g, {});
          live->m_cards.Prepare(g, first);
          const u32 mine = records + first * PLAYER_SIZE;
          const u32 old = records + (1 - first) * PLAYER_SIZE;
          g.Set8(mine, 8);
          g.Set8(mine + 5, 3);
          g.Set8(mine + 6, 3);
          g.Set8(mine + 7, first);
          g.Set32(alt + first * PLAYER_SIZE, 1);
          g.Set8(old, 0x12);
          g.Set8(old + 1, 0);
          g.Set8(old + 5, 7);
          g.Set16(old + 0xc, 'R');
          g.Set8(old + 0x18, 37);
          g.Set32(alt + (1 - first) * PLAYER_SIZE, 2);
          g.Set8(records + 2 * PLAYER_SIZE, 0x11);
          live->m_their_name = "Previous";
          live->m_their_live = Picks{true, 0x12};
          live->m_told_stage = 14;
          live->CloseSession("opponent gone");
          EXPECT_TRUE(live->m_their_name.empty());
          EXPECT_FALSE(live->m_their_live);
          EXPECT_FALSE(live->m_told_stage);
          ram.Show("muMenuMain", "sqMenuMain");
          live->m_online_mode = mode;
          live->m_host = next == 0;
          live->BeginEntry(false);
          live->FoundOpponent(system);
          const u32 local = records + next * PLAYER_SIZE;
          const u32 other = records + (1 - next) * PLAYER_SIZE;
          EXPECT_EQ(g.U8(local), 8);
          EXPECT_EQ(g.U8(local + 5), 3);
          EXPECT_EQ(g.U8(local + 7), next);
          EXPECT_EQ(g.U32(alt + next * PLAYER_SIZE), 1u);
          EXPECT_EQ(g.U8(other), SecondSeat::NO_CHARACTER);
          EXPECT_EQ(g.U8(other + 1), 3);
          EXPECT_EQ(g.U8(other + 5), 0);
          EXPECT_EQ(g.U16(other + 0xc), 0);
          EXPECT_EQ(g.U8(other + 0x18), 120);
          EXPECT_EQ(g.U32(alt + (1 - next) * PLAYER_SIZE), 0u);
          EXPECT_EQ(g.U8(records + 2 * PLAYER_SIZE), 0x11);
          live->EndEntry();
        }
      }
    }
    // A Find over the previous select captures our token before backing out.
    for (const bool host : {false, true})
    {
      TwoHands game{ram};
      constexpr SecondSeat::Choice own{0x08, 3};
      ASSERT_NO_FATAL_FAILURE(FirstOpponent(game, host, own, {0x12, 0}));
      live->m_cards.Prepare(g, host ? 0 : 1);
      FindAgain();
      ASSERT_TRUE(SelectExit::Active());
      game.Lift(0);
      game.Show();
      live->Menu(system, false);
      EXPECT_EQ(live->m_search_start, std::optional(own));
      SelectExit::Stop();
    }
  }

  // Find a match in the window over the select, after an opponent left: the next match is played as
  // the fighter and costume this player chose, whichever ports the two matches gave them.
  void CheckOwnFighterInTheNextSearch()
  {
    using Choice = SecondSeat::Choice;
    const MenuRam ram(system);
    const Common::ScopeGuard cleanup([&] {
      live->m_search_start.reset();
      SecondSeat::ClearSteering();
      JoinPanel::Close();
    });
    constexpr Choice OWN{0x08, 3}, SAME_FIGHTER{0x08, 5}, OTHER{0x12, 0}, NEXT{0x11, 2}, NEW{0x07, 1};
    for (const bool first : {false, true})
    {
      for (const bool second : {false, true})
      {
        for (const Choice other : {OTHER, SAME_FIGHTER})
        {
          for (const Choice next : {NEXT, SAME_FIGHTER})
          {
            for (const bool placed_anew : {false, true})
            {
              SCOPED_TRACE(fmt::format("{} then {}, against {:#x}/{} then {:#x}/{}{}",
                                       first ? "host" : "guest", second ? "host" : "guest",
                                       other.slot, other.costume, next.slot, next.costume,
                                       placed_anew ? ", a new fighter between" : ""));
              TwoHands game{ram};
              ASSERT_NO_FATAL_FAILURE(FirstOpponent(game, first, OWN, other));
              game.Play(40, false);  // They left. Both cards stay.
              if (placed_anew)
              {
                game.Lift(0);
                game.Play(10, false);
                game.Pick(0, NEW);
                game.Play(5, false);
              }
              const Choice own = placed_anew ? NEW : OWN;
              FindAgain();
              EXPECT_EQ(NextOpponent(game, second, next), std::optional(own));
              EXPECT_EQ(game.hands[second ? 0 : 1].token, own);
            }
          }
        }
        // The same without a search: START is the player's, the fighter still theirs.
        TwoHands game{ram};
        ASSERT_NO_FATAL_FAILURE(FirstOpponent(game, first, OWN, OTHER));
        game.Play(40, false);
        EXPECT_FALSE(NextOpponent(game, second, NEXT));
        EXPECT_EQ(game.hands[second ? 0 : 1].token, OWN);
      }
    }
  }

  // The other player is gone and both fighters still lie on the select. START never opens a local
  // match with them, also between two games of a tournament set, and the next pairing still gets
  // this player's own fighter.
  void CheckNoMatchAgainstALeftFighter()
  {
    using Choice = SecondSeat::Choice;
    const MenuRam ram(system);
    const Common::ScopeGuard cleanup([] { SecondSeat::ClearSteering(); });
    constexpr Choice OWN{0x08, 3}, OTHER{0x12, 0}, NEW{0x07, 1};
    const auto start_goes_on = [] {
      SecondSeat::OwnInput({});
      const GCPadStatus start{.button = PAD_BUTTON_START};
      return !SecondSeat::OwnDrives() || (SecondSeat::OwnPad(start).button & PAD_BUTTON_START);
    };
    for (const bool host : {true, false})
    {
      for (const bool back : {false, true})
      {
        SCOPED_TRACE(fmt::format("{}, they come back {}", host ? "host" : "guest", back));
        TwoHands game{ram};
        ASSERT_NO_FATAL_FAILURE(FirstOpponent(game, host, OWN, OTHER));
        game.Play(1, false);
        EXPECT_FALSE(start_goes_on());
        game.Play(40, false);
        if (host)
        {
          // Their slot is empty, this player's fighter stays.
          EXPECT_TRUE(game.hands[1].in_hand);
          EXPECT_EQ(game.hands[0].token, OWN);
          EXPECT_FALSE(game.hands[0].in_hand);
        }
        else
        {
          // Slot 2 is this player's own, which the next search goes by.
          EXPECT_EQ(game.hands[1].token, OWN);
          EXPECT_EQ(SecondSeat::OwnToken(ram.G()), std::optional(OWN));
          EXPECT_FALSE(start_goes_on());
        }
        if (back)
        {
          NextOpponent(game, host, OTHER);
          EXPECT_EQ(game.hands[host ? 0 : 1].token, OWN);
          EXPECT_EQ(game.hands[host ? 1 : 0].token, OTHER);
          continue;
        }
        if (!host)
        {
          game.Lift(0);
          game.Play(40, false);
          EXPECT_TRUE(game.hands[1].in_hand);
          game.Pick(0, OWN);
          game.Play(5, false);
        }
        // Somebody else sits down at this machine: theirs stays, and START is the game's again.
        game.Put(1, NEW);
        game.Play(40, false);
        EXPECT_EQ(game.hands[1].token, NEW);
        EXPECT_FALSE(game.hands[1].in_hand);
        EXPECT_TRUE(start_goes_on());
      }
    }
  }

  // The same as P2, where the other player's fighter lies on P1: this player's own goes there and
  // P2's card empties, by itself and once. The next pairing or search may come at any moment of it.
  void CheckTheGuestGetsP1Back()
  {
    using Choice = SecondSeat::Choice;
    const MenuRam ram(system);
    const Common::ScopeGuard cleanup([&] {
      live->m_search_start.reset();
      SecondSeat::ClearSteering();
      JoinPanel::Close();
    });
    constexpr Choice OWN{0x08, 3}, SAME_FIGHTER{0x08, 5}, OTHER{0x12, 0}, NEXT{0x11, 2}, NEW{0x07, 1};
    for (const Choice other : {OTHER, SAME_FIGHTER})
    {
      SCOPED_TRACE(fmt::format("against {:#x}/{}", other.slot, other.costume));
      {
        TwoHands game{ram};
        game.returns = true;
        ASSERT_NO_FATAL_FAILURE(FirstOpponent(game, false, OWN, other));
        game.Play(600, false);
        EXPECT_EQ(game.hands[0].token, OWN);
        EXPECT_FALSE(game.hands[0].in_hand);
        EXPECT_TRUE(game.hands[1].in_hand);
        EXPECT_FALSE(SecondSeat::PuttingBack());
        EXPECT_FALSE(SecondSeat::OwnDrives());  // START and all else is the player's again.
        // A second player sits down here: nothing moves a second time.
        game.Put(1, NEW);
        game.Play(200, false);
        EXPECT_EQ(game.hands[0].token, OWN);
        EXPECT_EQ(game.hands[1].token, NEW);
        EXPECT_FALSE(game.hands[1].in_hand);
      }
      for (const bool host : {false, true})
      {
        for (const int after : {1, 25, 40, 60, 90, 600})
        {
          for (const bool search : {false, true})
          {
            SCOPED_TRACE(fmt::format("{} after {} frames{}", host ? "host" : "guest", after,
                                     search ? ", by a search" : ""));
            TwoHands game{ram};
            game.returns = true;
            ASSERT_NO_FATAL_FAILURE(FirstOpponent(game, false, OWN, other));
            game.Play(after, false);
            if (search)
            {
              EXPECT_EQ(SecondSeat::OwnToken(ram.G()), std::optional(OWN));
              FindAgain();
              live->Menu(system, false);  // Still on its way: that isn't the player lifting it.
              EXPECT_EQ(live->m_search_start, std::optional(OWN));
            }
            EXPECT_EQ(NextOpponent(game, host, NEXT), search ? std::optional(OWN) : std::nullopt);
            EXPECT_EQ(game.hands[host ? 0 : 1].token, OWN);
            EXPECT_FALSE(game.hands[host ? 0 : 1].in_hand);
          }
        }
      }
    }
    // Their first input ends it, and what they put down then is their pick.
    TwoHands game{ram};
    game.returns = true;
    ASSERT_NO_FATAL_FAILURE(FirstOpponent(game, false, OWN, OTHER));
    for (int i = 0; i < 200 && !game.hands[0].in_hand; ++i)
      game.Play(1, false);
    ASSERT_TRUE(game.hands[0].in_hand);
    game.Play(5, false);
    ASSERT_TRUE(SecondSeat::OwnDrives());
    const GCPadStatus right{.stickX = 255};
    SecondSeat::OwnInput(right);
    EXPECT_EQ(SecondSeat::OwnPad(right).stickX, right.stickX);
    game.Play(5, false);
    EXPECT_FALSE(SecondSeat::PuttingBack());
    game.Pick(0, NEW);
    game.Play(5, false);
    EXPECT_EQ(SecondSeat::OwnToken(ram.G()), std::optional(NEW));
    // Lifted before the other player left, it isn't sure: nothing moves by itself.
    TwoHands unsure{ram};
    unsure.returns = true;
    ASSERT_NO_FATAL_FAILURE(FirstOpponent(unsure, false, OWN, OTHER));
    unsure.Lift(1);
    unsure.Play(200, false);
    EXPECT_EQ(unsure.hands[0].token, OTHER);
    EXPECT_FALSE(SecondSeat::PuttingBack());
  }

  // A room of four is over: only this player's own fighter is left, on P1, wherever they sat. P3 and
  // P4 may have lost their controllers by then. START never waits for good on what stays there.
  void CheckOnlyTheirOwnIsLeftOfAGroup()
  {
    using Choice = SecondSeat::Choice;
    const MenuRam ram(system);
    const Common::ScopeGuard cleanup([] { SecondSeat::ClearSteering(); });
    constexpr Choice OWN{0x08, 3};
    constexpr std::array<Choice, 4> THEIRS{{{0x12, 0}, {0x11, 2}, {0x07, 1}, {0x12, 4}}};
    const auto start_goes_on = [] {
      SecondSeat::OwnInput({});
      const GCPadStatus start{.button = PAD_BUTTON_START};
      return !SecondSeat::OwnDrives() || (SecondSeat::OwnPad(start).button & PAD_BUTTON_START);
    };
    for (const bool plugged : {true, false})
    {
      for (u8 seat = 0; seat < 4; ++seat)
      {
        SCOPED_TRACE(fmt::format("P{}, P3 and P4 {}", seat + 1, plugged ? "plugged in" : "gone"));
        SecondSeat::ClearSteering();
        TwoHands game{ram};
        game.returns = true;
        std::array<TwoHands::Hand, 2> more{};  // P3 and P4
        const auto show = [&] {
          game.Show();
          for (u8 i = 0; i < 2; ++i)
            ram.Fighter(more[i].in_hand, 2 + i, more[i].token.slot, more[i].token.costume);
        };
        show();
        game.Reopen(false);
        game.Play(30, false);
        game.Pick(0, OWN);
        game.Play(5, false);
        for (u8 port = 0; port < 4; ++port)
        {
          auto& hand = port < 2 ? game.hands[port] : more[port - 2];
          hand = {port == seat ? OWN : THEIRS[port], false};
        }
        for (int i = 0; i < 40; ++i)
        {
          show();
          SecondSeat::WatchOwn(ram.G(), seat, static_cast<u8>(0xF & ~(1 << seat)));
        }
        for (int i = 0; i < 900; ++i)
        {
          show();
          game.Play(1, false);
          if (i == 0)
            EXPECT_FALSE(start_goes_on());
          for (u8 port = 2; plugged && port < 4; ++port)
          {
            auto& hand = more[port - 2];
            const u16 now = SecondSeat::Pad(port).value_or(GCPadStatus{}).button;
            if (now & ~std::exchange(hand.held, now) & PAD_BUTTON_B)
              hand = {.held = now};
          }
        }
        EXPECT_EQ(game.hands[0].token.slot, OWN.slot);
        EXPECT_FALSE(game.hands[0].in_hand);
        EXPECT_TRUE(game.hands[1].in_hand);
        if (plugged)
        {
          EXPECT_EQ(game.hands[0].token, OWN);
          EXPECT_TRUE(more[0].in_hand && more[1].in_hand);
        }
        EXPECT_TRUE(start_goes_on());
        EXPECT_FALSE(SecondSeat::Pad(1) || SecondSeat::Pad(2) || SecondSeat::Pad(3));
      }
    }
  }

  // After a match as P2, P1's token is the last opponent's until this player lifts it.
  void CheckTheirTokenIsNeverOurs()
  {
    using Choice = SecondSeat::Choice;
    const MenuRam ram(system);
    const Common::ScopeGuard cleanup([&] {
      live->StopPicking();
      live->m_search_start.reset();
      SecondSeat::ClearSteering();
      JoinPanel::Close();
      SelectExit::Stop();
      live->FindFromMenu({});
      ClearFind();
    });
    constexpr Choice OWN{0x08, 3}, OTHER{0x12, 0}, NEXT{0x11, 2};
    for (const bool lifted : {false, true})
    {
      SCOPED_TRACE(lifted ? "our own token is in the hand" : "their token lands after they left");
      TwoHands game{ram};
      ASSERT_NO_FATAL_FAILURE(FirstOpponent(game, false, OWN, OTHER));
      if (lifted)
        game.Lift(1);
      else
        game.hands[0].flying = true;
      game.Play(10, !lifted ? false : true, false);
      game.hands[0].flying = false;
      game.Play(30, false);
      FindAgain();
      // Never by itself without our own token down, and never as theirs.
      EXPECT_EQ(NextOpponent(game, true, NEXT), lifted ? std::nullopt : std::optional(OWN));
      EXPECT_EQ(game.hands[0].token, OWN);
    }
    // The fighter screen before a search (Ranked, 2v2, a room's code) goes by the same token.
    for (const bool lifted : {false, true})
    {
      SCOPED_TRACE(lifted ? "fighter screen, not sure" : "fighter screen");
      TwoHands game{ram};
      ASSERT_NO_FATAL_FAILURE(FirstOpponent(game, false, OWN, OTHER));
      if (lifted)
        game.Lift(1);
      game.Play(30, false);
      const auto start = [&] {
        game.Show();
        live->PickBeforeSearch(system);
        g_fighter_input.Read({});
        GCPadStatus pad;
        pad.button = PAD_BUTTON_START;
        g_fighter_input.Read(pad);
        live->PickBeforeSearch(system);
        EXPECT_FALSE(FindAsked());  // The next frame, once the select's last changes are noted.
        game.Play(1, false);
        live->PickBeforeSearch(system);
      };
      live->BeginFighters(OnlineMode::Unranked);
      live->m_fighter_entry.reset();
      start();
      EXPECT_EQ(FindAsked(), !lifted);
      EXPECT_EQ(live->m_fighter_pick, lifted ? std::nullopt : std::optional(OWN));
      if (lifted)
      {
        // Placed again, it is theirs.
        game.Lift(0);
        game.Play(5, false);
        game.Pick(0, NEXT);
        game.Play(5, false);
        start();
        EXPECT_TRUE(FindAsked());
        EXPECT_EQ(live->m_fighter_pick, std::optional(NEXT));
      }
      ClearFind();
      live->StopPicking();
      JoinPanel::Close();
    }
  }

  // The fighter screen before a search, reached from the menus as the player does. The game shows
  // the last match's two tokens there.
  void Enter(TwoHands& game, const std::array<TwoHands::Hand, 2>& last)
  {
    ClearFind();
    game.started.reset();
    game.ram.Show("muMenuMain", "sqMenuMain");
    game.Play(3, false);
    live->BeginFighters(OnlineMode::Unranked);
    live->PickBeforeSearch(system);
    EXPECT_FALSE(g_fighter_input.Enabled());
    game.hands = last;
    game.ram.Show("scSelctCharacter", "sqVsMelee");
  }

  void FighterFrames(TwoHands& game, int count)
  {
    for (int i = 0; i < count && !FindAsked(); ++i)
    {
      game.Show();
      live->PickBeforeSearch(system);
      game.Play(1, false);
    }
  }

  void PressOnFighters(u16 button)
  {
    ASSERT_TRUE(g_fighter_input.Enabled());
    g_fighter_input.Read({});
    g_fighter_input.Read(GCPadStatus{.button = button});
  }

  // Returns once START went through or was refused.
  void EnterAndStart(TwoHands& game, const std::array<TwoHands::Hand, 2>& last, bool at_once)
  {
    Enter(game, last);
    FighterFrames(game, at_once ? 2 : 400);
    EXPECT_FALSE(FindAsked());  // Never without their START.
    ASSERT_NO_FATAL_FAILURE(PressOnFighters(PAD_BUTTON_START));
    FighterFrames(game, 700);
  }

  void LeaveFighters()
  {
    ClearFind();
    live->StopPicking();
    JoinPanel::Close();
    SecondSeat::ClearSteering();
  }

  // r162, 05:28Z: START after a match said "Pick your fighter again first". The player's own last
  // pick, also one placed offline since, goes back on their card, and START takes what lies there.
  void CheckStartAfterAMatch()
  {
    using Choice = SecondSeat::Choice;
    const MenuRam ram(system);
    const Common::ScopeGuard cleanup([&] {
      LeaveFighters();
      SecondSeat::ForgetPickForTests();
    });
    constexpr Choice OWN{0x08, 3}, SAME_FIGHTER{0x08, 5}, OTHER{0x12, 0}, NEW{0x07, 2};
    enum class Offline { Nothing, Placed, PlacedAndLifted };
    for (const bool first : {true, false})
    {
      for (const Choice other : {OTHER, SAME_FIGHTER})
      {
        for (const Offline offline : {Offline::Nothing, Offline::Placed, Offline::PlacedAndLifted})
        {
          for (const bool at_once : {false, true})
          {
            SCOPED_TRACE(fmt::format("was {}, against {:#x}/{}, offline {}, START {}",
                                     first ? "P1" : "P2", other.slot, other.costume,
                                     static_cast<int>(offline), at_once ? "at once" : "later"));
            SecondSeat::ForgetPickForTests();
            TwoHands game{ram};
            ASSERT_NO_FATAL_FAILURE(FirstOpponent(game, first, OWN, other));
            const auto last = game.hands;
            game.Reopen(false);
            game.Play(30, false);
            if (offline != Offline::Nothing)
            {
              game.Lift(0);
              game.Play(5, false);
              game.Pick(0, NEW);
              game.Play(5, false);
            }
            if (offline == Offline::PlacedAndLifted)
            {
              game.Lift(0);
              game.Play(5, false);
            }
            const Choice own = offline == Offline::Nothing ? OWN : NEW;
            ASSERT_NO_FATAL_FAILURE(EnterAndStart(game, last, at_once));
            EXPECT_TRUE(FindAsked());
            EXPECT_EQ(live->m_fighter_pick, std::optional(own));
            EXPECT_FALSE(game.hands[0].in_hand);
            EXPECT_EQ(game.hands[0].token, own);  // On the screen is what is played.
            LeaveFighters();
          }
        }
      }
    }
  }

  // Random can't be steered to, so nothing moves by itself. After a match as P1 the card shows what
  // their Random became, and START takes that, as before. After one as P2 it shows the last
  // opponent's fighter: never theirs, also when they placed Random on P1 since.
  void CheckStartWithRandomStored()
  {
    using Choice = SecondSeat::Choice;
    const MenuRam ram(system);
    const Common::ScopeGuard cleanup([&] {
      LeaveFighters();
      SecondSeat::ForgetPickForTests();
    });
    constexpr Choice RANDOM{SecondSeat::RANDOM, 0}, BECAME{0x11, 1}, OWN{0x08, 3}, OTHER{0x12, 0};
    for (const bool first : {true, false})
    {
      for (const bool at_once : {false, true})
      {
        SCOPED_TRACE(fmt::format("was P{}, START {}", first ? 1 : 2, at_once ? "at once" : "later"));
        SecondSeat::ForgetPickForTests();
        TwoHands game{ram};
        ASSERT_NO_FATAL_FAILURE(FirstOpponent(game, first, first ? RANDOM : OWN, OTHER));
        auto last = game.hands;
        if (first)
        {
          last[0].token = BECAME;
        }
        else
        {
          game.Reopen(false);
          game.Play(30, false);
          game.Lift(0);
          game.Play(5, false);
          game.Pick(0, RANDOM);
          game.Play(5, false);
        }
        ASSERT_NO_FATAL_FAILURE(EnterAndStart(game, last, at_once));
        EXPECT_EQ(FindAsked(), first);
        EXPECT_EQ(live->m_fighter_pick, first ? std::optional(BECAME) : std::nullopt);
        EXPECT_FALSE(live->m_fighter_start);
        EXPECT_FALSE(game.hands[0].in_hand);
        EXPECT_EQ(game.hands[0].token, first ? BECAME : OTHER);
        LeaveFighters();
      }
    }
  }

  // Putting their fighter back ends by itself or with the screen, and Orca's pads with it.
  void CheckPuttingBackEnds()
  {
    using Choice = SecondSeat::Choice;
    const MenuRam ram(system);
    const Common::ScopeGuard cleanup([&] {
      LeaveFighters();
      SelectExit::Stop();
      SecondSeat::ForgetPickForTests();
    });
    constexpr Choice OWN{0x08, 3}, OTHER{0x12, 0}, FOX{0x07, 2};
    enum class End { Unreadable, B, Scene };
    for (const End end : {End::Unreadable, End::B, End::Scene})
    {
      SCOPED_TRACE(static_cast<int>(end));
      SecondSeat::ForgetPickForTests();
      TwoHands game{ram};
      ASSERT_NO_FATAL_FAILURE(FirstOpponent(game, false, OWN, OTHER));
      const auto last = game.hands;
      if (end == End::Unreadable)
      {
        game.unreadable = true;
        ASSERT_NO_FATAL_FAILURE(EnterAndStart(game, last, true));
        EXPECT_FALSE(live->m_fighter_start);  // Refused, not waiting for good.
        EXPECT_EQ(live->m_fighter_mode, OnlineMode::Unranked);
      }
      else
      {
        Enter(game, last);
        for (int frame = 0; frame < 100 && !game.hands[0].in_hand; ++frame)
          FighterFrames(game, 1);
        ASSERT_TRUE(game.hands[0].in_hand);
        FighterFrames(game, 5);
        EXPECT_TRUE(SecondSeat::OwnDrives());
        if (end == End::B)
        {
          ASSERT_NO_FATAL_FAILURE(PressOnFighters(PAD_BUTTON_B));
        }
        else
        {
          ram.Show("muMenuMain", "sqMenuMain");
        }
        live->PickBeforeSearch(system);
        EXPECT_FALSE(live->m_fighter_mode);
        game.Play(1, false);
      }
      EXPECT_FALSE(FindAsked());
      EXPECT_FALSE(SecondSeat::OwnDrives());
      EXPECT_FALSE(SecondSeat::Pad(1));
      SelectExit::Stop();
      if (end == End::Unreadable)
      {
        // The panel is back: they pick for themselves, and START goes on.
        game.unreadable = false;
        FighterFrames(game, 30);
        game.Lift(0);
        FighterFrames(game, 5);
        game.Pick(0, FOX);
        FighterFrames(game, 5);
        ASSERT_NO_FATAL_FAILURE(PressOnFighters(PAD_BUTTON_START));
        FighterFrames(game, 5);
        EXPECT_TRUE(FindAsked());
        EXPECT_EQ(live->m_fighter_pick, std::optional(FOX));
      }
      LeaveFighters();
    }
  }

  // One START of 3 to 5 frames, as a hand gives it, in the first moments of the fighter screen, by a
  // player who never touches the hand: the fighter of the last game still lies there. What should
  // happen: with their own pick known, that START counts, and they search with it. With nothing
  // known, either the fighter that lies there or nothing at all. Never another one, never none.
  // Only a START already down at the first read after the screen opened may still be the last page's,
  // and does nothing. The next one counts.
  void CheckBriefFirstStart()
  {
    using Choice = SecondSeat::Choice;
    const MenuRam ram(system);
    const Common::ScopeGuard cleanup([&] {
      LeaveFighters();
      SecondSeat::ForgetPickForTests();
    });
    constexpr Choice OWN{0x08, 3}, OTHER{0x12, 0};
    for (const bool known : {true, false})
    {
      for (const bool first : {true, false})
      {
        for (const int held : {3, 4, 5})
        {
          for (const int from : {0, 1, 2, 3})
          {
            SCOPED_TRACE(fmt::format("own pick {}, was P{}, START down for frames {} to {}",
                                     known ? "known" : "unknown", first ? 1 : 2, from,
                                     from + held - 1));
            SecondSeat::ForgetPickForTests();
            TwoHands game{ram};
            ASSERT_NO_FATAL_FAILURE(FirstOpponent(game, first, OWN, OTHER));
            const auto last = game.hands;
            if (!known)
              SecondSeat::ForgetPickForTests();
            Enter(game, last);
            for (int frame = 0; frame < 700 && !FindAsked(); ++frame)
            {
              const u16 button = frame >= from && frame < from + held ? PAD_BUTTON_START : 0;
              g_fighter_input.Read(GCPadStatus{.button = button});
              FighterFrames(game, 1);
            }
            EXPECT_FALSE(game.hands[0].in_hand);
            EXPECT_FALSE(live->m_fighter_start);
            const Choice lies = known ? OWN : last[0].token;
            EXPECT_EQ(game.hands[0].token, lies);
            // Frame 0 is the one the screen opens in, so frame 1 is the first read after it.
            if (known)
            {
              EXPECT_EQ(FindAsked(), from > 1);
            }
            if (FindAsked())
            {
              EXPECT_EQ(live->m_fighter_pick, std::optional(lies));
            }
            else
            {
              EXPECT_FALSE(live->m_fighter_pick);
            }
            if (known && !FindAsked())
            {
              ASSERT_NO_FATAL_FAILURE(PressOnFighters(PAD_BUTTON_START));
              FighterFrames(game, 5);
              EXPECT_TRUE(FindAsked());
              EXPECT_EQ(live->m_fighter_pick, std::optional(OWN));
            }
            LeaveFighters();
          }
        }
      }
    }
  }

  // The first search of the evening: nothing of theirs is stored, so nothing moves by itself.
  void CheckFirstStartOfTheEvening()
  {
    using Choice = SecondSeat::Choice;
    const MenuRam ram(system);
    const Common::ScopeGuard cleanup([&] {
      LeaveFighters();
      SecondSeat::ForgetPickForTests();
    });
    constexpr Choice FOX{0x07, 2};
    SecondSeat::ForgetPickForTests();
    TwoHands game{ram};
    ASSERT_NO_FATAL_FAILURE(EnterAndStart(game, {}, false));
    EXPECT_FALSE(FindAsked());
    EXPECT_TRUE(game.hands[0].in_hand);
    EXPECT_FLOAT_EQ(game.hands[0].x, TwoHands::Hand{}.x);
    EXPECT_FLOAT_EQ(game.hands[0].y, TwoHands::Hand{}.y);
    EXPECT_FALSE(SecondSeat::Pad(1));
    game.Pick(0, FOX);
    game.Play(5, false);
    ASSERT_NO_FATAL_FAILURE(PressOnFighters(PAD_BUTTON_START));
    FighterFrames(game, 5);
    EXPECT_TRUE(FindAsked());
    EXPECT_EQ(live->m_fighter_pick, std::optional(FOX));
  }

  void CheckTeamsReturn()
  {
    SecondSeat::ForgetPickForTests();
    const MenuRam ram(system);
    const Common::ScopeGuard cleanup([&] {
      live->StopPicking();
      JoinPanel::Close();
      SelectExit::Stop();
    });
    live->m_online_mode = OnlineMode::Teams;
    live->m_results = 0xf;
    live->AfterMeshMatch();
    ASSERT_EQ(live->m_fighter_mode, OnlineMode::Teams);
    ASSERT_TRUE(live->m_fighter_entry);
    EXPECT_EQ(live->m_fighter_entry->results, 0xf);
    EXPECT_FALSE(live->m_ask);
    ram.Show("muMenuMain", "sqMenuMain");
    live->Menu(system, false);
    EXPECT_EQ(ram.ExitCode(), 1u);
    ram.Show("scSelctCharacter", "sqVsMelee");
    live->Menu(system, false);
    EXPECT_TRUE(g_fighter_input.Enabled());
    EXPECT_FALSE(FindAsked());
    live->m_fighter_search = true;
    JoinPanel::WaitForSearch();
    for (int count = 1; count < 4; ++count)
    {
      live->OnYouGame({YouGame::News::Kind::Status, "Looking for players..."});
      EXPECT_TRUE(Orca::UX::TextEntry::PadCaptured());
      EXPECT_TRUE(live->m_fighter_search);
    }
    JoinPanel::ChooseForTests(JoinPanel::Choice::Cancel);
    live->Menu(system, false);
    EXPECT_FALSE(Orca::UX::TextEntry::Capturing());
    EXPECT_EQ(live->m_fighter_mode, OnlineMode::Teams);
    EXPECT_TRUE(g_fighter_input.Enabled());
    EXPECT_FALSE(FindAsked());
    live->m_fighter_search = true;
    JoinPanel::WaitForSearch(OnlineMode::Teams);
    YouGame::OverlayLeaveForTests();
    live->Menu(system, false);
    EXPECT_FALSE(live->m_fighter_search);
    EXPECT_EQ(live->m_fighter_mode, OnlineMode::Teams);
    EXPECT_TRUE(g_fighter_input.Enabled());
    EXPECT_FALSE(JoinPanel::WantsMappedA());
    EXPECT_FALSE(FindAsked());
    live->StopPicking();
    // A private room never goes to the fighters or asks for a new search: back to its room or the menu.
    live->m_online_mode = OnlineMode::RoomTeams;
    live->AfterMeshMatch();
    EXPECT_FALSE(live->m_fighter_mode);
    EXPECT_FALSE(live->m_ask);
  }
  // A random 2v2 whose room failed while everyone still picks: Menu hears the finder's Failed before
  // the match's own update sees its void. `overlay`: this player left with the app's button instead.
  void CheckTeamsDropWhilePicking(bool overlay, JoinPanel::Choice panel = JoinPanel::Choice::None,
                                  bool known = false)
  {
    const MenuRam ram(system);
    // A started game has this layer. Without it a 2v2 has nowhere to plug in P3 and P4.
    struct Session final : Config::ConfigLayerLoader
    {
      Session() : ConfigLayerLoader(Config::LayerType::Netplay) {}
      void Load(Config::Layer*) override {}
      void Save(Config::Layer*) override {}
    };
    Config::AddLayer(std::make_unique<Session>());
    const Common::ScopeGuard cleanup([&] {
      live->StopPicking();
      live->CloseSession("checked");
      JoinPanel::Close();
      SelectExit::Stop();
      Config::RemoveLayer(Config::LayerType::Netplay);
    });
    const auto group = Omc::Test::MakeAdmittedGroup(std::string(Orca::Mod::EngineVersion()), FRAME_US,
                                                    MAX_PREDICTION, false);
    ASSERT_TRUE(group);
    live->m_fingerprint = Fingerprint{};
    YouGame::News news{YouGame::News::Kind::Matched};
    news.queued = true;
    news.mode = OnlineMode::Teams;
    news.mesh = group->Handoff();
    ASSERT_TRUE(news.mesh);
    live->OnYouGame(news);
    ASSERT_TRUE(live->m_mesh);
    const auto since = std::chrono::steady_clock::now();
    while (!group->Pump(live->NowUs()) || !live->m_connected)
    {
      live->UpdateMesh(nullptr);
      ASSERT_FALSE(live->m_closed) << live->m_message;
      ASSERT_LT(std::chrono::steady_clock::now() - since, 5s);
      std::this_thread::sleep_for(1ms);
    }
    live->EndEntry();
    ram.Show("scSelctCharacter", "sqVsMelee");

    YouGame::News failed{YouGame::News::Kind::Failed, "The multiplayer match ended for everyone."};
    failed.mode = OnlineMode::Teams;
    failed.mesh = news.mesh;
    if (panel != JoinPanel::Choice::None)
    {
      JoinPanel::WaitRoster(live->m_mesh->Lineup(), 0, true);
      JoinPanel::ChooseForTests(panel);
      live->Menu(system, false);
      ASSERT_TRUE(live->m_player_quit);
    }
    else if (overlay)
    {
      YouGame::OverlayLeaveForTests();
      live->Menu(system, false);
    }
    else
    {
      if (known)
      {
        picojson::value remaining;
        ASSERT_TRUE(picojson::parse(remaining, R"([{"id":"1"},{"id":"3"},{"id":"0"}])").empty());
        news.mesh->NoteDeparture(remaining);
      }
      news.mesh->void_all = true;
      live->OnYouGame(failed);
    }
    ASSERT_TRUE(live->m_mesh) << "the match ended without its own way out";
    EXPECT_FALSE(JoinPanel::WantsMappedA());
    if (!live->m_closed)
      live->UpdateMesh(nullptr);
    ASSERT_TRUE(live->m_closed);
    const bool left = overlay || panel != JoinPanel::Choice::None;
    EXPECT_EQ(live->m_message, left  ? "You left the match" :
                               known ? "P3 left. This match doesn't count." :
                                       "This match doesn't count: a player disconnected");
    live->m_results = 0;
    live->AfterMeshMatch();
    EXPECT_EQ(live->m_fighter_mode, OnlineMode::Teams);
    EXPECT_TRUE(live->m_fighter_entry);
    // In a fight the match's end comes first and the finder's word after it: nothing changes.
    live->OnYouGame(failed);
    EXPECT_EQ(live->m_fighter_mode, OnlineMode::Teams);
    EXPECT_FALSE(JoinPanel::WantsMappedA());
    EXPECT_FALSE(FindAsked());
  }

  // Found, but the match never reached this game: a sentence, and the fighters again.
  void CheckTeamsFailedStart()
  {
    const MenuRam ram(system);
    const Common::ScopeGuard cleanup([&] {
      live->StopPicking();
      JoinPanel::Close();
      SelectExit::Stop();
    });
    ram.Show("scSelctCharacter", "sqVsMelee");
    for (const bool found : {true, false})
    {
      live->m_fighter_mode = OnlineMode::Teams;
      live->m_fighter_search = true;
      live->m_fighter_pick = SecondSeat::Choice{7, 3};
      JoinPanel::WaitForSearch();
      YouGame::News failed{YouGame::News::Kind::Failed, "Couldn't start the match. Try again."};
      failed.mode = OnlineMode::Teams;
      failed.queued = found;
      live->OnYouGame(failed);
      EXPECT_FALSE(live->m_fighter_search);
      EXPECT_EQ(live->m_fighter_mode.has_value(), found);
      // Any other end of a search (no service, not signed in) stays on the panel, to be read.
      EXPECT_EQ(JoinPanel::WantsMappedA(), !found);
      EXPECT_FALSE(FindAsked());
    }
  }

  void CheckTeamsVersionRefusal()
  {
    const MenuRam ram(system);
    const Common::ScopeGuard cleanup([&] {
      live->StopPicking();
      JoinPanel::Close();
      SelectExit::Stop();
    });
    ram.Show("scSelctCharacter", "sqVsMelee");
    live->m_fighter_mode = OnlineMode::Teams;
    live->m_fighter_search = true;
    JoinPanel::WaitForSearch(OnlineMode::Teams);
    YouGame::News failed{YouGame::News::Kind::Failed, "Update your game to play this mode."};
    failed.mode = OnlineMode::Teams;
    failed.refused = "unsupported_version";
    live->OnYouGame(failed);
    EXPECT_FALSE(live->m_fighter_search);
    EXPECT_FALSE(live->m_fighter_mode);
    EXPECT_FALSE(FindAsked());
    EXPECT_EQ(JoinPanel::MessageForTests(), failed.text);
  }

  // Searching again can't help such a copy: back to the online menu with the reason, whichever way
  // the search began, and nothing left that would search on.
  void CheckNoOnlinePlayForThisCopy()
  {
    const MenuRam ram(system);
    const auto clean = [&] {
      live->StopPicking();
      JoinPanel::Close();
      SelectExit::Stop();
      ClearFind();
    };
    const Common::ScopeGuard cleanup([&] { clean(); });
    ram.Show("scSelctCharacter", "sqVsMelee");
    for (const char* refused : {"update_required", "old_build", "build_replaced", "app_not_ready"})
    {
      for (const auto& row : ONLINE_MODES)
      {
        for (const bool fighters : {true, false})
        {
          SCOPED_TRACE(fmt::format("{} {} {}", refused, row.name, fighters));
          clean();
          if (fighters)
          {
            live->m_fighter_mode = row.mode;
            live->m_fighter_search = true;
          }
          JoinPanel::WaitForSearch(row.mode, "PLAY#314");
          JoinPanel::NewVersion("newer");
          YouGame::News failed{YouGame::News::Kind::Failed, "The reason."};
          failed.mode = row.mode;
          failed.refused = refused;
          failed.room = "longroom1234";
          live->OnYouGame(failed);
          EXPECT_FALSE(live->m_fighter_search);
          EXPECT_FALSE(live->m_fighter_mode);
          EXPECT_FALSE(FindAsked());
          EXPECT_TRUE(live->m_retry_room.empty());
          EXPECT_EQ(JoinPanel::MessageForTests(), failed.text);
          EXPECT_TRUE(JoinPanel::CodeForTests().empty());
          EXPECT_FALSE(JoinPanel::SearchingFromMenu());
        }
      }
      // The page's own search: its panel, without the room to try again.
      clean();
      YouGame::News failed{YouGame::News::Kind::Failed, "The reason."};
      failed.refused = refused;
      failed.room = "longroom1234";
      live->OnYouGame(failed);
      EXPECT_TRUE(live->m_retry_room.empty()) << refused;
      EXPECT_EQ(JoinPanel::MessageForTests(), failed.text) << refused;
      EXPECT_FALSE(FindAsked());
    }
  }

  void CheckNewVersionLine()
  {
    const Common::ScopeGuard close([] { JoinPanel::Close(); });
    JoinPanel::WaitForSearch();
    const auto status = JoinPanel::MessageForTests();
    JoinPanel::ChooseForTests(JoinPanel::Choice::Cancel);
    live->OnYouGame({YouGame::News::Kind::NewVersion, "A newer one."});
    EXPECT_EQ(JoinPanel::MessageForTests(), status + "\nA newer one.");
    EXPECT_EQ(JoinPanel::Take().choice, JoinPanel::Choice::Cancel);  // not swallowed
    live->OnYouGame({YouGame::News::Kind::Status, "Still looking."});
    EXPECT_EQ(JoinPanel::MessageForTests(), "Still looking.\nA newer one.");
    JoinPanel::Close();
    EXPECT_TRUE(JoinPanel::MessageForTests().empty());
    JoinPanel::WaitForSearch();
    EXPECT_EQ(JoinPanel::MessageForTests(), status);
  }

  // This player's token in the hand on P1 for a while, as SecondSeat sees every frame of a select.
  void HoldToken(const MenuRam& ram)
  {
    ram.Fighter(true);
    for (int frame = 0; frame < 30; ++frame)
      SecondSeat::Frame(ram.G(), false, false, SecondSeat::SelectPorts(true), {});
  }
  // And put down there with their A.
  void PlaceToken(const MenuRam& ram)
  {
    TwoHands::PressA();
    ram.Fighter(false);
    SecondSeat::Frame(ram.G(), false, false, SecondSeat::SelectPorts(true), {});
  }

  // The code typed before the fighters is still the search's after them, and after a cancel.
  void CheckTypedCodeSurvivesThePick()
  {
    const MenuRam ram(system);
    const Common::ScopeGuard cleanup([&] {
      live->StopPicking();
      JoinPanel::Close();
      SelectExit::Stop();
      live->FindFromMenu({});
      ClearFind();
    });
    // UNRANKED stands in for the modes with a code: it needs no pool from the app.
    for (const auto& typed : {OnlineSearch{OnlineMode::Unranked, "PLAY#314"},
                              OnlineSearch{OnlineMode::Unranked, ""}})
    {
      live->BeginFighters(typed.mode, SelectExit::OWN_PORT, typed.code);
      live->m_fighter_entry.reset();
      ram.Show("scSelctCharacter", "sqVsMelee");
      HoldToken(ram);
      PlaceToken(ram);
      for (int search = 0; search < 2; ++search)
      {
        live->PickBeforeSearch(system);
        ASSERT_TRUE(g_fighter_input.Enabled());
        GCPadStatus pad;
        g_fighter_input.Read(pad);
        pad.button = PAD_BUTTON_START;
        g_fighter_input.Read(pad);
        live->PickBeforeSearch(system);
        EXPECT_FALSE(FindAsked());
        live->PickBeforeSearch(system);
        ASSERT_TRUE(FindAsked());
        EXPECT_EQ(live->m_search, typed);
        ClearFind();
        live->m_search = {};
        JoinPanel::ChooseForTests(JoinPanel::Choice::Cancel);
        live->Menu(system, false);
      }
      live->StopPicking();
      EXPECT_TRUE(live->m_fighter_code.empty());
    }
  }

  enum class SearchStart { Placed, Lifted, Cancelled, Results, Late };

  void CheckSearchStart(SearchStart step)
  {
    const MenuRam ram(system);
    SecondSeat::ClearSteering();
    SecondSeat::ForgetPickForTests();
    JoinPanel::Close();
    const Common::ScopeGuard cleanup([&] {
      live->CloseSession("search start test");
      live->StopPicking();
      SecondSeat::ClearSteering();
      JoinPanel::Close();
      SelectExit::Stop();
    });
    if (step == SearchStart::Results)
    {
      ram.Show("scVsResult", "sqVsMelee");
      JoinPanel::Ask();
      JoinPanel::ChooseForTests(JoinPanel::Choice::Find);
      live->Menu(system, true);
      EXPECT_FALSE(live->m_search_start);
    }
    else
    {
      live->BeginFighters(OnlineMode::Unranked);
      live->m_fighter_entry.reset();
      ram.Show("scSelctCharacter", "sqVsMelee");
      HoldToken(ram);
      PlaceToken(ram);
      live->Menu(system, false);
      ASSERT_TRUE(g_fighter_input.Enabled());
      g_fighter_input.Read({});
      g_fighter_input.Read(GCPadStatus{.button = PAD_BUTTON_START});
      live->Menu(system, false);
      EXPECT_FALSE(live->m_search_start);  // START waits until the card has shown one pick twice.
      live->Menu(system, false);
      ASSERT_EQ(live->m_search_start, (SecondSeat::Choice{7, 3}));
      live->OnYouGame({YouGame::News::Kind::Status, "Looking for an opponent..."});
      if (step == SearchStart::Lifted)
      {
        ram.Fighter(true);
        live->Menu(system, false);
        EXPECT_FALSE(live->m_search_start);
        ram.Fighter(false);  // Putting it down again doesn't repeat the search Start.
      }
      if (step == SearchStart::Cancelled)
      {
        JoinPanel::ChooseForTests(JoinPanel::Choice::Cancel);
        live->Menu(system, false);
        EXPECT_FALSE(live->m_fighter_search);
      }
    }
    YouGame::News news{YouGame::News::Kind::Matched};
    news.queued = step != SearchStart::Cancelled;
    news.mode = news.queued ? OnlineMode::Unranked : OnlineMode::Room;
    news.player = step == SearchStart::Late ? 0 : 1;
    news.text = Live::NewCode();
    news.link.ctx = live.get();
    news.link.send = [](void*, const void*, size_t) {};
    news.link.read = [](void*, u8*, u32) -> size_t { return 0; };
    news.link.done = [](void*) {};
    omc_key player{};
    ASSERT_EQ(omc_key_new(&player), 0);
    news.me = Signing::Guest(player, OMC_BPP0_PROFILE, std::time(nullptr));
    ASSERT_TRUE(news.me);
    live->OnYouGame(news);
    ASSERT_TRUE(live->m_session);
    const bool automatic = step == SearchStart::Placed || step == SearchStart::Late;
    EXPECT_EQ(SecondSeat::SearchPick().has_value(), automatic);
    // The match's own event, which also closes the search panel. Until then the panel has the pad,
    // and an A pressed there picks no fighter.
    omc0_event connected{};
    connected.type = OMC0_CONNECTED;
    live->OnEvent(connected);
    ASSERT_TRUE(live->m_connected);
    ASSERT_FALSE(Orca::UX::TextEntry::PadCaptured());
    ram.Show("muMenuMain", "sqMenuMain");
    live->FoundOpponent(system);
    ASSERT_TRUE(live->m_found);
    ram.Show("scSelctCharacter", "sqVsMelee");
    const auto ports = SecondSeat::SelectPorts(live->m_host);
    ram.Fighter(!automatic, ports.own);
    ram.Fighter(step == SearchStart::Late, ports.other, 8, 0);
    live->FoundOpponent(system);
    ASSERT_FALSE(live->m_found);
    const auto frame = [&] {
      SecondSeat::Frame(ram.G(), true, false, ports, std::nullopt, 0);
      return SecondSeat::OwnPad({}).button & PAD_BUTTON_START;
    };
    if (!automatic)
    {
      // A manual pick comes after the new panels have settled. Don't model
      // the old port's token as an immovable token from a previous match.
      for (int i = 0; i < 60; ++i)
        ASSERT_EQ(frame(), 0);
      TwoHands::PressA();
      ram.Fighter(false, ports.own);
    }
    if (step == SearchStart::Late)
    {
      // An older opponent is still on the fighter screen for 30 seconds.
      for (int i = 0; i < 1800; ++i)
        ASSERT_EQ(frame(), 0);
      ram.Fighter(false, ports.other, 8, 0);
    }
    bool started = false;
    for (int i = 0; i < 90 && !started; ++i)
      started = frame() != 0;
    EXPECT_EQ(started, automatic);
    if (!automatic)
    {
      EXPECT_EQ(SecondSeat::OwnPad(GCPadStatus{.button = PAD_BUTTON_START}).button, PAD_BUTTON_START);
      return;
    }
    ram.Show("scSelStage", "sqVsMelee");
    for (int i = 0; i < 90; ++i)
      ASSERT_EQ(frame(), 0);
  }

  void CheckSearchTakeover()
  {
    const MenuRam ram(system);
    const Common::ScopeGuard cleanup([] { SecondSeat::ClearSteering(); });
    ram.Show("scSelctCharacter", "sqVsMelee");
    ram.Fighter(false);
    for (u16 button : std::array<u16, 4>{PAD_BUTTON_B, PAD_BUTTON_A, PAD_TRIGGER_Z, 0})
    {
      SecondSeat::ClearSteering();
      SecondSeat::SetSearchPick(SecondSeat::Choice{7, 3});
      SecondSeat::RestoreSearchPick();
      ram.Fighter(true, 1, 8, 0);
      const auto frame = [&] {
        SecondSeat::Frame(ram.G(), true, false, {0, 1}, std::nullopt, 0);
      };
      for (int i = 0; i < 360; ++i)
        frame();
      ASSERT_TRUE(SecondSeat::OwnDrives());
      ram.Fighter(false, 1, 8, 0);
      frame();
      GCPadStatus input;
      input.button = button;
      if (!button)
        input.stickX = 255;
      const auto pad = SecondSeat::OwnPad(input);
      EXPECT_EQ(pad.button, input.button);
      EXPECT_EQ(pad.stickX, input.stickX);
      EXPECT_FALSE(SecondSeat::OwnDrives());
      for (int i = 0; i < 90; ++i)
      {
        frame();
        ASSERT_EQ(SecondSeat::OwnPad({}).button & PAD_BUTTON_START, 0);
      }
    }
  }

  void CheckRankedEntryFailures()
  {
    const MenuRam ram(system);
    const Common::ScopeGuard cleanup([&] {
      live->StopPicking();
      JoinPanel::Close();
      SelectExit::Stop();
    });
    ram.Show("muMenuMain", "sqMenuMain");
    live->BeginFighters(OnlineMode::Ranked);
    live->m_fighter_entry->deadline_us = 0;
    live->PickBeforeSearch(system);
    EXPECT_EQ(JoinPanel::MessageForTests(), "Couldn't open character select. Try again.");
    EXPECT_FALSE(live->m_fighter_mode);
    EXPECT_FALSE(FindAsked());

    // The pool disappeared between opening character select and pressing START.
    ASSERT_FALSE(YouGame::ModeReady(OnlineMode::Ranked));
    live->BeginFighters(OnlineMode::Ranked);
    live->m_fighter_entry.reset();
    ram.Show("scSelctCharacter", "sqVsMelee");
    ram.Fighter(false);
    live->PickBeforeSearch(system);
    g_fighter_input.Read({});
    g_fighter_input.Read(GCPadStatus{.button = PAD_BUTTON_START});
    live->PickBeforeSearch(system);
    live->PickBeforeSearch(system);
    EXPECT_EQ(JoinPanel::MessageForTests(), "Ranked isn't available right now");
    EXPECT_FALSE(live->m_fighter_mode);
    EXPECT_FALSE(FindAsked());
  }

  void CheckPickBeforeSearch()
  {
    SecondSeat::ForgetPickForTests();
    const MenuRam ram(system);
    const Common::ScopeGuard cleanup([&] {
      live->StopPicking();
      JoinPanel::Close();
      SelectExit::Stop();
    });
    ram.Show("muMenuMain", "sqMenuMain");
    JoinPanel::Close();
    JoinPanel::Arm();
    JoinPanel::PlayOnline();
    live->Menu(system, false);
    EXPECT_FALSE(FindAsked());
    EXPECT_EQ(ram.ExitCode(), 0u);
    JoinPanel::ChooseForTests(JoinPanel::Choice::Fighter);
    live->Menu(system, false);
    live->Menu(system, false);
    EXPECT_EQ(ram.ExitCode(), 1u);
    EXPECT_FALSE(FindAsked());

    ram.Show("scSelctCharacter", "sqVsMelee");
    HoldToken(ram);
    live->Menu(system, false);
    ASSERT_TRUE(g_fighter_input.Enabled());
    const auto read = [](u16 buttons) {
      GCPadStatus pad;
      pad.button = buttons;
      return g_fighter_input.Read(pad).button;
    };
    EXPECT_EQ(read(PAD_BUTTON_START), 0);
    read(0);
    EXPECT_EQ(read(PAD_BUTTON_START | PAD_BUTTON_A), PAD_BUTTON_A);
    live->PickBeforeSearch(system);
    EXPECT_FALSE(FindAsked());  // hovering
    PlaceToken(ram);
    read(PAD_BUTTON_START);
    live->PickBeforeSearch(system);
    EXPECT_FALSE(FindAsked());  // held
    read(0);
    read(PAD_BUTTON_START);
    live->PickBeforeSearch(system);
    EXPECT_FALSE(FindAsked());  // one frame later
    live->PickBeforeSearch(system);
    ASSERT_TRUE(FindAsked());
    EXPECT_EQ(live->m_fighter_pick, (SecondSeat::Choice{7, 3}));
    EXPECT_FALSE(live->m_casual_select);
    EXPECT_TRUE(Orca::UX::TextEntry::PadCaptured());
    ClearFind();  // Simulate consumption without asking the finder for a real match.
    JoinPanel::ChooseForTests(JoinPanel::Choice::Cancel);
    live->Menu(system, false);
    EXPECT_FALSE(Orca::UX::TextEntry::Capturing());
    EXPECT_TRUE(g_fighter_input.Enabled());
    read(PAD_BUTTON_START);
    live->PickBeforeSearch(system);
    EXPECT_FALSE(FindAsked());
    read(0);
    EXPECT_EQ(read(PAD_BUTTON_B), PAD_BUTTON_B);  // Lift the fighter after cancelling.
    EXPECT_FALSE(live->m_fighter_pick);
    ram.Fighter(true);
    live->PickBeforeSearch(system);
    EXPECT_FALSE(Orca::UX::TextEntry::Capturing());
    EXPECT_TRUE(g_fighter_input.Enabled());
    read(0);
    EXPECT_EQ(read(PAD_BUTTON_B), 0);
    live->PickBeforeSearch(system);
    EXPECT_TRUE(Orca::UX::TextEntry::PadCaptured());
    EXPECT_FALSE(FindAsked());
    EXPECT_FALSE(g_fighter_input.Enabled());
    EXPECT_EQ(read(PAD_BUTTON_START | PAD_BUTTON_B), PAD_BUTTON_START | PAD_BUTTON_B);
  }
  void ClearFind()
  {
    live->m_find_menu = false;
    live->m_casual_select = false;
  }
  void SetWaitLobby(bool wait) { live->m_wait_lobby = wait; }
  // A match loading (its countdown), or none.
  void SetLoading(bool loading)
  {
    if (loading)
      live->BeginCountdown();
    else
      live->End();
  }

  void CheckRollbackLog()
  {
    const bool was_on = PeerWait::g_on.exchange(false);
    const Common::ScopeGuard restore([&] { PeerWait::g_on = was_on; });
    TestClock clock;
    UseTestClock(clock);
    omc0_event advance{};
    advance.type = OMC0_ADVANCE;
    advance.rolling_back = 1;
    live->m_events.assign(5, advance);
    advance.rolling_back = 0;
    live->m_events.push_back(advance);  // same batch, outside the rollback
    live->BeginRollbackLog(300);
    EXPECT_FALSE(live->m_rollback);

    PeerWait::g_on = true;
    live->m_early_decision = {Rollback::EarlyAdmission::Split, 5};
    live->BeginRollbackLog(300);
    ASSERT_TRUE(live->m_rollback);
    // A retry after rebuilding Whole must retain the first lookup and the admission.
    live->m_rollback->region_tag = 300;
    live->m_rollback->found = true;
    live->m_early_decision = {};
    omc0_event load{};
    load.type = OMC0_LOAD;
    load.frame = 300;
    EXPECT_FALSE(live->RunEvent(system, load));  // no Whole snapshot: abort
    EXPECT_TRUE(live->m_guest_lost);
    EXPECT_FALSE(live->m_rollback);
    EXPECT_EQ(PeerWait::TakeLine(),
              "omc rollback: early=Split early_depth=5 depth=5 target=300 current=305 "
              "tag=300 found=yes result=abort");
    EXPECT_FALSE(PeerWait::TakeLine());
  }

  void RunBatch(bool rollback)
  {
    if (!live->m_session)
      Open();
    live->m_port = std::make_unique<Rollback::RingPort>(system, MAX_PREDICTION, false);
    live->BeginCountdown();
    std::array<u8, 4 * OMC_BPP0_PAD_BYTES> inputs{42};
    omc0_event advance{};
    advance.type = OMC0_ADVANCE;
    advance.inputs = inputs.data();
    advance.frame = 1;
    advance.rolling_back = rollback;
    live->m_events.push_back(advance);
    if (rollback)
      live->m_events.push_back(advance);
    live->OnBoundary(system, Guest(system));
    ASSERT_TRUE(live->Running());
    EXPECT_EQ(live->m_ran, 1u);
    EXPECT_EQ(live->m_pads[0][0], 42);
    EXPECT_EQ(Rollback::IsResimulating(), rollback);
    if (rollback)
    {
      ASSERT_FALSE(live->m_events.empty());
      live->m_recovery.next = 1;
      live->m_recovery.pads.emplace_back();
      LoadWait::SetWaitedTicks(99);
    }
  }

  void CheckReset()
  {
    EXPECT_TRUE(live->Waiting());
    EXPECT_TRUE(live->Offline());
    EXPECT_FALSE(live->Finished());
    EXPECT_TRUE(live->m_events.empty());
    EXPECT_FALSE(live->m_ran);
    EXPECT_FALSE(live->m_recovery.next);
    EXPECT_TRUE(live->m_recovery.pads.empty());
    EXPECT_FALSE(live->m_port);
    EXPECT_FALSE(Rollback::RingPort::Active());
    EXPECT_FALSE(Rollback::IsResimulating());
    EXPECT_FALSE(Rollback::RerunHide::RerunFollows());
    EXPECT_EQ(LoadWait::WaitedTicks(), 0);
  }

  void PauseDuringLoad(bool stop)
  {
    Open();
    auto& cpu = system.GetCPU();
    ASSERT_TRUE(cpu.IsStepping());
    std::atomic<bool> resume = false;
    std::thread confirmation([&] {
      std::this_thread::sleep_for(25ms);
      if (stop)
        cpu.Stop();
      else
      {
        resume = true;
        cpu.SetStepping(false);
      }
    });
    const bool loaded = live->WaitFor(system, [&] { return resume.load(); });
    if (!loaded)
      live->GiveUp("interrupted test barrier");
    confirmation.join();
    EXPECT_EQ(loaded, !stop);
    EXPECT_TRUE(reason.empty());
    EXPECT_FALSE(live->m_closed);
    EXPECT_TRUE(live->m_session);
    if (!stop)
      RunBatch(false);
    Match::OnEmulationStop();
    EXPECT_EQ(reason, "quit");
  }

  void EarlyHost(bool threaded, bool valid)
  {
    UdpPtr guest(omc0_udp_open(0));
    ASSERT_TRUE(guest);
    int port = 49000;
    while (!live->m_udp && port < 49100)
      live->m_udp.reset(omc0_udp_open(static_cast<u16>(++port)));
    ASSERT_TRUE(live->m_udp);
    const std::string address = "127.0.0.1:" + std::to_string(port);
    const char* dest = address.c_str();
    ASSERT_EQ(omc0_udp_peers(guest.get(), &dest, 1), 0);
    auto h = ConfigForPeer(true);
    h.ctx = live.get();
    h.send = Live::SendPacket;
    live->m_session.reset(omc0_session_new(&h));
    ASSERT_TRUE(live->m_session);
    if (threaded)
      live->m_arrivals.Start(live->m_udp.get());
    auto g = ConfigForPeer(false);
    g.send = omc0_udp_send;
    g.ctx = guest.get();
    std::unique_ptr<omc0_session, Deleter<omc0_session_free>> peer(omc0_session_new(&g));
    ASSERT_TRUE(peer);
    int n = 0;
    const u64 now = omc0_now_us();
    const u8 junk[40]{};
    omc0_udp_send(guest.get(), junk, sizeof(junk));
    if (valid)
      omc0_update(peer.get(), now, &n);
    // macOS delivers loopback datagrams after sendto returns. The guest has to have reached the
    // host's socket: a host that has heard from nobody has nobody to tell.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    // Host has never called update or offered a fingerprint.
    Match::OnEmulationStop();
    omc0_udp_poll(guest.get(), peer.get(), 100000);
    const auto* events = omc0_update(peer.get(), now + 200000, &n);
    if (!valid)
      EXPECT_EQ(n, 0);
    else
    {
      ASSERT_EQ(n, 1);
      EXPECT_EQ(events[0].type, OMC0_LEFT);
      EXPECT_STREQ(events[0].text, "quit");
    }
  }

  // Two Orcas over real OMC0 sessions, the first one hosting, on one clock and in-memory links.
  struct TwoOrcas
  {
    struct Link
    {
      Link* peer;
      std::deque<std::vector<u8>> packets;
    };
    Link links[2]{};
    TestClock clock{1'000'000};
    std::unique_ptr<Live> seats[2];

    explicit TwoOrcas(LivePath path = LivePath::Standard)
    {
      for (auto& seat : seats)
        seat = std::make_unique<Live>(path);
    }
    ~TwoOrcas()
    {
      for (auto& seat : seats)
        seat->CloseSession("checked");
    }
    void Update(Live* seat)
    {
      if (!seat->m_session)  // this one left, as in Poll
        return;
      seat->ReceivePackets(0);
      for (const auto& e : seat->Update(clock.us))
        seat->OnEvent(e);
    }
    void Pass(u64 us)
    {
      for (const u64 end = clock.us + us; clock.us < end;)
      {
        clock.us += 50'000;
        for (auto& seat : seats)
          Update(seat.get());
      }
    }
  };
  void ConnectOrcas(TwoOrcas* pair, u8 layout_offers = 0)
  {
    using Link = TwoOrcas::Link;
    auto& links = pair->links;
    for (size_t i = 0; i < 2; ++i)
    {
      Live& seat = *pair->seats[i];
      auto c = ConfigForPeer(i == 0);
      c.build = "Orca 0.9.143";
      c.profile = OMC_BPP0_PROFILE;
      c.first_frame = OMC_BPP0_START_FRAME;
      c.hash_every = OMC_BPP0_EVERY;
      links[i].peer = &links[1 - i];
      c.ctx = &seat;
      c.send = Live::SendPacket;
      seat.m_link.ctx = &links[i];
      seat.m_link.send = [](void* ctx, const void* data, size_t n) {
        const auto* bytes = static_cast<const u8*>(data);
        static_cast<Link*>(ctx)->peer->packets.emplace_back(bytes, bytes + n);
      };
      seat.m_link.read = [](void* ctx, u8* data, u32) -> size_t {
        auto& packets = static_cast<Link*>(ctx)->packets;
        if (packets.empty())
          return 0;
        const size_t n = packets.front().size();
        std::memcpy(data, packets.front().data(), n);
        packets.pop_front();
        return n;
      };
      seat.m_link.done = [](void*) {};
      seat.m_clock = {&TestClock::Read, &pair->clock};
      seat.m_host = i == 0;
      seat.m_play = static_cast<u8>(i);
      seat.m_session.reset(omc0_session_new(&c));
      ASSERT_TRUE(seat.m_session);
      ASSERT_EQ(omc0_offer_mode(seat.m_session.get(), MODE, Fingerprint{}.data()), 0);
      if (layout_offers & (1u << i))
        ASSERT_EQ(omc0_offer_pad_layouts(seat.m_session.get()), 0);
      seat.m_offered = true;
    }
    pair->Pass(2'000'000);
    ASSERT_TRUE(pair->seats[0]->m_connected && pair->seats[1]->m_connected);
  }

  enum class RankedExit { BothFail, OneFails, Quit };

  void CheckRankedStart(RankedExit how)
  {
    system.GetCPU().SetStepping(false);
    TwoOrcas pair(LivePath::Script);
    ASSERT_NO_FATAL_FAILURE(ConnectOrcas(&pair));
    for (int slot : {0, 1})
    {
      auto& seat = *pair.seats[slot];
      ASSERT_TRUE(seat.m_set.Begin(OnlineMode::Ranked, slot,
          R"({"id":"00112233445566778899aabbccddeeff","winsRequired":2,"bestOf":3,"expires":5400000})",
          pair.clock.us));
      seat.m_started = true;
      seat.BeginCountdown();  // Even START isn't a frame played.
    }
    const int sends = YouGame::SetCallsForTests();
    const int leaves = YouGame::FailedStartCallsForTests();
    if (how == RankedExit::Quit)
      pair.seats[0]->Leave("quit", "You left the match");
    else
      EXPECT_FALSE(pair.seats[0]->GiveUp("the match's start was refused"));
    if (how == RankedExit::BothFail)
      pair.seats[1]->OnEvent({.type = OMC0_DESYNC});
    pair.Pass(750'000);  // Let even an in-play LEAVE through its final-input grace.
    for (auto& seat : pair.seats)
    {
      EXPECT_TRUE(seat->m_closed);
      EXPECT_EQ(seat->m_set.State(), MatchSet::Status::Void);
      EXPECT_TRUE(seat->m_set.Games().empty());
      seat->m_set.SendAbort();  // App quit during the linger.
    }
    EXPECT_EQ(YouGame::SetCallsForTests(), sends + (how == RankedExit::Quit ? 1 : 0));
    EXPECT_EQ(YouGame::FailedStartCallsForTests(), leaves + (how == RankedExit::Quit ? 0 : 2));
  }

  void CheckLayoutProposals(u8 offers)
  {
    system.GetCPU().SetStepping(false);
    const MenuRam ram(system);
    const Guest& g = ram.G();
    // MenuRam maps MEM1 only. Keep the fake global, select and tag table there.
    constexpr u32 global = 0x80e20000, select = 0x80e21000, records = 0x80e22000;
    g.Set32(OMC_BPP0_GLOBAL, global);
    g.Set32(global + 0x10, select);
    g.Set32(global + 0x28, records);
    g.Set16(records + 0xe0, 'A');
    auto layout = DEFAULT_LAYOUT;
    layout[0] = 2;
    g.Write(records + 0xf4, layout.data(), 12);
    TwoOrcas pair;
    ASSERT_NO_FATAL_FAILURE(ConnectOrcas(&pair, offers));
    auto& host = *pair.seats[0];
    auto& guest = *pair.seats[1];
    const u8 port = guest.PickPort();
    const auto expected = offers == 3 ? layout : DEFAULT_LAYOUT;
    ram.Show("scSelctCharacter", "sqVsMelee");
    ram.Fighter(true, host.PickPort(), 0, 0);
    ram.Fighter(true, port, 1, 0);
    const u32 area = 0x80e14000 + port * 0x1000;
    g.Set32(area + 0x1b0, port);
    g.Set32(area + 0x1c8, 0xffffffff);
    g.Set8(0x80585b00 + 16, 1);
    const Common::ScopeGuard cleanup([] {
      SecondSeat::ClearSteering();
      SecondSeat::ForgetPickForTests();
    });
    SecondSeat::ForgetPickForTests();
    // As in Live's frame boundary, let both panels settle and the guest take
    // ownership before expecting SELECT. No preview while the token is restored.
    guest.SendLivePick(g);
    EXPECT_FALSE(guest.m_sent_live);
    for (int i = 0; i < 45; ++i)
      SecondSeat::Frame(g, true, false, SecondSeat::SelectPorts(false), {});
    ASSERT_FALSE(SecondSeat::OwnRestoring());
    ASSERT_FALSE(SecondSeat::OwnWrong());
    guest.SendLivePick(g);
    ASSERT_TRUE(guest.m_sent_live);
    pair.Pass(200'000);
    ASSERT_TRUE(host.m_their_live);
    EXPECT_EQ(host.m_their_live->layout, DEFAULT_LAYOUT);
    g.Set32(area + 0x1c8, 0);  // Same fighter and costume. Only the tag changed.
    guest.SendLivePick(g);
    pair.Pass(200'000);
    EXPECT_EQ(host.m_their_live->layout, expected);
    g.Set8(select + 0xb8 + port * PLAYER_SIZE, 1);
    g.Set8(select + 0xb8 + port * PLAYER_SIZE + 0x18, 0);
    ram.Show("scSelStage", "sqVsMelee");
    const auto lock = EncodePicks(Picks{true, 0}, host.PickPort());
    ASSERT_EQ(omc0_propose(host.m_session.get(), lock.data(), lock.size()), 0);
    pair.Pass(100'000);
    ASSERT_TRUE(guest.m_their_picks.ready);
    guest.HoldForPicks(system, g);
    pair.Pass(100'000);
    ASSERT_TRUE(host.m_their_picks.ready);
    EXPECT_EQ(host.m_their_picks.layout, expected);
    g.Set8(records + 0xf4, 4);  // The early proposal already locked this game.
    ASSERT_TRUE(guest.Pick(system, g, 2));
    pair.Pass(100'000);
    EXPECT_EQ(host.m_their_picks.layout, expected);
    ASSERT_TRUE(host.Pick(system, g, 2));
    pair.Pass(200'000);
    ASSERT_TRUE(guest.m_next);
    EXPECT_TRUE(std::ranges::equal(guest.m_next->pad_layout[1], expected));
    EXPECT_TRUE(guest.Pick(system, g, 2));
    guest.m_next->pad_layout[1][0] = 0;
    EXPECT_FALSE(guest.Pick(system, g, 2));
  }

  // Our seat on the stage screen against a side that knows nothing of StageWait (0.9.98, and Brawl
  // Online, which locks in with no stage), over real OMC0 sessions. `early`: the host's SETUP comes
  // while our screen is open. Else our time runs out.
  // `picked`: the stage the other side chose, sent before our time is up when we host, and only
  // after our random one when they do.
  void CheckStageWait(bool hosting, bool early, u16 picked = NO_STAGE, bool back = false,
                      bool changed = false)
  {
    SCOPED_TRACE(fmt::format("hosting {}, early setup {}, their stage {:#x}", hosting, early, picked));
    system.GetCPU().SetStepping(false);
    const MenuRam ram(system);
    const Guest& g = ram.G();
    constexpr u32 base = 0x80e16000, select = base + 0x1000, task = 0x80E13800;
    g.Set32(0x805A00E0, base);
    g.Set32(base + 8, base + 0x2000);
    g.Set32(base + 0x10, select);
    g.Set32(base + 0x14, base + 0x3000);
    g.Set32(base + 0x1c, base + 0x4000);
    g.Set32(base + 0x24, base + 0x5000);
    for (u8 i = 0; i < 4; ++i)
    {
      const u32 slot = 0x80585b00 + 16 * i, files = base + 0x6000 + 4 * i;
      g.Set8(slot, i);
      g.Set32(slot + 8, files);
      g.Set8(files + 2, 0x0c);
    }
    if (changed)
    {
      // Put character 1 on a square the two-hand fixture can reach.
      g.Set8(0x80585b00 + 16, 0xff);
      g.Set8(0x80585b00 + 16 * 0x08, 1);
      g.Set32(0x80585b00 + 16 * 0x08 + 8, base + 0x6004);
    }
    g.Set8(select + 0xb8 + PLAYER_SIZE, 1);
    ram.Show("scSelStage", "sqVsMelee");
    g.Set32(0x80E11000 + 0x3AC, task);
    namespace S = Orca::UX::RankedPPlus;
    constexpr u32 cursor = 0x80E13C00;
    g.Set32(task + S::SSS_CURSOR, cursor);
    g.Set32(cursor + S::SSS_CURSOR_X, std::bit_cast<u32>(-31.0f));
    g.Set32(cursor + S::SSS_CURSOR_Y, std::bit_cast<u32>(0.0f));
    g.Set32(task + S::SSS_HOVERED, 0);

    TwoOrcas pair;
    const Common::ScopeGuard close([&] {
      if (back)
        SecondSeat::ClearSteering();
      SecondSeat::SetStagePad(std::nullopt);
    });
    ConnectOrcas(&pair);
    if (HasFatalFailure())
      return;
    const auto pass = [&](u64 us) { pair.Pass(us); };
    Live& ours = *pair.seats[hosting ? 0 : 1];
    Live& theirs = *pair.seats[hosting ? 1 : 0];

    // They lock in with a fighter and no stage; ours goes out as our screen opens.
    const auto lock = EncodePicks(Picks{true, static_cast<u8>(hosting ? 1 : 0)}, theirs.PickPort());
    ASSERT_EQ(omc0_propose(theirs.m_session.get(), lock.data(), lock.size()), 0);
    pass(100'000);
    ASSERT_TRUE(ours.m_their_picks.ready);
    ours.HoldForPicks(system, g);
    ours.TimeStagePick(g);
    ASSERT_TRUE(ours.m_told_stage);
    EXPECT_EQ(*ours.m_told_stage, 45u);
    EXPECT_FALSE(SecondSeat::OwnDrives());
    pass(500'000);

    u32 stage = 2;
    if (early)
    {
      ASSERT_FALSE(hosting);
      ASSERT_TRUE(theirs.Pick(system, g, stage));
    }
    const auto ports = SecondSeat::SelectPorts(hosting);
    const auto fighters = [&] {
      ours.TellTheyAreReady(g);
      ours.HoldForPicks(system, g);
      SecondSeat::Frame(g, true, false, ports, {}, SecondSeat::RESULTS_1V1, ours.AgreedFighter(g));
      ours.TimeStagePick(g);
    };
    if (back && !changed)
    {
      // The guest's withdrawal can cross a SETUP that is already on its way.
      SecondSeat::ClearSteering();
      SecondSeat::SetSearchPick(SecondSeat::Choice{ports.own, 0});
      SecondSeat::RestoreSearchPick();
      SecondSeat::Frame(g, true, false, ports, {});  // stage screen ended the search START
      ram.Show("scSelctCharacter", "sqVsMelee");
      ram.Fighter(false, 0, 0, 0);
      ram.Fighter(false, 1, 1, 0);
      for (int i = 0; i < 45; ++i)
        fighters();
      ASSERT_FALSE(SecondSeat::OwnRestoring());
      EXPECT_FALSE(ours.m_early);
      EXPECT_EQ(ours.m_told_fighter_seconds, std::optional<u32>(45));
      EXPECT_FALSE(SecondSeat::OwnDrives());
    }
    if (early)
    {
      pass(200'000);
      ASSERT_TRUE(ours.m_next);
    }
    else
    {
      pass(43'500'000);
      if (back)
      {
        fighters();
        EXPECT_EQ(ours.m_told_fighter_seconds, std::optional<u32>(1));
      }
      else
      {
        ours.TimeStagePick(g);
        EXPECT_EQ(ours.m_told_stage, std::optional<u32>(1));
      }
      EXPECT_FALSE(SecondSeat::OwnDrives());
      if (hosting && picked != NO_STAGE)
      {
        Picks chosen{true, 1};
        chosen.stage = picked;
        const auto bytes = EncodePicks(chosen, theirs.PickPort());
        ASSERT_EQ(omc0_propose(theirs.m_session.get(), bytes.data(), bytes.size()), 0);
      }
      pass(1'500'000);
      ASSERT_FALSE(ours.m_closed || theirs.m_closed);
    }
    if (back)
    {
      if (changed)
      {
        // SETUP beat the guest's first frame after B. A different token is already down.
        ASSERT_TRUE(ours.m_next);
        ASSERT_TRUE(ours.m_guest_proposal);
        SecondSeat::ClearSteering();
        SecondSeat::ForgetPickForTests();
        ram.Show("scSelctCharacter", "sqVsMelee");
        TwoHands game{ram};
        game.Put(0, {0x12, 0});
        game.Put(1, {0x07, 0});
        bool started = false;
        for (int i = 0; i < 500 && !started; ++i)
        {
          game.Show();
          fighters();
          // The guest keeps tapping START while Orca restores the agreed token.
          // Raw input is sampled before the pad override, just as in Rollback.
          GCPadStatus raw;
          if (i % 2)
            raw.button = PAD_BUTTON_START;
          SecondSeat::OwnInput(raw);
          const auto pad = SecondSeat::OwnPad(raw);
          EXPECT_FALSE(SecondSeat::OwnToken(g)) << i;
          ours.SendLivePick(g);
          if (SecondSeat::OwnWrong() || SecondSeat::OwnRestoring())
            EXPECT_FALSE(ours.m_sent_live) << i;
          started = (pad.button & PAD_BUTTON_START) != 0;
          game.Press(1, pad);
        }
        ASSERT_TRUE(started);
        EXPECT_EQ(game.hands[1].token.slot, 0x08u);
        EXPECT_FALSE(game.hands[1].in_hand);
        EXPECT_FALSE(SecondSeat::OwnWrong());
        EXPECT_NE(ours.m_told_ready_us, 0u);
      }
      else
      {
        ram.Fighter(true, ports.own, ports.own, 0);
        fighters();
        EXPECT_FALSE(SecondSeat::OwnPad({}).button & PAD_BUTTON_START);
        ram.Fighter(false, ports.own, ports.own, 0);
        bool started = false;
        for (int i = 0; i < 60 && !started; ++i)
        {
          fighters();
          started = (SecondSeat::OwnPad({}).button & PAD_BUTTON_START) != 0;
        }
        ASSERT_TRUE(started);
        EXPECT_FALSE(SecondSeat::Pad(ports.own));
      }
      ram.Show("scSelStage", "sqVsMelee");
      ours.HoldForPicks(system, g);
      SecondSeat::Frame(g, true, false, ports, {});
    }
    if (early)
      ours.TimeStagePick(g);
    else
    {
      for (u32 i = 0; i <= StageWait::SETTLE_FRAMES; ++i)
      {
        EXPECT_FALSE(ours.m_stage_wait.Stage()) << i;
        ours.TimeStagePick(g);
      }
      ASSERT_TRUE(ours.m_stage_wait.Stage());
      stage = *ours.m_stage_wait.Stage();
      const auto allowed = SetTurn{}.stages;
      EXPECT_NE(std::ranges::find(allowed, stage), allowed.end()) << stage;
      EXPECT_EQ(std::ranges::find(allowed, picked), allowed.end());  // So it can't be ours by chance.
    }
    // No line any more, and the screen closes without the player: to a tile, then A.
    EXPECT_FALSE(ours.m_told_stage);
    ASSERT_TRUE(SecondSeat::OwnDrives());
    // Reproduce the held Left at the far edge. Drive the cursor from the returned pad,
    // reporting hover only when it actually enters the measured Project+ grid.
    namespace C = Orca::UX::StageCursors;
    GCPadStatus left;
    left.stickX = 0;
    EXPECT_GT(SecondSeat::OwnPad(left).stickX, 128);
    g.Set32(task + S::SSS_HOVERED, S::PAGE_ITEM);
    ours.TimeStagePick(g);
    EXPECT_EQ(SecondSeat::OwnPad(left).button, 0);
    EXPECT_GT(SecondSeat::OwnPad(left).stickX, 128);
    bool pressed = false;
    int x = -31, y = 0;
    for (int i = 0; i < 60 && !pressed; ++i)
    {
      const bool tile = C::Hovered(C::PPlusLayout(), 0, x * 16, y * 16) >= 0;
      g.Set32(cursor + S::SSS_CURSOR_X, std::bit_cast<u32>(static_cast<float>(x)));
      g.Set32(cursor + S::SSS_CURSOR_Y, std::bit_cast<u32>(static_cast<float>(y)));
      g.Set32(task + S::SSS_HOVERED, tile ? 1 : 0);
      ours.TimeStagePick(g);
      const auto pad = SecondSeat::OwnPad(left);
      pressed = (pad.button & PAD_BUTTON_A) != 0;
      EXPECT_FALSE(pressed && !tile);
      x += (pad.stickX > 128) - (pad.stickX < 128);
      y += (pad.stickY > 128) - (pad.stickY < 128);
    }
    EXPECT_TRUE(pressed);

    // The tile that closed the screen (Smashville) is not what gets played.
    ASSERT_TRUE(ours.Pick(system, g, 0x21));
    pass(200'000);
    if (!hosting && !early)
    {
      // The other side hosts: without a stage of its own the guest's counts.
      ASSERT_TRUE(theirs.Pick(system, g, picked == NO_STAGE ? 0 : picked));
      pass(200'000);
    }
    if (picked != NO_STAGE)
      stage = picked;
    ASSERT_TRUE(ours.m_next && theirs.m_next);
    EXPECT_EQ(StageKind(*ours.m_next), stage);
    EXPECT_EQ(StageKind(*theirs.m_next), stage);
    if (changed)
    {
      EXPECT_EQ(ours.m_next->ports[1].character, 1);
      EXPECT_EQ(theirs.m_next->ports[1].character, 1);
    }
    EXPECT_FALSE(ours.m_closed || theirs.m_closed);
  }

  // Two seats over real OMC0 sessions, one emulated game each. `quitter` presses the quit buttons
  // and the match ends on `closer`'s side first: the other seat only hears that seat's leave.
  // `tap`: the buttons are down for one frame only, and the closer's packets stop just before the
  // quitter's game reaches it. The quitter waits, reading its pad many times a frame, until the leave.
  // `frozen`: the other seat's game stands still just before the quit. Its packets keep coming, with
  // no new input. The quitter is the closer.
  void CheckWhoQuit(size_t quitter, size_t closer, const char* build, const char* origin, bool ko = false,
                    bool tap = false, bool frozen = false)
  {
    SCOPED_TRACE(fmt::format("quitter {}, closes first {}, {} {}, KO {}, tap {}, frozen {}", quitter,
                             closer, build, origin, ko, tap, frozen));
    constexpr u32 press = 200;
    constexpr u16 chord = PAD_TRIGGER_L | PAD_TRIGGER_R | PAD_BUTTON_A | PAD_BUTTON_START;
    constexpr u32 tap_delay = 3;
    const ScopedEnv delay("OMC_DELAY", tap ? "3" : "0"), mode("OMC_MODE", origin);
    u32 waits = 0;  // the quitter's tries to run a frame while none could
    const bool queue = std::string_view(origin) == "unranked";
    system.GetCPU().SetStepping(false);
    struct Link
    {
      Link* peer;
      std::deque<std::vector<u8>> packets;
    };
    Link links[2]{};
    TestClock clock;
    const TeamBattleRam ram(system);
    ram.First(1, 1);
    ram.ShowFight(true);
    const auto& g = ram.G();
    g.Set32(0x80408C28, 0x1160);
    g.Set32(0x80584084, 0);
    const auto first = std::make_unique<Live>(), other = std::make_unique<Live>();
    Live* seats[] = {first.get(), other.get()};
    const Common::ScopeGuard close([&] {
      for (auto* seat : seats)
        if (seat->m_session)
          seat->AppQuit();
    });
    for (size_t i = 0; i < 2; ++i)
    {
      Live& seat = *seats[i];
      auto c = ConfigForPeer(i == 0);
      c.build = build;
      c.first_frame = OMC_BPP0_START_FRAME;
      c.hash_every = OMC_BPP0_EVERY;
      c.delay = tap ? tap_delay : 0;
      links[i].peer = &links[1 - i];
      c.ctx = &seat;
      c.send = Live::SendPacket;
      seat.m_link.ctx = &links[i];
      seat.m_link.send = [](void* ctx, const void* data, size_t n) {
        const auto* bytes = static_cast<const u8*>(data);
        static_cast<Link*>(ctx)->peer->packets.emplace_back(bytes, bytes + n);
      };
      seat.m_link.read = [](void* ctx, u8* data, u32) -> size_t {
        auto& packets = static_cast<Link*>(ctx)->packets;
        if (packets.empty())
          return 0;
        const size_t n = packets.front().size();
        std::memcpy(data, packets.front().data(), n);
        packets.pop_front();
        return n;
      };
      seat.m_link.done = [](void*) {};
      seat.m_clock = {&TestClock::Read, &clock};
      seat.m_host = i == 0;
      seat.m_play = static_cast<u8>(i);
      seat.m_queued = queue;
      seat.m_setup.ports[2].state = seat.m_setup.ports[3].state = 3;
      seat.m_session.reset(omc0_session_new(&c));
      ASSERT_TRUE(seat.m_session);
      const Fingerprint fp{};
      ASSERT_EQ(omc0_offer_mode(seat.m_session.get(), MODE, fp.data()), 0);
      seat.m_offered = true;
      seat.m_port = std::make_unique<Rollback::RingPort>(system, MAX_PREDICTION, false);
    }
    // The operator's flags after each frame, for each seat's own game.
    std::array<std::array<u8, 400>, 2> flags;
    for (auto& seat : flags)
      seat.fill(1);
    u64 quit_us = 0;  // when the quitter's game first ran the quit
    for (int tick = 1; tick < (frozen ? 1000 : 400) && !(seats[0]->m_over_us && seats[1]->m_over_us);
         ++tick)
    {
      clock.us += FRAME_US;
      for (size_t i = 0; i < 2; ++i)
      {
        Live& seat = *seats[i];
        if (seat.m_over_us)
          continue;
        auto* session = seat.m_session.get();
        omc0_stats stats{};
        omc0_get_stats(session, &stats);
        const bool cut = tap && i == quitter && stats.frame + 8 >= press;
        if (cut && !seats[closer]->m_over_us)
          links[i].packets.clear();
        else if (cut && links[i].packets.size() > 1)
          links[i].packets.erase(links[i].packets.begin(), links[i].packets.end() - 1);  // their leave
        seat.ReceivePackets(0);
        const bool stands = frozen && i != quitter && stats.frame + 2 >= press;
        if (seat.m_started && !seat.m_quit && !stands)
        {
          omc0_get_stats(session, &stats);
          FrameInput::Sample sample;
          if (i == quitter && (tap ? stats.frame == press : stats.frame >= press))
            sample.pad.button = chord;
          for (int read = 0; read < (cut && stats.frame > press ? 40 : 1); ++read)
          {
            const auto input = seat.EncodeInput(g, sample);
            ASSERT_TRUE(input);
            omc0_add_input(session, static_cast<int>(i), input->data());
          }
          waits += cut && stats.frame > press;
          if (cut && stats.frame > press)
          {
            // Its own game must not have seen the buttons yet.
            ASSERT_LE(stats.frame, press + tap_delay);
            ASSERT_EQ(seat.m_quit_by, Live::QuitBy::None);
          }
        }
        for (const auto& e : seat.Update(clock.us))
        {
          switch (e.type)
          {
          case OMC0_CONNECTED:
            seat.OnEvent(e);
            if (seat.m_host)
              ASSERT_EQ(omc0_setup(session, "test", 4, 1, 2), 0);
            break;
          case OMC0_SETUP:
            if (!seat.m_host)
              break;
            ASSERT_EQ(omc0_barrier(session, e.data, e.len), 0);
            [[fallthrough]];
          case OMC0_BARRIER:
            seat.BeginCountdown();
            ASSERT_EQ(omc0_ready(session, 7), 0);
            break;
          case OMC0_ADVANCE:
          {
            ASSERT_LT(e.frame, flags[i].size());
            ASSERT_TRUE(seat.RunEvent(system, e));
            // The game marks the quit in the frame that reads the buttons.
            g.Set8(FLAGS, flags[i][e.frame - 1]);
            if (HoldsQuit(g, seat.m_pads[0]) || HoldsQuit(g, seat.m_pads[1]))
              g.Set8(FLAGS, 0x31);
            flags[i][e.frame] = g.U8(FLAGS);
            const bool over = ko && g.U8(FLAGS) == 0x31;
            ram.Frame(e.frame, {4, over ? 0u : 3u, 0, 0}, 2000 - e.frame, over);
            seat.FrameRan(g);
            seat.m_ran.reset();
            break;
          }
          case OMC0_SAVE:
          case OMC0_LOAD:
            break;
          case OMC0_DESYNC:
            FAIL() << "desync at " << e.frame;
          default:
            EXPECT_FALSE(seat.RunEvent(system, e));
            break;
          }
        }
        if (i == quitter && seat.m_quit && quit_us == 0)
          quit_us = clock.us;
        if (!seat.m_over_us && i == closer)
          seat.EndOnQuit();
      }
    }
    EXPECT_EQ(waits > 1, tap);
    for (size_t i = 0; i < 2; ++i)
    {
      SCOPED_TRACE(i);
      const Live& seat = *seats[i];
      ASSERT_TRUE(seat.m_over_us);
      EXPECT_TRUE(seat.m_end.receipt);
      EXPECT_EQ(seat.m_result_agreed, ko);
      const bool again = !ko && queue && i != quitter;
      EXPECT_EQ(seat.m_closed == QueueRules::FollowUp::Requeue, again);
      if (ko)
        EXPECT_EQ(seat.m_message, "Match over: both games agree on the result");
      else if (i == quitter)
        EXPECT_EQ(seat.m_message, "You left the match");
      else
        EXPECT_EQ(seat.m_message, again ? "The other player left the match. Searching again..." :
                                          "The other player left the match");
    }
    if (!frozen)
      return;
    ASSERT_NE(quit_us, 0u);
    EXPECT_GE(*seats[quitter]->m_over_us - quit_us, QUIT_CONFIRM_US);
    EXPECT_LT(*seats[quitter]->m_over_us - quit_us, QUIT_CONFIRM_US + 1'000'000);
    // On until each game has left its fight, and the one who stayed searches again.
    const Common::ScopeGuard panel([] { JoinPanel::Close(); });
    for (size_t i = 0; i < 2; ++i)
    {
      SCOPED_TRACE(i);
      Live& seat = *seats[i];
      ASSERT_TRUE(seat.HasMenu());
      seat.m_online = true;  // as Prepare sets it
      // Without pausing the game itself never marked the quit. With it, the pause screen did.
      g.Set8(FLAGS, static_cast<u8>(i == quitter && !seat.m_no_pause ? 0x31 : 1));
      seat.NextFrame(system, g);
      EXPECT_TRUE(seat.Waiting());
      for (u32 n = 1; n < ALONE_FRAMES; ++n)
        seat.Idle(system, g, true);
      EXPECT_TRUE(QuitRequested(g));
      if (i == quitter || !queue)
        continue;
      clock.us += LINGER_US;
      seat.Menu(system, false);
      EXPECT_TRUE(seat.Offline());
      EXPECT_TRUE(JoinPanel::MessageForTests().ends_with("Searching again..."));
    }
  }

  void CheckQuitLimit()
  {
    TestClock clock;
    clock.us = 1'000'000;
    ASSERT_NO_FATAL_FAILURE(StartPadGame("BO 0.2.64", 0));
    live->m_clock = {&TestClock::Read, &clock};
    EXPECT_FALSE(live->QuitWaitedOut());  // nobody quit
    live->m_quit = 200;
    EXPECT_FALSE(live->QuitWaitedOut());
    clock.us += QUIT_CONFIRM_US - 1;
    EXPECT_FALSE(live->QuitWaitedOut());
    ++clock.us;
    EXPECT_TRUE(live->QuitWaitedOut());
    // An input of theirs came since.
    --live->m_quit_unconfirmed->next_remote;
    EXPECT_FALSE(live->QuitWaitedOut());
    clock.us += QUIT_CONFIRM_US;
    EXPECT_TRUE(live->QuitWaitedOut());
    // A rollback took the quit back, and it came again.
    live->m_quit.reset();
    EXPECT_FALSE(live->QuitWaitedOut());
    live->m_quit = 200;
    EXPECT_FALSE(live->QuitWaitedOut());
    clock.us += QUIT_CONFIRM_US;
    live->m_quit = 201;  // or on another frame
    EXPECT_FALSE(live->QuitWaitedOut());
    live->m_quit.reset();
    live->m_clock = {};
    live->End();
    live->CloseSession("fixture");
  }

  // Their game ran our quit and left before ours reached it, by their leave or by the room's word.
  // `reads` tries that ran no frame and `reruns` rollback frames come after it. With `sent` false the
  // buttons were let go before any frame could take them.
  struct JustSent
  {
    u32 frames_since = 0;
    u32 reads = 0;
    u32 reruns = 0;
    bool by_room = false;
    bool sent = true;
    bool captured = false;
  };
  void CheckQuitJustSent(const JustSent& at, const char* message)
  {
    SCOPED_TRACE(fmt::format("frames {}, reads {}, reruns {}, by room {}, sent {}, captured {}",
                             at.frames_since, at.reads, at.reruns, at.by_room, at.sent, at.captured));
    const ScopedEnv mode("OMC_MODE", "unranked");
    const TeamBattleRam ram(system, false);
    ram.ShowFight(true);
    const auto& g = ram.G();
    g.Set32(0x80408C28, 0x1160);
    ASSERT_NO_FATAL_FAILURE(StartPadGame("BO 0.2.64", 0));
    live->m_queued = true;
    FrameInput::Sample sample;
    sample.pad.button = PAD_TRIGGER_L | PAD_TRIGGER_R | PAD_BUTTON_A | PAD_BUTTON_START;
    // One try of the loop top: the pad is read, or the captured sample taken, and given to the session.
    const auto read = [&] {
      live->m_input.Submit(live->m_session.get(), live->m_play, [&] { return sample; },
                           [&](FrameInput::Sample s) { return live->EncodeInput(g, s); });
    };
    // Our game's own frames never show the buttons here: they come later, by the input delay.
    const Pads neutral{};
    u32 frame = 120;
    const auto run = [&](bool rerun) {
      ASSERT_TRUE(live->RunEvent(system, {.type = OMC0_ADVANCE, .frame = rerun ? frame : ++frame,
                                          .inputs = neutral.front().data(), .rolling_back = rerun}));
      live->m_ran.reset();
    };
    if (at.captured)
      live->m_input.Capture([&] { return sample; });
    read();
    if (at.captured)
      sample.pad.button = 0;  // a frozen sample stays what it was
    for (u32 i = 0; at.captured && i < 40; ++i)
      read();
    if (at.sent)
      ASSERT_NO_FATAL_FAILURE(run(false));
    sample.pad.button = 0;
    read();
    if (!at.sent)
      ASSERT_NO_FATAL_FAILURE(run(false));
    for (u32 i = 0; i < at.frames_since; ++i)
    {
      read();
      ASSERT_NO_FATAL_FAILURE(run(false));
    }
    for (u32 i = 0; i < at.reads; ++i)
      read();
    for (u32 i = 0; i < at.reruns; ++i)
      ASSERT_NO_FATAL_FAILURE(run(true));
    if (at.by_room)
      live->HearDeparture(true, false, "");
    else
      live->OnEvent({.type = OMC0_LEFT, .text = "quit"});
    EXPECT_EQ(live->m_message, message);
    EXPECT_EQ(live->m_end.requeue, live->m_message.ends_with("Searching again..."));
    live->End();
    live->CloseSession("fixture");
    live->m_over_us.reset();
    live->m_quit_sent = 0;
    live->m_quit_read = false;
  }

  // A launch without the menu. Their side settles the quit before our game has run its frame, so
  // our game never saw the buttons: it still leaves the fight, once the player could read why.
  void CheckSettledQuitLeavesTheFight(const char* build, bool ours, bool by_room)
  {
    SCOPED_TRACE(fmt::format("{}, ours {}, by room {}", build, ours, by_room));
    const ScopedEnv mode("OMC_MODE", "unranked"), launch("OMC_SECRET", "fixture");
    live = std::make_unique<Live>();
    s_live = live.get();
    ASSERT_FALSE(live->HasMenu());
    // A pass waits while the CPU is paused, as it starts.
    system.GetCPU().SetStepping(false);
    const TeamBattleRam ram(system, false);
    ram.ShowFight(true);
    const auto& g = ram.G();
    g.Set32(0x80408C28, 0x1160);
    g.Set8(FLAGS, 1);
    ASSERT_NO_FATAL_FAILURE(StartPadGame(build, 0));
    live->m_udp.reset(omc0_udp_open(0));  // Idle still reads after a match
    ASSERT_TRUE(live->m_udp);
    live->m_online = true;  // as Prepare sets it
    live->m_quit_sent = ours ? 1 : 0;
    if (by_room)
      live->HearDeparture(true, false, "");
    else
      live->OnEvent({.type = OMC0_LEFT, .text = "quit"});
    ASSERT_TRUE(live->m_over_us);
    EXPECT_TRUE(live->m_message.starts_with(ours ? "You left the match" :
                                                   "The other player left the match"));
    ASSERT_FALSE(live->m_quit);
    live->NextFrame(system, g);
    EXPECT_TRUE(live->Waiting());
    for (u32 n = 2; n < ALONE_FRAMES; ++n)
      live->Idle(system, g, true);
    EXPECT_FALSE(QuitRequested(g));
    live->Idle(system, g, true);
    EXPECT_TRUE(QuitRequested(g));
    live->CloseSession("fixture");
    live->m_quit_sent = 0;
  }

  // Feed a real OMC0 HELLO, then drive the same ADVANCE, loop top and pad-thread writes as play.
  using SessionPtr = std::unique_ptr<omc0_session, Deleter<omc0_session_free>>;
  // `keep`: the other side's session, for a test that goes on using it.
  void StartPadGame(const char* build, u8 local, const char* mode = MODE, bool offer = false,
                    SessionPtr* keep = nullptr)
  {
    const ScopedEnv delay("OMC_DELAY", "0");
    auto ours = ConfigForPeer(local == 0);
    ours.build = "Orca 0.9.89";
    ours.no_pause = live->PauseQueue();  // as Open does
    ours.clean = omc_bpp0_clean;
    live->m_host = local == 0;
    live->m_play = local;
    live->m_session.reset(omc0_session_new(&ours));
    ASSERT_TRUE(live->m_session);
    auto theirs = ConfigForPeer(local != 0);
    theirs.build = build;
    theirs.no_pause = offer;
    theirs.name = "Brawl Online v0.2.15";  // never choose a rule by the player name
    theirs.ctx = live->m_session.get();
    theirs.send = [](void* ctx, const void* data, size_t size) {
      omc0_receive(static_cast<omc0_session*>(ctx), data, size, FRAME_US);
    };
    decltype(live->m_session) peer(omc0_session_new(&theirs));
    ASSERT_TRUE(peer);
    const Fingerprint fp{};
    ASSERT_EQ(omc0_offer_mode(live->m_session.get(), mode, fp.data()), 0);
    ASSERT_EQ(omc0_offer_mode(peer.get(), mode, fp.data()), 0);
    int count = 0;
    omc0_update(live->m_session.get(), FRAME_US, &count);  // offer before receiving their HELLO
    omc0_update(peer.get(), FRAME_US, &count);
    const auto* events = omc0_update(live->m_session.get(), FRAME_US, &count);
    ASSERT_EQ(count, 1);
    ASSERT_EQ(events[0].type, OMC0_CONNECTED);
    live->OnEvent(events[0]);
    live->OnEvent({.type = OMC0_START});
    live->m_setup.ports[2].state = live->m_setup.ports[3].state = 3;
    live->m_port = std::make_unique<Rollback::RingPort>(system, MAX_PREDICTION, false);
    live->BeginCountdown();
    if (keep)
      *keep = std::move(peer);
  }

  // The room says the other player is gone. `why`: the leave their game sent first, which the session
  // still holds; none for a game that just went away.
  void CheckReasonBeforeTheRoomsWord(const char* why, const char* message)
  {
    SCOPED_TRACE(why ? why : "no leave");
    const ScopedEnv mode("OMC_MODE", "unranked");
    SessionPtr peer;
    ASSERT_NO_FATAL_FAILURE(StartPadGame("BO 0.2.64", 0, MODE, false, &peer));
    live->m_queued = true;
    EXPECT_EQ(omc0_leave_reason(live->m_session.get()), nullptr);
    if (why)
    {
      omc0_leave(peer.get(), why);
      ASSERT_STREQ(omc0_leave_reason(live->m_session.get()), why);
    }
    ASSERT_FALSE(live->m_closed);
    live->HearDeparture(true, false, "");
    EXPECT_TRUE(live->m_closed);
    EXPECT_EQ(live->m_message, message);
    live->End();
    peer.reset();
    live->CloseSession("fixture");
    live->m_over_us.reset();
  }

  static constexpr u32 FLAGS = 0x80E0311B, PAD_SYSTEM = 0x80E04000, SLOTS = 0x805BAD00;

  void CheckQueueStart(const char* build, bool no_pause, bool ranked = false)
  {
    const ScopedEnv mode("OMC_MODE", "unranked");
    const TeamBattleRam ram(system, false);
    ram.ShowFight(true);
    const auto& g = ram.G();
    g.Set32(0x805A0040, PAD_SYSTEM);
    g.Set32(0x80408C28, 0x1160);
    constexpr u16 quit = PAD_TRIGGER_L | PAD_TRIGGER_R | PAD_BUTTON_A | PAD_BUTTON_START;
    constexpr std::array<u8, 2> ports{0, 1};
    struct Press
    {
      u16 buttons;
      u32 duration;
      u32 start_lead;
    };
    constexpr std::array<Press, 4> presses{{
        {PAD_BUTTON_START, 1, 0}, {PAD_BUTTON_START, 60, 0}, {quit, 1, 0}, {quit, 1, 4}}};
    for (u8 player : ports)
    {
      for (const auto& [buttons, duration, lead] : presses)
      {
        SCOPED_TRACE(static_cast<int>(player));
        SCOPED_TRACE(duration);
        SCOPED_TRACE(buttons);
        SCOPED_TRACE(lead);
        const u32 press = 122 + lead;
        using Frame = std::pair<std::array<u8, 8 * PAD_BYTES>, u8>;
        std::vector<Frame> first;
        for (u8 local : ports)
        {
          live->m_queued = true;
          if (ranked)
          {
            constexpr char grant[] =
                R"({"id":"00112233445566778899aabbccddeeff","winsRequired":2,"bestOf":3,"expires":5400000})";
            ASSERT_TRUE(live->m_set.Begin(OnlineMode::Ranked, local, grant, live->NowUs()));
          }
          ASSERT_NO_FATAL_FAILURE(StartPadGame(build, local));
          EXPECT_EQ(live->m_no_quit, ranked);
          EXPECT_EQ(live->m_no_pause, no_pause);
          g.Set8(FLAGS, 1);
          // A wrong prediction at 122. Restore the operator byte from before the press and
          // re-run 121..123 with corrected inputs, including a speculative quit taken back.
          for (u32 pass = 0; pass < lead + duration + 8; ++pass)
          {
            const bool rerun = pass >= 4 && pass <= 6;
            const u32 frame = 120 + pass - (pass >= 4 ? 3 : 0);
            SCOPED_TRACE(frame);
            if (pass == 4)
              g.Set8(FLAGS, 1);
            u16 held = frame >= press && frame < press + duration ? buttons : 0;
            if (frame >= 122 && frame < press)
              held = PAD_BUTTON_START;
            if (pass == 2)
              held = buttons == quit ? 0 : quit;
            ram.Frame(frame - 1, {4, 4, 0, 0}, 2000 - frame, false);
            FrameInput::Sample sample;
            sample.pad.isConnected = true;
            sample.pad.button = local == player ? held : PAD_BUTTON_X;
            g.Set32(0x80584084, no_pause && held == quit ? 2 : 0);
            const auto encoded = live->EncodeInput(g, sample);
            ASSERT_TRUE(encoded);
            // Ranked strips Start even inside the full chord. Still feed a raw chord
            // from the remote pad below, including rollback and corrected input.
            if (ranked || (no_pause && (sample.pad.button & quit) != quit))
              sample.pad.button &= ~PAD_BUTTON_START;
            EXPECT_EQ(*encoded, GamePad(sample.pad, live->m_setup.pad_layout[local]));
            Pads inputs{};
            inputs[local] = *encoded;
            sample.pad.button = local == player ? PAD_BUTTON_X : held;
            inputs[1 - local] = GamePad(sample.pad, live->m_setup.pad_layout[1 - local]);
            const Pads raw = inputs;
            live->m_events.push_back({.type = OMC0_ADVANCE, .frame = frame,
                                      .inputs = inputs.front().data(), .rolling_back = rerun});
            live->OnBoundary(system, g);
            ASSERT_TRUE(live->Running());
            ASSERT_FALSE(live->OnLoopTop(system, g));
            Frame seen;
            ASSERT_TRUE(g.Read(SLOTS, seen.first.data(), static_cast<u32>(seen.first.size())));
            seen.second = g.U8(FLAGS);
            if (local == 0)
              first.push_back(seen);
            else
              EXPECT_EQ(seen, first.at(pass));
            EXPECT_EQ(inputs, raw);
            const u32 expected = no_pause ? held & ~0x1000u : u32{held};
            EXPECT_EQ(g.U32(SLOTS + player * 0x40u), expected);
            EXPECT_EQ(g.U32(SLOTS + (1u - player) * 0x40u), u32{PAD_BUTTON_X});
            const bool quitting = pass < 4 ? frame >= 122 && buttons != quit :
                                             frame >= press && buttons == quit;
            EXPECT_EQ(seen.second, static_cast<u8>(no_pause && !ranked && quitting ? 0x31 : 1));
            live->OnPadThread(system, g);
            EXPECT_EQ(g.U32(SLOTS + player * 0x40u + 4), expected);
          }
          EXPECT_EQ(live->m_quit.has_value(), no_pause && !ranked && buttons == quit);
          if (ranked)
            EXPECT_EQ(live->m_quit_hint_until_us, 0u);
          if (live->m_quit)
            EXPECT_EQ(*live->m_quit, press);
          live->End();
          live->m_ran.reset();
          live->m_quit.reset();
          live->CloseSession("fixture");
        }
      }
    }
  }

  void CheckPauseScope(const char* build, const char* origin, bool by_code, const char* mode,
                       bool applies, bool offer = false)
  {
    SCOPED_TRACE(build);
    SCOPED_TRACE(origin);
    SCOPED_TRACE(mode);
    const ScopedEnv launch("OMC_MODE", origin);
    // Open sets this for codes and non-queued YouGame rooms. Launcher tickets
    // instead name the kind of private match in OMC_MODE.
    live->m_code_modes = by_code;
    const Guest g(system);
    g.Set32(0x80408C28, 0x1160);
    ASSERT_NO_FATAL_FAILURE(StartPadGame(build, 1, mode, offer));
    EXPECT_EQ(live->m_no_pause, applies);
    FrameInput::Sample sample;
    sample.pad.button = PAD_BUTTON_START;
    const auto encoded = live->EncodeInput(g, sample);
    ASSERT_TRUE(encoded);
    if (applies)
      sample.pad.button = 0;
    EXPECT_EQ(*encoded, GamePad(sample.pad, live->m_setup.pad_layout[1]));
    live->End();
    live->CloseSession("fixture");
    EXPECT_FALSE(live->m_no_pause);
  }

  // Start alone in a match without pausing: how to quit, for two seconds, to who pressed it.
  void CheckQuitHint()
  {
    const ScopedEnv mode("OMC_MODE", "unranked");
    const TeamBattleRam ram(system, false);
    ram.ShowFight(true);
    const auto& g = ram.G();
    g.Set32(0x80408C28, 0x1160);
    constexpr u16 quit = PAD_TRIGGER_L | PAD_TRIGGER_R | PAD_BUTTON_A | PAD_BUTTON_START;
    TestClock clock;
    const auto hints = [](std::string_view text = "Hold L + R + A + Start to quit",
                          double now_ms = 0) {
      auto toasts = Orca::UX::Overlay().View(now_ms, Orca::UX::Stats::Off).toasts;
      std::erase_if(toasts, [&](const auto& toast) { return toast.text != text; });
      return toasts;
    };
    // One frame of play with these buttons held here and there.
    const auto play = [&](u32 frame, u16 mine, u16 theirs, bool rerun,
                          PadSource source = PadSource::Dolphin) {
      FrameInput::Sample sample;
      sample.source = source;
      sample.pad.button = mine;
      Pads inputs{};
      if (!rerun)
      {
        const auto encoded = live->EncodeInput(g, sample);
        ASSERT_TRUE(encoded);
        inputs[0] = *encoded;
      }
      sample.pad.button = theirs;
      inputs[1] = GamePad(sample.pad, live->m_setup.pad_layout[1]);
      ram.Frame(frame - 1, {4, 4, 0, 0}, 2000 - frame, false);
      live->m_events.push_back({.type = OMC0_ADVANCE, .frame = frame,
                                .inputs = inputs.front().data(), .rolling_back = rerun});
      live->OnBoundary(system, g);
      EXPECT_FALSE(live->OnLoopTop(system, g));
    };
    const auto start = [&](const char* build) {
      ASSERT_NO_FATAL_FAILURE(StartPadGame(build, 0));
      live->m_clock = {&TestClock::Read, &clock};
      clock.us = 10'000'000;
      live->m_start_held = 0;
      live->m_quit_hint_until_us = 0;
      g.Set8(FLAGS, 1);
    };
    const auto stop = [&] {
      live->End();
      live->m_ran.reset();
      live->m_quit.reset();
      live->m_clock = {};
      live->CloseSession("fixture");
    };
    // The overlay is shared: an earlier test's hint can still be on it, and ours must not stay.
    const auto forget = [] { Orca::UX::Overlay().Update({}, Orca::UX::YgOrb::NowMs() + 2001); };
    forget();
    const Common::ScopeGuard clear([&] { forget(); });

    ASSERT_NO_FATAL_FAILURE(start("Orca 0.9.89"));  // Start pauses
    play(120, PAD_BUTTON_START, 0, false);
    EXPECT_TRUE(hints().empty());
    stop();

    ASSERT_NO_FATAL_FAILURE(start("BO 0.2.64"));
    play(120, 0, PAD_BUTTON_START, false);  // theirs
    play(120, 0, PAD_BUTTON_START, true);
    EXPECT_TRUE(hints().empty());
    play(121, PAD_BUTTON_START, 0, false);
    ASSERT_EQ(hints().size(), 1u);
    const double at = hints().front().at;
    EXPECT_EQ(hints("Hold L + R + A + Start to quit", at + 1999).size(), 1u);
    EXPECT_TRUE(hints("Hold L + R + A + Start to quit", at + 2000).empty());
    play(121, 0, 0, true);
    play(122, 0, 0, false);
    clock.us += 1'900'000;
    play(123, PAD_BUTTON_START, 0, false);  // again while it shows
    ASSERT_EQ(hints().size(), 1u);
    EXPECT_EQ(hints().front().at, at);
    clock.us += 100'000;
    play(124, PAD_BUTTON_START, 0, false);  // still held
    EXPECT_EQ(hints().size(), 1u);
    play(125, 0, 0, false);
    play(126, PAD_BUTTON_START, 0, false);
    EXPECT_EQ(hints().size(), 2u);
    stop();

    ASSERT_NO_FATAL_FAILURE(start("BO 0.2.64"));
    play(120, quit, 0, false);  // they know
    EXPECT_EQ(hints().size(), 2u);
    stop();

    // The app's pad, by its own names.
    const Common::ScopeGuard unplug([] { Orca::UX::StopControllerStream(); });
    Orca::UX::AcceptAppPads(Orca::UX::ParsePadsLine(
        R"(yg-pads {"seq":1,"t":0,"pads":[{"slot":0,"b":16,"lx":0,"ly":0,"rx":0,"ry":0,"lt":0,"rt":0,"name":"Wireless Controller","kind":"ps"}]})"));
    ASSERT_TRUE(Orca::UX::LocalPad(true));
    ASSERT_NO_FATAL_FAILURE(start("BO 0.2.64"));
    play(120, PAD_BUTTON_START, 0, false, PadSource::App);
    EXPECT_EQ(hints("Hold L2 + R2 + Cross + Options to quit").size(), 1u);
    stop();
  }

  // The last KO lands at `ko` and a quit at `quit`, in a match without pausing or a normal one.
  void CheckKoAndQuit(const char* build, u32 ko, u32 quit, bool ko_wins)
  {
    SCOPED_TRACE(build);
    SCOPED_TRACE(quit);
    const ScopedEnv mode("OMC_MODE", "unranked");
    const TeamBattleRam ram(system, false);
    ram.ShowFight(true);
    ram.First(1, 0);
    const auto& g = ram.G();
    ASSERT_NO_FATAL_FAILURE(StartPadGame(build, 0));
    for (const bool rerun : {false, true})
    {
      SCOPED_TRACE(rerun);
      for (u32 frame = std::min(ko, quit); frame <= ko; ++frame)
      {
        ram.Frame(frame, {frame < ko ? 1u : 0u, 1, 0, 0}, 2000 - frame, frame == ko);
        g.Set8(FLAGS, frame >= quit ? 0x31 : 1);
        live->m_ran = frame;
        live->FrameRan(g);
      }
      EXPECT_EQ(live->m_game_set.has_value(), ko_wins);
      EXPECT_EQ(live->m_quit.has_value(), quit < ko);
    }
    live->m_ran.reset();
    live->m_game_set.reset();
    live->m_quit.reset();
    live->End();
    live->CloseSession("fixture");
  }

  // However a match without pausing ends, the game gets its pause words back as zeros, once.
  void CheckPauseWordsAfterMatch()
  {
    const ScopedEnv mode("OMC_MODE", "unranked");
    // A pass waits while the CPU is paused, as it starts.
    system.GetCPU().SetStepping(false);
    const TeamBattleRam ram(system, false);
    ram.ShowFight(true);
    const auto& g = ram.G();
    g.Set32(0x80408C28, 0x1160);
    // The rule word, then the four hold timers.
    using Words = std::array<u32, 5>;
    constexpr std::array<u32, 5> at{0x80584084, 0x80584080, 0x80584088, 0x80584090, 0x80584098};
    constexpr Words playing{0, 50, 50, 50, 50}, cleared{}, own{2, 7, 8, 9, 10};
    const auto words = [&] {
      Words out{};
      for (size_t i = 0; i < at.size(); ++i)
        out[i] = g.U32(at[i]);
      return out;
    };
    const auto set = [&](const Words& in) {
      for (size_t i = 0; i < at.size(); ++i)
        g.Set32(at[i], in[i]);
    };
    const auto pass = [&] {
      live->OnBoundary(system, g);
      EXPECT_FALSE(live->OnLoopTop(system, g));
      live->OnPadThread(system, g);
    };
    std::array<u8, 2 * OMC_BPP0_PAD_BYTES> inputs{};
    inputs[2] = 0x10;  // Start
    const auto advance = [&](u32 frame, bool rerun) {
      ram.Frame(frame - 1, {4, 4, 0, 0}, 2000 - frame, false);
      live->m_events.push_back({.type = OMC0_ADVANCE, .frame = frame, .inputs = inputs.data(),
                                .rolling_back = rerun});
    };
    enum class End
    {
      Ko,
      Quit,
      Lost,
      TheyLeft,
      RoomLeft,
      SceneLeft,
    };
    for (const End end : {End::Ko, End::Quit, End::Lost, End::TheyLeft, End::RoomLeft, End::SceneLeft})
    {
      SCOPED_TRACE(static_cast<int>(end));
      g.Write(0x80E00A00, "scMelee", 8);
      g.Set8(FLAGS, 1);
      live->m_queued = true;
      set(own);
      ASSERT_NO_FATAL_FAILURE(StartPadGame("BO 0.2.64", 1));
      live->m_udp.reset(omc0_udp_open(0));  // Idle still reads after a match
      ASSERT_TRUE(live->m_udp);
      ASSERT_TRUE(live->m_no_pause);
      advance(120, false);
      pass();
      EXPECT_EQ(words(), playing);
      set(own);  // a loaded state holds whatever the game had then
      advance(120, true);
      pass();
      EXPECT_EQ(words(), playing);

      if (end == End::SceneLeft)
      {
        g.Write(0x80E00A00, "scTitle", 8);
        EXPECT_FALSE(live->OnLoopTop(system, g));
      }
      else
      {
        if (end == End::Ko)
          live->m_events.push_back({.type = OMC0_RESULT});
        else if (end == End::Lost)
          live->m_events.push_back({.type = OMC0_LEFT, .text = "timeout"});
        else if (end == End::TheyLeft)
          live->m_events.push_back({.type = OMC0_LEFT, .text = "quit"});
        else
        {
          if (end == End::Quit)
          {
            g.Set8(FLAGS, 0x31);  // as ApplyNoPause marks it, with the frame that ran
            live->m_quit = 120;
          }
          live->Leave("quit", "Match over: a player quit");
        }
        // A re-run already queued, then a pass of a whole rebuild, still run after the end.
        advance(120, true);
        pass();
        EXPECT_TRUE(live->Running());
        EXPECT_EQ(words(), playing);
        live->m_recovery.first = live->m_recovery.next.emplace(100);
        live->m_recovery.pads.resize(2 * MAX_PREDICTION);
        pass();
        EXPECT_TRUE(live->Running());
        EXPECT_EQ(words(), playing);
        live->m_recovery = {};
        live->OnBoundary(system, g);
        EXPECT_TRUE(live->Waiting());
        if (end == End::RoomLeft)
          live->CloseSession("room left");  // before the game's next pass
        EXPECT_FALSE(live->OnLoopTop(system, g));
      }
      EXPECT_TRUE(live->Waiting());
      EXPECT_EQ(words(), cleared);

      // From here on they are the game's: its menus, then a match that pauses as usual.
      set(own);
      for (int i = 0; i < 3; ++i)
        pass();
      EXPECT_EQ(words(), own);
      live->CloseSession("fixture");
      live->m_quit.reset();
      live->m_ran.reset();
      g.Write(0x80E00A00, "scMelee", 8);
      g.Set8(FLAGS, 1);
      live->m_queued = true;
      ASSERT_NO_FATAL_FAILURE(StartPadGame("Orca 0.9.89", 1));
      ASSERT_FALSE(live->m_no_pause);
      advance(120, false);
      pass();
      EXPECT_EQ(words(), own);
      EXPECT_EQ(g.U32(SLOTS), 0x1000u);
      live->End();
      live->m_ran.reset();
      live->CloseSession("fixture");
      pass();
      EXPECT_EQ(words(), own);
    }
  }

  // A recording with Start in its inputs, played back by the rule it names.
  void CheckReplayPauseRule(const char* rule)
  {
    SCOPED_TRACE(rule ? rule : "unmarked");
    const bool no_pause = rule && std::string_view(rule) == "1";
    const TeamBattleRam ram(system, false);
    const auto& g = ram.G();
    const std::string in = dir + "/in.omr", out = dir + "/out.omr";
    constexpr u32 first = OMC_BPP0_START_FRAME, count = 40, press = first + 3;
    {
      const auto setup = std::make_unique<omc_bpp0_setup>();
      const auto built = BuildSetup({Picks{true, 0}, Picks{true, 1}}, 2);
      ASSERT_EQ(omc_bpp0_setup_decode(setup.get(), built.data(), built.size()), 0);
      setup->n_start = 0;  // no start values: there is no game to give them to
      std::vector<u8> bytes(OMC_BPP0_MAX_SETUP);
      bytes.resize(omc_bpp0_setup_encode(setup.get(), bytes.data(), bytes.size()));
      ASSERT_FALSE(bytes.empty());
      const RecordPtr record(omc_record_new());
      if (rule)
        omc_record_set(record.get(), "no_pause", rule);
      ASSERT_EQ(omc_record_set_setup(record.get(), bytes.data(), bytes.size()), 0);
      const std::array<u8, 2> ports{0, 1};
      ASSERT_EQ(omc_record_input_format(record.get(), first, ports.data(), 2, OMC_BPP0_PAD_BYTES), 0);
      for (u32 frame = first; frame < first + count; ++frame)
      {
        std::array<u8, 2 * OMC_BPP0_PAD_BYTES> pads{};
        pads[3] = 1;                          // left, played either way
        pads[2] = frame >= press ? 0x10 : 0;  // Start
        ASSERT_EQ(omc_record_add_input(record.get(), frame, pads.data()), 0);
      }
      ASSERT_TRUE(Records::Save(record.get(), in));
    }
    const auto replay = MakeReplay(in, out);
    ASSERT_TRUE(replay);
    ASSERT_FALSE(replay->Finished());
    const auto set_words = [&](u32 word, u32 timer) {
      g.Set32(0x80584084, word);
      for (u32 port = 0; port < 4; ++port)
        g.Set32(0x80584080 + 8 * port, timer);
    };
    const auto expect_words = [&](u32 word, u32 timer) {
      EXPECT_EQ(g.U32(0x80584084), word);
      for (u32 port = 0; port < 4; ++port)
        EXPECT_EQ(g.U32(0x80584080 + 8 * port), timer);
    };
    set_words(2, 7);
    replay->OnMatchSetup(system, g, 0);
    ram.Frame(1, {4, 4, 0, 0}, 2000, false);
    g.Set32(OMC_BPP0_GAME_FRAME + 0x14, 2);
    EXPECT_FALSE(replay->OnLoopTop(system, g));
    ASSERT_TRUE(replay->DrivesPacing());
    for (u32 frame = first; frame < first + count; ++frame)
    {
      ram.Frame(frame - 1, {4, 4, 0, 0}, 2000 - frame, false);
      replay->OnBoundary(system, g);
      ASSERT_TRUE(replay->Running());
      EXPECT_FALSE(replay->OnLoopTop(system, g));
      EXPECT_EQ(g.U32(SLOTS), frame >= press && !no_pause ? 0x1001u : 1u) << frame;
      if (no_pause)
        expect_words(0, 50);
      else
        expect_words(2, 7);
    }
    ram.Frame(first + count - 1, {4, 4, 0, 0}, 1000, false);
    replay->OnBoundary(system, g);
    EXPECT_TRUE(replay->Finished());
    EXPECT_FALSE(replay->OnLoopTop(system, g));
    if (no_pause)
      expect_words(0, 0);
    else
      expect_words(2, 7);
    set_words(2, 9);
    EXPECT_FALSE(replay->OnLoopTop(system, g));
    expect_words(2, 9);

    const RecordPtr played(Records::Load(out));
    ASSERT_TRUE(played);
    EXPECT_STREQ(omc_record_get(played.get(), "no_pause"), rule);
  }

  void CheckReplayCheckpoints(bool checkpoints, std::optional<u32> wrong,
                              std::optional<bool> memory_rule = std::nullopt)
  {
    // A session error is sticky for the whole process. Check the player notice and file here.
    const ScopedEnv offline("ORCA_SESSION", "0");
    const TeamBattleRam ram(system, false);
    const auto& g = ram.G();
    constexpr u32 first = OMC_BPP0_START_FRAME, last = first + 2 * OMC_BPP0_EVERY;
    const std::string in = dir + "/check.omr";
    const RecordPtr record(omc_record_new());
    auto setup = BuildSetup({Picks{true, 0}, Picks{true, 1}}, 2);
    constexpr u32 scheduler = 0x80E30000, task = 0x80E31000;
    if (memory_rule)
    {
      const auto captured = std::make_unique<omc_bpp0_setup>();
      ASSERT_EQ(omc_bpp0_setup_decode(captured.get(), setup.data(), setup.size()), 0);
      captured->n_start = 0;
      ASSERT_EQ(omc_bpp0_add_value(captured->start, &captured->n_start, "serial", 0x10001), 0);
      if (*memory_rule)
        ASSERT_EQ(omc_bpp0_add_value(captured->start, &captured->n_start, OMC_BPP0_START_MEMORY, 1), 0);
      setup.resize(OMC_BPP0_MAX_SETUP);
      setup.resize(omc_bpp0_setup_encode(captured.get(), setup.data(), setup.size()));
      ASSERT_FALSE(setup.empty());
      g.Set32(OMC_BPP0_TASK_SCHEDULER, scheduler);
      g.Set32(scheduler + 0x130, task);
      g.Set32(OMC_BPP0_FIGHTER_CTOR, 0x48000100);
      g.Set32(OMC_BPP0_FIGHTER_CTOR + 0x100, 0x3C60935F);
    }
    ASSERT_EQ(omc_record_set_setup(record.get(), setup.data(), setup.size()), 0);
    const std::array<u8, 2> ports{0, 1};
    ASSERT_EQ(omc_record_input_format(record.get(), first, ports.data(), 2, OMC_BPP0_PAD_BYTES), 0);
    const std::array<u8, 2 * OMC_BPP0_PAD_BYTES> pads{};
    for (u32 frame = first; frame <= last; ++frame)
      ASSERT_EQ(omc_record_add_input(record.get(), frame, pads.data()), 0);

    // First play the inputs alone to obtain real checkpoint values, then play the saved file.
    u64 reference_start = 0;
    for (const bool reference : {true, false})
    {
      const std::string out = dir + (reference ? "/reference.omr" : "/result.omr");
      ASSERT_TRUE(Records::Save(record.get(), in));
      const auto replay = MakeReplay(in, out);
      ASSERT_TRUE(replay);
      replay->OnMatchSetup(system, g, 0);
      const u32 attacker = reference ? 0x10000u : 0x10001u;
      if (memory_rule)
      {
        g.Set32(task + 0x28, 0x10000);  // retained from an earlier match
        g.Set32(OMC_BPP0_FIGHTER_VARIABLES, 123);
        replay->OnStageCreate(g);
        EXPECT_EQ(g.U32(OMC_BPP0_FIGHTER_VARIABLES), *memory_rule ? 0u : 123u);
        EXPECT_EQ(g.U32(task + 0x28), *memory_rule ? 0x7FFF0000u : 0x10000u);
        // The fresh copy created an extra manager. Its attacker's ID is one higher.
        g.Set32(task + 0x28, attacker);
      }
      ram.Frame(1, {4, 4, 0, 0}, 2000, false);
      g.Set32(OMC_BPP0_GAME_FRAME + 0x14, 2);
      ASSERT_FALSE(replay->OnLoopTop(system, g));
      ASSERT_TRUE(replay->DrivesPacing());
      if (memory_rule)
      {
        EXPECT_EQ(g.U32(task + 0x28), attacker);
        EXPECT_EQ(g.U32(OMC_BPP0_OBJECT_SERIAL), *memory_rule ? attacker + 1 : 0x10001u);
        MatchState state;
        const u64 here = replay->ReadL1(g, &state);
        if (reference)
          reference_start = here;
        else
          EXPECT_EQ(here, reference_start);
      }
      for (u32 frame = first - 1; frame <= last; ++frame)
      {
        ram.Frame(frame, {4, 4, 0, 0}, 2000 - frame, false);
        if (reference && checkpoints && (frame % OMC_BPP0_EVERY == 0 || frame == wrong))
        {
          MatchState state;
          const u64 hash = replay->ReadL1(g, &state);
          ASSERT_EQ(omc_record_add_hash(record.get(), frame, frame == wrong ? hash ^ 1 : hash), 0);
        }
        replay->OnBoundary(system, g);
        if (!reference && frame == wrong)
        {
          ASSERT_TRUE(replay->Finished()) << frame;
          EXPECT_FALSE(replay->DrivesPacing());
          replay->OnBoundary(system, g);
          EXPECT_FALSE(File::Exists(out));
          const auto toasts = Orca::UX::Overlay().View(0, Orca::UX::Stats::Off).toasts;
          ASSERT_FALSE(toasts.empty());
          EXPECT_EQ(toasts.back().text, fmt::format("Replay stopped at frame {}.", frame));
          return;
        }
        ASSERT_EQ(replay->Finished(), frame == last) << frame;
      }
      ASSERT_TRUE(File::Exists(out));
      if (memory_rule)
      {
        const RecordPtr played(Records::Load(out));
        ASSERT_TRUE(played);
        size_t size = 0;
        const auto* bytes = omc_record_setup(played.get(), &size);
        const auto saved = std::make_unique<omc_bpp0_setup>();
        ASSERT_TRUE(bytes);
        ASSERT_EQ(omc_bpp0_setup_decode(saved.get(), bytes, size), 0);
        EXPECT_EQ(omc_bpp0_start_memory(saved.get()), *memory_rule ? 1 : 0);
      }
    }
    EXPECT_FALSE(wrong.has_value());
  }

  // A live feed of `count` empty frames from `setup`, handed over in one piece and then ended.
  class WholeFeed final : public FeedInput
  {
  public:
    static constexpr FollowFeed::Prefix PREFIX{1, 2, 3, 4, 5};

    WholeFeed(const std::vector<u8>& setup, u64 start, u32 count)
    {
      constexpr std::string_view name = R"({"format":"file","name":"live.oml","first_frame":0})";
      m_wire = {'Y', 'G', 'R', 'S', 1, 0, 0, 0, static_cast<u8>(name.size()), 0, 0, 0};
      m_wire.insert(m_wire.end(), name.begin(), name.end());
      std::vector<u8> first(8);
      Put(first, 0, static_cast<u32>(start >> 32));
      Put(first, 4, static_cast<u32>(start));
      first.insert(first.end(), setup.begin(), setup.end());
      Packet(OMC_BPP0_START_FRAME, 0, first);
      Packet(OMC_BPP0_START_FRAME, count, std::vector<u8>(count * 2 * OMC_BPP0_PAD_BYTES));
    }

    std::string Poll(FollowFeed& feed) override
    {
      return feed.Append(m_wire) && feed.End() ? "" : feed.Error();
    }

  private:
    static void Put(std::vector<u8>& bytes, size_t at, u32 value, bool little = false)
    {
      for (size_t i = 0; i < 4; ++i)
        bytes[at + (little ? i : 3 - i)] = static_cast<u8>(value >> (8 * i));
    }

    void Packet(u32 frame, u32 count, const std::vector<u8>& payload)
    {
      const size_t chunk = m_wire.size(), at = chunk + 32;
      m_wire.insert(m_wire.end(), {'Y', 'G', 'R', 'C'});
      m_wire.resize(at);
      Put(m_wire, chunk + 4, m_sequence, true);
      Put(m_wire, chunk + 8, 1, true);
      Put(m_wire, chunk + 20, static_cast<u32>(128 + payload.size()), true);
      m_wire.insert(m_wire.end(), {'O', 'M', 'L', '1'});
      m_wire.insert(m_wire.end(), PREFIX.begin(), PREFIX.end());
      m_wire.resize(at + 32);
      Put(m_wire, at + 20, m_sequence++);
      Put(m_wire, at + 24, frame);
      Put(m_wire, at + 28, count);
      m_wire.insert(m_wire.end(), m_digest.begin(), m_digest.end());
      m_wire.insert(m_wire.end(), payload.begin(), payload.end());
      omc_sha256(m_wire.data() + at, m_wire.size() - at, m_digest.data());
      m_wire.resize(m_wire.size() + 64);  // the signature, checked before the relay
    }

    std::vector<u8> m_wire;
    std::array<u8, 32> m_digest{};
    u32 m_sequence = 0;
  };

  // A watched match whose menu left other tasks than the players' did: the start hash alone decides.
  void CheckWatchedStart(bool memory_rule = false)
  {
    EXPECT_FALSE(FollowRequested());  // no live address: a player's copy
    system.GetCPU().SetStepping(false);
    const TeamBattleRam ram(system, false);
    const auto& g = ram.G();
    constexpr u32 TASK_SCHEDULER_PTR = 0x805A0068, NO_TASKS = 0x80E30000;
    g.Set32(TASK_SCHEDULER_PTR, NO_TASKS);
    const Common::ScopeGuard restore([&] { g.Set32(TASK_SCHEDULER_PTR, 0); });
    const auto setup = std::make_unique<omc_bpp0_setup>();
    const auto built = BuildSetup({Picks{true, 0}, Picks{true, 1}}, 2);
    ASSERT_EQ(omc_bpp0_setup_decode(setup.get(), built.data(), built.size()), 0);
    setup->n_start = 0;  // no start values: there is no game to give them to
    ASSERT_EQ(omc_bpp0_add_value(setup->start, &setup->n_start, "task_order.0.someTask", 0), 0);
    if (memory_rule)
    {
      ASSERT_EQ(omc_bpp0_add_value(setup->start, &setup->n_start, OMC_BPP0_START_MEMORY, 1), 0);
      ASSERT_EQ(omc_bpp0_add_value(setup->start, &setup->n_start, "serial", 0x10001), 0);
    }
    std::vector<u8> bytes(OMC_BPP0_MAX_SETUP);
    bytes.resize(omc_bpp0_setup_encode(setup.get(), bytes.data(), bytes.size()));
    ASSERT_FALSE(bytes.empty());
    std::string refused, skipped;
    ASSERT_TRUE(WriteBarrier(g, *setup, memory_rule, &refused, &skipped));
    ASSERT_NE(refused.find("someTask only in the record"), std::string::npos);

    // Plays up to the start of a feed that names `start`; the hash this game has there.
    const auto watch = [&](u64 start, bool plays) {
      SCOPED_TRACE(plays ? "same start" : "other start");
      const auto replay = MakeFollowReplay(
          WholeFeed::PREFIX, std::make_unique<WholeFeed>(bytes, start, 120), std::string());
      replay->OnMatchSetup(system, g, 0);
      EXPECT_FALSE(replay->Finished());
      constexpr u32 task = 0x80E31000;
      const u32 id = plays ? 0x10001u : 0x10000u;
      if (memory_rule)
      {
        replay->OnStageCreate(g);
        g.Set32(NO_TASKS + 0x130, task);
        g.Set32(task + 0x28, id);
      }
      ram.Frame(1, {4, 4, 0, 0}, 2000, false);
      g.Set32(OMC_BPP0_GAME_FRAME + 0x14, 2);
      EXPECT_FALSE(replay->OnLoopTop(system, g));
      if (memory_rule)
      {
        EXPECT_EQ(g.U32(task + 0x28), id);
        EXPECT_EQ(g.U32(OMC_BPP0_OBJECT_SERIAL), id + 1);
      }
      EXPECT_EQ(replay->Finished(), !plays);
      EXPECT_EQ(replay->DrivesPacing(), plays);
      MatchState l1;
      const u64 here = replay->ReadL1(g, &l1);
      if (plays)
      {
        ram.Frame(OMC_BPP0_START_FRAME - 1, {4, 4, 0, 0}, 1999, false);
        replay->OnBoundary(system, g);
        EXPECT_TRUE(replay->Running());
        EXPECT_FALSE(replay->Finished());
      }
      replay->StopReplay();
      return here;
    };
    const u64 start = watch(0, false);
    ASSERT_NE(start, 0u);
    EXPECT_EQ(watch(start, true), start);
    watch(start ^ 1, false);
  }

  void CheckFightNames()
  {
    using namespace Orca::UX;
    using Names = std::array<std::string, 2>;
    const auto shown = [] { return Overlay().View(0, Stats::Off).fight_names; };
    const Names pair{"Fleet 21", "Fleet 25"};
    Open();
    live->m_connected = true;
    live->m_setup.ports[2].state = live->m_setup.ports[3].state = 3;
    const auto show = [&](const Guest& g) { live->UpdateFightNames(g, false); };
    const MenuRam menu(system);
    for (const auto scene : {"muMenuMain", "scSelctCharacter", "scSelStage", "scVsResult"})
    {
      menu.Show(scene, "sqVsMelee");
      EXPECT_FALSE(FightHudVisible(menu.G()));
    }
    const TeamBattleRam ram(system, false);
    EXPECT_FALSE(FightHudVisible(ram.G()));  // scMelee is still loading
    ram.ShowFight(true);
    for (u8 port : {0, 1})
    {
      live->m_play = port;
      live->m_own_name = pair[port];
      live->m_their_name = pair[1 - port];
      show(ram.G());
      EXPECT_EQ(shown(), pair);
      ram.ShowFight(false);
      Rollback::SetResimulating(true);
      show(ram.G());
      Rollback::SetResimulating(false);
      EXPECT_EQ(shown(), pair);  // a rollback pass must not publish
      show(ram.G());
      EXPECT_EQ(shown(), Names{});
      ram.ShowFight(true);
    }
    live->m_their_name = SelectExit::MatchName(" Player ");
    show(ram.G());
    EXPECT_EQ(shown(), (Names{"", "Fleet 25"}));
    live->UpdateFightNames(ram.G(), true);
    EXPECT_EQ(shown(), Names{});
    // A frame planned before the match closed or ended still runs after it.
    show(ram.G());
    EXPECT_NE(shown(), Names{});
    live->m_closed = QueueRules::FollowUp::OpponentLeft;
    show(ram.G());
    EXPECT_EQ(shown(), Names{});
    live->m_closed.reset();
    live->m_over_us = live->NowUs();
    show(ram.G());
    EXPECT_EQ(shown(), Names{});
    live->m_over_us.reset();
    live->m_setup.ports[2].state = 0;
    show(ram.G());
    EXPECT_EQ(shown(), Names{});
  }

  void CheckFightNameState()
  {
    using namespace Orca::UX;
    Open();
    live->m_connected = true;
    live->m_setup.ports[2].state = live->m_setup.ports[3].state = 3;
    const TeamBattleRam ram(system, false);
    ram.ShowFight(true);
    ImGuiContext* context = ImGui::CreateContext();
    const Common::ScopeGuard cleanup([&] {
      live->HideFightNames();
      ShutdownOverlay();
      ImGui::DestroyContext(context);
    });
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {1920, 1080};
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_RendererHasVtxOffset;
    io.Fonts->AddFontDefault();
    InitOverlay();
    SetPictureForTests(PictureArea{22, 0, 1876, 1080});
    const auto draw = [&] {
      live->UpdateFightNames(ram.G(), false);
      ImGui::NewFrame();
      OSD::DrawMessagesAndHostOverlay();
      ImGui::Render();
      int indices = 0;
      for (const ImDrawList* list : ImGui::GetDrawData()->CmdLists)
        for (const auto& cmd : list->CmdBuffer)
          if (cmd.ClipRect.y > 1005)
            indices += cmd.ElemCount;
      return indices;
    };
    // Serialize the fixture's emulated CPU, timing, MEM1, MEM2 and caches, including bytes
    // outside the checkpoint reader. The ImGui host frame must leave them all unchanged.
    const auto snapshot = [&] {
      const auto save = [&](PointerWrap& p) {
        system.GetPowerPC().DoState(p);
        system.GetCoreTiming().DoState(p);
        system.GetMemory().DoState(p);
      };
      u8* ptr = nullptr;
      PointerWrap measure(&ptr, 0, PointerWrap::Mode::Measure);
      save(measure);
      std::vector<u8> state(reinterpret_cast<size_t>(ptr));
      ptr = state.data();
      PointerWrap write(&ptr, state.size(), PointerWrap::Mode::Write);
      save(write);
      EXPECT_TRUE(write.IsWriteMode());
      return state;
    };
    for (u32 frame = 120; frame <= 180; frame += OMC_BPP0_EVERY)
    {
      ram.Frame(frame, {4, 3, 0, 0}, 2000 - frame, false);
      ram.Damage(0, static_cast<float>(frame - 120));
      live->m_own_name = SelectExit::MatchName("");
      live->m_their_name = SelectExit::MatchName("Player");
      EXPECT_EQ(draw(), 0);
      const auto without = snapshot();
      MatchState before, after;
      const u64 checkpoint = live->ReadL1(ram.G(), &before);
      EXPECT_EQ(before.base.game_frame, frame);
      live->HideFightNames();
      live->m_own_name = "Fleet 21";
      live->m_their_name = "Fleet 25";
      EXPECT_GT(draw(), 0);
      EXPECT_TRUE(snapshot() == without);
      EXPECT_EQ(live->ReadL1(ram.G(), &after), checkpoint);
      EXPECT_EQ(before.Proof(), after.Proof());
      live->HideFightNames();
    }
  }

  // A 2v2 Team Battle as a hosted four-port roster binds it (BindMesh), at a match's start
  // (Prepare).
  void TeamBattle(const std::array<u8, 4>& teams)
  {
    for (u8 port = 0; port < 4; ++port)
      live->m_setup.ports[port] = {port, 0, static_cast<u8>(W5X4B_STOCKS), 0, teams[port]};
    live->m_l1_limit = 4;
    live->m_game_set.reset();
    live->m_sudden_death.clear();
    live->m_overtime.clear();
    live->m_timers = {};
    live->m_said_stocks.reset();
  }

  // As MeshFrameRan, after `frame` ran: Live's own reader, then its end decision.
  bool Ran(const TeamBattleRam& ram, u32 frame, MatchState* state)
  {
    live->ReadL1(ram.G(), state);
    return live->MeshGameSet(ram.G(), *state, frame);
  }

  // w5x4b, on Live's reader and end decision (TeamFixture.h's knockouts).
  void PlayW5x4b(const std::array<u8, 4>& teams)
  {
    SCOPED_TRACE(fmt::format("teams {} {} {} {}", teams[0], teams[1], teams[2], teams[3]));
    TeamBattle(teams);
    const TeamBattleRam ram(system);
    ram.First(2, 1);  // read only at a game set: team 0 alone in first place
    std::array<u8, 4> member{};
    u8 members = 0;
    for (u8 port = 0; port < 4; ++port)
    {
      if (teams[port] == 1)
        member[port] = members++;
    }
    ASSERT_EQ(members, 2);
    const auto stocks = [&](u32 frame) {
      std::array<u32, 4> s{};
      for (u8 port = 0; port < 4; ++port)
        s[port] = teams[port] == 0 ? W5X4B_STOCKS : W5x4bStocks(member[port], frame);
      return s;
    };
    const auto team1 = [&](u32 frame) {
      u32 n = 0;
      for (u8 port = 0; port < 4; ++port)
        n += teams[port] == 1 ? stocks(frame)[port] : 0;
      return n;
    };
    MatchState state;
    const auto run = [&](u32 frame) {
      // 8:00 at the first input, counting down.
      ram.Frame(frame, stocks(frame), 8 * 60 * 60 - (frame - 120), frame >= W5X4B_GAME_SET);
      return Ran(ram, frame, &state);
    };
    // Team 1 loses two stocks across its two players (by 150), is at 2 and 2 (by 180), has one
    // player out while the partner plays on (by 240), and has no stocks left before the game
    // raises its game set (250 to 252). None of that ends the match.
    EXPECT_EQ(team1(150), 6u);
    EXPECT_EQ(team1(180), 4u);
    EXPECT_EQ(team1(240), 1u);
    EXPECT_EQ(team1(W5X4B_GAME_SET - 1), 0u);
    for (u32 frame = 120; frame < W5X4B_GAME_SET; ++frame)
    {
      ASSERT_FALSE(run(frame)) << "frame " << frame;
      ASSERT_EQ(state.count, 4);
      for (u8 port = 0; port < 4; ++port)
        ASSERT_EQ(state.Fighter(port).stocks, stocks(frame)[port]) << "port " << int(port);
    }
    EXPECT_FALSE(live->m_game_set);
    // The game's own game set ends it, at its frame: a team result with one team first.
    ASSERT_TRUE(run(W5X4B_GAME_SET));
    ASSERT_TRUE(live->m_game_set);
    EXPECT_EQ(*live->m_game_set, W5X4B_GAME_SET);
    EXPECT_TRUE(live->m_sudden_death.empty());
    // A rollback that runs earlier frames again takes it back; the re-run ends it again.
    EXPECT_FALSE(run(W5X4B_GAME_SET - 2));
    EXPECT_FALSE(live->m_game_set);
    EXPECT_FALSE(run(W5X4B_GAME_SET - 1));
    ASSERT_TRUE(run(W5X4B_GAME_SET));
    // What each seat then signs (LiveResults::Over): one placement per team.
    const auto result = MakeResult(TeamLineup(teams), state, W5X4B_GAME_SET, state.Hash(),
                                   live->DeadOvertimes() >= OVERTIME_LIMIT);
    ASSERT_TRUE(result);
    ASSERT_EQ(result->n_ports, 4);
    for (const auto& row : std::span(result->ports, 4))
    {
      const u8 team = teams[row.owner.port];
      EXPECT_EQ(row.owner.team_id, team);
      EXPECT_EQ(row.placement, team == 0 ? 1 : 2) << "port " << int(row.owner.port);
      EXPECT_EQ(row.stocks, team == 0 ? W5X4B_STOCKS : 0u) << "port " << int(row.owner.port);
    }
  }

  // The clock runs out with the teams level (3 + 1 and 2 + 2): the game's game set is a tie's,
  // with one player but two teams in first place, and its sudden death follows in the same scene.
  void PlayTeamTie()
  {
    TeamBattle({0, 0, 1, 1});
    const TeamBattleRam ram(system);
    ram.First(1, 2);
    MatchState state;
    u32 frame = 120;
    const auto run = [&](u32 clock, bool game_set, bool shown) {
      ram.Frame(frame, {3, 1, 2, 2}, clock, game_set);
      ram.SceneGameSet(shown);
      return Ran(ram, frame++, &state);
    };
    for (u32 clock = 60; clock > 1; --clock)
      ASSERT_FALSE(run(clock, false, false));
    // The tie, the scene's game set for it, then sudden death. The rule's game set stays up.
    for (const bool shown : {false, true, true, false, false})
      ASSERT_FALSE(run(1, true, shown)) << "frame " << frame - 1;
    EXPECT_EQ(live->m_sudden_death.size(), 3u);
    EXPECT_FALSE(live->m_game_set);
    // The sudden death's own game set.
    ASSERT_TRUE(run(1, true, true));
    ASSERT_TRUE(live->m_game_set);
    EXPECT_EQ(*live->m_game_set, frame - 1);
  }

  // Project+'s overtime: each time the clock runs out with the teams level the game gives more
  // time, and OVERTIME_LIMIT in a row with no stock or damage changing end the match as a draw.
  void PlayTeamOvertimes()
  {
    const std::array<u8, 4> teams{0, 0, 1, 1};
    TeamBattle(teams);
    const TeamBattleRam ram(system);
    MatchState state;
    u32 frame = 120;
    // The clock runs out again: 4, 3, 2, 1 frames. Past the first, each 4 is an overtime.
    const auto clock_runs_out = [&] {
      for (const u32 clock : {4u, 3u, 2u, 1u})
      {
        ram.Frame(frame, {2, 2, 2, 2}, clock, false);
        if (Ran(ram, frame++, &state))
          return true;
      }
      return false;
    };
    ASSERT_FALSE(clock_runs_out());
    for (size_t n = 1; n < OVERTIME_LIMIT; ++n)
    {
      ASSERT_FALSE(clock_runs_out()) << "overtime " << n;
      ASSERT_EQ(live->DeadOvertimes(), n);
    }
    // Before the next, team 1's second player (slot 3, past the frozen two-fighter L1) takes
    // damage. That restarts the count.
    ram.Damage(3, 12.f);
    for (size_t n = 1; n < OVERTIME_LIMIT; ++n)
    {
      ASSERT_FALSE(clock_runs_out()) << "overtime " << n << " after the damage";
      ASSERT_EQ(live->DeadOvertimes(), n);
    }
    // The next with nothing changing is the draw, at its own frame.
    const u32 draw = frame;
    ASSERT_TRUE(clock_runs_out());
    EXPECT_EQ(live->DeadOvertimes(), OVERTIME_LIMIT);
    ASSERT_TRUE(live->m_game_set);
    EXPECT_EQ(*live->m_game_set, draw);
    const auto result = MakeResult(TeamLineup(teams), state, draw, state.Hash(), true);
    ASSERT_TRUE(result);
    for (const auto& row : std::span(result->ports, 4))
      EXPECT_EQ(row.placement, 1) << "port " << int(row.owner.port);
  }

  enum class MusicSession
  {
    Offline,
    Singles,
    Doubles,
  };

  void CheckStageMusic(MusicSession session)
  {
    const MenuRam ram(system);
    Orca::Profile profile;
    profile.game_id = "PPLUS321";
    profile.disc = "RSBE01";
    profile.launcher_hash = "fixture";
    profile.revision = 2;
    Orca::SetActiveProfile(profile);
    const Common::ScopeGuard reset([] { Orca::SetActiveProfile(std::nullopt); });

    struct Pad final : SerialInterface::CSIDevice_GCController
    {
      using CSIDevice_GCController::CSIDevice_GCController;
      GCPadStatus GetPadStatus() override
      {
        GCPadStatus pad;
        pad.button = PAD_BUTTON_Y | PAD_BUTTON_X;
        return pad;
      }
    };
    const auto check = [&](bool block) {
      for (int port = 0; port < 4; ++port)
      {
        Pad pad(system, SerialInterface::SIDEVICE_GC_CONTROLLER, port);
        u32 hi, lo;
        pad.GetData(hi, lo);
        EXPECT_EQ((hi >> 16) & (PAD_BUTTON_X | PAD_BUTTON_Y),
                  u32(block ? PAD_BUTTON_X : PAD_BUTTON_X | PAD_BUTTON_Y)) << port;
      }
    };

    ram.Show("scSelStage", "sqVsMelee");
    if (session == MusicSession::Offline)
    {
      live->Idle(system, ram.G(), true);
      check(false);
      return;
    }
    if (session == MusicSession::Doubles)
    {
      const auto group = Omc::Test::MakeMeshGroup("2+2");
      ASSERT_TRUE(group);
      const Common::ScopeGuard close([&] { live->CloseSession("test done"); });
      live->m_mesh = group->TakeFirst();
      ASSERT_TRUE(live->BindMesh());
      check(false);
      const auto deadline = std::chrono::steady_clock::now() + 5s;
      while (!live->m_connected)
      {
        ASSERT_LT(std::chrono::steady_clock::now(), deadline);
        group->Pump(live->NowUs());
        live->UpdateMesh(nullptr);
        ASSERT_FALSE(live->m_closed);
        std::this_thread::sleep_for(1ms);
      }
      live->EndEntry();
      check(true);
      live->BeginCountdown();
      check(false);
      return;
    }

    Open();
    live->m_connected = true;
    ram.Show("scSelctCharacter", "sqVsMelee");
    live->Idle(system, ram.G(), true);
    check(false);
    ram.Show("scSelStage", "sqVsMelee");
    live->Idle(system, ram.G(), true);
    check(true);
    EXPECT_EQ(ram.G().U32(Orca::UX::RankedPPlus::MUSIC_SELECT), 0u);

    Orca::Profile brawl;
    brawl.game_id = "RSBE01";
    brawl.revision = 2;
    Orca::SetActiveProfile(brawl);
    check(false);
    Orca::SetActiveProfile(profile);

    // A trip already underway still belongs to the same selection.
    ram.G().Set32(Orca::UX::RankedPPlus::MUSIC_SELECT, 1);
    ram.Show("muMenuMain", "sqMenuMain");
    live->Idle(system, ram.G(), true);
    EXPECT_FALSE(live->m_closed);
    EXPECT_TRUE(live->m_chose);
    EXPECT_EQ(ram.G().U32(Orca::UX::RankedPPlus::MUSIC_SELECT), 1u);
    check(false);

    ram.G().Set32(Orca::UX::RankedPPlus::MUSIC_SELECT, 0);
    ram.Show("scSelctCharacter", "sqVsMelee");
    live->Idle(system, ram.G(), true);
    ram.Show("muMenuMain", "sqMenuMain");
    live->Idle(system, ram.G(), true);
    EXPECT_TRUE(live->m_closed);
    EXPECT_TRUE(live->m_player_quit);
    EXPECT_FALSE(live->m_chose);
    ram.Show("scSelStage", "sqVsMelee");
    check(false);
  }

  // `n` of Live's menu frames on what `ram` shows.
  PortPresses MenuFrames(const MenuRam& ram, int n)
  {
    PortPresses out;
    std::array<bool, 4> held{};
    for (int frame = 0; frame < n; ++frame)
    {
      live->Idle(system, ram.G(), true);
      for (int port = 0; port < 4; ++port)
      {
        const auto pad = Rollback::RawInputOverride(port);
        out.driven[port] |= pad.has_value();
        const bool a = pad && (pad->button & PAD_BUTTON_A);
        out.presses[port] += a && !held[port];
        held[port] = a;
      }
    }
    return out;
  }

  // w5x4g: a hosted 2v2 ends, the room goes back to its lobby, its next offer's group connects,
  // and the way out goes on to the Versus select, where the group's select sets up the next match.
  void PlayGroupResultsThenNextMatch()
  {
    const MenuRam ram(system);
    // The match that ended (AtStart on the mesh): a 2v2 on all four ports, played online.
    TeamBattle({0, 0, 1, 1});
    live->KeepResultsPorts(true);
    live->m_online = true;
    ASSERT_EQ(live->m_results, 0b1111);
    ram.Show("scVsResult", "sqVsMelee");

    // The room's lobby, before its next offer: the others are confirmed as a 1v1's second seat
    // confirms the other player. P1 is the player's own: Orca presses nothing there.
    const auto lobby = MenuFrames(ram, 120);
    EXPECT_EQ(lobby.presses[0], 0);
    for (int port = 1; port < 4; ++port)
    {
      EXPECT_TRUE(lobby.driven[port]) << "port " << port;
      EXPECT_GE(lobby.presses[port], 2) << "port " << port;
    }

    // The next offer's group connects (OMC_CONNECTED): the way out takes all four through.
    live->m_connected = true;
    live->BeginEntry(true);
    ASSERT_TRUE(live->m_found);
    EXPECT_EQ(live->m_found->results, 0b1111);
    const auto offer = MenuFrames(ram, 60);
    for (int port = 0; port < 4; ++port)
      EXPECT_GE(offer.presses[port], 2) << "port " << port;
    EXPECT_TRUE(live->m_found);
    EXPECT_TRUE(SelectExit::Active());

    // All four ready, the game's next select: P1 holds B back to the menu, nobody else moves.
    ram.Show("scSelctCharacter", "sqVsMelee");
    live->Idle(system, ram.G(), true);
    const auto back = Rollback::RawInputOverride(0);
    ASSERT_TRUE(back);
    EXPECT_EQ(back->button, PAD_BUTTON_B);
    for (int port = 1; port < 4; ++port)
      EXPECT_FALSE(Rollback::RawInputOverride(port)) << "port " << port;

    // The main menu takes the Versus exit, as after a pairing: the select from there is the
    // group's (TeamSelect), which sets up the next match.
    ram.Show("muMenuMain", "sqMenuMain");
    live->Idle(system, ram.G(), true);
    ASSERT_TRUE(live->m_found);
    EXPECT_FALSE(SelectExit::Active());
    EXPECT_EQ(ram.ExitCode(), 1u);  // sqMenuMain's Versus
    for (int port = 0; port < 4; ++port)
      EXPECT_FALSE(SelectExit::Pad(port)) << "port " << port;

    ram.Show("scSelctCharacter", "sqVsMelee");
    live->Idle(system, ram.G(), true);
    EXPECT_FALSE(live->m_found);

    // The next match's own start keeps its own fighters: two of four ports played, or an OMC0 1v1.
    live->m_setup.ports[1].state = live->m_setup.ports[3].state = 3;
    live->KeepResultsPorts(true);
    EXPECT_EQ(live->m_results, 0b0101);
    live->KeepResultsPorts(false);
    EXPECT_EQ(live->m_results, 0b0011);
    live->m_connected = false;
  }

  enum class Arrival
  {
    Normal,
    Late,
    Never,
    OnFighters  // searched from a local fighter screen
  };

  void CheckEntry(Arrival arrival)
  {
    TestClock clock;
    const MenuRam ram(system);
    Open();
    live->m_clock = {&TestClock::Read, &clock};
    const Common::ScopeGuard restore([&] { live->m_clock = {}; });
    live->m_queued = true;
    if (arrival == Arrival::OnFighters)
      ram.Show("scSelctCharacter", "sqVsMelee");
    omc0_event connected{};
    connected.type = OMC0_CONNECTED;
    live->OnEvent(connected);
    ASSERT_TRUE(live->m_found);
    ASSERT_TRUE(SelectExit::Pad());
    EXPECT_EQ(SelectExit::Pad()->button, 0);
    if (arrival == Arrival::OnFighters)
    {
      // That screen is still the local one: B is held for the player until it is gone.
      int held = 0;
      for (int i = 0; i < 120; ++i)
      {
        live->Idle(system, ram.G(), true);
        ASSERT_TRUE(live->m_found);
        ASSERT_TRUE(SelectExit::Pad());
        held += SelectExit::Pad()->button == PAD_BUTTON_B;
      }
      EXPECT_GT(held, 0);
      EXPECT_FALSE(live->m_chose);
    }
    if (arrival == Arrival::Late)
    {
      // A press that opened Casual under the panel must not replace this match.
      live->FindFromMenu();
      ram.Show("scMemoryChange", "sqVsMelee");
      live->Idle(system, ram.G(), true);
      EXPECT_FALSE(live->m_find_menu);
      ASSERT_TRUE(live->m_found);
    }
    ram.Show("muMenuMain", "sqMenuMain");
    live->Idle(system, ram.G(), true);
    EXPECT_EQ(ram.ExitCode(), 1u);  // First available frame.
    ASSERT_TRUE(live->m_found);
    if (arrival == Arrival::Late || arrival == Arrival::Never)
    {
      clock.us = SelectExit::Entry::TIMEOUT_US - 1;
      live->Idle(system, ram.G(), true);
      ASSERT_TRUE(live->m_found);
      EXPECT_TRUE(reason.empty());
      if (arrival == Arrival::Never)
      {
        ++clock.us;
        // A hung menu may still poll the pads without another frame boundary.
        live->Idle(system, ram.G(), false);
        EXPECT_FALSE(live->m_found);
        EXPECT_FALSE(SelectExit::Active());
        EXPECT_TRUE(live->m_closed);
        EXPECT_FALSE(live->m_end.requeue);
        EXPECT_EQ(reason, "quit");
        EXPECT_NE(live->m_message.find("character select"), std::string::npos);
        return;
      }
      // Back on the running menu without taking the exit. Ask again.
      ram.Show("muMenuMain", "sqMenuMain");
      live->Idle(system, ram.G(), true);
      ASSERT_TRUE(live->m_found);
      EXPECT_EQ(ram.ExitCode(), 1u);
    }
    ram.Show("scSelctCharacter", "sqVsMelee");
    live->Idle(system, ram.G(), true);
    EXPECT_FALSE(live->m_found);
    EXPECT_TRUE(live->m_chose);
    EXPECT_FALSE(SelectExit::Active());
    EXPECT_TRUE(reason.empty());
  }

  // The guest's select with the last opponent's token still on P2 and this one ready: the token goes
  // back to the hand, START held back until then, and the line says what this player has to do.
  void CheckReadyLine()
  {
    constexpr u32 TASK = 0x80E20000, AREAS = 0x80E21000, HANDS = 0x80E28000, SIZE = 0x1000;
    constexpr u32 OTHERS = 0x0b;
    const MenuRam ram(system);
    const auto& g = ram.G();
    SecondSeat::ClearSteering();
    const Common::ScopeGuard clear([] { SecondSeat::ClearSteering(); });
    const auto token = [&](u32 port, bool down, u32 slot) {
      const u32 area = AREAS + port * SIZE;
      g.Set32(area + 0x1B8, slot);
      g.Set32(area + 0x1BC, 0);
      g.Set8(area + 0x1F8, !down);
      g.Set8(area + 0x1F9, 0);
    };
    ram.Show("scSelctCharacter", "sqVsMelee");
    g.Set32(CurrentScene(g, "scSelctCharacter").value() + 0x400, TASK);
    for (u32 port = 0; port < 2; ++port)
    {
      g.Set32(TASK + 0x44 + 4 * port, AREAS + port * SIZE);
      g.Set32(AREAS + port * SIZE + 0x1A8, HANDS + port * SIZE);
      g.Set32(AREAS + port * SIZE + 0x1B4, 1);
      token(port, false, SecondSeat::NO_CHARACTER);
    }
    // The last match was as P1: P2's token is that opponent's.
    SecondSeat::ForgetPickForTests();
    SecondSeat::Frame(g, true, true, SecondSeat::SelectPorts(true), {});
    SecondSeat::ClearSteering();
    Open();
    ASSERT_EQ(live->PickPort(), 1);
    live->m_connected = true;
    live->m_their_picks.ready = true;
    token(1, true, OTHERS);

    GCPadStatus start;
    start.button = PAD_BUTTON_START;
    bool lifted = false;
    for (int frame = 0; frame < 60 && !lifted; ++frame)
    {
      live->Idle(system, g, true);
      ASSERT_FALSE(live->m_closed);
      EXPECT_EQ(live->m_told_ready_us, 0u) << frame;
      const u16 buttons = SecondSeat::OwnPad(start).button;
      EXPECT_EQ(buttons & PAD_BUTTON_START, 0) << frame;
      lifted = buttons & PAD_BUTTON_B;
    }
    ASSERT_TRUE(lifted);
    token(1, false, SecondSeat::NO_CHARACTER);
    for (int frame = 0; frame < 3; ++frame)
      live->Idle(system, g, true);
    EXPECT_FALSE(SecondSeat::OwnRestoring());
    EXPECT_NE(live->m_told_ready_us, 0u);
    EXPECT_FALSE(live->m_told_token_down);
    EXPECT_EQ(SecondSeat::OwnPad(start).button, PAD_BUTTON_START);

    // Their own token down, and up again: the other text at once, not after WAITING_US.
    TwoHands::PressA();
    token(1, true, 0x08);
    live->Idle(system, g, true);
    EXPECT_TRUE(live->m_told_token_down);
    token(1, false, 0x08);
    live->Idle(system, g, true);
    EXPECT_FALSE(live->m_told_token_down);
    live->m_connected = false;
  }

  // Local results and online results need different drivers for the second pad.
  void PlayPairingResults()
  {
    const MenuRam ram(system);
    ASSERT_EQ(live->m_results, SelectExit::ResultsPorts(false, 0));
    ram.Show("scVsResult", "sqVsMelee");
    // A local versus match has no SecondSeat. P2 would wait here indefinitely.
    live->BeginEntry(false);
    const auto local = MenuFrames(ram, 60);
    EXPECT_GE(local.presses[0], 2);
    EXPECT_GE(local.presses[1], 2);
    live->EndEntry();

    live->m_online = true;
    const auto waiting = MenuFrames(ram, 60);
    EXPECT_EQ(waiting.presses[0], 0);
    EXPECT_EQ(waiting.presses[1], 0);
    // No peer left. Both machines now use P1, regardless of the match winner.
    for (bool host : {false, true})
    {
      for (bool connected : {false, true})
      {
        SecondSeat::ClearSteering();
        const auto step = [&](u16 buttons, u16 expected) {
          SecondSeat::Frame(ram.G(), connected, true, SecondSeat::SelectPorts(host), {});
          ASSERT_TRUE(SecondSeat::OwnDrives());
          ASSERT_EQ(SecondSeat::LocalPort(), 0);
          EXPECT_EQ(SecondSeat::OwnPad(GCPadStatus{.button = buttons}).button, expected);
          ASSERT_TRUE(SecondSeat::Pad(1));
          EXPECT_EQ(SecondSeat::Pad(1)->button, expected & (PAD_BUTTON_A | PAD_BUTTON_START));
        };
        step(PAD_BUTTON_START, 0);
        step(PAD_BUTTON_START, 0);
        step(PAD_BUTTON_A, 0);
        step(0, 0);
        step(PAD_BUTTON_START, PAD_BUTTON_START);
        step(0, 0);
        step(PAD_BUTTON_START, PAD_BUTTON_START);
        step(0, 0);
        step(PAD_BUTTON_A, PAD_BUTTON_A);
        step(PAD_TRIGGER_Z, PAD_TRIGGER_Z);
        step(PAD_TRIGGER_Z | PAD_BUTTON_START, PAD_TRIGGER_Z | PAD_BUTTON_START);
        step(0, 0);
      }
    }
    EXPECT_FALSE(waiting.driven[2]);
    EXPECT_FALSE(waiting.driven[3]);

    // OMC0_CONNECTED.
    live->m_connected = true;
    live->BeginEntry(false);
    for (int frame = 0; frame < 60; ++frame)
    {
      live->Idle(system, ram.G(), true);
      ASSERT_TRUE(SelectExit::Pad(0));
      EXPECT_FALSE(SelectExit::Pad(1));
      const auto seat = SecondSeat::Pad(1);
      const auto pad = Rollback::RawInputOverride(1);
      ASSERT_TRUE(seat && pad);
      EXPECT_EQ(pad->button, SelectExit::Pad(0)->button & (PAD_BUTTON_A | PAD_BUTTON_START));
      EXPECT_EQ(pad->button, seat->button) << "frame " << frame;
      EXPECT_FALSE(Rollback::RawInputOverride(2));
      EXPECT_FALSE(Rollback::RawInputOverride(3));
    }
    live->EndEntry();
    live->m_connected = false;
  }

  // `early`: they go before the results are up, while the game is between the two scenes.
  void CheckDeparture(const char* why, bool results, bool manual = false, bool early = false)
  {
    using namespace Orca::UX;
    const bool gate = ControlReference::GetInputGate();
    const Common::ScopeGuard cleanup([gate] {
      JoinPanel::Close();
      StopControllerStream();
      ControlReference::SetInputGate(gate);
    });
    ControlReference::SetInputGate(true);
    JoinPanel::Close();
    const MenuRam ram(system);
    ram.Show(early ? "scMemoryChange" : results ? "scVsResult" : "scSelctCharacter", "sqVsMelee");
    Open();
    ASSERT_TRUE(live->HasMenu());
    live->m_online = live->m_connected = true;
    live->m_their_name = "Fleet 21";
    live->m_over_us = live->NowUs() - LINGER_US;
    if (why)
      live->OnEvent({.type = OMC0_LEFT, .text = why});
    else
      live->Leave("quit", "You left the match");
    const auto departed = [] { return Overlay().View(0, Stats::Off).departed_player; };
    if (early)
    {
      MenuFrames(ram, 5);
      ASSERT_TRUE(live->Offline());
      EXPECT_FALSE(TextEntry::Capturing());
      ram.Show("scVsResult", "sqVsMelee");
    }
    const auto pads = MenuFrames(ram, 60);
    ASSERT_TRUE(live->Offline());
    if (!results || (why && std::string_view(why) == "error"))
    {
      EXPECT_TRUE(TextEntry::PadCaptured());
      EXPECT_TRUE(departed().empty());
      return;
    }
    EXPECT_FALSE(TextEntry::Capturing());
    EXPECT_FALSE(TextEntry::PadCaptured());
    EXPECT_FALSE(JoinPanel::WantsMappedA());
    EXPECT_EQ(departed(), why ? "Fleet 21" : "");
    EXPECT_FALSE(pads.driven[0]);
    EXPECT_EQ(pads.presses[1], 0);
    if (manual)
    {
      // Both Escape and MenuCombo (Z + Start) deliver this same request.
      ASSERT_TRUE(JoinPanel::Reopen());
    }
    else
    {
      // Only advance the fixture when both fighters have actually received an A press.
      Snapshot pad{.session = "results", .held = true, .pads = {{.seat = 0}}};
      const auto sample = [&](bool pressed) {
        pad.pads.front().pressed[0] = pressed;
        ++pad.sequence;
        AcceptAppPads(pad);
        return MenuPad(MapStandardPad(pad.pads.front()));
      };
      DialogInput::ResetForTest();  // The last round's A was let go long ago.
      sample(false);
      const auto confirm = sample(true);
      ASSERT_TRUE(confirm);
      ASSERT_NE(confirm->button & PAD_BUTTON_A, 0);
      SecondSeat::OwnPad({});
      SecondSeat::OwnPad(*confirm);
      ASSERT_TRUE(SecondSeat::Pad(1));
      ASSERT_EQ(SecondSeat::Pad(1)->button, PAD_BUTTON_A);
      ram.Show("scMemoryChange", "sqVsMelee");
      live->Idle(system, ram.G(), true);
      EXPECT_FALSE(TextEntry::Capturing());
      ram.Show("scSelctCharacter", "sqVsMelee");
    }
    live->Idle(system, ram.G(), true);
    EXPECT_TRUE(departed().empty());
    EXPECT_TRUE(TextEntry::Capturing());
    EXPECT_TRUE(TextEntry::PadCaptured());
    EXPECT_TRUE(JoinPanel::WantsMappedA());
    if (why)
      EXPECT_EQ(live->m_message, "Fleet 21 left");
  }

  // The opponent leaves in the same moment as the player presses something on the open page.
  void CheckDepartureKeepsChoice(JoinPanel::Choice choice)
  {
    using namespace Orca::UX;
    const Common::ScopeGuard cleanup([] {
      JoinPanel::Close();
      Overlay().SetDepartedPlayer({});
    });
    const MenuRam ram(system);
    ram.Show("scVsResult", "sqVsMelee");
    Open();
    live->m_online = live->m_connected = true;
    live->m_their_name = "Fleet 21";
    JoinPanel::Ask({}, "Keep playing", true);
    ASSERT_TRUE(TextEntry::Capturing());
    live->m_over_us = live->NowUs() - LINGER_US;
    live->OnEvent({.type = OMC0_LEFT, .text = "quit"});
    JoinPanel::ChooseForTests(choice);
    live->Idle(system, ram.G(), true);
    EXPECT_TRUE(live->Offline());
    EXPECT_FALSE(TextEntry::Capturing());
    // Leave is done. Keep playing has nobody left, so the panel still comes after the results.
    const bool keep = choice == JoinPanel::Choice::Offline;
    EXPECT_EQ(live->m_ask, keep);
    EXPECT_EQ(Overlay().View(0, Stats::Off).departed_player, keep ? "Fleet 21" : "");
  }

  // This player was removed, or the host closed the lobby: the results stay up without "<name> left",
  // and the panel gives the reason after them.
  void CheckRoomClosedOverResults()
  {
    using namespace Orca::UX;
    const Common::ScopeGuard cleanup([] { JoinPanel::Close(); });
    JoinPanel::Close();
    const MenuRam ram(system);
    ram.Show("scVsResult", "sqVsMelee");
    Open();
    live->m_online = live->m_connected = true;
    live->m_their_name = "Fleet 21";
    live->m_over_us = live->NowUs() - LINGER_US;
    live->m_room_gone = true;
    live->Close("You were removed from the room", Cause::TheyLeft, true);
    MenuFrames(ram, 5);
    ASSERT_TRUE(live->Offline());
    EXPECT_FALSE(TextEntry::Capturing());
    EXPECT_TRUE(Overlay().View(0, Stats::Off).departed_player.empty());
    ram.Show("scSelctCharacter", "sqVsMelee");
    live->Idle(system, ram.G(), true);
    EXPECT_TRUE(TextEntry::Capturing());
    EXPECT_EQ(JoinPanel::MessageForTests(), "You were removed from the room");
  }

  // The host leaves and closes the lobby in one go: both are heard in the same update.
  void CheckLobbyClosedWithDeparture()
  {
    using namespace Orca::UX;
    const Common::ScopeGuard cleanup([] {
      JoinPanel::Close();
      Overlay().SetDepartedPlayer({});
    });
    JoinPanel::Close();
    const MenuRam ram(system);
    ram.Show("scVsResult", "sqVsMelee");
    const auto end = [&](const std::string& words) {
      Open();
      live->m_online = live->m_connected = live->m_lobby = true;
      live->m_room = "abc123";
      live->m_their_name = "Fleet 21";
      live->m_over_us = live->NowUs() - LINGER_US;
      live->HearDeparture(true, false, words);
      EXPECT_TRUE(live->m_wait_lobby);
      EXPECT_EQ(live->m_room_gone, !words.empty());
      live->Idle(system, ram.G(), true);
      ASSERT_TRUE(live->Offline());
      EXPECT_FALSE(TextEntry::Capturing());
      EXPECT_TRUE(live->m_ask);
    };
    end("The lobby was closed");
    EXPECT_FALSE(live->m_wait_lobby);
    live->CancelAsk();
    // Only the player left: this copy goes back to wait in the lobby. If that fails while the
    // results are still up, the panel says so after them.
    end({});
    EXPECT_TRUE(live->m_wait_lobby);
    live->OnYouGame({.kind = YouGame::News::Kind::Failed, .text = "Couldn't join the lobby", .room = "abc123"});
    EXPECT_FALSE(TextEntry::Capturing());
    MenuFrames(ram, 5);
    EXPECT_FALSE(TextEntry::Capturing());
    ram.Show("scSelctCharacter", "sqVsMelee");
    live->Idle(system, ram.G(), true);
    EXPECT_TRUE(TextEntry::Capturing());
    EXPECT_EQ(JoinPanel::MessageForTests(), "Couldn't join the lobby");
    // The room ended with the match, so the way back into it failed at once: the panel still says
    // why the match ended, before the results are gone and after.
    for (const bool shown : {false, true})
    {
      SCOPED_TRACE(shown);
      JoinPanel::Close();
      live->CancelAsk();
      ram.Show("scVsResult", "sqVsMelee");
      end({});
      if (shown)
      {
        ram.Show("scSelctCharacter", "sqVsMelee");
        live->Idle(system, ram.G(), true);
        EXPECT_EQ(JoinPanel::MessageForTests(), "Fleet 21 left. Waiting for a friend...");
      }
      YouGame::News failed{YouGame::News::Kind::Failed, "Couldn't go online. Try again."};
      failed.returning = true;
      live->OnYouGame(failed);
      ram.Show("scSelctCharacter", "sqVsMelee");
      live->Idle(system, ram.G(), true);
      EXPECT_TRUE(TextEntry::Capturing());
      EXPECT_EQ(JoinPanel::MessageForTests(), "Fleet 21 left");
      EXPECT_FALSE(live->m_wait_lobby);
      EXPECT_TRUE(live->m_retry_room.empty());
    }
  }

  // Leave after the other player left. A room from this game's own menu goes back to that menu.
  // Only a lobby on the app's page stops the game for it.
  void CheckLeaveGoesBackToWhereTheRoomCameFrom()
  {
    const MenuRam ram(system);
    const auto clean = [&] {
      live->CloseSession("end of room test");
      live->StopPicking();
      live->CancelAsk();
      live->m_lobby = live->m_wait_lobby = live->m_own_room = false;
      JoinPanel::Close();
      SelectExit::Stop();
      ClearFind();
    };
    const Common::ScopeGuard cleanup([&] { clean(); });
    for (const auto mode : {OnlineMode::Room, OnlineMode::Direct, OnlineMode::Unranked})
    {
      for (const int player : {0, 1})
      {
        for (const bool waits : {false, true})
        {
          SCOPED_TRACE(fmt::format("{} player {} waits {}", Info(mode).name, player, waits));
          clean();
          YouGame::News news{YouGame::News::Kind::Matched};
          news.mode = mode;
          news.player = player;
          news.room = "abc123";
          news.text = Live::NewCode();
          news.link.ctx = live.get();
          news.link.send = [](void*, const void*, size_t) {};
          news.link.read = [](void*, u8*, u32) -> size_t { return 0; };
          news.link.done = [](void*) {};
          live->OnYouGame(news);
          ASSERT_TRUE(live->m_session);
          const bool own = mode != OnlineMode::Unranked;  // the page's rooms carry this mode
          EXPECT_EQ(live->m_own_room, own);
          live->m_lobby = true;  // as in a game the app started
          live->m_online = live->m_connected = true;
          live->m_over_us = live->NowUs() - LINGER_US;
          if (waits)
            live->HearDeparture(true, false, {});
          else
            live->Close("The other player left the match", Cause::TheyLeft, true);
          ram.Show("scSelctCharacter", "sqVsMelee");
          for (int i = 0; i < 5 && !Orca::UX::TextEntry::Capturing(); ++i)
            live->Idle(system, ram.G(), true);
          ASSERT_TRUE(live->Offline());
          ASSERT_TRUE(Orca::UX::TextEntry::Capturing());
          EXPECT_FALSE(JoinPanel::MessageForTests().empty());
          const int quits = YouGame::QuitCallsForTests(), leaves = YouGame::LeaveCallsForTests();
          JoinPanel::ChooseForTests(JoinPanel::Choice::Lobby);  // the button Leave
          live->Menu(system, false);
          EXPECT_EQ(YouGame::QuitCallsForTests() - quits, own ? 0 : 1);
          EXPECT_EQ(YouGame::LeaveCallsForTests() - leaves, 1);
          if (own)  // The page's lobby has stopped the game.
          {
            EXPECT_FALSE(live->m_wait_lobby);
            // The online menu, with nothing of the room left.
            EXPECT_TRUE(Orca::UX::TextEntry::Capturing());
            EXPECT_EQ(JoinPanel::MessageForTests(), "");
            EXPECT_FALSE(live->m_lobby);
            EXPECT_TRUE(live->m_retry_room.empty());
            EXPECT_FALSE(FindAsked());
          }
        }
      }
    }
  }

  // The frames of a player who leaves with B: the fighters with the other player, then the menu.
  void BackOutOfTheFighters(const MenuRam& ram)
  {
    ram.Show("scSelctCharacter", "sqVsMelee");
    live->Idle(system, ram.G(), true);
    ASSERT_TRUE(live->m_chose);
    ram.Show("muMenuMain", "sqMenuMain");
    live->Idle(system, ram.G(), true);
  }

  // With the other player there, the press that lifts the fighter never goes on to leave them.
  void CheckALiftNeverLeaves()
  {
    const MenuRam ram(system);
    const Common::ScopeGuard cleanup([&] {
      live->CloseSession("end of lift test");
      g_lift_press.Read({});
      JoinPanel::Close();
      SelectExit::Stop();
    });
    const auto read = [](u16 buttons) {
      GCPadStatus pad;
      pad.button = buttons;
      pad.analogB = buttons & PAD_BUTTON_B ? 255 : 0;
      const GCPadStatus seen = g_lift_press.Read(pad);
      EXPECT_EQ(seen.analogB != 0, (seen.button & PAD_BUTTON_B) != 0);
      return seen.button;
    };
    Open();
    live->m_connected = true;
    const u8 port = live->PickPort();
    ram.Show("scSelctCharacter", "sqVsMelee");
    const auto frame = [&](bool in_hand) {
      ram.Fighter(in_hand, port);
      live->Idle(system, ram.G(), true);
      ASSERT_TRUE(live->m_chose);
      ASSERT_TRUE(g_lift_press.On());
    };
    read(0);
    ASSERT_NO_FATAL_FAILURE(frame(false));
    EXPECT_EQ(read(PAD_BUTTON_B), PAD_BUTTON_B);  // picks it up
    for (int i = 0; i < 120; ++i)
    {
      ASSERT_NO_FATAL_FAILURE(frame(true));
      ASSERT_EQ(read(PAD_BUTTON_B | PAD_BUTTON_START), PAD_BUTTON_START) << i;
    }
    // Let go, then held again with the fighter in the hand: that is the game's own way out.
    EXPECT_EQ(read(0), 0);
    for (int i = 0; i < 120; ++i)
    {
      ASSERT_NO_FATAL_FAILURE(frame(true));
      ASSERT_EQ(read(PAD_BUTTON_B), PAD_BUTTON_B) << i;
    }
    ram.Show("scSelStage", "sqVsMelee");
    live->Idle(system, ram.G(), true);
    EXPECT_FALSE(g_lift_press.On());
    EXPECT_EQ(read(PAD_BUTTON_B), PAD_BUTTON_B);
    // The B that came back from the stages is spent too.
    ram.Show("scSelctCharacter", "sqVsMelee");
    ASSERT_NO_FATAL_FAILURE(frame(false));
    EXPECT_EQ(read(PAD_BUTTON_B), 0);
    live->CloseSession("the other player is gone");
    EXPECT_FALSE(g_lift_press.On());
  }

  // Pushes up from the first fighters end at the grid. One held against its edge goes on to BACK.
  void CheckAStepUpNeverReachesBack()
  {
    using namespace Orca::UX::Rules;
    const MenuRam ram(system);
    const Common::ScopeGuard cleanup([&] {
      live->CloseSession("end of edge test");
      g_lift_press.Read({});
      JoinPanel::Close();
      SelectExit::Stop();
    });
    Open();
    live->m_connected = true;
    const u8 port = live->PickPort();
    ram.Show("scSelctCharacter", "sqVsMelee");
    float x = -25, y = 6.5f, late = 0;
    // The game moves the hand by the pad of the frame before.
    const auto play = [&](u8 stick_y, int frames) {
      for (int i = 0; i < frames; ++i)
      {
        const bool back = y > 15 && x < -20;
        ram.Fighter(true, port);
        ram.Hand(port, back ? CSS_HAND_EXIT : CSS_HAND_GRID_HOLDING, back ? CSS_BUTTON_BACK : 0, x, y);
        live->Idle(system, ram.G(), true);
        GCPadStatus pad;
        pad.stickY = stick_y;
        pad.button = PAD_BUTTON_A;
        const GCPadStatus seen = g_lift_press.Read(pad);
        EXPECT_EQ(seen.button, PAD_BUTTON_A);
        y += std::exchange(late, (seen.stickY - 128) / 127.0f);
      }
    };
    for (int push = 0; push < 10; ++push)
    {
      play(255, 15);
      ASSERT_LT(y, 15);
      play(128, 5);
    }
    EXPECT_GT(y, 13);
    play(0, 5);  // Down is free.
    EXPECT_LT(y, 13);
    play(255, 60);
    EXPECT_GT(y, 16);
    // Elsewhere, and without the other player, nothing holds the hand.
    x = -10, y = 12.5f, late = 0;
    play(255, 10);
    EXPECT_GT(y, 16);
    live->CloseSession("the other player is gone");
    GCPadStatus up;
    up.stickY = 255;
    EXPECT_EQ(g_lift_press.Read(up).stickY, 255);
  }

  // The line that says they are ready counts the last seconds, and only those.
  void CheckTheLastSecondsAreSaid()
  {
    const MenuRam ram(system);
    const Common::ScopeGuard cleanup([&] {
      live->CloseSession("end of countdown test");
      SecondSeat::ClearSteering();
      JoinPanel::Close();
    });
    Open();
    live->m_connected = true;
    ram.Show("scSelctCharacter", "sqVsMelee");
    ram.Fighter(true, 0);
    ram.Fighter(true, 1);
    SecondSeat::ForgetPickForTests();
    for (int i = 0; i < 45; ++i)
      SecondSeat::Frame(ram.G(), true, false, SecondSeat::SelectPorts(live->m_host), {});
    ASSERT_FALSE(SecondSeat::OwnRestoring());
    const auto after = [&](u64 seconds) {
      live->m_stage_wait.Reset();
      live->m_stage_wait.Proposal(false, live->NowUs() - seconds * 1'000'000);
      live->m_their_picks.ready = true;
      live->TellTheyAreReady(ram.G());
      EXPECT_NE(live->m_told_ready_us, 0u);
      return live->m_told_fighter_seconds;
    };
    using Limit = Live::PickLimit;
    // Nobody knows when the other side ends it: no number.
    EXPECT_EQ(live->m_pick_limit, Limit::Unknown);
    EXPECT_FALSE(after(50));
    EXPECT_FALSE(after(110));
    live->m_pick_limit = Limit::FromFirstPick;
    EXPECT_FALSE(after(20));
    EXPECT_EQ(after(50), std::optional<u32>(10));
    EXPECT_EQ(after(55), std::optional<u32>(5));
    live->CloseSession("the other player is gone");
    EXPECT_EQ(live->m_pick_limit, Limit::Unknown);
    for (const char* build : {"Brawl Online v0.2.15", "BO 0.2.58"})
      EXPECT_EQ(Live::PickLimitOf({.build = build}), Limit::FromFirstPick) << build;
    for (const char* build : {"Orca 0.9.143 abc", "Orca"})
      EXPECT_EQ(Live::PickLimitOf({.build = build}), Limit::FromLastChange) << build;
    for (const char* build : {"Brawlback", "Brawlback 1", "Orcas", ""})
      EXPECT_EQ(Live::PickLimitOf({.build = build}), Limit::Unknown) << build;
    EXPECT_EQ(Live::PickLimitOf({}), Limit::Unknown);
  }

  // Two Orcas, the other one in and holding its game for us (its own WaitForPicks). The seconds end
  // when it gives up, and another fighter gives the whole time again.
  void CheckTheSecondsEndWithTheirWait(bool hosting)
  {
    SCOPED_TRACE(fmt::format("hosting {}", hosting));
    constexpr u64 S = 1'000'000;
    system.GetCPU().SetStepping(false);
    const MenuRam ram(system);
    const Guest& g = ram.G();
    constexpr u32 base = 0x80e16000;
    g.Set32(0x805A00E0, base);
    for (u8 i = 0; i < 4; ++i)
    {
      const u32 slot = 0x80585b00 + 16 * i, files = base + 0x6000 + 4 * i;
      g.Set8(slot, i);
      g.Set32(slot + 8, files);
      g.Set8(files + 2, 0x0c);
    }
    ram.Show("scSelctCharacter", "sqVsMelee");
    ram.Fighter(true, 0, 1, 0);
    ram.Fighter(true, 1, 1, 0);
    TwoOrcas pair(LivePath::Script);  // no menu: a wait would read a controller for it
    const Common::ScopeGuard cleanup([] {
      SecondSeat::ClearSteering();
      SelectExit::Stop();
      JoinPanel::Close();
    });
    ConnectOrcas(&pair);
    if (HasFatalFailure())
      return;
    Live& ours = *pair.seats[hosting ? 0 : 1];
    Live& theirs = *pair.seats[hosting ? 1 : 0];
    const u8 own = SecondSeat::SelectPorts(hosting).own;
    SecondSeat::ForgetPickForTests();
    for (int i = 0; i < 45; ++i)
      SecondSeat::Frame(g, true, false, SecondSeat::SelectPorts(hosting), {});
    ASSERT_FALSE(SecondSeat::OwnRestoring());
    ours.SendLivePick(g);
    pair.Pass(S);
    ASSERT_TRUE(ours.m_sent_live);

    const auto lock = EncodePicks(Picks{true, 2}, theirs.PickPort());
    ASSERT_EQ(omc0_propose(theirs.m_session.get(), lock.data(), lock.size()), 0);
    const u64 start = pair.clock.us;
    u64 changed = 0;
    std::optional<u32> shown;
    std::vector<u32> before, after;  // the numbers said, before and after the other fighter
    const bool ready = theirs.WaitForPicks(system, [&] {
      pair.clock.us += 50'000;
      pair.Update(&ours);
      if (!changed && pair.clock.us - start >= 110 * S)
      {
        ram.Fighter(true, own, 3, 0);
        changed = pair.clock.us;
      }
      ours.SendLivePick(g);
      ours.TellTheyAreReady(g);
      shown = ours.m_told_fighter_seconds;
      auto& said = changed ? after : before;
      if (shown && (said.empty() || said.back() != *shown))
        said.push_back(*shown);
      return pair.clock.us - start > 400 * S;  // it never gave up
    });
    EXPECT_FALSE(ready);
    ASSERT_NE(changed, 0u);
    // It gave up two minutes after the change, with 1 on our screen.
    EXPECT_NEAR(static_cast<double>(pair.clock.us - changed), 120e6, 0.3e6);
    EXPECT_EQ(before, (std::vector<u32>{15, 14, 13, 12, 11}));
    EXPECT_EQ(after, (std::vector<u32>{15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1}));
    pair.Pass(S);
    EXPECT_TRUE(ours.m_closed);
  }

  // Back on the panel after a match opens the ONLINE menu, and B there closes it.
  void CheckBackAfterAMatchIsOnline()
  {
    using Orca::UX::TextEntry::Capturing;
    const MenuRam ram(system);
    ram.Show("scSelctCharacter", "sqVsMelee");
    const Common::ScopeGuard cleanup([] { JoinPanel::Close(); });
    JoinPanel::AskOver("Ivy left");
    EXPECT_EQ(JoinPanel::MessageForTests(), "Ivy left");
    JoinPanel::ChooseForTests(JoinPanel::Choice::Offline);
    live->Menu(system, false);
    EXPECT_TRUE(Capturing());
    EXPECT_EQ(JoinPanel::MessageForTests(), "");
    JoinPanel::ChooseForTests(JoinPanel::Choice::Offline);
    live->Menu(system, false);
    EXPECT_FALSE(Capturing());
    // Every other page's stays the way back into the game.
    JoinPanel::Ask({}, "Play offline");
    JoinPanel::ChooseForTests(JoinPanel::Choice::Offline);
    live->Menu(system, false);
    EXPECT_FALSE(Capturing());
  }

  static constexpr char CUP_GRANT[] =
      R"({"id":"00112233445566778899aabbccddeeff","winsRequired":2,"bestOf":3,"expires":5400000})";
  static constexpr char CUP_TOO_LATE[] =
      "Your time to come back ran out. The organizer will decide this match.";

  void CheckRankedStop(bool countdown)
  {
    ASSERT_NO_FATAL_FAILURE(Open());
    live->m_connected = true;
    ASSERT_TRUE(live->m_set.Begin(OnlineMode::Ranked, 0, CUP_GRANT, live->NowUs()));
    if (countdown)
      live->BeginCountdown();
    const int reports = YouGame::SetCallsForTests();
    const int failures = YouGame::FailedStartCallsForTests();
    Match::OnEmulationStop();  // The window and app shutdown path, not a guest scene change.
    EXPECT_EQ(reason, "quit");
    EXPECT_EQ(YouGame::SetCallsForTests(), reports + 1);
    EXPECT_EQ(YouGame::FailedStartCallsForTests(), failures);
    EXPECT_TRUE(live->Offline());
  }

  void CheckCupStartExit(bool scene_exit)
  {
    ASSERT_NO_FATAL_FAILURE(Open());
    live->m_connected = true;
    ASSERT_TRUE(live->m_set.Begin(OnlineMode::Cup, 0, CUP_GRANT, live->NowUs(), R"({"games":[]})"));
    live->BeginCountdown();
    const int reports = YouGame::SetCallsForTests();
    const int failures = YouGame::FailedStartCallsForTests();
    if (scene_exit)
      live->Left();
    else
      live->Leave("error", "Setup failed");
    EXPECT_EQ(reason, scene_exit ? "quit" : "error");
    EXPECT_TRUE(live->m_set.BrokenOff());
    EXPECT_EQ(YouGame::SetCallsForTests(), reports + (scene_exit ? 1 : 0));
    EXPECT_EQ(YouGame::FailedStartCallsForTests(), failures);
  }

  // One seat of a tournament set after its first game, before the second.
  static void BetweenCupGames(Live& seat, int local, std::string their_name)
  {
    ASSERT_TRUE(seat.m_set.Begin(OnlineMode::Cup, local, CUP_GRANT, seat.NowUs(), R"({"games":[0]})"));
    seat.m_cup_code = "KFQBTXWZ";
    seat.m_their_name = std::move(their_name);
    seat.m_over_us = seat.NowUs();
  }

  // The set broke off, undecided: `line` over the code box, the code in it, and time to come back.
  void ExpectCupBox(Live& seat, const std::string& line)
  {
    EXPECT_TRUE(seat.Offline());
    EXPECT_FALSE(seat.m_set.HasSet());
    EXPECT_EQ(JoinPanel::CodeForTests(), "KFQBTXWZ");
    EXPECT_EQ(JoinPanel::MessageForTests(), line);
    EXPECT_EQ(seat.m_cup_left_code, "KFQBTXWZ");
    EXPECT_EQ(seat.m_cup_left_until, seat.NowUs() + CUP_RETURN_US);
    EXPECT_EQ(seat.m_cup_return_until, 0u);
  }

  // Between two games of a cup set one player takes too long to pick, or goes. Both can play on.
  void CheckCupBreaksForBoth(bool hosting, bool left)
  {
    SCOPED_TRACE(fmt::format("hosting {}, left {}", hosting, left));
    constexpr u64 S = 1'000'000;
    system.GetCPU().SetStepping(false);
    const MenuRam ram(system);
    ram.Show("scSelctCharacter", "sqVsMelee");
    TwoOrcas pair(LivePath::Script);  // no menu: a wait would read a controller for it
    const Common::ScopeGuard cleanup([] {
      SecondSeat::ClearSteering();
      SelectExit::Stop();
      JoinPanel::Close();
    });
    ConnectOrcas(&pair);
    if (HasFatalFailure())
      return;
    Live& late = *pair.seats[hosting ? 0 : 1];
    Live& waits = *pair.seats[hosting ? 1 : 0];
    ASSERT_NO_FATAL_FAILURE(BetweenCupGames(late, hosting ? 0 : 1, "Fleet 25"));
    ASSERT_NO_FATAL_FAILURE(BetweenCupGames(waits, hosting ? 1 : 0, "Fleet 40"));
    JoinPanel::Close();
    const int sets = YouGame::SetCallsForTests();
    if (left)
    {
      late.LeaveOpenCup("backed out of the fighters");
      ExpectCupBox(late, "You left the match. Come back within 5 minutes to play on.");
      EXPECT_EQ(YouGame::SetCallsForTests(), sets + 1);  // on purpose, so the server hears it
      JoinPanel::Close();
    }
    else
    {
      waits.m_over_us.reset();  // on the stage screen of the next game
      const u64 start = pair.clock.us;
      EXPECT_FALSE(waits.WaitForPicks(system, [&] {
        pair.clock.us += 50'000;
        pair.Update(&late);
        return pair.clock.us - start > 400 * S;  // it never gave up
      }));
      EXPECT_NEAR(static_cast<double>(pair.clock.us - start), 120e6, 0.3e6);
    }
    pair.Pass(2 * S);
    ASSERT_TRUE(waits.m_closed);
    waits.Menu(system, false);
    ExpectCupBox(waits, left ? "Fleet 40 left. Come back within 5 minutes to play on." :
                               "Fleet 40 didn't pick in time. Come back within 5 minutes to play on.");
    if (!left)
    {
      ASSERT_TRUE(late.m_closed);
      JoinPanel::Close();
      late.Menu(system, false);
      ExpectCupBox(late, "Time to pick ran out. Come back within 5 minutes to play on.");
      EXPECT_EQ(YouGame::SetCallsForTests(), sets);  // nobody chose to leave
    }
  }

  // Every other way a cup set ends keeps its own page, and none says it didn't count while the
  // server still has it open.
  void CheckHowACupSetEnds()
  {
    const MenuRam ram(system);
    ram.Show("scSelctCharacter", "sqVsMelee");
    TestClock clock{10'000'000};
    const auto clean = [&] {
      live->m_clock = {&TestClock::Read, &clock};
      live->CloseSession("end of cup test");
      live->m_cup_code.clear();
      live->m_cup_left_code.clear();
      live->m_cup_return_until = live->m_cup_left_until = 0;
      live->CancelAsk();
      JoinPanel::Close();
      SelectExit::Stop();
    };
    const Common::ScopeGuard cleanup([&] {
      clean();
      live->m_clock = {};
    });
    enum class Page { Box, Search, Menu };
    struct Way
    {
      omc0_event event;
      Page page;
      const char* line;
    };
    const Way ways[] = {
        {{.type = OMC0_LEFT, .text = "picks"}, Page::Box, "Time to pick ran out"},
        {{.type = OMC0_LEFT, .text = "quit"}, Page::Box, "Fleet 40 left"},
        {{.type = OMC0_LEFT, .text = "start"}, Page::Box, "Fleet 40 didn't finish picking in time"},
        {{.type = OMC0_LEFT, .text = "load"}, Page::Box, "Fleet 40's game didn't finish loading"},
        {{.type = OMC0_LEFT, .text = "timeout"}, Page::Search, nullptr},
        {{.type = OMC0_LEFT, .text = "drop"}, Page::Search, nullptr},
        {{.type = OMC0_DESYNC, .mine = 1, .theirs = 2}, Page::Search, nullptr},
        {{.type = OMC0_LEFT, .text = "engine-release"}, Page::Menu,
         "The other player's game can't play against this version"},
        {{}, Page::Menu, "The organizer will decide this match."},
    };
    for (const auto& way : ways)
    {
      SCOPED_TRACE(way.event.text ? way.event.text : way.line ? way.line : "drift");
      clean();
      Open();
      live->m_connected = true;
      ASSERT_NO_FATAL_FAILURE(BetweenCupGames(*live, 0, "Fleet 40"));
      if (way.event.text || !way.line)
        live->OnEvent(way.event);
      else
        live->m_set.Reply(R"({"t":"set-result","id":"00112233445566778899aabbccddeeff","status":"organizer"})",
                          clock.us);
      clock.us += 2 * LINGER_US;
      live->Menu(system, false);
      EXPECT_TRUE(live->Offline());
      EXPECT_TRUE(Orca::UX::TextEntry::Capturing());
      EXPECT_EQ(JoinPanel::MessageForTests().find("didn't count"), std::string::npos);
      if (way.page == Page::Box)
      {
        ExpectCupBox(*live, std::string(way.line) + ". Come back within 5 minutes to play on.");
        continue;
      }
      EXPECT_EQ(live->m_cup_left_until, 0u);
      EXPECT_EQ(live->m_cup_return_until != 0, way.page == Page::Search);
      EXPECT_EQ(live->m_cup_code, way.page == Page::Search ? "KFQBTXWZ" : "");
      if (way.line)
        EXPECT_EQ(JoinPanel::MessageForTests(), way.line);
    }
  }

  // Back in time the set goes on with its score. Too late, the box says who decides.
  void CheckComingBackToACupSet(bool in_time)
  {
    SCOPED_TRACE(in_time ? "in time" : "too late");
    const MenuRam ram(system);
    ram.Show("scSelctCharacter", "sqVsMelee");
    TestClock clock{10'000'000};
    live->m_clock = {&TestClock::Read, &clock};
    const Common::ScopeGuard cleanup([&] {
      live->CloseSession("end of cup test");
      live->m_cup_code.clear();
      live->m_cup_left_code.clear();
      live->m_cup_left_until = 0;
      live->m_clock = {};
      JoinPanel::Close();
      SelectExit::Stop();
    });
    Open();
    live->m_connected = true;
    ASSERT_NO_FATAL_FAILURE(BetweenCupGames(*live, 0, "Fleet 40"));
    live->OnEvent({.type = OMC0_LEFT, .text = "picks"});
    clock.us += 2 * LINGER_US;
    live->Menu(system, false);
    ExpectCupBox(*live, "Time to pick ran out. Come back within 5 minutes to play on.");
    clock.us += CUP_RETURN_US - 1;
    live->Menu(system, false);
    EXPECT_EQ(JoinPanel::CodeForTests(), "KFQBTXWZ");
    if (in_time)
    {
      live->FindCup(JoinPanel::CodeForTests());
      EXPECT_EQ(live->m_cup_left_until, 0u);
      EXPECT_EQ(live->m_cup_code, "KFQBTXWZ");
      Open();
      ASSERT_NO_FATAL_FAILURE(BetweenCupGames(*live, 0, "Fleet 40"));
      EXPECT_EQ(live->m_set.Score(), "Set  1 - 0");
      clock.us += 2;
      live->Menu(system, false);  // the old limit means nothing now
      EXPECT_EQ(live->m_set.Score(), "Set  1 - 0");
      EXPECT_EQ(live->m_cup_code, "KFQBTXWZ");
      return;
    }
    clock.us += 1;
    live->Menu(system, false);
    EXPECT_EQ(JoinPanel::MessageForTests(), CUP_TOO_LATE);
    EXPECT_EQ(live->m_cup_left_until, 0u);
    EXPECT_TRUE(Orca::UX::TextEntry::Capturing());
    StartWithTheCode();  // the organizer can let them play on
  }

  // From a set's second game on, the line that says they are ready is written once, not every frame.
  void CheckTheWaitingLineIsWrittenOnce()
  {
    const MenuRam ram(system);
    TestClock clock{10'000'000};
    live->m_clock = {&TestClock::Read, &clock};
    const Common::ScopeGuard cleanup([&] {
      live->CloseSession("end of waiting line test");
      live->m_cup_code.clear();
      live->m_clock = {};
      SecondSeat::ClearSteering();
      JoinPanel::Close();
      SelectExit::Stop();
    });
    SecondSeat::ClearSteering();
    SecondSeat::ForgetPickForTests();
    Open();
    live->m_connected = true;
    ASSERT_NO_FATAL_FAILURE(BetweenCupGames(*live, 1, "Fleet 40"));
    clock.us += 2 * LINGER_US;
    // Each screen takes away the other one's line.
    live->m_told_ready_us = clock.us;
    ram.Show("scVsResult", "sqVsMelee");
    live->Idle(system, ram.G(), true);
    EXPECT_EQ(live->m_told_ready_us, 0u);
    live->m_told_results_us = clock.us;
    ram.Show("scSelctCharacter", "sqVsMelee");
    ram.Fighter(true, 0);
    ram.Fighter(true, 1);
    live->Idle(system, ram.G(), true);
    EXPECT_EQ(live->m_told_results_us, 0u);

    live->m_their_picks.ready = true;
    for (int frame = 0; frame < 120 && !live->m_told_ready_us; ++frame)
    {
      clock.us += 16'667;
      live->Idle(system, ram.G(), true);
    }
    ASSERT_NE(live->m_told_ready_us, 0u);
    int written = 0;
    for (int frame = 0; frame < 240; ++frame)  // four of its five seconds
    {
      const u64 before = live->m_told_ready_us;
      clock.us += 16'667;
      live->Idle(system, ram.G(), true);
      written += live->m_told_ready_us != before;
    }
    EXPECT_EQ(written, 0);
    EXPECT_FALSE(live->m_closed);
  }

  // Nothing in a tournament match stops the game, and leaving it early keeps its code in the box.
  void CheckCupLeavesKeepTheGame()
  {
    const MenuRam ram(system);
    const auto clean = [&] {
      live->CloseSession("end of cup test");
      live->m_cup_code.clear();
      live->m_cup_return_until = live->m_cup_left_until = 0;
      live->m_cup_left_code.clear();
      live->m_lobby = live->m_own_room = false;
      live->CancelAsk();
      JoinPanel::Close();
      SelectExit::Stop();
    };
    const Common::ScopeGuard cleanup([&] { clean(); });
    constexpr char grant[] =
        R"({"id":"00112233445566778899aabbccddeeff","winsRequired":2,"bestOf":3,"expires":5400000})";
    EXPECT_TRUE(Live::FromOwnMenu(OnlineMode::Cup));
    const int quits = YouGame::QuitCallsForTests();
    ram.Show("scSelctCharacter", "sqVsMelee");
    // In the panel, with B on the fighters, or the other player did.
    enum class Way { Panel, Back, They };
    for (const Way way : {Way::Panel, Way::Back, Way::They})
    {
      SCOPED_TRACE(static_cast<int>(way));
      const bool they_left = way == Way::They;
      clean();
      Open();
      ASSERT_TRUE(live->m_set.Begin(OnlineMode::Cup, 0, grant, live->NowUs(), R"({"games":[0]})"));
      live->m_cup_code = "KFQBTXWZ";
      live->m_online = live->m_connected = live->m_lobby = true;
      live->m_own_room = Live::FromOwnMenu(OnlineMode::Cup);
      if (they_left)
      {
        live->m_over_us = live->NowUs() - LINGER_US;
        live->HearDeparture(true, false, {});
        for (int i = 0; i < 5 && live->m_session; ++i)
          live->Idle(system, ram.G(), true);
      }
      else
      {
        const int leaves = YouGame::LeaveCallsForTests();
        if (way == Way::Back)
        {
          ASSERT_NO_FATAL_FAILURE(BackOutOfTheFighters(ram));
        }
        else
        {
          JoinPanel::ChooseForTests(JoinPanel::Choice::Leave);
          live->Menu(system, false);
        }
        EXPECT_EQ(YouGame::LeaveCallsForTests(), leaves + 1);
        EXPECT_TRUE(live->Offline());
        EXPECT_FALSE(live->m_set.HasSet());
        constexpr char LINE[] = "You left the match. Come back within 5 minutes to play on.";
        EXPECT_EQ(JoinPanel::CodeForTests(), "KFQBTXWZ");
        EXPECT_EQ(JoinPanel::MessageForTests(), LINE);
        // Offered for the whole time. Then only the line changes.
        ASSERT_GT(live->m_cup_left_until, live->NowUs() + CUP_RETURN_US - 10'000'000);
        live->Menu(system, false);
        EXPECT_EQ(JoinPanel::CodeForTests(), "KFQBTXWZ");
        EXPECT_EQ(JoinPanel::MessageForTests(), LINE);
        live->m_cup_left_until = live->NowUs();
        live->Menu(system, false);
        EXPECT_EQ(JoinPanel::CodeForTests(), "KFQBTXWZ");
        EXPECT_EQ(JoinPanel::MessageForTests(), CUP_TOO_LATE);
        EXPECT_EQ(live->m_cup_left_until, 0u);
        EXPECT_TRUE(live->m_cup_left_code.empty());
        // Another match's box by then keeps its line.
        JoinPanel::BackFromFighters(OnlineMode::Cup, "MNPQRSTV", "Not ready yet");
        JoinPanel::CupTooLate("KFQBTXWZ", LINE);
        EXPECT_EQ(JoinPanel::CodeForTests(), "MNPQRSTV");
        EXPECT_EQ(JoinPanel::MessageForTests(), "Not ready yet");
      }
      EXPECT_TRUE(live->Offline());
      EXPECT_TRUE(Orca::UX::TextEntry::Capturing());  // some way on, never a closed game
      // Even that button, should it ever show here, stays in the game.
      JoinPanel::ChooseForTests(JoinPanel::Choice::Lobby);
      live->Menu(system, false);
      EXPECT_TRUE(Orca::UX::TextEntry::Capturing());
      EXPECT_EQ(YouGame::QuitCallsForTests(), quits);
    }
  }

  // Each way a mesh match closes, on a hosted Live in a friend room and in a queue room, and on a
  // plain one: whether the CPU itself then leaves YouGame's room (Idle, once the session is over).
  void CloseMeshMatches()
  {
    for (const auto path : {LivePath::HostedMesh, LivePath::Standard})
    {
      for (const bool friends : {true, false})
      {
        const bool hosted = path == LivePath::HostedMesh;
        // Only a hosted friend room's finder settles a void (its HostedRoom).
        const bool settles = hosted && friends;
        SCOPED_TRACE(fmt::format("hosted {}, friend room {}", hosted, friends));
        Live other(path);
        // Each attempt as the finder hands it off. `stays`: rooms voided it and the finder kept
        // this seat (room_stays).
        const auto close = [&](const char* message, Cause cause, bool stays) {
          other.m_handoff = std::make_shared<YouGame::MeshMatch>(nullptr, settles);
          other.m_handoff->room_stays = stays;
          other.Close(message, cause);
          ASSERT_TRUE(other.m_closed);
        };
        // The next session starts with no close, quit or refusal of its own.
        const auto next = [&] {
          other.CloseSession("mesh ended");
          EXPECT_FALSE(other.m_closed);
          EXPECT_EQ(other.LeavesRoomAfterMesh(), !hosted);
        };
        close("This match doesn't count: a player disconnected", Cause::GaveUp, false);
        EXPECT_EQ(other.LeavesRoomAfterMesh(), !settles);
        next();
        close("This match doesn't count: the games drifted apart", Cause::TheyLeft, false);
        EXPECT_EQ(other.LeavesRoomAfterMesh(), !settles);
        next();
        // Kept by the finder: a queue room's seat leaves all the same.
        close("This match doesn't count: a player disconnected", Cause::GaveUp, true);
        EXPECT_EQ(other.LeavesRoomAfterMesh(), !settles);
        next();
        close("You left the match", Cause::Quit, false);
        EXPECT_TRUE(other.LeavesRoomAfterMesh());
        next();
        // A refused admission (UpdateMesh) leaves even a friend room.
        other.m_refused = true;
        close("The group could not agree on the match setup", Cause::GaveUp, false);
        EXPECT_TRUE(other.LeavesRoomAfterMesh());
        next();
      }
    }
  }

  enum class Ending
  {
    VoidAll,       // the finder's void_all, room_stays set (a friend room's VoidAndStay)
    GuestLeft,     // a guest's LEAVE, as the library's terminal event (OMC_VOID_ALL_V4)
    GaveUp,        // this seat's own error (GiveUp)
    Quit,          // this player's own quit
    Rejected,      // a peer's game the others refuse at HELLO (OMC_REJECTED), before connecting
    RollbackLost,  // a rollback state that could not be restored (FailRollback)
  };

  // w5x4k (Orca 0.9.61): a committed "4x1" attempt handed to a Live, its group connected and its
  // match counting down, then closed. Hooks' FrameBoundary stops the core (Core::Stop, and the
  // app quits) once the match is Finished(). A hosted seat's game goes on, unless a failed
  // restore left its guest memory half written. In a friend room its room stays the finder's,
  // through the linger's end (Idle) too, unless this player quit or the group refused the
  // admission; a queue room's seat leaves it there, at the first boundary after the close.
  // Elsewhere a close still ends the one-shot attempt's emulator.
  void CloseCommittedAttempt(LivePath path, bool friends, Ending ending)
  {
    const bool hosted = path == LivePath::HostedMesh;
    const bool settles = hosted && friends;
    const bool refused = ending == Ending::Rejected;
    const bool ends = !hosted || ending == Ending::RollbackLost;
    const bool leaves = !settles || ending == Ending::Quit || refused;
    SCOPED_TRACE(fmt::format("hosted {}, friend room {}, ending {}", hosted, friends,
                             static_cast<int>(ending)));
    // The hosted seat's panel asks again after its session (Menu): close it for the next test.
    const Common::ScopeGuard panel([] { JoinPanel::Close(); });
    // Refused: peer 3's game is another release, which every other peer refuses at HELLO.
    const auto group = Omc::Test::MakeMeshGroup("4x1", refused ? 3 : -1);
    ASSERT_TRUE(group);
    Live seat(path);  // after the group: its session sends on the group's links
    if (hosted)
      seat.m_handoff = std::make_shared<YouGame::MeshMatch>(nullptr, settles);
    seat.m_mesh = group->TakeFirst();
    ASSERT_TRUE(seat.BindMesh());
    const auto since = std::chrono::steady_clock::now();
    for (;;)
    {
      const bool others = group->Pump(seat.NowUs());
      seat.UpdateMesh(nullptr);
      if (refused ? seat.m_closed.has_value() : others && seat.m_connected)
        break;
      ASSERT_FALSE(seat.m_closed);
      ASSERT_LT(std::chrono::steady_clock::now() - since, 5s)
          << (refused ? "no refusal" : "the group never connected");
      std::this_thread::sleep_for(1ms);
    }
    if (refused)
    {
      EXPECT_FALSE(seat.m_connected);
      EXPECT_TRUE(seat.m_refused);
      EXPECT_EQ(seat.m_message, "The group could not agree on the match setup");
    }
    else
    {
      seat.BeginCountdown();
      ASSERT_TRUE(seat.DrivesPacing());
    }
    switch (ending)
    {
    case Ending::VoidAll:
      // A friend room's finder voids and keeps this seat (VoidAndStay). Even so a queue room's
      // seat leaves (LeavesRoomAfterMesh).
      ASSERT_TRUE(seat.m_handoff);
      seat.m_handoff->room_stays = true;
      seat.m_handoff->void_all = true;
      seat.UpdateMesh(nullptr);
      break;
    case Ending::GuestLeft:
      // v4 delivers a peer's LEAVE as OMC_VOID_ALL_V4; OMC_LEFT (v0's) shares its case.
      group->Leave(3, seat.NowUs());
      for (int i = 0; i < 100 && !seat.m_closed; ++i)
        seat.UpdateMesh(nullptr);
      EXPECT_EQ(seat.m_message, "This match doesn't count: a player disconnected");
      break;
    case Ending::GaveUp:
      seat.GiveUp("invalid mesh setup");
      break;
    case Ending::Quit:
      seat.Leave("quit", "You left the match");
      break;
    case Ending::Rejected:
      break;
    case Ending::RollbackLost:
      seat.FailRollback(42, "load failure");
      break;
    }
    ASSERT_TRUE(seat.m_closed);
    EXPECT_FALSE(seat.DrivesPacing());
    EXPECT_EQ(seat.Finished(), ends);
    EXPECT_EQ(seat.LeavesRoomAfterMesh(), leaves);
    Guest g(system);
    EXPECT_FALSE(seat.Prepare(system, g, 0));
    // The linger's end, at the first boundary after the close (no timer): this seat's own leave,
    // if any, then the session's end. A direct mesh leaves at the app's quit instead.
    const int calls = YouGame::LeaveCallsForTests();
    seat.Idle(system, g, true);
    EXPECT_EQ(YouGame::LeaveCallsForTests() - calls, hosted && leaves ? 1 : 0);
    EXPECT_EQ(seat.Finished(), ends);
    if (!hosted)
      return;
    EXPECT_TRUE(seat.Offline());
    EXPECT_FALSE(seat.Prepare(system, g, 0));
    seat.Idle(system, g, true);
    EXPECT_EQ(YouGame::LeaveCallsForTests() - calls, leaves ? 1 : 0);
    EXPECT_EQ(seat.Finished(), ends);
  }

  // A hosted seat's next attempt after a void: the finder's second handoff to the same Live is
  // taken (OnYouGame), its session opens and its group connects, nothing of the first attempt in
  // the way (a close, its end time, a finish, a quit or a refusal). Each attempt is a real signed
  // admission (MakeAdmittedGroup). The select and the load after that need a running game.
  void TakeHandoffsAcrossAVoid(bool friends)
  {
    SCOPED_TRACE(fmt::format("friend room {}", friends));
    const Common::ScopeGuard panel([] { JoinPanel::Close(); });
    const std::string release(Orca::Mod::EngineVersion());
    std::array<std::unique_ptr<Omc::Test::MeshGroup>, 2> groups;
    for (auto& group : groups)
    {
      group = Omc::Test::MakeAdmittedGroup(release, FRAME_US, MAX_PREDICTION, friends);
      ASSERT_TRUE(group);
    }
    Live seat(LivePath::HostedMesh);  // after the groups: its sessions send on their links
    seat.m_fingerprint = Fingerprint{};
    Guest g(system);
    for (size_t attempt = 0; attempt < groups.size(); ++attempt)
    {
      SCOPED_TRACE(fmt::format("attempt {}", attempt + 1));
      auto& group = *groups[attempt];
      YouGame::News news{YouGame::News::Kind::Matched};
      news.queued = !friends;
      news.mesh = group.Handoff();
      ASSERT_TRUE(news.mesh);
      seat.OnYouGame(news);
      // Taken and opened, not refused (Fail would leave and ask the panel).
      ASSERT_EQ(seat.m_handoff, news.mesh);
      ASSERT_TRUE(seat.m_mesh);
      EXPECT_FALSE(news.mesh->void_all);
      EXPECT_FALSE(seat.m_closed);
      EXPECT_FALSE(seat.m_over_us);
      EXPECT_FALSE(seat.Finished());
      const auto since = std::chrono::steady_clock::now();
      for (;;)
      {
        const bool others = group.Pump(seat.NowUs());
        seat.UpdateMesh(nullptr);
        ASSERT_FALSE(seat.m_closed) << seat.m_message;
        if (others && seat.m_connected)
          break;
        ASSERT_LT(std::chrono::steady_clock::now() - since, 5s) << "the group never connected";
        std::this_thread::sleep_for(1ms);
      }
      if (attempt + 1 == groups.size())
        break;
      // The first attempt: a guest leaves during its countdown, and the first boundary after
      // that ends the session (and, in a queue room, leaves the room).
      seat.BeginCountdown();
      group.Leave(3, seat.NowUs());
      for (int i = 0; i < 100 && !seat.m_closed; ++i)
        seat.UpdateMesh(nullptr);
      ASSERT_TRUE(seat.m_closed);
      const int calls = YouGame::LeaveCallsForTests();
      seat.Idle(system, g, true);
      EXPECT_TRUE(seat.Offline());
      EXPECT_EQ(YouGame::LeaveCallsForTests() - calls, friends ? 0 : 1);
      EXPECT_FALSE(seat.Finished());
    }
  }

  // A hosted seat's OMC1 session, opened from the finder's handoff (OnYouGame) with `omc_delay`
  // as $OMC_DELAY ("" unset) and connected to its group, then the delay its start sets
  // (SetMeshDelay, at OMC_START).
  void SetDelayAtTheStart(const char* omc_delay)
  {
    SCOPED_TRACE(fmt::format("OMC_DELAY \"{}\"", omc_delay));
    const ScopedEnv env("OMC_DELAY", omc_delay);
    const Common::ScopeGuard panel([] { JoinPanel::Close(); });
    const std::string release(Orca::Mod::EngineVersion());
    const auto group = Omc::Test::MakeAdmittedGroup(release, FRAME_US, MAX_PREDICTION, true);
    ASSERT_TRUE(group);
    Live seat(LivePath::HostedMesh);  // after the group: its session sends on the group's links
    seat.m_fingerprint = Fingerprint{};
    YouGame::News news{YouGame::News::Kind::Matched};
    news.mesh = group->Handoff();
    ASSERT_TRUE(news.mesh);
    seat.OnYouGame(news);
    ASSERT_TRUE(seat.m_mesh);
    const auto since = std::chrono::steady_clock::now();
    for (;;)
    {
      const bool others = group->Pump(seat.NowUs());
      seat.UpdateMesh(nullptr);
      ASSERT_FALSE(seat.m_closed) << seat.m_message;
      if (others && seat.m_connected)
        break;
      ASSERT_LT(std::chrono::steady_clock::now() - since, 5s) << "the group never connected";
      std::this_thread::sleep_for(1ms);
    }
    const auto effective = [&] { return seat.m_mesh->Status().stats.effective_delay; };
    const bool fixed = *omc_delay != 0;
    // The session opened with $OMC_DELAY, else 1 until the start's pick.
    const u32 opened = fixed ? static_cast<u32>(std::strtoul(omc_delay, nullptr, 10)) : 1;
    EXPECT_EQ(effective(), opened);
    // A delay the pick never gives, so the start's own setting shows.
    ASSERT_EQ(omc_set_delay_v4(seat.m_mesh->Handle(), 9), 0);
    const MeshDelayPick pick = PickMeshDelay(seat.m_mesh->Status(), omc_delay);
    seat.SetMeshDelay();
    EXPECT_EQ(pick.fixed, fixed);
    if (fixed)
    {
      // $OMC_DELAY's delay is the session's own: the start leaves it alone.
      EXPECT_EQ(effective(), 9u);
      EXPECT_EQ(seat.m_delay, opened);
    }
    else
    {
      // On in-memory links every round trip is short: the least delay.
      EXPECT_EQ(pick.frames, 1u);
      EXPECT_EQ(effective(), pick.frames);
      EXPECT_EQ(seat.m_delay, pick.frames);
    }
  }
};

using OmcLive = LiveTest;

TEST_F(OmcLive, IdleSearchRetriesOnceThenStops)
{
  PickEnd("picks", false, true, true);
  PickEnd("picks", false, true, false);
}

TEST_F(OmcLive, IdleSearchMadePickResetsTheCount)
{
  PickEnd("picks", false, true, true);
  PickEnd("lobby", true, false, true);
  PickEnd("picks", false, true, true);
  PickEnd("lobby", false, true, false);
}

TEST_F(OmcLive, IdleSearchOpponentOnlyAlwaysRetries)
{
  for (int i = 0; i < 5; ++i)
    PickEnd("lobby", true, false, true);
  PickEnd("start", true, true, true);
  PickEnd("picks", false, true, true);
}

TEST_F(OmcLive, IdleSearchBothMissAndStageTimeoutCount)
{
  PickEnd("lobby", false, false, true);
  PickEnd("lobby", true, true, false);
  FindAgain();
  PickEnd("picks", true, true, true);
  PickEnd("picks", true, true, false);
}

TEST_F(OmcLive, IdleSearchTheirLatePickIsNeverOurs) { CheckTheirLatePick(); }

TEST_F(OmcLive, IdleSearchLeavesAndConnectionFailuresAreNeutral)
{
  PickEnd("picks", false, true, true);
  for (const char* why : {"quit", "drop", "timeout", "unreachable", "error", "load", "load-here"})
    PickEnd(why, false, false, true);
  PickEnd("picks", false, true, false);
}

TEST_F(OmcLive, IdleSearchManualFindStartsFresh)
{
  PickEnd("picks", false, true, true);
  FindAgain();
  PickEnd("picks", false, true, true);
  PickEnd("picks", false, true, false);
  FindAgain();
  PickEnd("picks", false, true, true);
}

TEST_F(OmcLive, IdleSearchDoesNotApplyToFriendsOrRanked)
{
  for (int i = 0; i < 3; ++i)
    PickEnd("picks", false, true, false, false);
  PickEnd("picks", false, true, true);
  // Ranked uses the separate OnlineMatch set rules. The OMC finder never searches ranked.
  EXPECT_FALSE(YouGame::PoolSearches(true));
}

TEST_F(OmcLive, StageMusicIsBlockedOnlineAndOnlyBackLeaves)
{
  CheckStageMusic(MusicSession::Singles);
}

TEST_F(OmcLive, StageMusicIsBlockedForBothLocalSeatsInDoubles)
{
  CheckStageMusic(MusicSession::Doubles);
}

TEST_F(OmcLive, StageMusicStaysAvailableOffline)
{
  CheckStageMusic(MusicSession::Offline);
}

TEST_F(OmcLive, StageTimeRunsOutOnTheSameStageForBothSides)
{
  CheckStageWait(true, false);
  CheckStageWait(false, false);
}

TEST_F(OmcLive, AStageTheOtherSideChoseBeatsOurRandomOne)
{
  CheckStageWait(true, false, 2);
  CheckStageWait(false, false, 2);
}

TEST_F(OmcLive, BackToFightersKeepsDeadlineAndGuestSetupOnEitherPort)
{
  CheckStageWait(true, false, 2, true);
  CheckStageWait(false, false, NO_STAGE, true);
  CheckStageWait(false, true, NO_STAGE, true);
}

TEST_F(OmcLive, GuestSetupBeforeBackRestoresAgreedFighter)
{
  CheckStageWait(false, true, NO_STAGE, true, true);
}

TEST_F(OmcLive, LayoutsAtEarlyAndFinalPickAndLateSetup)
{
  for (u8 offers : {1, 2, 3})
    CheckLayoutProposals(offers);
}

TEST_F(OmcLive, AnEarlySetupClosesTheStageScreen)
{
  CheckStageWait(false, true);
}

TEST_F(OmcLive, TestEndAtConfirmedCheckpoint)
{
  PlayToTestEnd("300", "300", 300);
}

TEST_F(OmcLive, TestEndBetweenCheckpoints)
{
  PlayToTestEnd("303", "303", 303);
}

TEST_F(OmcLive, BothRecordingsSayTheMatchHadNoPausing)
{
  PlayToTestEnd("300", "300", 300, false, false, true);
}

TEST_F(OmcLive, TestEndMismatchPlaysOn)
{
  PlayToTestEnd("300", "301", 310, true);
}

TEST_F(OmcLive, TestEndMissingPeerOfferPlaysOn)
{
  PlayToTestEnd("300", "", 310, true);
}

TEST_F(OmcLive, NoTestEndKeepsNormalResult)
{
  PlayToTestEnd("", "", 310);
}

TEST_F(OmcLive, WarmAuditFailureAllowsResultThenRefusesRematch)
{
  PlayToTestEnd("", "", 310, false, true);
}

TEST(OmcTestEnd, RequiresTestMarkAndPlayableFrame)
{
  const ScopedEnv frame("ORCA_TEST_END_AT_FRAME", "300");
  for (const auto* mark : {"", "0", "true", "01"})
  {
    const ScopedEnv commands("ORCA_TEST_COMMANDS", mark);
    EXPECT_EQ(TestEndFrame(), 0u);
  }
  const ScopedEnv commands("ORCA_TEST_COMMANDS", "1");
  EXPECT_EQ(TestEndFrame(), 300u);
  for (const auto* invalid : {"", "-300", "0", "119", "300x", " 300", "4294967296"})
  {
    const ScopedEnv value("ORCA_TEST_END_AT_FRAME", invalid);
    EXPECT_EQ(TestEndFrame(), 0u);
  }
}

TEST_F(OmcLive, OfflineMenusExcludeDirectHostEvenWithLocalPack)
{
  const ScopedEnv offline("ORCA_SESSION", "0");
  Orca::Mod::SetLocalPack("fixture");
  Orca::Profile profile;
  profile.disc = "RSBE01";
  profile.launcher_hash = "fixture";
  profile.revision = 2;
  Orca::SetActiveProfile(profile);
  const Common::ScopeGuard reset([] {
    Orca::SetActiveProfile(std::nullopt);
    Orca::Mod::SetLocalPack({});
  });
  ASSERT_TRUE(Orca::UX::WatchOfflineMenus(system));
  const ScopedEnv host("OMC_HOST", "1");
  EXPECT_FALSE(Orca::UX::WatchOfflineMenus(system));
}

TEST_F(OmcLive, OfflineMenusLogOncePerBootWithoutAProfileFrameHook)
{
  const ScopedEnv offline("ORCA_SESSION", "0");
  const MenuRam ram(system);
  Orca::Profile profile;
  profile.disc = "RSBE01";
  profile.launcher_hash = "fixture";
  profile.revision = 2;
  Orca::SetActiveProfile(profile);
  const Common::ScopeGuard reset([] { Orca::SetActiveProfile(std::nullopt); });
  {
    const ScopedEnv online("ORCA_SESSION", "1");
    EXPECT_FALSE(Orca::UX::WatchOfflineMenus(system));
  }
  for (const auto* first : {"muMenuMain", "scSelctCharacter", "scSelStage", "scMelee"})
  {
    SCOPED_TRACE(first);
    const auto hook = Orca::UX::WatchOfflineMenus(system);
    ASSERT_TRUE(hook);
    auto& field = system.GetVideoEvents().vi_end_field_event;
    ram.Show("scTitle", "sqTitle");
    testing::internal::CaptureStderr();
    field.Trigger();
    EXPECT_EQ(testing::internal::GetCapturedStderr(), "");
    ram.Show(first, "sqVsMelee");
    testing::internal::CaptureStderr();
    field.Trigger();
    field.Trigger();
    ram.Show("muMenuMain", "sqMenuMain");
    field.Trigger();
    EXPECT_EQ(testing::internal::GetCapturedStderr(), "orca: the game reached its menus (offline)\n");
  }
}

TEST_F(OmcLive, FirstMenuFrameReportsOncePerBootEvenWhenSkippingTheMainMenu)
{
  const MenuRam ram(system);
  for (const auto* first : {"muMenuMain", "scSelctCharacter", "scSelStage", "scMelee"})
  {
    SCOPED_TRACE(first);
    bool reached = false;
    ram.Show("scBoot", "sqBoot");
    EXPECT_FALSE(FirstMenuFrame(ram.G(), reached));
    ram.Show("scTitle", "sqTitle");
    EXPECT_FALSE(FirstMenuFrame(ram.G(), reached));
    ram.Show(first, "sqVsMelee");
    EXPECT_TRUE(FirstMenuFrame(ram.G(), reached));
    EXPECT_FALSE(FirstMenuFrame(ram.G(), reached));
    ram.Show("muMenuMain", "sqMenuMain");
    EXPECT_FALSE(FirstMenuFrame(ram.G(), reached));
  }
}

TEST_F(OmcLive, InvalidGuestReadWarnsOnceAndCountsEveryAccess)
{
  ScopedEnv session("ORCA_SESSION", "1");
  MenuRam ram(system);
  auto& ppc = system.GetPPCState();
  const u32 old_pc = ppc.pc;
  ppc.pc = 0x8018cd9c;
  auto* out = std::tmpfile();
  ASSERT_NE(out, nullptr);
  Orca::Status::SetOutput(out);
  static std::string panic;
  panic.clear();
  const auto old_log = Common::RegisterPanicAlertLogHandler([](const char* line) { panic = line; });
  const auto old_alert = Common::RegisterMsgAlertHandler(nullptr);
  Common::ScopeGuard restore([&] {
    Common::RegisterMsgAlertHandler(old_alert);
    Common::RegisterPanicAlertLogHandler(old_log);
    Orca::Status::SetOutput(nullptr);
    std::fclose(out);
    ppc.pc = old_pc;
    Rollback::Diag::ResetSummary();
  });

  Rollback::Diag::ResetSummary();
  auto& mmu = system.GetMMU();
  EXPECT_EQ(mmu.Read<u32>(0x24), 0u);
  EXPECT_EQ(mmu.Read<u32>(0x28), 0u);
  mmu.Write<u32>(1, 0x24);
  EXPECT_NE(Rollback::Diag::DescribeWindow().find("mmu_invalid 3 (unique pcs 1)"),
            std::string::npos);
  Rollback::Diag::ResetSummary();
  EXPECT_EQ(mmu.Read<u32>(0x24), 0u);
  EXPECT_EQ(Orca::PanicDiag::InvalidWindow().Summary(), "mmu_invalid 1 (unique pcs 1)");
  ppc.pc += 4;
  auto mapping = std::make_unique<MMIO::Mapping>();
  EXPECT_EQ(mapping->Read<u32>(system, 0x0c001234), 0u);
  EXPECT_EQ(Orca::PanicDiag::InvalidWindow().Summary(), "mmu_invalid 2 (unique pcs 2)");
  EXPECT_TRUE(panic.empty()) << panic;
  std::rewind(out);
  char line[128];
  ASSERT_NE(std::fgets(line, sizeof(line), out), nullptr);
  EXPECT_STREQ(line, "orca warn mmu_invalid read pc=0x8018cd9c addr=0x00000024\n");
  ASSERT_NE(std::fgets(line, sizeof(line), out), nullptr);
  EXPECT_STREQ(line, "orca warn mmu_invalid write pc=0x8018cd9c addr=0x00000024\n");
  ASSERT_NE(std::fgets(line, sizeof(line), out), nullptr);
  EXPECT_STREQ(line, "orca warn mmu_invalid read pc=0x8018cda0 addr=0x0c001234\n");
  EXPECT_EQ(std::fgets(line, sizeof(line), out), nullptr);

  PanicAlertFmt("Invalid read from another site");
  EXPECT_TRUE(panic.starts_with("orca error assert at ")) << panic;
}

// OMC1 picks its input delay by OMC0's rule, ceil(one way / 16.67 ms - 1.75) in 1-6, one way half
// the round trip: 30 ms -> 1, 65 -> 1, 108 -> 2, 137 -> 3 (and 300 -> 6, the most; none -> 1).
TEST(OmcMeshDelay, PicksFromTheRoundTripAsOmc0Does)
{
  constexpr std::array<std::pair<u32, u32>, 6> expected{
      {{30, 1}, {65, 1}, {108, 2}, {137, 3}, {300, 6}, {0, 1}}};
  for (const auto& [rtt_ms, frames] : expected)
  {
    SCOPED_TRACE(fmt::format("{} ms", rtt_ms));
    // Peer 0 is this seat; peer 1 the only other.
    const MeshDelayPick pick =
        PickMeshDelay(MeshStatus(2, 0, {{0, 0}, {rtt_ms * 1000, rtt_ms * 1000}}), "");
    EXPECT_EQ(pick.frames, frames);
    EXPECT_EQ(pick.frames, static_cast<u32>(Rollback::OnlineMatch::DelayForOneWay(rtt_ms / 2.0)));
    EXPECT_FALSE(pick.fixed);
    EXPECT_EQ(pick.peer, rtt_ms ? 1 : OMC_NO_PEER);
    EXPECT_EQ(pick.rtt_us, rtt_ms * 1000);
  }
}

// From the slowest link: the most of the other peers' medians, not the smoothed round trips, not
// this seat's own entry, and not a peer whose round trip is gone stale.
TEST(OmcMeshDelay, PicksFromTheSlowestPeersMedian)
{
  // This seat is peer 1. Peer 2's median is the most (137 ms), though peer 0's smoothed round trip
  // is higher (a late sample the median leaves out).
  MeshDelayPick pick = PickMeshDelay(
      MeshStatus(4, 1, {{30'000, 200'000}, {0, 0}, {137'000, 140'000}, {65'000, 66'000}}), "");
  EXPECT_EQ(pick.peer, 2);
  EXPECT_EQ(pick.rtt_us, 137'000u);
  EXPECT_EQ(pick.frames, 3u);
  // The same group, seen from peer 2: its own entry never counts, so peer 3's 65 ms is the most.
  pick = PickMeshDelay(
      MeshStatus(4, 2, {{30'000, 31'000}, {0, 0}, {137'000, 140'000}, {65'000, 66'000}}), "");
  EXPECT_EQ(pick.peer, 3);
  EXPECT_EQ(pick.frames, 1u);
  // A stale peer (omc_get_status_v4 zeroes its round trip, its median left over) doesn't count.
  pick = PickMeshDelay(MeshStatus(3, 0, {{0, 0}, {300'000, 0}, {108'000, 110'000}}), "");
  EXPECT_EQ(pick.peer, 2);
  EXPECT_EQ(pick.frames, 2u);
  // Before its first median a peer counts its smoothed round trip.
  pick = PickMeshDelay(MeshStatus(3, 0, {{0, 0}, {65'000, 66'000}, {0, 137'000}}), "");
  EXPECT_EQ(pick.peer, 2);
  EXPECT_EQ(pick.rtt_us, 137'000u);
  EXPECT_EQ(pick.frames, 3u);
  // A peer past the roster's count is not in the match.
  pick = PickMeshDelay(
      MeshStatus(3, 0, {{0, 0}, {30'000, 30'000}, {65'000, 65'000}, {137'000, 137'000}}), "");
  EXPECT_EQ(pick.peer, 2);
  EXPECT_EQ(pick.frames, 1u);
  // No round trip yet from anyone: the least delay.
  pick = PickMeshDelay(MeshStatus(4, 0, {}), "");
  EXPECT_EQ(pick.peer, OMC_NO_PEER);
  EXPECT_EQ(pick.rtt_us, 0u);
  EXPECT_EQ(pick.frames, 1u);
}

// $OMC_DELAY wins over the round trip, read as the session's open reads it (Live::Number).
TEST(OmcMeshDelay, OmcDelayOverridesThePick)
{
  const omc_status_v4 slow = MeshStatus(2, 0, {{0, 0}, {137'000, 137'000}});
  for (const auto& [value, frames] : std::array<std::pair<const char*, u32>, 4>{
           {{"4", 4}, {"1", 1}, {"0", 0}, {"12", 12}}})
  {
    SCOPED_TRACE(value);
    const MeshDelayPick pick = PickMeshDelay(slow, value);
    EXPECT_TRUE(pick.fixed);
    EXPECT_EQ(pick.frames, frames);
  }
  EXPECT_FALSE(PickMeshDelay(slow, "").fixed);
  EXPECT_EQ(PickMeshDelay(slow, "").frames, 3u);
}

// A hosted seat's start sets the pick on its OMC1 session, unless $OMC_DELAY fixed the delay the
// session opened with.
TEST_F(OmcLive, AMeshStartSetsThePickedDelayUnlessOmcDelayFixesIt)
{
  SetDelayAtTheStart("");
  SetDelayAtTheStart("4");
}

// Time sync v2 through Live and RingPort (review of 65e1f9113e): 10 frames behind, Live asks for one batch of
// three skips. On schedule (each frame starts when it is due) RingPort applies each, a frame earlier; on a
// frame already late it drops it and the schedule keeps its pace, so a slow PC piles up nothing to repay.
TEST_F(OmcLive, TimeSync2SkipsOnlyOnSchedule)
{
  omc0_timesync2 behind{};
  behind.negotiated = 1, behind.samples = OMC0_TS2_SAMPLES, behind.has_peer = 1;
  behind.local = 0, behind.peer = 20;  // (0 - 20) / 2: ten frames behind
  const Orca::Net::Pads pads{};
  for (const bool late : {false, true})
  {
    TestClock clock;
    auto& port = UseTestClock(clock);
    std::vector<int> skipped;
    for (int frame = 1; frame <= 400; ++frame)
    {
      const double due = port.VirtualDueUs().value_or(0);
      // On schedule: the frame starts when due. Late: two frames after it, as on a PC that can't keep up.
      clock.us = static_cast<std::uint64_t>(due + (late && frame > 1 ? 2 * FRAME_US : 0));
      const int applied = port.SkipsApplied(), dropped = port.SkipsDropped();
      PaceTimeSync2(behind);
      port.SetPads(frame, pads);
      const double next = *port.VirtualDueUs();
      if (port.SkipsApplied() != applied)
      {
        skipped.push_back(frame);
        EXPECT_NEAR(next, due, 1) << frame;  // a frame earlier than one frame on
      }
      if (port.SkipsDropped() != dropped)
        EXPECT_NEAR(next - due, FRAME_US, 1) << frame;  // dropped: the schedule keeps its pace, no frame earlier
    }
    EXPECT_EQ(port.SkipsApplied(), late ? 0 : 3) << late;
    EXPECT_EQ(port.SkipsDropped(), late ? 3 : 0) << late;
    if (!late)
      EXPECT_EQ(skipped, (std::vector<int>{150, 155, 160}));
  }
}

TEST_F(OmcLive, FailedWholeRetryLogsOneRollbackWithTheOriginalDepth)
{
  CheckRollbackLog();
}

TEST_F(OmcLive, StopDuringRollbackThenBootAndAdvance)
{
  RunBatch(true);
  Shutdown();
  CheckReset();
  Boot();
  RunBatch(false);
}

TEST_F(OmcLive, CancelStopResumesLoad)
{
  PauseDuringLoad(false);
}

TEST_F(OmcLive, ConfirmStopDuringLoad)
{
  PauseDuringLoad(true);
}

TEST_F(OmcLive, FingerprintingHostFindsQueuedGuest)
{
  EarlyHost(true, true);
  EarlyHost(false, true);
  EarlyHost(true, false);
}

TEST_F(OmcLive, BrawlOnlineQueueStartOnEitherPadAcrossRollback)
{
  CheckQueueStart("Brawl Online v0.2.15", true);
}

TEST_F(OmcLive, RankedBlocksPauseAndQuitOnEitherPadAcrossRollback)
{
  CheckQueueStart("Orca 0.9.96", true, true);
  CheckQueueStart("BO 0.2.64", true, true);
}

TEST_F(OmcLive, OrcaQueueStartOnEitherPadAcrossRollback)
{
  CheckQueueStart("Orca 0.9.85", false);
}

TEST_F(OmcLive, BrawlOnlinePrivateMatchesKeepStartEvenWithPlainSinglesRules)
{
  for (const char* mode : {MODE, OMC_BPP0_FRIENDS})
  {
    CheckPauseScope("BO 0.2.58", "", true, mode, false);  // join code
    for (const char* origin : {"friend", "room", "invite", "private"})
    {
      CheckPauseScope("BO 0.2.58", origin, true, mode, false);
      CheckPauseScope("BO 0.2.58", origin, false, mode, false);
    }
  }
}

TEST_F(OmcLive, NoPauseOnlyForUnrankedBrawlOnlineQueue)
{
  CheckPauseScope("BO 0.2.64", "unranked", false, MODE, true);
  CheckPauseScope("BO 0.2.58", "casual", false, MODE, true);
  CheckPauseScope("BO omc.kit1", "1v1", false, MODE, true);
  CheckPauseScope("Brawl Online v0.2.15", "ranked", false, MODE, false);
  for (const char* build : {"Orca 0.9.66", "Brawlback 1", "Other Brawl Online v0.2.15"})
  {
    CheckPauseScope(build, "unranked", false, MODE, false);
    CheckPauseScope(build, "friend", true, OMC_BPP0_FRIENDS, false);
  }
}

TEST_F(OmcLive, ASharedOfferPlaysWithoutPausingInTheQueueOnly)
{
  for (const char* build : {"Brawlback 1", "BO 0.2.64"})
    CheckPauseScope(build, "unranked", false, MODE, true, true);
  // Two Orcas both offer. They pause as before, whatever their versions.
  CheckPauseScope("Orca 0.9.92 0123456789", "unranked", false, MODE, false, true);
  CheckPauseScope("Brawlback 1", "ranked", false, MODE, false, true);
  CheckPauseScope("Brawlback 1", "unranked", false, OMC_BPP0_FRIENDS, false, true);
  for (const char* mode : {MODE, OMC_BPP0_FRIENDS})
  {
    CheckPauseScope("Brawlback 1", "", true, mode, false, true);  // join code
    for (const char* origin : {"friend", "room", "invite", "private"})
      CheckPauseScope("Brawlback 1", origin, false, mode, false, true);
  }
}

TEST_F(OmcLive, AKoWinsOverAQuitOnItsFrameButNotAnEarlierOne)
{
  CheckKoAndQuit("BO 0.2.64", 150, 150, true);
  CheckKoAndQuit("BO 0.2.64", 150, 148, false);
  CheckKoAndQuit("Orca 0.9.89", 150, 150, true);
  CheckKoAndQuit("Orca 0.9.89", 150, 148, true);  // as before
}

TEST_F(OmcLive, StartWithoutPausingSaysHowToQuitForTwoSeconds)
{
  CheckQuitHint();
}

// A quit is what lets the one who stayed search again after a match that counted (QueueRules).
TEST_F(OmcLive, AQuitAlreadyReceivedIsNotLostWhenTheRoomSpeaksFirst)
{
  CheckReasonBeforeTheRoomsWord("quit", "The other player left the match. Searching again...");
  CheckReasonBeforeTheRoomsWord("timeout", "Brawl Online v0.2.15 left. Searching again...");
  CheckReasonBeforeTheRoomsWord(nullptr, "Brawl Online v0.2.15 left. Searching again...");
}

TEST_F(OmcLive, NoPauseUsesTheGamesQuitTableAndClearsAllPadCopies)
{
  const TeamBattleRam ram(system, false);
  ram.ShowFight(true);
  const auto& g = ram.G();
  g.Set32(0x805A0040, PAD_SYSTEM);
  const std::array<u32, 4> masks{0x1160, 0x1160, 0x1340, 0x11210};
  for (u32 type = 0; type < 4; ++type)
    g.Set32(0x80408C28 + 4 * type, masks[type]);

  for (u32 type = 0; type < 4; ++type)
  {
    Pads pads{};
    auto& pad = pads[1];
    pad[0x3F] = static_cast<u8>(type);
    for (u32 word = 0; word < 6; ++word)
    {
      const u32 held = masks[type] | 0x800;  // extra buttons still count
      pad[4 * word + 1] = static_cast<u8>(held >> 16);
      pad[4 * word + 2] = static_cast<u8>(held >> 8);
      pad[4 * word + 3] = static_cast<u8>(held);
    }
    const auto raw = pads;
    // OMC0 currently normalizes all four types to GameCube on both send and receive.
    auto wire = pad;
    omc_bpp0_clean(wire.data());
    EXPECT_EQ(wire[0x3F], u8{0});
    for (u32 offset = 0x44; offset < 0x944; offset += 0x40)
      for (u32 word = 0; word < 6; ++word)
        g.Set32(PAD_SYSTEM + offset + word * 4, 0x1100);

    g.Set8(FLAGS, 0x80);
    g.Set32(0x80584084, 2);
    MatchState state;
    const u64 before = live->ReadL1(g, &state);
    ApplyNoPause(g, pads, 0);  // countdown
    EXPECT_EQ(g.U8(FLAGS), u8{0x80});
    EXPECT_EQ(g.U32(0x80584084), 0u);
    for (u32 port = 0; port < 4; ++port)
      EXPECT_EQ(g.U32(0x80584080 + 8 * port), 50u);
    EXPECT_EQ(live->ReadL1(g, &state), before);
    for (u32 offset = 0x44; offset < 0x944; offset += 0x40)
      for (u32 word = 0; word < 6; ++word)
        EXPECT_EQ(g.U32(PAD_SYSTEM + offset + word * 4), 0x100u);
    for (u32 word = 0; word < 6; ++word)
      EXPECT_EQ(pad[word * 4 + 2], static_cast<u8>(raw[1][word * 4 + 2] & 0xEF));

    for (u8 flags : std::array<u8, 4>{0x80, 0x10, 0x20, 0x40})
    {
      pads = raw;
      g.Set8(FLAGS, flags);
      ApplyNoPause(g, pads, 3);
      EXPECT_EQ(g.U8(FLAGS), flags == 0x80 ? u8{0xB0} : flags);
    }
  }
}

TEST_F(OmcLive, AQuitNamesWhoPressedNotWhoseGameClosedFirst)
{
  constexpr std::array<size_t, 2> SEATS{0, 1};
  for (const size_t quitter : SEATS)
    for (const size_t closer : SEATS)
    {
      CheckWhoQuit(quitter, closer, "BO 0.2.64", "unranked");
      CheckWhoQuit(quitter, closer, "Orca 0.9.92", "unranked");
      CheckWhoQuit(quitter, closer, "Orca 0.9.92", "friend");
      CheckWhoQuit(quitter, closer, "BO 0.2.64", "unranked", true);
    }
}

TEST_F(OmcLive, ATappedQuitIsOursHoweverLongOurGameWaits)
{
  for (const size_t quitter : {size_t{0}, size_t{1}})
  {
    CheckWhoQuit(quitter, 1 - quitter, "BO 0.2.64", "unranked", false, true);
    CheckWhoQuit(quitter, 1 - quitter, "Orca 0.9.92", "unranked", false, true);
  }
}

// Their game stands still while their app still sends: the session sees a live link and no frame is
// asked for past the quit, so only the quit's own limit ends the wait.
TEST_F(OmcLive, AQuitTheOtherSideNeverConfirmsStillEnds)
{
  for (const size_t quitter : {size_t{0}, size_t{1}})
  {
    CheckWhoQuit(quitter, quitter, "BO 0.2.64", "unranked", false, false, true);
    CheckWhoQuit(quitter, quitter, "Orca 0.9.92", "unranked", false, false, true);
    CheckWhoQuit(quitter, quitter, "Orca 0.9.92", "friend", false, false, true);
  }
}

TEST_F(OmcLive, OnlyNewInputOrATakenBackQuitStartsTheQuitsLimitAgain)
{
  CheckQuitLimit();
}

TEST_F(OmcLive, TheQuitButtonsWeJustSentAreOurs)
{
  constexpr const char* US = "You left the match";
  constexpr const char* THEM = "The other player left the match. Searching again...";
  CheckQuitJustSent({}, US);
  CheckQuitJustSent({.by_room = true}, US);
  CheckQuitJustSent({.frames_since = 29}, US);
  CheckQuitJustSent({.frames_since = 30}, THEM);
  // A wait reads the pad over and over, and a rollback runs frames again: neither is time passing.
  CheckQuitJustSent({.reads = 200}, US);
  CheckQuitJustSent({.reruns = 200}, US);
  CheckQuitJustSent({.frames_since = 29, .reads = 200, .reruns = 200}, US);
  CheckQuitJustSent({.captured = true}, US);
  CheckQuitJustSent({.reads = 200, .by_room = true}, US);
  // Pressed and let go while no frame ran: nothing was sent, so the quit is theirs.
  CheckQuitJustSent({.sent = false}, THEM);
}

TEST_F(OmcLive, AQuitTheirSideSettledFirstLeavesTheFightWithoutTheMenu)
{
  for (const char* build : {"BO 0.2.64", "Orca 0.9.92"})
  {
    CheckSettledQuitLeavesTheFight(build, true, false);
    CheckSettledQuitLeavesTheFight(build, true, true);
    CheckSettledQuitLeavesTheFight(build, false, false);
  }
}

TEST_F(OmcLive, NoPauseClearsThePauseWordsOnceHoweverTheMatchEnds)
{
  CheckPauseWordsAfterMatch();
}

TEST_F(OmcLive, ReplayFollowsTheRecordingsPauseRule)
{
  CheckReplayPauseRule("1");
  CheckReplayPauseRule("0");
  CheckReplayPauseRule(nullptr);
}

TEST_F(OmcLive, ReplayStartAndCheckpointsAllowTaskIdsShiftedByOne)
{
  CheckReplayCheckpoints(true, std::nullopt, true);
}

TEST_F(OmcLive, ReplayWithoutStartMemoryKeepsLegacyCounterAndVariables)
{
  CheckReplayCheckpoints(true, std::nullopt, false);
}

TEST_F(OmcLive, ReplayStopsAtFirstWrongCheckpoint)
{
  CheckReplayCheckpoints(true, OMC_BPP0_START_FRAME);
}

TEST_F(OmcLive, ReplayStopsAtWrongMiddleCheckpoint)
{
  CheckReplayCheckpoints(true, OMC_BPP0_START_FRAME + OMC_BPP0_EVERY);
}

TEST_F(OmcLive, ReplayRejectsWrongCheckpointAtEndOfInput)
{
  CheckReplayCheckpoints(true, OMC_BPP0_START_FRAME + 2 * OMC_BPP0_EVERY);
}

TEST_F(OmcLive, ReplayChecksStoredFramesBetweenRegularCheckpoints)
{
  CheckReplayCheckpoints(true, OMC_BPP0_START_FRAME + 7);
}

TEST_F(OmcLive, ReplayFinishesWithMatchingCheckpoints)
{
  CheckReplayCheckpoints(true, std::nullopt);
}

TEST_F(OmcLive, ReplayFinishesWithoutCheckpoints)
{
  CheckReplayCheckpoints(false, std::nullopt);
}

TEST_F(OmcLive, AWatchedMatchIsRefusedForItsStartHashOnly)
{
  CheckWatchedStart();
}

TEST_F(OmcLive, WatchedStartAllowsTaskIdsShiftedByOne)
{
  CheckWatchedStart(true);
}

TEST_F(OmcLive, FightNamesFollowSetupAndHudOnFirstRunsOnly)
{
  CheckFightNames();
}

TEST_F(OmcLive, FightNamesLeaveEmulatedStateAndCheckpointsIdentical)
{
  CheckFightNameState();
}

// w5x4b (Orca 0.9.55): a 4-stock 2v2 Team Battle. On Live's own L1 reader and OMC1 end
// decision, team 1 losing two stocks across its two players, then 2 and 2, then one player out
// while the partner plays on, and even no stocks left, never finishes the match. Only the
// game's own game set (rule+0x74) does, at its frame, with one placement per team.
TEST_F(OmcLive, TeamBattleEndsOnlyAtTheGamesGameSet)
{
  PlayW5x4b({0, 0, 1, 1});
  PlayW5x4b({1, 0, 0, 1});
}

// A Team Battle tie waits through its sudden death. The result is read as the teams' (two
// first), not the players' (one first, which would have ended it at the tie).
TEST_F(OmcLive, TeamBattleTieEndsAfterSuddenDeath)
{
  PlayTeamTie();
}

// The overtime draw counts all four fighters' stocks and damage, not the first two.
TEST_F(OmcLive, TeamBattleOvertimeDrawCountsAllFourFighters)
{
  PlayTeamOvertimes();
}

// w5x4g (Orca 0.9.58): after a hosted 2v2's result all four stayed in the room and its next offer
// came, but every machine sat on Brawl's results under "Finish this screen to start the match", P1
// and P2 ready, P3 and P4 waiting. Between matches each machine's controller drives P1 only, and
// the 1v1's way out and second seat pressed P1 and P2. On Live's own menu frames: the second seat
// confirms P2 to P4 in the lobby, the next offer's way out confirms all four, leaves the select
// with P1 alone and takes the Versus exit.
TEST_F(OmcLive, AGroupsResultsAreConfirmedForEveryFighterBeforeItsNextMatch)
{
  PlayGroupResultsThenNextMatch();
}

TEST(OmcStartPress, CountsEachPressOnceAndNotTheOneHeldFromBefore)
{
  StartPress start;
  EXPECT_FALSE(start.Fresh(PAD_BUTTON_START));  // Down since before the record began.
  EXPECT_FALSE(start.Fresh(PAD_BUTTON_A));
  EXPECT_TRUE(start.Fresh(PAD_BUTTON_START));  // Pauses.
  EXPECT_FALSE(start.Fresh(PAD_BUTTON_START | PAD_BUTTON_A));
  EXPECT_FALSE(start.Fresh(0));
  EXPECT_TRUE(start.Fresh(PAD_BUTTON_START));  // Goes on.
}

TEST(OmcFighterInput, HoldingBackThroughALiftReturnsOnce)
{
  // The keyboard mapping, adapter and app pads all reach the same GameCube input.
  FighterInput input;
  input.Enable(true);
  input.Placed(true);
  input.Read({});
  GCPadStatus pad;
  pad.button = PAD_BUTTON_B;
  pad.analogB = 255;
  EXPECT_EQ(input.Read(pad).button, PAD_BUTTON_B);
  EXPECT_EQ(input.Take(), 0);
  input.Placed(false);
  for (int i = 0; i < 29; ++i)
  {
    EXPECT_EQ(input.Read(pad).button, 0);
    EXPECT_EQ(input.Read(pad).analogB, 0);
    EXPECT_EQ(input.Take(), 0);
  }
  EXPECT_EQ(input.Take(), PAD_BUTTON_B);
  input.Enable(false);
  EXPECT_EQ(input.Take(), 0);
}

TEST(OmcFighterInput, AFlyingTokenIsLiftedToo)
{
  LiftPress input;
  GCPadStatus pad;
  pad.button = PAD_BUTTON_B | PAD_BUTTON_START;
  pad.analogB = 255;
  input.Read({});
  // Without the other player nothing is held back.
  EXPECT_EQ(input.Read(pad).button, pad.button);
  input.Read({});
  input.Frame(true, true, true);
  EXPECT_EQ(input.Read(pad).button, pad.button);
  input.Frame(true, true, false);  // on its way to the hand
  EXPECT_EQ(input.Read(pad).button, PAD_BUTTON_START);
  EXPECT_EQ(input.Read(pad).analogB, 0);
  // A second press before it gets there doesn't leave either.
  input.Read({});
  EXPECT_EQ(input.Read(pad).button, PAD_BUTTON_START);
  input.Frame(true, false, false);
  EXPECT_EQ(input.Read(pad).button, PAD_BUTTON_START);
  input.Read({});
  EXPECT_EQ(input.Read(pad).button, pad.button);
}

TEST_F(OmcLive, ThePressThatLiftsAFighterNeverLeaves) { CheckALiftNeverLeaves(); }

TEST_F(OmcLive, AStepUpNeverReachesBack) { CheckAStepUpNeverReachesBack(); }

TEST_F(OmcLive, TheLastSecondsToPickAreSaid) { CheckTheLastSecondsAreSaid(); }

TEST_F(OmcLive, TheSecondsEndWhenAnotherOrcaStopsWaiting)
{
  CheckTheSecondsEndWithTheirWait(false);
  CheckTheSecondsEndWithTheirWait(true);
}

TEST_F(OmcLive, BackAfterAMatchOpensTheOnlineMenu) { CheckBackAfterAMatchIsOnline(); }

TEST_F(OmcLive, TeamsKnownDropNamesThePortWhilePicking)
{
  CheckTeamsDropWhilePicking(false, JoinPanel::Choice::None, true);
}
TEST_F(OmcLive, TeamsDropWhilePickingGoesBackToTheFighters) { CheckTeamsDropWhilePicking(false); }
TEST_F(OmcLive, TeamsLeaveWhilePickingGoesBackToTheFighters) { CheckTeamsDropWhilePicking(true); }
TEST_F(OmcLive, TeamsRosterCancelLeavesThroughTheMatch)
{
  CheckTeamsDropWhilePicking(false, JoinPanel::Choice::Cancel);
}
TEST_F(OmcLive, TeamsPanelLeaveGoesBackToTheFighters)
{
  CheckTeamsDropWhilePicking(false, JoinPanel::Choice::Leave);
}
TEST_F(OmcLive, TeamsFailedStartGoesBackToTheFighters) { CheckTeamsFailedStart(); }
TEST_F(OmcLive, TypedCodeSurvivesTheFighterPick) { CheckTypedCodeSurvivesThePick(); }
TEST_F(OmcLive, TeamsSearchPickP1) { CheckTeamSearchPick(0, true); }
TEST_F(OmcLive, TeamsSearchPickP2) { CheckTeamSearchPick(1, true); }
TEST_F(OmcLive, TeamsSearchPickP3) { CheckTeamSearchPick(2, true); }
TEST_F(OmcLive, TeamsSearchPickP4) { CheckTeamSearchPick(3, true); }
TEST_F(OmcLive, TeamsSearchPickAbsent) { CheckTeamSearchPick(3, false); }

TEST_F(OmcLive, PublicTeamsReturnsToFightersAfterResultsAndCancel)
{
  CheckTeamsReturn();
}

TEST_F(OmcLive, TeamsVersionRefusalReturnsToMenu) { CheckTeamsVersionRefusal(); }

TEST_F(OmcLive, LeaveGoesBackToWhereTheRoomCameFrom) { CheckLeaveGoesBackToWhereTheRoomCameFrom(); }

TEST_F(OmcLive, NoLocalMatchAgainstTheFighterOfAPlayerWhoLeft) { CheckNoMatchAgainstALeftFighter(); }

TEST_F(OmcLive, TheGuestGetsTheFirstCardBackWhenTheOtherPlayerLeaves) { CheckTheGuestGetsP1Back(); }

TEST_F(OmcLive, OnlyTheOwnFighterIsLeftOfAGroupMatch) { CheckOnlyTheirOwnIsLeftOfAGroup(); }

TEST_F(OmcLive, NothingInACupMatchStopsTheGame) { CheckCupLeavesKeepTheGame(); }

TEST_F(OmcLive, ACupPickTimeoutLeadsBothBackToTheCode)
{
  CheckCupBreaksForBoth(false, false);
  CheckCupBreaksForBoth(true, false);
}

TEST_F(OmcLive, WhoStaysInACupMatchGetsTheCodeToo)
{
  CheckCupBreaksForBoth(false, true);
  CheckCupBreaksForBoth(true, true);
}

TEST_F(OmcLive, EveryEndOfACupSetHasItsPage) { CheckHowACupSetEnds(); }

TEST_F(OmcLive, BackInTimeACupSetKeepsItsScore) { CheckComingBackToACupSet(true); }

TEST_F(OmcLive, TooLateForACupSetSaysWhoDecides) { CheckComingBackToACupSet(false); }

TEST_F(OmcLive, TheWaitingLineIsWrittenOnceInASet) { CheckTheWaitingLineIsWrittenOnce(); }

TEST_F(OmcLive, ACopyThatCannotPlayOnlineGoesBackToTheMenu) { CheckNoOnlinePlayForThisCopy(); }

TEST_F(OmcLive, TheNewerVersionLineStaysThroughTheSearchOnly) { CheckNewVersionLine(); }

TEST_F(OmcLive, TeamsVersionNoticeKeepsCancel)
{
  const Common::ScopeGuard close([] { JoinPanel::Close(); });
  JoinPanel::WaitForSearch(OnlineMode::Teams);
  JoinPanel::ChooseForTests(JoinPanel::Choice::Cancel);
  JoinPanel::VersionNotice("Update your game to play this mode.");
  EXPECT_TRUE(JoinPanel::MessageForTests().ends_with("Update your game to play this mode."));
  EXPECT_EQ(JoinPanel::Take().choice, JoinPanel::Choice::Cancel);
}

TEST_F(OmcLive, VersionNoticeKeepsCancelAndDoesNotSurviveLeaving)
{
  const Common::ScopeGuard close([] { JoinPanel::Close(); });
  JoinPanel::WaitForSearch();
  const auto status = JoinPanel::MessageForTests();
  JoinPanel::ChooseForTests(JoinPanel::Choice::Cancel);
  JoinPanel::VersionNotice("Check for updates.");
  EXPECT_EQ(JoinPanel::MessageForTests(), status + "\nCheck for updates.");
  EXPECT_EQ(JoinPanel::Take().choice, JoinPanel::Choice::Cancel);
  JoinPanel::Close();
  JoinPanel::VersionNotice("Too late");
  EXPECT_TRUE(JoinPanel::MessageForTests().empty());
  JoinPanel::WaitForSearch();
  EXPECT_EQ(JoinPanel::MessageForTests(), status);
}

TEST_F(OmcLive, SearchStartPlacesTheGuestAndConfirmsItWithoutAnotherPress)
{
  CheckSearchStart(SearchStart::Placed);
}

TEST_F(OmcLive, SearchStartLiftedTokenNeedsManualConfirmation)
{
  CheckSearchStart(SearchStart::Lifted);
}

TEST_F(OmcLive, SearchStartCancelledBeforeJoiningARoomNeverConfirms)
{
  CheckSearchStart(SearchStart::Cancelled);
}

TEST_F(OmcLive, SearchStartWaitsForAnOlderOpponentStillChoosing)
{
  CheckSearchStart(SearchStart::Late);
}

TEST_F(OmcLive, SearchStartFromResultsNeverConfirmsAnOldFighter)
{
  CheckSearchStart(SearchStart::Results);
}

TEST_F(OmcLive, SearchStartYieldsToButtonsAndStickEvenOnTheConfirmFrame)
{
  CheckSearchTakeover();
}

TEST_F(OmcLive, RankedExplainsFailedEntryAndUnavailableSearch)
{
  CheckRankedEntryFailures();
}

TEST_F(OmcLive, UnrankedNeedsAPlacedFighterAndFreshStartAndCancelNeverRequeues)
{
  CheckPickBeforeSearch();
}

TEST_F(OmcLive, CoinLauncherKeepsItsQuitChoice)
{
  const MenuRam ram(system);
  ram.Show("scCoinShooter", "sqCoinShooter");
  const Common::ScopeGuard close([] { JoinPanel::Close(); });
  JoinPanel::Arm();
  JoinPanel::ChooseForTests(JoinPanel::Choice::Find);
  MenuFrames(ram, 1);
  EXPECT_TRUE(live->Offline());
  EXPECT_EQ(JoinPanel::MessageForTests(), "Go back to the main menu, then search again.");
}

TEST_F(OmcLive, VersusEntryUsesTheFirstMenuAndSelectFrames)
{
  CheckEntry(Arrival::Normal);
}

TEST_F(OmcLive, VersusEntryRetriesAndAcceptsALateSelect)
{
  CheckEntry(Arrival::Late);
}

TEST_F(OmcLive, StuckVersusExitLeavesBothPlayersEvenWithoutAnotherFrame)
{
  CheckEntry(Arrival::Never);
}

TEST_F(OmcLive, VersusEntryLeavesTheFightersASearchBeganOn)
{
  CheckEntry(Arrival::OnFighters);
}

TEST_F(OmcLive, TheOtherPlayersReadyLineFollowsThisPlayersToken)
{
  CheckReadyLine();
}

// An OMC0 pairing's results stay the 1v1's, pad for pad.
TEST_F(OmcLive, APairingsResultsKeepTheSecondSeatsPort)
{
  PlayPairingResults();
}

TEST_F(OmcLive, ResultsDepartureWaitsForThePlayersA)
{
  CheckDeparture("quit", true);
}

// Brawl Online goes back to its character select within seconds of the last stock (12-22, room
// 3ee53rxf): it is gone before this game's results are up.
TEST_F(OmcLive, ADepartureBeforeTheResultsLeavesThemReadable)
{
  CheckDeparture("quit", true, false, true);
}

TEST_F(OmcLive, ARoomThatClosesOverTheResultsIsNotAnOpponentLeaving)
{
  CheckRoomClosedOverResults();
}

TEST_F(OmcLive, ALobbyThatClosesAsTheyLeaveIsNotRejoinedOverTheResults)
{
  CheckLobbyClosedWithDeparture();
}

TEST_F(OmcLive, ResultsDepartureStillAllowsManualOpen)
{
  CheckDeparture("timeout", true, true);
}

TEST_F(OmcLive, ResultsDepartureDoesNotDelaySelectOrErrors)
{
  CheckDeparture("quit", false);
  CheckDeparture("error", true);
}

TEST_F(OmcLive, ResultsDepartureKeepsAChoiceMadeInTheSameMoment)
{
  CheckDepartureKeepsChoice(JoinPanel::Choice::Leave);
}

TEST_F(OmcLive, ResultsDepartureStillAsksAfterKeepPlaying)
{
  CheckDepartureKeepsChoice(JoinPanel::Choice::Offline);
}

TEST_F(OmcLive, ResultsDepartureLocalQuitKeepsNormalFollowUp)
{
  CheckDeparture(nullptr, true);
}

// 8b9rwcte: in a hosted friend room a void or a peer gone (OMC_LEFT, OMC_VOID_ALL_V4, the
// finder's void_all) closes the match, but the room is the finder's to keep or leave
// (ROOM_SETTLE): this seat often hears a guest's leave before the finder hears rooms' lobby
// without that guest. Only the player's own quit or a refused admission leaves from the CPU. In a
// hosted queue room and on any other path every close leaves, as before, room_stays or not.
TEST_F(OmcLive, AHostedVoidLeavesTheRoomToTheFinder)
{
  CloseMeshMatches();
}

// w5x4k (Orca 0.9.61): a guest's exit during the next select, its overlay Leave lobby, and a
// mid-match quit each stopped every other seat's emulator (the close finished the match, Hooks
// stopped the core, and the app quit left the room). On a committed, connected attempt in a
// friend room: no close of a hosted seat finishes its match or, short of this player's quit,
// leaves the room.
TEST_F(OmcLive, AHostedSeatsGameGoesOnAfterAnyClose)
{
  for (const auto ending : {Ending::VoidAll, Ending::GuestLeft, Ending::GaveUp, Ending::Quit})
    CloseCommittedAttempt(LivePath::HostedMesh, true, ending);
}

// A hosted queue room has no finder waiting for rooms' lobby (ROOM_SETTLE is a friend room's):
// after a void its seat leaves the room at the first boundary, as before 8b9rwcte, however the
// CPU met it (rooms' void kept by the finder too), and its game still goes on.
TEST_F(OmcLive, AHostedQueueSeatLeavesItsRoomAfterAVoidAndPlaysOn)
{
  for (const auto ending : {Ending::VoidAll, Ending::GuestLeft, Ending::GaveUp, Ending::Quit})
    CloseCommittedAttempt(LivePath::HostedMesh, false, ending);
}

// A refused admission (one seat's game refused at HELLO) fails the same way on every attempt:
// a friend room's seat leaves too, and its game goes on.
TEST_F(OmcLive, ARefusedAdmissionLeavesTheRoomAndPlaysOn)
{
  CloseCommittedAttempt(LivePath::HostedMesh, true, Ending::Rejected);
  CloseCommittedAttempt(LivePath::HostedMesh, false, Ending::Rejected);
  CloseCommittedAttempt(LivePath::DirectMesh, false, Ending::Rejected);
}

// A rollback state that could not be restored leaves guest memory half written: even a hosted
// seat's emulator ends (Finished), in either room.
TEST_F(OmcLive, ALostRollbackStateEndsEvenAHostedEmulator)
{
  CloseCommittedAttempt(LivePath::HostedMesh, true, Ending::RollbackLost);
  CloseCommittedAttempt(LivePath::HostedMesh, false, Ending::RollbackLost);
  CloseCommittedAttempt(LivePath::DirectMesh, false, Ending::RollbackLost);
}

// A direct mesh's one-shot attempt still ends its emulator on a close.
TEST_F(OmcLive, ADirectMeshCloseStillFinishes)
{
  for (const auto ending : {Ending::GuestLeft, Ending::GaveUp, Ending::Quit})
    CloseCommittedAttempt(LivePath::DirectMesh, false, ending);
}

// After a void the same hosted Live takes the finder's next handoff, opens it and connects.
TEST_F(OmcLive, AHostedSeatTakesTheNextHandoffAfterAVoid)
{
  TakeHandoffsAcrossAVoid(true);
  TakeHandoffsAcrossAVoid(false);
}

// The page's queue pick (`embed queue casual`, Orca/UX/PagePick.h) is taken where the game's own
// Online -> Casual is, as its FindFromMenu: once the game is on its menus, once, and never over a
// Find already asked, a lobby's wait or a match, loading or running: one that comes meanwhile is
// dropped, never started after it.
TEST_F(OmcLive, ThePagesQueuePickAsksFindAMatchOnTheMenusOnly)
{
  namespace PagePick = Orca::UX::PagePick;
  using Orca::UX::OnlinePick;
  using Outcome = PagePick::Outcome;
  ASSERT_TRUE(live->HasMenu());
  static Live* s_target = nullptr;
  s_target = live.get();
  PagePick::Clear();
  PagePick::SetQueuesForTests(PagePick::Queues{.casual = true});
  // Production starts it through AnnounceOnlinePick, which finds the process's own match: here, the
  // fixture's.
  PagePick::SetStartForTests([](OnlinePick) { s_target->FindFromMenu(); });
  Common::ScopeGuard reset([] {
    PagePick::Clear();
    PagePick::SetQueuesForTests(std::nullopt);
    PagePick::SetStartForTests(nullptr);
  });
  EXPECT_FALSE(PagePickBusy());
  EXPECT_EQ(PagePick::Request(OnlinePick::Casual), Outcome::Kept);
  EXPECT_EQ(PagePick::Ready(), Outcome::Kept);
  // Still booting: the game isn't on its menus.
  EXPECT_EQ(TakePagePick(false), Outcome::Waiting);
  EXPECT_FALSE(FindAsked());
  // On them: Find a match, asked as the game's own pick asks it (Menu takes it next).
  EXPECT_EQ(TakePagePick(true), Outcome::Started);
  EXPECT_TRUE(FindAsked());
  EXPECT_EQ(TakePagePick(true), Outcome::Waiting);
  // A duplicate while that Find waits for Menu: never asked twice.
  EXPECT_TRUE(PagePickBusy());
  EXPECT_EQ(PagePick::Request(OnlinePick::Casual), Outcome::Kept);
  EXPECT_EQ(TakePagePick(true), Outcome::Busy);
  ClearFind();
  EXPECT_FALSE(PagePickBusy());
  // In a friend lobby's wait, while a match loads, in its session and while it runs: ignored too.
  SetWaitLobby(true);
  EXPECT_EQ(PagePick::Request(OnlinePick::Casual), Outcome::Kept);
  EXPECT_EQ(TakePagePick(true), Outcome::Busy);
  SetWaitLobby(false);
  SetLoading(true);
  EXPECT_EQ(PagePick::Request(OnlinePick::Casual), Outcome::Kept);
  EXPECT_EQ(TakePagePick(true), Outcome::Busy);
  SetLoading(false);
  Open();
  EXPECT_TRUE(PagePickBusy());
  EXPECT_EQ(PagePick::Request(OnlinePick::Casual), Outcome::Kept);
  EXPECT_EQ(TakePagePick(true), Outcome::Busy);
  // A running match's frames (NextFrame) never reach Idle: the pick goes at its first one.
  EXPECT_EQ(PagePick::Request(OnlinePick::Casual), Outcome::Kept);
  RunBatch(false);
  EXPECT_EQ(PagePick::Pending(), std::nullopt);
  EXPECT_FALSE(FindAsked());
}

// Last: a player's own choice outlives their matches, and these tests too.
TEST_F(OmcLive, DepartedOpponentCardClearsOnEitherPort) { CheckDepartedCard(); }
TEST_F(OmcLive, OwnTagStaysInTheNextSearchOnEitherPort) { CheckOwnTagInTheNextSearch(); }
TEST_F(OmcLive, OwnFighterStaysInTheNextSearchOnEitherPort) { CheckOwnFighterInTheNextSearch(); }
TEST_F(OmcLive, TheLastOpponentsTokenIsNeverOurs) { CheckTheirTokenIsNeverOurs(); }
TEST_F(OmcLive, StartAfterAMatchTakesTheirOwnFighter) { CheckStartAfterAMatch(); }
TEST_F(OmcLive, StartWithRandomStoredTakesNoOpponentsFighter) { CheckStartWithRandomStored(); }
TEST_F(OmcLive, PuttingTheirFighterBackAlwaysEnds) { CheckPuttingBackEnds(); }
TEST_F(OmcLive, StartPressedBrieflyInTheFirstMomentCounts) { CheckBriefFirstStart(); }
TEST_F(OmcLive, FirstStartOfTheEveningMovesNothing) { CheckFirstStartOfTheEvening(); }
TEST_F(OmcLive, OwnFighterCostumeOnSwap) { CheckCostumeOnSwap(); }
TEST_F(OmcLive, OwnFighterCostumeOnAMiddleSquare) { CheckCostumeOnAMiddleSquare(); }
TEST_F(OmcLive, OwnFighterAfterAFinishedMatch) { CheckOwnFighterAfter(Between::MatchFinished); }
TEST_F(OmcLive, OwnFighterAfterTheyLeftOnTheFighters) { CheckOwnFighterAfter(Between::LeftOnFighters); }
TEST_F(OmcLive, OwnFighterAfterTheyLeftOnTheStages) { CheckOwnFighterAfter(Between::LeftOnStages); }
TEST_F(OmcLive, OwnFighterAfterTheyLeftOnTheResults) { CheckOwnFighterAfter(Between::LeftOnResults); }
TEST_F(OmcLive, OwnFighterAfterStartTimedOut) { CheckOwnFighterAfter(Between::StartTimedOut); }
TEST_F(OmcLive, OwnFighterAfterTheStageTimedOut) { CheckOwnFighterAfter(Between::StageTimedOut); }
TEST_F(OmcLive, OwnFighterAfterThreeMinutes) { CheckOwnFighterAfter(Between::ThreeMinutes); }
TEST_F(OmcLive, OwnFighterAfterACancelledSearch) { CheckOwnFighterAfter(Between::SearchCancelled); }
TEST_F(OmcLive, OwnFighterAfterARefusedRematch) { CheckOwnFighterAfter(Between::RematchRefused); }
TEST_F(OmcLive, OwnFighterIsStoredThroughTheRealPadOnly) { CheckPlacingThroughThePad(); }
TEST_F(OmcLive, OwnFighterWithAnUnseenPressTakesTheSecondTry) { CheckUnseenPressIsNoTrap(); }
TEST_F(OmcLive, RankedStopWhileLoadingSendsAbort) { CheckRankedStop(false); }
TEST_F(OmcLive, RankedStopInCountdownSendsAbort) { CheckRankedStop(true); }
TEST_F(OmcLive, CupExitInCountdownStillSendsAbort) { CheckCupStartExit(true); }
TEST_F(OmcLive, CupSetupErrorStillLeavesSetOpen) { CheckCupStartExit(false); }
TEST_F(OmcLive, RankedBothStartsFailBeforeFirstFrame) { CheckRankedStart(RankedExit::BothFail); }
TEST_F(OmcLive, RankedStartFailureReachesPeer) { CheckRankedStart(RankedExit::OneFails); }
TEST_F(OmcLive, RankedPlayerQuitDoesNotMakePeerQuit) { CheckRankedStart(RankedExit::Quit); }
TEST_F(OmcLive, RankedNoteAfter100msReplacesDisconnect) { CheckRankedNoteGrace(NoteEnd::Arrives); }
TEST_F(OmcLive, RankedNoteTimeoutAt500msKeepsDisconnect) { CheckRankedNoteGrace(NoteEnd::Timeout); }
TEST_F(OmcLive, BackDuringRankedNoteWaitActsImmediately) { CheckRankedNoteGrace(NoteEnd::Back); }
TEST_F(OmcLive, SearchDuringRankedNoteWaitActsImmediately) { CheckRankedNoteGrace(NoteEnd::Search); }
TEST_F(OmcLive, ClosedSocketEndsRankedNoteWait) { CheckRankedNoteGrace(NoteEnd::SocketClosed); }
TEST_F(OmcLive, BackKeepsThePendingSet) { CheckBackWhileConfirming(false); }
TEST_F(OmcLive, OverlayLeaveKeepsThePendingSet) { CheckBackWhileConfirming(true); }
TEST_F(OmcLive, BackFromAConfirmingCupMatchIsFreeForTheNext) { CheckLeavingAConfirmingCupMatch(false); }
TEST_F(OmcLive, FindFromAConfirmingCupMatchIsTakenUp) { CheckLeavingAConfirmingCupMatch(true); }
TEST_F(OmcLive, TheCupCodeStaysUntilItsMatchIsConfirmed) { CheckTheCupCodeStays(); }
TEST_F(OmcLive, TheNextCupMatchTakesItsNewCodeFromTheApp) { CheckTheNextCupCode(true); }
TEST_F(OmcLive, TheNextCupMatchTakesItsNewCodeTyped) { CheckTheNextCupCode(false); }
TEST_F(OmcLive, TheAppsNewCupCodeWinsOverAnOpenOne) { CheckTheAppsCupCodeWins(); }
TEST_F(OmcLive, ACupSearchAlwaysEndsAtTheCodeBox) { CheckCupSearchEndsAtTheCodeBox(); }
TEST_F(OmcLive, StageDeadlineChecksCurrentFighterBeforeStart) { CheckDeadlineChecksCurrentFighter(); }
TEST_F(OmcLive, OwnFighterGuardSendsNothingElse) { CheckWrongFighterIsNotSent(); }
TEST_F(OmcLive, OwnFighterIsShownAndNeverTheLastOpponents) { CheckStrayFighterIsNotShown(); }
TEST_F(OmcLive, AOnAPlateMakesNoCpuOnline) { CheckAMakesNoCpu(); }
TEST_F(OmcLive, ACpuSeatIsThePlayersAgain) { CheckNoCpuComesBack(); }
TEST_F(OmcLive, AOnAPlateMakesNoCpuInAGroup) { CheckAMakesNoCpuInAGroup(); }
TEST_F(OmcLive, ACpuSeatDoesNotBeginAGroup) { CheckNoCpuInAGroup(); }
TEST_F(OmcLive, FriendsAtThisComputerPlayOnlyOffline)
{
  CheckFriendsAtThisComputer();
}
TEST_F(OmcLive, NoFriendsCardGoesOnline)
{
  CheckNoFriendsCardGoesOnline();
}
TEST_F(OmcLive, OwnFighterWhenStartComesAsThePickChanges) { CheckStartAsThePickChanges(); }
}  // namespace

void Test::MissHostedPick()
{
  LiveTest::MissHostedPick();
}

void Test::PrepareHostedLive()
{
  LiveTest::PrepareHosted();
}

void Test::CheckTheAppsCode()
{
  LiveTest::WithSwitchGame([] { LiveTest::CheckTheAppsCode(); });
}

std::string Test::PumpHostedLive()
{
  return LiveTest::PumpHosted();
}

void Test::WithSwitchGame(const std::function<void()>& run)
{
  LiveTest::WithSwitchGame(run);
}

void Test::PumpRoomSwitch(unsigned players, SwitchStage stop)
{
  LiveTest::SwitchFrames(players, stop);
}

void Test::CheckFailedRoomSwitch(unsigned players, bool results)
{
  LiveTest::CheckFailedRoomSwitch(players, results);
}

void Test::CheckPlatformTimeout(const std::string& command)
{
  LiveTest::CheckPlatformTimeout(command);
}

void Test::CheckSwitchedSession(unsigned players, bool compare_boot)
{
  LiveTest::CheckSwitchedSession(players, compare_boot);
}

void Test::LoseHostedGuest()
{
  LiveTest::LoseGuest();
}

void Test::DropHostedFingerprint()
{
  LiveTest::DropFingerprint();
}
}  // namespace Omc
