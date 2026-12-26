// Real profile, kit host callbacks and menu snapshot, without a game or network.
// SPDX-License-Identifier: GPL-2.0-or-later
#include "profiles/BrawlOnlineSession.h"
#include "OmcProfile.h"
#include "OmcKitEvents.h"
#include "BrawlOnline/Rollback/GameplaySession.h"
#include "Core/ConfigManager.h"
#include "Core/System.h"
#include "InputCommon/GCPadStatus.h"
#include "check.h"
#include "omc/brawl_pplus0.h"
#include "omc/record.h"
#include "yougame_online.h"
#include <chrono>
#include <cstring>
#include <memory>
#include <thread>

static omc_drv_host callbacks;
static OmcKit::Profile* profile;
static omc_drv_status status;
OmcKit::Profile* omc_kit_make_BrawlPPlus();
namespace OmcKit
{
const ProfileEntry omc_kit_profiles[] = {
    {"BrawlPPlus", [] { return profile = omc_kit_make_BrawlPPlus(); }}};
const int omc_kit_profile_count = 1;
}
#undef omc_drv_new
extern "C" omc_drv* omc_drv_new(const omc_drv_config*, const omc_drv_host*, const char**);
extern "C" omc_drv* capture(const omc_drv_config* c, const omc_drv_host* h, const char** why)
{
  callbacks = *h;
  return omc_drv_new(c, h, why);
}
extern "C" void snapshot(const omc_drv*, omc_drv_status* out) { *out = status; }

struct Probe final : OmcKit::Guest
{
  mutable unsigned writes = 0;
  bool Read(uint32_t, void*, uint32_t) const override { return false; }
  bool Write(uint32_t, const void*, uint32_t) const override
  {
    ++writes;
    return true;
  }
  void CodeChanged(uint32_t) const override {}
};

static bool room;
static int leaves;
#undef omc_drv_leave
extern "C" void omc_drv_leave(omc_drv*);
extern "C" void observe_leave(omc_drv* driver)
{
  ++leaves;
  if (room)
    return omc_drv_leave(driver);
  callbacks.note(callbacks.ctx, "over", "left:quit");
}

const yg_match_api* yg_online_match()
{
  static const yg_match_api api{
      [](yg_match_event* event, omc_link* link) -> int {
        CHECK(room);
        *link = {nullptr, [](void*, const void*, size_t) {},
                 [](void*, uint8_t*, uint32_t) -> size_t { return 0; }, nullptr};
        const std::string ticket = "OMC_SECRET=" + std::string(32, '0') +
                                   "\nOMC_MACHINE=" + std::to_string(!status.host) + "\nOMC_MODE=private\n";
        CHECK(ticket.size() <= sizeof event->ticket);
        std::memcpy(event->ticket, ticket.data(), ticket.size());
        event->ticket_len = ticket.size();
        return YG_MATCH_READY;
      },
      [](const char* mode, const char*) { CHECK(!std::strcmp(mode, "room")); }};
  return &api;
}

static int previews;
extern "C" int room_select(omc_drv*, const void* data, size_t len)
{
  const auto* pick = static_cast<const uint8_t*>(data);
  CHECK(room && len == 21 && !pick[1] && pick[3] == !status.host);
  CHECK(pick[4] == 3 && pick[5] == 2);
  ++previews;
  return 0;
}

extern "C" size_t room_preview(const omc_drv*, uint8_t* out, size_t cap, int*)
{
  if (!room)
    return 0;
  uint8_t pick[21]{0, 0, 1, static_cast<uint8_t>(status.host), 5};
  CHECK(cap >= sizeof pick);
  std::memcpy(out, pick, sizeof pick);
  return sizeof pick;
}

// MatchSetup feeds the driver while it waits for the peer. Stand in for its
// proposal and the agreed mode, exercising the real profile callbacks.
static uint8_t setup_bytes[OMC_BPP0_MAX_SETUP];
static size_t setup_len;
static omc_drv_plan gameplay;
using Clock = std::chrono::steady_clock;
static Clock::time_point ready_at;
static int start_polls;
extern "C" const omc_drv_plan* room_frame(omc_drv*, const void* pads)
{
  if (gameplay.n)
    return &gameplay;
  if (!std::strcmp(status.state, "loading"))
  {
    static const omc_drv_plan waiting{1, -1, 0, nullptr};
    CHECK(!pads);
    ++start_polls;
    // As in reach_start, the host supplies the barrier, the guest waits for it.
    if (start_polls == 1)
    {
      size_t len = 0;
      CHECK(callbacks.barrier(callbacks.ctx, setup_bytes, sizeof setup_bytes, &len) == 1);
      CHECK(bool(len) == bool(status.host));
    }
    if (!status.host && start_polls == 3)
      CHECK(!callbacks.start(callbacks.ctx, setup_bytes, setup_len));
    if (start_polls >= 4 && Clock::now() >= ready_at)
      status.state = "playing";
    return &waiting;
  }
  if (!room || setup_len)
    return nullptr;
  uint8_t mine[64]{}, theirs[64]{};
  void* ctx = callbacks.ctx;
  const auto n = callbacks.picks(ctx, mine, sizeof mine);
  CHECK(n == 21 && mine[1] && mine[3] == !status.host);
  CHECK(mine[4] == 3 && mine[5] == 2 && mine[n - 1] == 0x21);
  std::memcpy(theirs, mine, n);
  theirs[3] = status.host;
  theirs[4] = 5;
  setup_len = callbacks.setup(ctx, status.host ? mine : theirs, n, status.host ? theirs : mine, n,
                              setup_bytes, sizeof setup_bytes);
  CHECK(setup_len && !omc_bpp0_check(status.peer.mode, setup_bytes, setup_len, nullptr, 0, 3));
  status.ports = status.host ? 1 : 2;  // assigned only when SETUP arrives
  CHECK(!callbacks.load(ctx, setup_bytes, setup_len));
  callbacks.note(ctx, "loading", "");
  return nullptr;
}

extern "C" const omc_drv_plan* room_sample(omc_drv* d, const void* (*read)(void*), void* ctx)
{
  CHECK(gameplay.n && !std::strcmp(status.state, "playing"));
  const auto* row = read(ctx);
  CHECK(row);
  return room_frame(d, row);
}

static void RoomTest(bool friends, bool host)
{
  using namespace OmcKit;
  room = true;
  status.host = host;
  const int own = !host, other = host;
  Core::System::GetInstance().ram.resize(0x600000);
  const auto& g = *profile->guest;
  g.Set32(0x80017508, 0x4BFFFCAC);
  g.Set32(0x805A0060, 0x80001000);
  g.Set32(0x80001004, 0x80002000);
  g.Set32(0x80002000, 0x80003000);
  const auto scene = [&](const char* name) {
    CHECK(g.Write(0x80003000, name, static_cast<uint32_t>(std::strlen(name) + 1)));
  };
  // Distinct fighters in the two post-select records, stage, Rules and the record menu.
  g.Set32(0x805A00E0, 0x80004000);
  g.Set32(0x80004010, 0x80005000);
  g.Set32(0x80004014, 0x80006000);
  g.Set32(0x8000401C, 0x80007000);
  g.Set32(0x80004024, 0x80008000);
  g.Set8(0x800050B8 + 0x5C * own, 3);
  g.Set8(0x800050BD + 0x5C * own, 2);
  g.Set8(0x800050B8 + 0x5C * other, 5);
  g.Set8(0x80006025, 1);
  g.Set8(0x80007002, 1);
  g.Set8(0x80007004, 7);
  g.Set8(0x80007006, 10);
  g.Set8(0x80007008, 5);
  CHECK(OmcKitFind::JoinRoom("friend-room"));
  OmcKitFind::Poll();
  CHECK(!profile->GameOwnsSetup());
  CHECK(profile->kit->Offered() == OMC_BPP0_FRIENDS "," OMC_BPP0_1V1);
  status.state = "choosing";
  status.peer.mode = friends ? OMC_BPP0_FRIENDS : OMC_BPP0_1V1;
  callbacks.note(callbacks.ctx, "connected", "");
  CHECK(!GameSession::Claim());
  // Even a valid stale Unranked lock must not supply this room's pick.
  auto& lock = Gprb::Session::local;
  lock.ready = true;
  lock.game = 1;
  lock.char_kind = 7;
  lock.stage_pick = 1;
  uint8_t pending[64];
  CHECK(!callbacks.picks(callbacks.ctx, pending, sizeof pending));
  scene("muMenuMain");
  GCPadStatus pad{};
  for (int i = 0; i < 120; ++i)
  {
    profile->Boundary(g);
    CHECK(Pad(0, &pad) && !pad.button);
  }
  for (int button : {0x200, 8, 0x100, 0x100})
    for (int i = 0; i < 68; ++i)
    {
      profile->Boundary(g);
      CHECK(Pad(0, &pad) && pad.button == (i < 4 ? button : 0));
    }
  scene("scSelctCharacter");
  // The local token is down on slot 3. The peer joins, then steers toward slot 5.
  g.Set32(0x80002400, 0x80009000);
  g.Set32(0x80009044 + 4 * own, 0x8000A000);
  g.Set32(0x80009044 + 4 * other, 0x8000B000);
  g.Set32(0x8000A1B4, 1);
  g.Set32(0x8000A1B8, 3);
  g.Set32(0x8000A1BC, 2);
  g.Set8(0x80585B30, 3);
  g.Set8(0x80585B50, 5);
  GCPadStatus physical{};
  physical.isConnected = true;
  physical.button = 0x400;
  physical.stickX = 37;
  auto sample = physical;
  Pad(0, &sample);  // the raw pad is saved even during scripted boot
  bool steered = false;
  for (int i = 0; i < 30; ++i)
  {
    profile->Boundary(g);
    GCPadStatus pads[2]{physical, {}};
    CHECK(Pad(0, &pads[0]) == !host);
    CHECK(Pad(1, &pads[1]));
    CHECK(pads[own].isConnected && pads[own].button == 0x400 && pads[own].stickX == 37);
    if (!i)
    {
      CHECK(pads[other].button == 0x100);
      g.Set32(0x8000B1B4, 1);
      g.Set8(0x8000B1F8, 1);
    }
    else
      steered |= pads[other].stickY > 128;
  }
  CHECK(previews == 1 && steered);
  scene("scSelStage");
  profile->Boundary(g);
  CHECK(!Pad(0, &pad) && !Pad(1, &pad));
  uint32_t regs[32]{};
  Cpu cpu{regs};
  regs[4] = 0x21;
  for (auto hook : profile->Hooks())
    if (hook.address == 0x806DCE94)
      profile->OnHook(hook.id, g, cpu);
  auto setup = std::make_unique<omc_bpp0_setup>();
  CHECK(setup_len && !omc_bpp0_setup_decode(setup.get(), setup_bytes, setup_len));
  CHECK(setup->ports[own].character == 3 && setup->ports[other].character == 5);
  CHECK(setup->ports[0].stocks == (friends ? 7 : 4) && setup->ports[1].stocks == setup->ports[0].stocks);
  CHECK(g.U8(0x80007004) == setup->ports[0].stocks && g.U8(0x80007008) == (friends ? 5 : 8));
  CHECK(!profile->menu_setup.has_value() && !GameSession::Claim());
  // The real BO profile holds the countdown, then takes its first rollback
  // input at the game's frame boundary. The menu and countdown stay untouched.
  auto& system = Core::System::GetInstance();
  system.ram.resize(0xc00000);
  system.exram.resize(0x200000);
  g.Set32(0x80004008, 0x8000C000);  // melee mode
  g.Set32(0x8059FFAC, 0x8000D000);  // application
  g.Set32(0x80B8A428, 0x8000E000);  // stage
  g.Set32(0x805A0068, 0x8000F000);  // scheduler
  using namespace std::chrono_literals;
  auto last_field = Clock::now();
  Clock::duration longest{};
  auto field = [&] {
    const auto now = Clock::now();
    if (now - last_field > longest)
      longest = now - last_field;
    CHECK(longest <= 500ms);
    last_field = now;
  };
  // Reproduce a slow peer on the singles host. Only returning to the game's
  // VIWaitForRetrace (or a real countdown boundary) earns a field here.
  const bool slow = host && !friends;
  ready_at = last_field + (slow ? 3001ms : 0ms);
  status.state = "loading";
  scene("scMelee");
  constexpr uint32_t frame = 0x901812A0;
  g.Set32(frame + 4, 1);
  g.Set32(frame + 0x14, 2);
  auto& ppc = system.ppc;
  ppc.spr[SPR_LR] = 0x80001234;
  ppc.gpr[3] = 42;
  Cpu loop{ppc.gpr, &ppc.pc, &ppc.npc, &ppc.spr[SPR_LR], &ppc.spr[SPR_CTR]};
  for (auto hook : profile->Hooks())
  {
    if (hook.address != 0x800171B4)
      continue;
    for (int i = 1; ; ++i)
    {
      profile->OnHook(hook.id, g, loop);
      CHECK(i == start_polls && i < 400 && system.determinism.empty());
      CHECK(g.U32(frame + 4) == 1);
      if (ppc.npc == hook.address + 4)
        break;
      CHECK(ppc.npc == 0x801E892C && *loop.lr == hook.address);
      ppc.gpr[3] = 0;  // clobbered by the guest call
      if (slow)
        std::this_thread::sleep_for(16683us);
      field();
    }
  }
  CHECK(start_polls >= 4 && !std::strcmp(status.state, "playing"));
  CHECK(*loop.lr == 0x80001234 && ppc.gpr[3] == 42);
  for (uint32_t f = 1; f + 1 < OMC_BPP0_START_FRAME; ++f)
  {
    g.Set32(frame + 4, f);
    FrameBoundary();
    field();
    CHECK(system.determinism.empty());
  }
  uint8_t inputs[OMC_MAX_PORTS * OMC_BPP0_PAD_BYTES]{};
  omc_drv_run first{OMC_BPP0_START_FRAME, inputs, 0, 1};
  gameplay = {1, -1, 1, &first};
  g.Set32(frame + 4, first.frame - 1);
  FrameBoundary();
  field();
  std::fprintf(stderr, "start polls=%d, longest field gap=%lld us\n", start_polls,
               static_cast<long long>(longest / 1us));
  CHECK(system.determinism == std::vector<bool>{true});
  // Polling between frames must not turn a tap into a held Start.
  g.Set32(0x80584084, 2);
  physical.button = 0x1400;
  CHECK(!Pad(0, &physical));
  uint8_t preview[OMC_BPP0_PAD_BYTES], actual[OMC_BPP0_PAD_BYTES];
  for (int i = 0; i < 60; ++i)
    CHECK(profile->PreviewPads(g, preview, sizeof preview) && preview[2] == 4);
  CHECK(profile->LocalPads(g, actual, sizeof actual) && !std::memcmp(actual, preview, sizeof actual));
  for (int i = 1; i < 50; ++i)
    CHECK(profile->LocalPads(g, actual, sizeof actual));
  CHECK(actual[2] == 0x14);
  // A private BO room remains ordinary Versus, even on fallback to plain 1v1.
  for (int port : {0, 1})
  {
    inputs[port * OMC_BPP0_PAD_BYTES + 2] = 0x10;
    profile->SetInputs(g, first.frame, inputs, false);
    CHECK(g.U32(0x805BAD00 + 0x40 * port) == 0x1000 && g.U32(0x80584084) == 2);
    inputs[port * OMC_BPP0_PAD_BYTES + 2] = 0;
  }
  physical.button = 0x400;
  CHECK(!Pad(0, &physical));
  if (friends)
  {
    gameplay.load = first.frame;  // the test ring refuses the restore, ending the match
    FrameBoundary();
    CHECK(system.determinism == std::vector<bool>({true, false}));
  }
  else if (host)
    Leave();
  else
    OmcKitFind::ShutdownClient();  // frontend quit sends LEAVE before core teardown
  CHECK(leaves == 1);
  gameplay = {};
  status.state = "over";
  scene("scVsResult");
  FrameBoundary();
  CHECK(profile->GameOwnsSetup() && Pad(other, &pad) && pad.button == 0x100);
  CHECK(system.determinism == std::vector<bool>({true, false}));
  CHECK(Pad(own, &pad) == !host);
  scene("muMenuMain");
  FrameBoundary();
  CHECK(profile->GameOwnsSetup() && !Pad(0, &pad) && !Pad(1, &pad));
  callbacks.note(callbacks.ctx, "meeting", "");
  status.state = "choosing";
  status.peer.mode = OMC_BPP0_1V1;
  callbacks.note(callbacks.ctx, "connected", "");
  CHECK(GameSession::Claim());
  CHECK(callbacks.picks(callbacks.ctx, pending, sizeof pending) == 21 && pending[4] == 7);
  Detach();
  CHECK(system.determinism == std::vector<bool>({true, false}));
}

static void SessionTest()
{
  using namespace OmcKit;
  namespace Session = GameSession;
  using Online::Client::MatchState;
  void* ctx = callbacks.ctx;
  const omc_link link{nullptr, [](void*, const void*, size_t) {},
                      [](void*, uint8_t*, uint32_t) -> size_t { return 0; }, nullptr};
  const std::string ticket = "OMC_SECRET=" + std::string(32, '0') +
                             "\nOMC_MACHINE=0\nOMC_PLAYER_NAME=Fleet 21\n";
  CHECK(Matched(ticket.data(), ticket.size(), &link));
  std::any no_setup;
  MatchState idle;
  CHECK(!Session::Claim() && !PPOM::MatchState(idle) && PPOM::Lobby().game == 42);
  callbacks.note(ctx, "meeting", "");
  callbacks.note(ctx, "connected", "");
  CHECK(Session::Claim());
  callbacks.note(ctx, "over", "left:quit");
  const auto left = Session::Read();
  CHECK(left && left->outcome.reason == "quit" && left->text == "The other player left");
  Session::Release();
  // The game has already surrendered its original search. Its next
  // GET_MATCH_STATE must not see a disconnect and clean up the claim.
  callbacks.note(ctx, "meeting", "");
  detail::FollowQueueLink();
  callbacks.note(ctx, "connected", "");
  CHECK(Session::Claim());
  for (auto reason : {"left:timeout", "left:quit", "left:pick-timeout", "left:error"})
  {
    if (!std::strcmp(reason, "left:error"))
      callbacks.note(ctx, "playing", "");
    callbacks.note(ctx, "over", reason);
    MatchState waiting;
    CHECK(Session::Service() && !Session::Active() && PPOM::MatchState(waiting));
    CHECK(waiting.state == Online::Matchmaking::State::Matchmaking &&
          !waiting.match && !PPOM::Lobby().disconnected);
    callbacks.note(ctx, "meeting", "");
    detail::FollowQueueLink();
    CHECK(Session::Read()->phase == OmcKitMenu::Phase::Searching);
    status.peer.name = "Next";
    callbacks.note(ctx, "connected", "");
    MatchState next;
    CHECK(Session::Active() && PPOM::MatchState(next) && next.match);
    CHECK(next.match->players[status.host].display_name == "Next");
  }
  callbacks.note(ctx, "playing", "");
  callbacks.note(ctx, "over", "left:timeout");
  Session::Release();
  OmcKitFind::Poll();
  CHECK(!Session::Owned() && !OmcKitFind::Searching());
  // They quit while the opponent was silent. The match still ends as a lost connection, which takes
  // the game out of it, and no new search holds the game.
  callbacks.note(ctx, "meeting", "");
  detail::FollowQueueLink();
  callbacks.note(ctx, "connected", "");
  CHECK(Session::Claim());
  callbacks.note(ctx, "playing", "");
  detail::QuitBy(OmcKit::Profile::Quit::Here);
  detail::DriverNote("over", "left:timeout", true, {}, no_setup);
  {
    MatchState quit;
    CHECK(PPOM::MatchState(quit) && quit.session.phase == "ended" && PPOM::Lobby().disconnected);
    CHECK(quit.session.error == omc_left_text("timeout") && !detail::MatchEnd().ResumeQueue());
  }
  Session::Release();
  CHECK(!Session::Owned());
  for (bool host : {false, true})
  {
    status.host = host;
    status.peer.name = "Opponent";
    callbacks.note(ctx, "meeting", "");
    CHECK(!Session::Claim());
    callbacks.note(ctx, "connected", "");
    CHECK(Session::Claim() && Session::Service() && !Session::Claim());
    MatchState ms;
    CHECK(PPOM::MatchState(ms) && ms.handoff == "started" && ms.session.phase == "running");
    CHECK(ms.match && ms.match->is_host == host && ms.match->local_player_index == !host);
    CHECK(ms.match->players.size() == 2 && ms.match->players[host].display_name == "Opponent");
    CHECK(ms.match->players[!host].display_name == "Fleet 21");
    CHECK(ms.match->players[!host].is_local && ms.match->players[!host].port == 1 + !host);
    CHECK(PPOM::Lobby().connected && PPOM::Lobby().local_port == !host && !PPOM::Lobby().setup_ready);
    callbacks.note(ctx, "over", host ? "Game over" : "left:timeout");
    CHECK(Session::Service() && PPOM::Lobby().disconnected == !host);
    MatchState end;
    CHECK(PPOM::MatchState(end) && end.session.phase == "ended" && end.session.detail["disconnected"]);
    callbacks.note(ctx, "meeting", "");
    callbacks.note(ctx, "connected", "");
    CHECK(Session::Read()->driver == DriverState::Over && !Session::Active());
    Session::Release();
    CHECK(!Session::Service() && !leaves && !Session::Owned());
  }
  CHECK(Session::Claim());
  detail::FollowQueueLink();
  Session::Release();
  Session::Release();
  CHECK(!Session::Read() && !Session::Claim() && !leaves);
  CHECK(!Session::Service() && leaves == 1 && !Session::Service() && leaves == 1);
  CHECK(!detail::MatchEnd().ResumeQueue());  // even a synchronous left:quit was our cancel
  callbacks.note(ctx, "meeting", "");
  callbacks.note(ctx, "connected", "");
  CHECK(Session::Claim());
  Session::Release();
  callbacks.note(ctx, "over", "left:timeout");
  callbacks.note(ctx, "meeting", "");
  callbacks.note(ctx, "connected", "");
  CHECK(!Session::Service() && leaves == 1 && Session::Claim());
  Detach();
  CHECK(!Session::Owned() && !Session::Read() && !Session::Service());
}

static void WatchMenuTest(const char* file)
{
  // Local playback owns both ports and has no live PPOM lock or lobby.
  auto* replay = omc_record_load_file(file);
  CHECK(replay);
  size_t len = 0;
  const auto* setup = omc_record_setup(replay, &len);
  status.state = "loading";
  status.ports = 3;
  CHECK(setup && len && !callbacks.load(callbacks.ctx, setup, len));
  auto recorded = std::make_unique<omc_bpp0_setup>();
  CHECK(!omc_bpp0_setup_decode(recorded.get(), setup, len));
  omc_record_free(replay);
  Core::System::GetInstance().ram.resize(0x600000);
  const auto& g = *profile->guest;
  g.Set32(0x805A0060, 0x80001000);
  g.Set32(0x80001004, 0x80002000);
  g.Set32(0x80002000, 0x80003000);
  const auto scene = [&](const char* name) {
    CHECK(g.Write(0x80003000, name, static_cast<uint32_t>(std::strlen(name) + 1)));
  };
  const auto frame = [&](int p1, int p2) {
    CHECK(profile->Boundary(g) == OmcKit::At::Outside);
    GCPadStatus a{}, b{};
    CHECK(OmcKit::Pad(0, &a) && OmcKit::Pad(1, &b));
    CHECK(a.isConnected && b.isConnected && a.button == p1 && b.button == p2);
  };
  // Repeated A on ONLINE opens Direct. Back out, move up to Group and select Brawl.
  constexpr int back = 0x200, up = 8, a = 0x100;
  scene("muMenuMain");
  for (int i = 0; i < 120; ++i)
    frame(0, 0);
  for (int button : {back, up, a, a})
    for (int i = 0; i < 68; ++i)
      frame(i < 4 ? button : 0, 0);
  scene("scSelctCharacter");
  for (int i = 0; i <= 203; ++i)
  {
    const bool first = (i >= 60 && i <= 63) || (i >= 140 && i <= 143);
    const bool second = (i >= 70 && i <= 73) || (i >= 150 && i <= 153);
    frame(i >= 200 ? 0x1000 : first ? a : 0, second ? a : 0);
  }
  scene("scSelStage");
  for (int i = 0; i <= 63; ++i)
    frame(i >= 60 ? a : 0, 0);
  // At the VS hook the recorded stage replaces the dummy stage, without SESSION.
  uint32_t regs[32]{};
  OmcKit::Cpu cpu{regs};
  regs[4] = 0xffff;
  for (auto hook : profile->Hooks())
    if (hook.address == 0x806DCE94)
      profile->OnHook(hook.id, g, cpu);
  CHECK(regs[4] == (uint32_t{recorded->init_block[0x12]} << 8 | recorded->init_block[0x13]));
  CHECK(!OmcKit::GameSession::Owned());
  OmcKit::Detach();
}

int main(int argc, char** argv)
{
  using namespace OmcKitMenu;
  using OmcKit::DriverState;
  SConfig::GetInstance().game_id = "RSBE01";
  status.state = "idle";
  CHECK(OmcKit::Install({}, {.save = [](int64_t f) {
                              CHECK(f == OMC_BPP0_START_FRAME);
                              CHECK(Core::System::GetInstance().determinism == std::vector<bool>{true});
                            },
                            .load = [](uint32_t) { return false; }}));
  OmcKit::PatchHooks(Core::System::GetInstance());
  CHECK(profile && profile->game_owned && OmcKit::DriverProfile() == OMC_BPP0_PROFILE);
  if (argc == 2 && (!std::strcmp(argv[1], "--room") || !std::strcmp(argv[1], "--singles") ||
                    !std::strcmp(argv[1], "--guest")))
    return RoomTest(!std::strcmp(argv[1], "--room"), std::strcmp(argv[1], "--guest") != 0), 0;
  if (argc == 3 && !std::strcmp(argv[1], "--watch"))
    return WatchMenuTest(argv[2]), 0;
  if (argc > 1)
    return SessionTest(), 0;
  CHECK(OmcKit::SelfTest("1v1").find("main loop") != std::string::npos);
  void* ctx = callbacks.ctx;
  status.host = 1;
  status.state = "meeting";
  callbacks.note(ctx, "meeting", "");
  CHECK(State().phase == Phase::Idle);
  status.state = "choosing";
  status.peer.name = "Opponent";
  callbacks.note(ctx, "connected", "Connected");
  CHECK(State().phase == Phase::Connected && State().host && State().peer == "Opponent");
  CHECK(!State().setup.has_value());
  CHECK(profile->Boundary(*profile->guest) == OmcKit::At::Outside);

  uint8_t mine[64]{}, theirs[64]{}, setup[OMC_BPP0_MAX_SETUP]{};
  auto& lock = Gprb::Session::local;
  CHECK(!callbacks.picks(ctx, mine, sizeof mine));
  lock.ready = true;
  lock.char_kind = 3;
  lock.costume = 0x40;
  lock.game = 1;
  lock.stage_pick = 0x21;
  CHECK(!callbacks.picks(ctx, mine, sizeof mine));
  CHECK(OmcKit::GameSession::Claim() && OmcKit::GameSession::Active());
  lock.game = 2;
  CHECK(!callbacks.picks(ctx, mine, sizeof mine));
  lock.game = 1;
  lock.stage_pick = 0xfffe;
  CHECK(!callbacks.picks(ctx, mine, sizeof mine));
  lock.stage_pick = 0x21;
  lock.port_values[0] = 1;
  lock.port_values[12] = 4;
  const auto n = callbacks.picks(ctx, mine, sizeof mine);
  CHECK(n == 21 && mine[3] == 0 && mine[4] == 3 && mine[5] == 62 && mine[7] == 4);
  std::memcpy(theirs, mine, n);
  theirs[3] = 1;
  theirs[4] = 5;
  theirs[5] = 61;
  const auto len = callbacks.setup(ctx, mine, n, theirs, n, setup, sizeof setup);
  CHECK(len && len <= sizeof setup);
  status.ports = 1;
  CHECK(callbacks.load(ctx, setup, len - 1));
  CHECK(!callbacks.load(ctx, setup, len));
  callbacks.note(ctx, "loading", "Loading");
  const auto loaded = State();
  const auto* lobby = std::any_cast<Gprb::Session::Lobby>(&loaded.setup);
  CHECK(OmcKit::PPOM::Lobby().setup_ready && OmcKit::PPOM::Lobby().stage == 0x21);
  CHECK(loaded.driver == DriverState::Loading && lobby && lobby->connected && lobby->setup_ready);
  CHECK(lobby->stage == 0x21 && lobby->game == 1 && lobby->players[0].costume == 0x40);
  CHECK(lobby->players[1].char_kind == 5 && lobby->players[1].costume == 0x80);
  CHECK(lobby->players[0].port_values[12] == 4);
  // PPOM's VS call consumes the accepted setup without reading a local VS pick or waiting.
  uint32_t regs[32]{};
  OmcKit::Cpu cpu{regs};
  Probe probe;
  const auto run = [&](uint32_t address) {
    for (auto hook : profile->Hooks())
      if (hook.address == address)
        profile->OnHook(hook.id, probe, cpu);
  };
  constexpr uint32_t vs = 0x806DCE94, stage_create = 0x809435F0;
  regs[4] = lobby->stage + 1;
  run(vs);
  run(stage_create);
  run(stage_create);
  CHECK(regs[4] == lobby->stage + 1 && !probe.writes);
  regs[4] = lobby->stage;
  run(vs);
  CHECK(regs[4] == lobby->stage && !probe.writes);
  run(stage_create);
  run(stage_create);
  CHECK(probe.writes >= 3);  // armed the normal match seeds only on PPOM's actual stage
  callbacks.note(ctx, "playing", "");
  CHECK(State().driver == DriverState::Playing && OmcKit::PPOM::Lobby().in_match);
  callbacks.note(ctx, "over", "left:timeout");
  CHECK(State().driver == DriverState::Over && State().outcome.reason == "timeout");
  CHECK(!State().setup.has_value());
  callbacks.note(ctx, "meeting", "");
  CHECK(State().phase == Phase::Idle && State().outcome.result == OmcKitFind::OMC_NONE);
  OmcKit::Detach();
}
