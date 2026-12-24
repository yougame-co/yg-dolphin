// Real kit, Brawl profile and Orca OMC0. Virtual time, guest RAM and link.
// SPDX-License-Identifier: GPL-2.0-or-later
#include <memory>
#include "queue_pair.h"
#include "profiles/BrawlOnlineSession.h"
#include "omc/brawl_pplus0.h"
#include "session.h"

using namespace OmcKit;
constexpr uint64_t field = 16683;
static uint64_t now = 1000000, transit;
static omc_drv* driver;
extern "C" uint64_t virtual_now() { return now; }
extern "C" void manual_poll(omc_drv*) {} // drive both endpoints on this thread
#undef omc_drv_poll
extern "C" void omc_drv_poll(omc_drv*);
#undef omc_drv_new
extern "C" omc_drv* omc_drv_new(const omc_drv_config*, const omc_drv_host*, const char**);
extern "C" omc_drv* capture(const omc_drv_config* c, const omc_drv_host* h, const char** why)
{
  auto config = *c;
  config.delay = 2;
  auto callbacks = *h;
  callbacks.session_clock_us = [](void*) { return now; };
  return driver = omc_drv_new(&config, &callbacks, why);
}

struct Wire
{
  std::deque<std::pair<uint64_t, std::vector<uint8_t>>> packets;
  uint64_t first = 0, sent = 0, ready = 0;
  static void Send(void* ctx, const void* data, size_t n)
  {
    auto& wire = *static_cast<Wire*>(ctx);
    const auto* p = static_cast<const uint8_t*>(data);
    if (p[5] == 4 && !wire.ready)
      wire.ready = now;
    if (p[5] == 32 && n > 37 && p[36] && !wire.sent)
      wire.sent = now;
    wire.packets.emplace_back(now + transit, std::vector<uint8_t>(p, p + n));
  }
  size_t Read(uint8_t* out)
  {
    if (packets.empty() || packets.front().first > now)
      return 0;
    const auto& bytes = packets.front().second;
    const auto n = bytes.size();
    std::memcpy(out, bytes.data(), n);
    if (out[5] == 32 && n > 37 && out[36] && !first) // INPUT with actual rows
      first = now;
    packets.pop_front();
    return n;
  }
};
static Wire to_kit, to_orca;

int main(int argc, char** argv)
{
  CHECK(argc == 3);
  const bool guest = std::string_view(argv[1]) == "guest";
  transit = std::atoi(argv[2]);
  SConfig::GetInstance().game_id = "RSBE01";
  auto& system = Core::System::GetInstance();
  system.ram.resize(0xc00000);
  system.exram.resize(0x200000);
  StateRing ring{};
  if (guest)
    ring.begin = [](int) { CHECK(to_orca.sent == now); };
  ring.save = [](int64_t) {};
  ring.load = [](uint32_t) { return false; };
  ring.max_states = 8;
  CHECK(Install({.honours_pacing = true}, ring));
  PatchHooks(system);
  const auto& g = *profile->guest;
  constexpr uint32_t frame = 0x901812A4, top = 0x800171B4;
  g.Set32(0x80017508, 0x4BFFFCAC);
  g.Set32(0x805A0060, 0x80001000);
  g.Set32(0x80001004, 0x80002000);
  g.Set32(0x80002000, 0x80003000);
  auto scene = [&](const char* name) { CHECK(g.Write(0x80003000, name, std::strlen(name) + 1)); };
  scene("scSelctCharacter");
  g.Set32(0x805A00E0, 0x80004000);
  g.Set32(0x80004008, 0x8000C000);
  g.Set32(0x80004010, 0x80005000);
  g.Set32(0x80004014, 0x80006000);
  g.Set32(0x8000401C, 0x80007000);
  g.Set32(0x80004024, 0x80008000);
  g.Set32(0x8059FFAC, 0x8000D000);
  g.Set32(0x80B8A428, 0x8000E000);
  g.Set32(0x805A0068, 0x8000F000);
  auto& ppc = system.ppc;
  Cpu cpu{ppc.gpr, &ppc.pc, &ppc.npc, &ppc.spr[SPR_LR], &ppc.spr[SPR_CTR]};
  auto hook = [&](uint32_t address) {
    for (auto h : profile->Hooks())
      if (h.address == address)
        profile->OnHook(h.id, g, cpu);
  };

  const omc_link link{&to_orca, Wire::Send, [](void*, uint8_t* p, uint32_t) { return to_kit.Read(p); }, nullptr};
  const auto ticket = Ticket(guest);
  CHECK(Matched(ticket.data(), ticket.size(), &link));
  uint8_t zeros[32]{}, pad[OMC_BPP0_PAD_BYTES]{};
  omc0_config c{};
  c.host = guest;
  c.secret = zeros;
  c.secret_len = 16;
  c.profile = OMC_BPP0_PROFILE;
  c.build = "fixture";
  c.input_bytes = sizeof pad;
  c.first_frame = OMC_BPP0_START_FRAME;
  c.hash_every = OMC_BPP0_EVERY;
  c.frame_us = field;
  c.delay = 2;
  c.max_prediction = 7;
  c.suggest = c.timesync2 = 1;
  c.send = Wire::Send;
  c.ctx = &to_kit;
  auto* peer = omc0_session_new(&c);
  CHECK(peer && !omc0_offer_mode(peer, OMC_BPP0_1V1, zeros));
  const uint8_t pick[] = {0, 1, 1, uint8_t(!guest), 5, 0, 255, 3, 3, 4, 10, 11, 12, 0, 1, 5, 2, 2, 128, 0, 1};
  Gprb::Session::local = {.ready = true, .char_kind = 2, .stage_pick = 1, .game = 1};
  uint64_t kit_due = now, orca_due = 0, drained = 0;
  uint32_t f = 0, advanced = 0;
  int loads = 0;
  bool loading = false;
  uint64_t frame125 = 0, gap = 0;
  for (int tick = 0; tick < 4000 && advanced < 131; ++tick, now += field / 3)
  {
    uint8_t packet[1200];
    while (size_t n = to_orca.Read(packet))
      omc0_receive(peer, packet, n, now);
    // Both sides use the same stand-in RAM for the start hash.
    if (guest && loading && !to_kit.ready)
      CHECK(!omc0_ready(peer, profile->Hash()));
    const bool due = orca_due && now >= orca_due;
    if (due)
    {
      CHECK(!omc0_add_input(peer, !guest, pad));
      orca_due += field;
    }
    int n = 0;
    for (auto* e = omc0_update(peer, now, &n); n--; ++e)
    {
      switch (e->type)
      {
      case OMC0_CONNECTED: CHECK(!omc0_propose(peer, pick, sizeof pick)); break;
      case OMC0_PROPOSAL:
        if (guest)
        {
          std::vector<uint8_t> setup(OMC_BPP0_MAX_SETUP);
          auto len = profile->Setup(pick, sizeof pick, e->data, e->len, setup.data(), setup.size());
          CHECK(len && !omc0_setup(peer, setup.data(), len, 1, 2));
        }
        break;
      case OMC0_SETUP:
        if (guest)
          CHECK(!omc0_barrier(peer, e->data, e->len));
        break;
      case OMC0_BARRIER: CHECK(!omc0_ready(peer, profile->Hash())); break;
      case OMC0_START: orca_due = now + (c.first_frame - 1) * field; break;
      case OMC0_ADVANCE:
        if (!e->rolling_back)
        {
          advanced = e->frame;
          if (advanced == 125)
            frame125 = now;
          if (advanced == 126)
            gap = now - frame125;
        }
        break;
      case OMC0_DESYNC: case OMC0_LEFT: case OMC0_REJECTED: CHECK(false); break;
      default: break;
      }
    }
    omc_drv_poll(driver);
    if (now < kit_due)
      continue;
    kit_due = now + field;
    CHECK(InMatch());
    if (!loading)
    {
      FrameBoundary();
      if (!GameSession::Owned() && State() == DriverState::Choosing)
        CHECK(GameSession::Claim());
      if (!PPOM::Lobby().setup_ready)
        continue;
      ppc.gpr[4] = PPOM::Lobby().stage;
      hook(0x806DCE94);
      scene("scMelee");
      g.Set32(frame, 1);
      g.Set32(frame + 8, 0x3f800000);
      g.Set32(frame + 0x10, 2);
      ppc.gpr[3] = 42;
      if (guest) // an outstanding file queue for twenty updates
      {
        g.Set32(0x8059FFF4, 0x80010000);
        g.Set32(0x80010008, 0x80011000);
        g.Set32(0x80011018, 0x80012000);
        g.Set16(0x80012002, 1);
      }
      loading = true;
    }
    if (!f)
    {
      hook(top);
      CHECK(g.U32(frame) == 1 && !OwnsPacing());
      if (ppc.npc == 0x80022F84)
      {
        CHECK(!to_orca.ready && ppc.gpr[3] == 0x80010000);
        ppc.gpr[3] = 0;
        if (++loads == 20)
        {
          g.Set16(0x80012002, 0);
          drained = now;
        }
        kit_due = now + field / 3;
      }
      else if (ppc.npc == top + 4)
      {
        CHECK(ppc.gpr[3] == 42);
        f = 1;
      }
      else
        CHECK(ppc.npc == 0x801E892C);
      continue;
    }
    g.Set32(frame, f);
    FrameBoundary();
    if (f < c.first_frame - 1)
    {
      if (OwnsPacing())
      {
        CHECK(guest);
        kit_due = now + field * 2 / 3; // simulated CPU cost without Dolphin throttle
      }
      if (guest && f == 2)
        kit_due += 343000; // CPU-bound field after GO, as in the staging trace
    }
    ++f;
  }
  omc0_stats stats{};
  omc0_get_stats(peer, &stats);
  omc_drv_status kit{};
  omc_drv_get_status(driver, &kit);
  const auto sent = int64_t(to_orca.sent) - int64_t(to_kit.sent);
  const auto skew = int64_t(to_orca.first) - int64_t(to_kit.first);
  std::fprintf(stderr, "kit %s transit=%llu us first INPUT send=%lld arrival=%lld us loads=%d Orca frame=%u gap=%llu waits=%u/%u\n",
               argv[1], (unsigned long long)transit, (long long)sent, (long long)skew, loads,
               advanced, (unsigned long long)gap, stats.waits, kit.stats.waits);
  CHECK(gap == field);
  CHECK(!guest || (loads == 20 && drained && to_orca.ready >= drained));
  CHECK(to_orca.first && to_kit.first && advanced >= 131 && !stats.waits && !kit.stats.waits);
  // With the kit hosting, Orca starts its own countdown on receipt of GO.
  const int64_t offset = guest ? 0 : transit;
  CHECK(std::abs(skew + offset) <= int64_t(field) && std::abs(sent + offset) <= int64_t(field));
  Leave();
  Detach();
  omc0_session_free(peer);
}
