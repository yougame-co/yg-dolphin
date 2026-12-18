// Real profile, kit host callbacks and menu snapshot, without a game or network.
// SPDX-License-Identifier: GPL-2.0-or-later
#include "profiles/BrawlOnlineSession.h"
#include "OmcProfile.h"
#include "BrawlOnline/Rollback/GameplaySession.h"
#include "Core/ConfigManager.h"
#include "Core/System.h"
#include "check.h"
#include "omc/brawl_pplus0.h"
#include <cstring>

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

static int leaves;
extern "C" void observe_leave(omc_drv*)
{
  ++leaves;
  callbacks.note(callbacks.ctx, "over", "left:quit");
}

static void SessionTest()
{
  using namespace OmcKit;
  namespace Session = GameSession;
  using Online::Client::MatchState;
  void* ctx = callbacks.ctx;
  MatchState idle;
  CHECK(!Session::Claim() && !PPOM::MatchState(idle) && PPOM::Lobby().game == 42);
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
  Session::Release();
  Session::Release();
  CHECK(!Session::Read() && !Session::Claim() && !leaves);
  CHECK(!Session::Service() && leaves == 1 && !Session::Service() && leaves == 1);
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

int main(int argc, char**)
{
  using namespace OmcKitMenu;
  using OmcKit::DriverState;
  SConfig::GetInstance().game_id = "RSBE01";
  status.state = "idle";
  CHECK(OmcKit::Attach({}));
  OmcKit::PatchHooks(Core::System::GetInstance());
  CHECK(profile && profile->game_owned && OmcKit::DriverProfile() == OMC_BPP0_PROFILE);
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
