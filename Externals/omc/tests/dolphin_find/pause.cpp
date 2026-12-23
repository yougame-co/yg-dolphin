// Shared P+ profile, synthetic guest RAM and the driver's agreed input rows.
// SPDX-License-Identifier: GPL-2.0-or-later
#include "queue_pair.h"
#include "omc/brawl_pplus0.h"
#include "../../src/session_internal.h"
#include <array>
#include <memory>

using namespace OmcKit;
static omc_drv_status status;
extern "C" void pause_status(const omc_drv*, omc_drv_status* out) { *out = status; }

// Real OMC0 HELLOs over memory links. Old peers omit the new bit.
enum PeerBuild { Old, New, BO };

static void Connect(PeerBuild host, PeerBuild guest, int local, bool queue = true)
{
  const PeerBuild builds[]{host, guest};
  omc_link links[]{Link(0), Link(1)};
  omc_session* sessions[2]{};
  uint8_t fp[32]{}, shared[16]{};
  for (int i : {0, 1})
  {
    packets[i].clear();
    omc_config c{};
    c.struct_size = sizeof c;
    c.host = !i;
    c.profile = OMC_BPP0_PROFILE;
    c.build = builds[i] == BO ? "BO 0.2.64" : "Dolphin";
    c.secret = shared;
    c.secret_len = sizeof shared;
    c.engine_release = "fixture";
    c.input_bytes = OMC_BPP0_PAD_BYTES;
    c.first_frame = OMC_BPP0_START_FRAME;
    c.frame_us = 16683;
    c.hash_every = OMC_BPP0_EVERY;
    c.send = links[i].send;
    c.ctx = links[i].ctx;
    sessions[i] = omc_session_new(&c);
    CHECK(sessions[i] && !omc_offer_mode(sessions[i], status.peer.mode, fp));
    if (queue && builds[i] == New)
      profile->OfferQueueFeatures(sessions[i]);
    if (builds[i] != Old || i == 0)
      omc_session_offer_suggestions(sessions[i]);  // bit 0 must coexist with bit 2
  }
  for (int round = 0; round < 4; ++round)
    for (int i : {0, 1})
    {
      int n;
      if (round)
        omc_link_poll(&links[i], sessions[i], 0);
      omc_update(sessions[i], omc_now_us(), &n);
    }
  for (auto* session : sessions)
  {
    omc_peer_info peer{};
    CHECK(!omc_peer(session, &peer));
    CHECK(bool(omc_no_pause(session)) == (queue && host == New && guest == New));
  }
  profile->Connected(sessions[local], queue);
  for (auto* session : sessions)
    omc_session_free(session);
}

static void Press(const Guest& g, bool suppressed)
{
  constexpr uint32_t slots = 0x805BAD00, pads = 0x80020000, flags = 0x8001011B;
  std::array<uint8_t, 2 * OMC_BPP0_PAD_BYTES> inputs{};
  for (int port : {0, 1})
  {
    auto* pad = inputs.data() + port * OMC_BPP0_PAD_BYTES;
    for (int duration : {1, 60})
    {
      profile->Saved(120);
      for (bool rollback : {false, true})
      {
        if (rollback)
          profile->Restored(120);
        for (int i = 0; i <= duration; ++i)
        {
          const uint8_t down = i < duration ? 0x14 : 0x04;  // Start + X, then X
          for (int word = 0; word < 6; ++word)
            pad[4 * word + 2] = down;
          g.Set32(0x80584084, 2);
          for (int j = 0; j < 4; ++j)
            g.Set32(0x80584080 + 8 * j, 0);
          for (int off = 0x44; off < 0x944; off += 0x40)
            for (int word = 0; word < 6; ++word)
              g.Set32(pads + off + 4 * word, 0x1100);
          profile->SetInputs(g, 120 + i, inputs.data(), rollback);
          CHECK(pad[2] == down && !g.U8(flags));
          for (int word = 0; word < 6; ++word)
            CHECK(g.U32(slots + port * 0x40 + 4 * word) == (suppressed ? 0x400u : uint32_t(down) << 8));
          CHECK(g.U32(0x80584084) == (suppressed ? 0 : 2));
          for (int j = 0; j < 4; ++j)
            CHECK(g.U32(0x80584080 + 8 * j) == (suppressed ? 50 : 0));
          for (int off = 0x44; off < 0x944; off += 0x40)
            for (int word = 0; word < 6; ++word)
              CHECK(g.U32(pads + off + 4 * word) == (suppressed ? 0x100 : 0x1100));
        }
      }
    }
    inputs.fill(0);
  }
}

int main()
{
  SConfig::GetInstance().game_id = "RSBE01";
  auto& system = Core::System::GetInstance();
  system.ram.resize(0xc00000);
  system.exram.resize(0x200000);
  status.state = "idle";
  CHECK(Attach({}));
  PatchHooks(system);
  const auto& g = *profile->guest;
  status.state = "playing";
  status.peer.mode = OMC_BPP0_1V1;
  status.ports = 1;
  auto setup = std::make_unique<omc_bpp0_setup>();
  setup->ports[0].character = 3;
  setup->ports[1].character = 5;
  setup->ports[2].state = setup->ports[3].state = 3;
  setup->countdown_pad[2][0x38] = setup->countdown_pad[3][0x38] = 0xFF;
  setup->init_block[0x13] = 1;
  omc_bpp0_rules(setup.get());
  CHECK(setup->set_rule[0x0a] == 1);
  uint8_t bytes[OMC_BPP0_MAX_SETUP];
  const auto len = omc_bpp0_setup_encode(setup.get(), bytes, sizeof bytes);
  CHECK(len && !omc_bpp0_check(status.peer.mode, bytes, len, nullptr, 0, 3));
  CHECK(!profile->Load(bytes, len) && !profile->Start(bytes, len));

  constexpr uint32_t slots = 0x805BAD00, pads = 0x80020000, flags = 0x8001011B;
  g.Set32(0x805A0040, pads);
  g.Set32(0x805A0060, 0x80001000);
  g.Set32(0x80001004, 0x80002000);
  g.Set32(0x80002000, 0x80003000);
  g.Set32(0x80002068, 0x80010000);
  g.Set32(0x80010000, 0x80011000);
  CHECK(g.Write(0x80003000, "scMelee", sizeof "scMelee"));
  CHECK(g.Write(0x80011000, "StOperatorInfoMelee", sizeof "StOperatorInfoMelee"));

  for (int local : {0, 1})
  {
    Connect(New, New, local);
    Press(g, true);
    Connect(New, Old, local);
    Press(g, false);
    Connect(Old, New, local);
    Press(g, false);
    Connect(Old, Old, local);
    Press(g, false);
    Connect(local ? BO : New, local ? New : BO, local);
    Press(g, true);
    // Same BO build and same plain 1v1. A private room uses ordinary Versus.
    Connect(local ? BO : New, local ? New : BO, local, false);
    Press(g, false);
    Connect(New, New, local, false);
    Press(g, false);
  }
  Connect(New, New, 0);
  std::array<uint8_t, 2 * OMC_BPP0_PAD_BYTES> inputs{};
  omc_result result{};
  for (int port : {0, 1})
  {
    auto* pad = inputs.data() + port * OMC_BPP0_PAD_BYTES;
    // A prediction may add a quit or miss one. Only this frame's row decides.
    for (int type = 0; type < 4; ++type)
    {
      constexpr uint32_t masks[] = {0x1160, 0x1160, 0x1340, 0x11210};
      const uint32_t mask = masks[type];
      inputs.fill(0);
      pad[0x3F] = type;
      pad[1] = mask >> 16;
      pad[2] = mask >> 8;
      pad[3] = mask;
      profile->Saved(200);
      profile->SetInputs(g, 200, inputs.data(), false);
      CHECK(g.U8(flags) == 0x30 && !profile->Over(200, &result) && !profile->Hash());
      CHECK(!(g.U32(slots + (port + (type ? 4 : 0)) * 0x40) & 0x1000));
      g.Set8(flags, 0);  // guest restore
      profile->Restored(200);
      pad[2] &= ~0x10;
      profile->SetInputs(g, 200, inputs.data(), true);
      CHECK(!g.U8(flags) && !profile->Over(200, &result) && profile->Hash());
      profile->Restored(200);
      pad[2] |= 0x10;
      profile->SetInputs(g, 200, inputs.data(), true);
      CHECK(g.U8(flags) == 0x30 && !profile->Over(200, &result));
      g.Set8(flags, 0);
    }
    inputs.fill(0);
  }

  // A KO and a quit on one frame: the KO counts, as in Brawl Online and Orca.
  {
    const auto run = [&](uint32_t frame, bool chord, bool ko) {
      std::array<uint8_t, 2 * OMC_BPP0_PAD_BYTES> row{};
      if (chord)
        row[2] = 0x11, row[3] = 0x60;
      profile->SetInputs(g, frame, row.data(), true);
      g.Set8(0x80012074, ko);
      result = {};
      return profile->Over(frame, &result);
    };
    const auto back = [&](uint32_t frame) { g.Set8(flags, 0); g.Set8(0x80012074, 0); profile->Restored(frame); };
    int bad = 0;
    const auto want = [&](const char* what, bool ok) {
      std::fprintf(stderr, "%s: %s\n", ok ? "ok  " : "FAIL", what), bad += !ok;
    };
    g.Set32(0x80002054, 0x80012000);
    g.Set32(0x805A00E0, 0x80013000);  // the game globals the L1 read goes through
    g.Set32(0x80013008, 0x80014000);
    // Frames only ever rerun in order, so start each case from one before every earlier end.
    const auto fresh = [&] { back(190); CHECK(run(190, false, false) == 0); };
    fresh();
    want("KO alone saves", run(300, false, true) == 1 && profile->Hash());
    back(300);
    want("KO and quit on one frame saves the KO", run(300, true, true) == 1 && result.n_ports == 2);
    want("its final hash is the real one", profile->Hash() != 0);
    back(300);
    want("rollback removes the KO: a quit", run(300, true, false) == 0 && !profile->Hash());
    back(300);
    want("rollback puts the KO back: saved", run(300, true, true) == 1 && profile->Hash());
    back(299);
    want("late input moves the quit one frame earlier: no result",
         run(299, true, false) == 0 && run(300, false, true) == 0 && run(301, false, true) == 0);
    back(300);
    g.Set8(flags, 0x30);  // the state saved after frame 299 holds the quit
    want("rerun of only the KO frame keeps the earlier quit", run(300, false, true) == 0);
    back(299);
    want("rollback removes the earlier quit: the KO saves",
         run(299, false, false) == 0 && run(300, false, true) == 1 && profile->Hash());
    // The last KO, then the chord on that frame and later ones, with a rollback across it.
    for (uint32_t later : {0u, 1u, 10u, 60u})
    {
      fresh();
      const auto name = "KO at 400, chord " + std::to_string(later) + " frames later";
      for (bool again : {false, true})
      {
        back(399);
        bool saved = run(399, false, false) == 0;
        for (uint32_t f = 400; f <= 400 + later; ++f)
          saved &= run(f, f == 400 + later, true) == (f == 400) && profile->Hash() != 0;
        want((name + (again ? ", rerun: the KO stands" : ": the KO stands")).c_str(), saved);
      }
      back(400);  // the KO was a wrong guess, the chord was not
      bool undone = true;
      for (uint32_t f = 400; f <= 400 + later; ++f)
        undone &= run(f, f == 400 + later, false) == 0;
      want((name + ", rollback removes the KO: a quit").c_str(), undone && !profile->Hash());
    }
    fresh();
    g.Set32(0x80002054, 0);
    g.Set32(0x805A00E0, 0);
    CHECK(!bad);
  }

  // The cleaner removes controller type from every transmitted row, and Brawl Online and Orca read
  // it from there. A Wii Remote declared at the barrier must not change the quit buttons here alone.
  setup->countdown_pad[1][0x3F] = 2;
  const auto wii = omc_bpp0_setup_encode(setup.get(), bytes, sizeof bytes);
  CHECK(wii && !omc_bpp0_check(status.peer.mode, bytes, wii, nullptr, 0, 3));
  CHECK(!profile->Start(bytes, wii));
  auto* remote = inputs.data() + OMC_BPP0_PAD_BYTES;
  remote[2] = 0x13;
  remote[3] = 0x40;
  remote[0x3F] = 2;
  omc_bpp0_clean(remote);
  profile->SetInputs(g, 200, inputs.data(), true);
  CHECK(!remote[0x3F] && !g.U8(flags));
  remote[2] = 0x11;
  remote[3] = 0x60;
  profile->SetInputs(g, 200, inputs.data(), true);
  CHECK(g.U8(flags) == 0x30);
  g.Set8(flags, 0);
  inputs.fill(0);
  setup->countdown_pad[1][0x3F] = 0;
  CHECK(omc_bpp0_setup_encode(setup.get(), bytes, sizeof bytes) == len);

  // The raw local chord must survive sampling even before the first simulation.
  GCPadStatus local{};
  local.isConnected = true;
  local.button = 0x1160;
  Pad(0, &local);
  g.Set32(0x80584084, 2);
  CHECK(profile->LocalPads(g, inputs.data(), inputs.size()) && inputs[2] == 0x11 && inputs[3] == 0x60);
  profile->SetInputs(g, 201, inputs.data(), false);
  CHECK(g.U8(flags) == 0x30 && !profile->Over(201, &result));
  profile->Ended("left:quit");
  CHECK(g.U8(flags) == 0x70);  // only now may the operator stop
  g.Set8(flags, 0);
  g.Set32(0x80584084, 2);
  status.peer.mode = OMC_BPP0_FRIENDS;
  Connect(New, New, 0, false);
  CHECK(!profile->Load(bytes, len) && !profile->Start(bytes, len));
  profile->SetInputs(g, 120, inputs.data(), false);
  CHECK(g.U32(slots) == 0x1160 && !g.U8(flags) && g.U32(0x80584084) == 2);
  Detach();
}
