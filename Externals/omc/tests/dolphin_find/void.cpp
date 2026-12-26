// A claimed BO queue, two real driver sessions and a minimal guest scene loop.
// SPDX-License-Identifier: GPL-2.0-or-later
#include <memory>
#include "queue_pair.h"
#include "Common/Logging/Log.h"
#include "OmcKitEvents.h"
#include "OmcKitPool.h"
#include "profiles/BrawlOnlineSession.h"
#include "BrawlOnline/Online/User.h"
#include "omc/brawl_pplus0.h"

using namespace OmcKit;
constexpr uint32_t frame = 0x901812A4, flags = 0x8001011B;
static int begins, ends;
static bool test_end;
using Timer = std::chrono::steady_clock;
static Timer::time_point silent, first_notice;
static int notices;

static void Waiting()
{
  CHECK(begins == 1 && ends == 0 && silent != Timer::time_point{});
  if (!notices++)
    first_notice = Timer::now();
}
static uint32_t step;
static omc_bpp0_l1 other;

// The stand-in game advances just its frame counter from the agreed barrier.
// Each driver hashes its own frame, including the replacement's first checkpoint.
static omc_drv* Peer()
{
  omc_drv_config c{};
  c.size = sizeof c;
  profile->Configure(&c);
  c.max_prediction = 7;
  omc_drv_host h{};
  h.size = sizeof h;
  h.picks = [](void*, uint8_t* out, size_t cap) {
    const uint8_t pick[] = {0, 1, 1, 1, 5, 0, 255, 3, 3, 4, 10, 11, 12, 0, 1, 5, 2, 2, 128, 0, 1};
    CHECK(cap >= sizeof pick);
    std::memcpy(out, pick, sizeof pick);
    return sizeof pick;
  };
  h.load = [](void*, const uint8_t*, size_t) { return 0; };
  h.start = [](void*, const uint8_t* bytes, size_t len) {
    auto setup = std::make_unique<omc_bpp0_setup>();
    CHECK(!omc_bpp0_setup_decode(setup.get(), bytes, len));
    CHECK(!omc_bpp0_l1_from_ram(&other, setup.get(), Guest::ReadFn,
                                 const_cast<Guest*>(profile->guest)));
    return 0;
  };
  h.hash = [](void*) { return omc_bpp0_l1_hash(&other); };
  h.run = [](void*, uint32_t f, const uint8_t*, int) { other.game_frame = f; };
  h.over = [](void*, uint32_t f, omc_result* result) {
    if (!test_end || f != 157)
      return 0;
    result->n_ports = 2;
    for (int i = 0; i < 2; ++i)
    {
      result->ports[i].port = i;
      result->ports[i].stocks = other.fighter[i].stocks;
      result->ports[i].damage_bits = other.fighter[i].damage;
    }
    omc_bpp0_place(result, 0);
    return 1;
  };
  auto* peer = omc_drv_new(&c, &h, nullptr);
  const auto link = Link(1);
  const auto ticket = Ticket(1) + "OMC_PLAYER_NAME=Opponent\n";
  CHECK(peer && !omc_drv_link(peer, &link) && !omc_drv_ticket(peer, ticket.data(), ticket.size()));
  CHECK(!omc_offer_no_pause(omc_drv_session(peer)));
  return peer;
}

int main(int argc, char** argv)
{
  test_end = argc == 2 && !std::strcmp(argv[1], "--test-end");
  // Round 1 ends on the quit buttons: theirs (our game or theirs closing first), or ours.
  const std::string_view quit = argc == 2 ? argv[1] : "";
  const bool they_quit = quit == "--they-quit" || quit == "--they-quit-first" || quit == "--they-quit-cancel";
  const bool we_quit = quit == "--we-quit";
  SConfig::GetInstance().game_id = "RSBE01";
  auto& system = Core::System::GetInstance();
  system.ram.resize(0xc00000);
  system.exram.resize(0x200000);
  CHECK(Install({.frame_wait = Waiting}, {.begin = [](int) { ++begins; }, .end = [] {
                       ++ends;
                       if (test_end)
                       {
                         CHECK(step == 157 && searches == 1 && !detail::MatchEnd().ResumeQueue());
                         // The fixture has two identical fighters (no stocks or damage).
                         CHECK(detail::MatchEnd().outcome.text == "Draw");
                       }
                     },
                     .save = [](int64_t) {}, .load = [](uint32_t) { return false; },
                     .step = [](uint32_t f) { step = f; }}));
  PatchHooks(system);
  const auto& g = *profile->guest;
  g.Set32(0x80017508, 0x4BFFFCAC);
  g.Set32(0x805A0060, 0x80001000);
  g.Set32(0x80001004, 0x80002000);
  g.Set32(0x80002000, 0x80003000);
  auto scene = [&](const char* name) { CHECK(g.Write(0x80003000, name, std::strlen(name) + 1)); };
  scene("scSelctCharacter");
  g.Set32(0x80002054, 0x80012000);  // match rule
  g.Set32(0x80002068, 0x80010000);
  g.Set32(0x80010000, 0x80011000);
  constexpr char info[] = "StOperatorInfoMelee";
  CHECK(g.Write(0x80011000, info, sizeof info));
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

  account_search = argc == 2 && !std::strcmp(argv[1], "--server-lost-account");
  const bool lost = account_search || (argc == 2 && !std::strcmp(argv[1], "--server-lost"));
  int takes = 0;
  uint64_t waiting = 0, final_wait = 0;
  if (lost)
  {
    using namespace std::chrono_literals;
    app_hello = account_search ? R"({"app":true,"signedIn":true,"netBroker":{"mode":"yougame"}})" :
                                 R"({"app":false,"signedIn":false})";
    auto search = [&] {
      OmcKitPool::Search(waiting, [&](uint64_t gen) { return gen == waiting; },
          [&](uint64_t gen) {
            CHECK(gen == waiting && !GameSession::Owned() && GameSession::Claim());
            ++takes;
            waiting = 0;
            return true;
          }, R"({"mode":"unranked","pool":"shared","own_mm":"example","ask_sign_in":false})");
    };
    auto projected = [&](bool server_lost) {
      Online::Client::MatchState ms;
      ms.error = "native error";
      const bool handled = PPOM::MatchState(ms, server_lost, waiting);
      if (handled)
        CHECK(ms.state == Online::Matchmaking::State::Matchmaking && ms.error.empty() && !ms.match);
      else
        CHECK(ms.error == "native error");
      return handled;
    };
    CHECK(!projected(true));  // cross-play off, or already cancelled
    waiting = 1;
    CHECK(!projected(false) && projected(true));  // DNS failed before the first UI tick
    MockClock::time += 251ms;
    CHECK(!projected(true));  // a stalled UI cannot hide the error
    // No response from either service. Reveal the original error on
    // the same poll that cancels the silent request at its deadline.
    search();
    MockClock::time += 59999ms;
    OmcKitFind::Poll();
    CHECK(projected(true) && !projected(false) && !takes);
    MockClock::time += 1ms;
    OmcKitFind::Poll();
    CHECK(!projected(true) && !OmcKitFind::Searching() && cancels == 1);
    searches = 0;
    ++waiting;
    for (auto code : {"no_pool", "no_game", "offline", "other", "new_code"})
    {
      search();
      CHECK(projected(true) && !projected(false));  // a ban must always pass through
      status_json = std::string("{\"queued\":false,\"code\":\"") + code + "\"}";
      refusal = true;
      OmcKitFind::Poll();
      CHECK(!projected(true) && !takes && !OmcKitFind::Searching());
      searches = 0;
      ++waiting;
    }
    search();
    CHECK(projected(true));
    OmcKitFind::Cancel();
    CHECK(!projected(true) && !OmcKitFind::Searching() && !takes && cancels == 2);
    Online::Client::MatchState cancelled;
    CHECK(!PPOM::MatchState(cancelled, false, 0) && cancelled.error.empty());
    searches = 0;
    final_wait = ++waiting;
    search();
    for (auto code : {"matchmaking_paused", "rate"})
    {
      status_json = std::string("{\"queued\":false,\"code\":\"") + code + "\"}";
      refusal = true;
      OmcKitFind::Poll();
      CHECK(projected(true) && !projected(false) && !takes);
      searches = 0;
      MockClock::time += 3s;
      search();
      CHECK(!searches && projected(true));
      MockClock::time += 75s;
      search();
      CHECK(searches == 1 && projected(true) && !takes);
    }
    // Keep the game searching across the whole 30-second hold.
    status_json = account_search ? R"({"queued":false,"code":"notHere","retry_after":30})" :
                                   R"({"queued":false,"code":"busy","retry_after":30})";
    refusal = true;
    OmcKitFind::Poll();
    searches = 0;
    for (int second = 1; second <= 30; ++second)
    {
      MockClock::time += 1s;
      search();
      OmcKitFind::Poll();
      CHECK(projected(true) && !projected(false) && !takes && searches == (second == 30));
    }
    status_json = R"({"queued":true})";
    OmcKitFind::Poll();
#if OMC_KIT_POOL_FIRST
    CHECK(takes == 1 && GameSession::Owned() && !OmcKitPool::Pending(final_wait));
#else
    CHECK(!takes && projected(true) && !projected(false));
#endif
  }
  else
  {
#if OMC_KIT_POOL_FIRST
    app_hello = R"({"app":false,"signedIn":false,"netBroker":{"mode":"yougame"}})";
    status_json = R"({"queued":true})";
    Online::Client::GetUser().display_name.clear();
    OmcKitPool::Search(99, [](uint64_t) { return true; }, [](uint64_t) { return false; });
    CHECK(!searches && OSD::last == "Sign in to Brawl Online to play across games.");
    Online::Client::GetUser().display_name = "Example#123";
    // The server queue's same atomic take callback now runs before HELLO.
    int claims = 0;
    const auto search = [&](uint64_t gen) {
      OmcKitPool::Search(gen, [=](uint64_t g) { return g == gen; }, [&, gen](uint64_t g) {
        CHECK(g == gen && !GameSession::Owned() && GameSession::Claim());
        ++claims;
        return true;
      }, R"({"mode":"unranked","pool":"shared","own_mm":"example","ask_sign_in":false})");
      OmcKitFind::Poll();
      Online::Client::MatchState ms;
      CHECK(GameSession::Service() && !GameSession::Active() && PPOM::MatchState(ms));
      CHECK(ms.state == Online::Matchmaking::State::Matchmaking && !GameSession::Claim());
    };
    search(1);
    GameSession::Release();
    OmcKitFind::Poll();
    CHECK(!OmcKitFind::Searching() && !GameSession::Owned() && cancels == 1 && claims == 1);
    searches = 0;
    search(2);
    CHECK(claims == 2);
#else
    OmcKitMenu::Search("unranked");
#endif
  }
  ready = true;
  for (int round : {1, 2})
  {
    CHECK(searches == round && releases == round - 1 && ready);
    auto* peer = Peer();
    OmcKitFind::Poll();
    CHECK(!ready && State() == DriverState::Meeting && profile->MenuReady(g));
    Gprb::Session::local = {.ready = true, .char_kind = uint8_t(round + 1), .stage_pick = 1, .game = 1};
    for (int i = 0; !PPOM::Lobby().setup_ready; ++i)
    {
      CHECK(i < 2000 && InMatch());
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      omc_drv_frame(peer, nullptr);
      FrameBoundary();
      if (round == 1 && !GameSession::Owned() && State() == DriverState::Choosing)
      {
        if (lost)
          OmcKitFind::Poll();
        else
          CHECK(GameSession::Claim());
      }
    }
    if (lost)
    {
      CHECK(takes == 1 && !waiting && !OmcKitPool::Pending(final_wait));
      CHECK(netplay_log.find("Example#123") == std::string::npos && netplay_log.find("Account A") == std::string::npos);
      if (account_search)
      {
        CHECK(netplay_log.find("NETPLAY shared search: notHere") != std::string::npos);
        CHECK(netplay_log.find("NETPLAY shared request route=account player_name=no") != std::string::npos);
        CHECK(netplay_log.find("NETPLAY shared handoff route=account player_name=no") != std::string::npos);
        CHECK((netplay_log.find("NETPLAY shared handoff route=account player_name=yes") != std::string::npos) ==
              (round == 2));
      }
      else
      {
        CHECK(netplay_log.find("NETPLAY shared request route=guest player_name=yes") != std::string::npos);
        CHECK(netplay_log.find("NETPLAY shared handoff route=guest player_name=yes") != std::string::npos);
      }
    }
    CHECK(GameSession::Active() && PPOM::Lobby().players[0].char_kind == round + 1);
    CHECK(omc_no_pause(omc_drv_session(peer)));
#if OMC_KIT_POOL_FIRST
    Online::Client::MatchState match;
    CHECK(PPOM::MatchState(match) && match.match && match.match->players.size() == 2);
    const char* local = account_search ? (round == 1 ? "Player" : "Account A") : "Example#123";
    CHECK(match.match->players[0].display_name == local);
    CHECK(match.match->players[1].display_name == "Opponent");
    omc_peer_info info{};
    CHECK(!omc_peer(omc_drv_session(peer), &info) && !std::strcmp(info.name, local));
#endif
    ppc.gpr[4] = PPOM::Lobby().stage;
    hook(0x806DCE94);  // VS consumes this pairing's setup
    scene("scMelee");
    g.Set8(flags, 0);
    g.Set32(frame, 1);
    g.Set32(frame + 8, 0x3f800000);  // normal frame delta
    g.Set32(frame + 0x10, 2);
    for (int i = 0; ; ++i)
    {
      CHECK(i < 2000 && InMatch());
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      omc_drv_frame(peer, nullptr);
      hook(0x800171B4);
      if (ppc.npc == 0x800171B8)
        break;
    }
    OmcKitFind::Poll();
    CHECK(State() == DriverState::Playing && PPOM::Lobby().in_match);
    // Both offered the bit. PPOM must still get the raw chord on the first frame and rollback.
    uint8_t inputs[2 * OMC_BPP0_PAD_BYTES]{};
    GCPadStatus chord{};
    chord.isConnected = true;
    chord.button = 0x1160;
    Pad(0, &chord);
    g.Set32(0x80584084, 2);
    CHECK(profile->PreviewPads(g, inputs, sizeof inputs));
    for (bool rollback : {false, true})
    {
      profile->SetInputs(g, OMC_BPP0_START_FRAME, inputs, rollback);
      CHECK(g.U32(0x805BAD00) == 0x1160 && g.U32(0x80584084) == 2 && !g.U8(flags));
    }
    chord.button = 0;
    Pad(0, &chord);
    g.Set32(0x80584084, 0);
    uint8_t pad[OMC_BPP0_PAD_BYTES]{};
    for (uint32_t f = OMC_BPP0_START_FRAME; f < OMC_BPP0_START_FRAME + 40; ++f)
    {
      g.Set32(frame, f - 1);
      omc_drv_frame(peer, pad);
      FrameBoundary();
      CHECK(step == f && begins == round && ends == round - 1);
      if (test_end && f == 157)
      {
        // The last boundary pumps ACKs and shuts down without another guest frame.
        // Keep driving the peer independently while the kit waits for agreement.
        g.Set32(frame, f);
        std::thread remote([&] {
          omc_drv_status status{};
          do
          {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            omc_drv_frame(peer, pad);
            omc_drv_get_status(peer, &status);
          } while (!status.over);
          CHECK(!std::strcmp(status.over, "Match over") && status.stats.checks_equal == 2);
          // Report the checked agreement before free waits on the peer's
          // evidence writer. The kit exits the whole process after its own drain.
          std::fprintf(stderr, "peer agreed at 157\n");
          omc_drv_free(peer);
        });
        FrameBoundary();
        remote.join();
        CHECK(false);  // the kit must exit 0
      }
    }
    omc_drv_status st{};
    omc_drv_get_status(peer, &st);
    CHECK(st.stats.checks_equal >= 2 && !st.over);
    std::fprintf(stderr, "round %d: %u equal checkpoints\n", round, st.stats.checks_equal);
    if (they_quit || we_quit)
    {
      uint8_t held[OMC_BPP0_PAD_BYTES]{};
      held[2] = 0x11, held[3] = 0x60;  // L+R+A+Start
      chord.button = we_quit ? 0x1160 : 0;
      Pad(0, &chord);
      for (int i = 0; InMatch(); ++i)
      {
        CHECK(i < 120);
        g.Set32(frame, step);
        omc_drv_frame(peer, they_quit ? held : pad);
        if (i == 20 && quit == "--they-quit-first")
          omc_drv_leave(peer);  // before our game ran its own quit
        else if (i == 20)
          g.Set8(flags, 0x30);  // the game's own quit, once both sides ran the buttons
        if (i == 20 && quit == "--they-quit-cancel")
          GameSession::Release();
        FrameBoundary();
      }
      chord.button = 0;
      Pad(0, &chord);
      const auto over = detail::MatchEnd();
      std::fprintf(stderr, "%s: \"%s\" (%s), searches again: %d\n", argv[1], over.outcome.text.c_str(),
                   over.outcome.reason.c_str(), over.ResumeQueue());
      CHECK(over.outcome.reason == (quit == "--they-quit-first" ? "quit" : "ended"));
      CHECK(over.outcome.text == (we_quit ? "You left the match" : "The other player left the match"));
      const bool again = they_quit && quit != "--they-quit-cancel";
      CHECK(detail::PendingResume() == again && GameSession::Owned() == (quit != "--they-quit-cancel"));
      if (we_quit)
        CHECK(GameSession::Read()->driver == DriverState::Over);  // the game shows the end, then lets go
      if (again)  // the game already ended on their quit when it closed first: no DISCONNECTED over it
        CHECK(PPOM::Lobby().disconnected == (quit == "--they-quit-first"));
      ready = true;
      for (int i = 0; i < 20; ++i)
        FrameBoundary(), OmcKitFind::Poll();
      CHECK(ready && searches == 1 && !OmcKitFind::Searching());  // the old stage is still up
      scene("scSelctCharacter");
      ready = false;
      for (int i = 0; i < 20; ++i)
        FrameBoundary(), OmcKitFind::Poll();
      CHECK(OmcKitFind::Searching() == again && searches == 1 + again);
      if (again)
      {
        // The game keeps its claim, so it starts no search of its own beside the kit's.
        CHECK(GameSession::Owned() && !GameSession::Claim() && releases == 1);
        CHECK(GameSession::Read()->phase == OmcKitMenu::Phase::Searching);
        CHECK(OSD::last == "The other player left the match. Searching again...");
      }
      omc_drv_free(peer);
      return 0;
    }
    if (round == 2)
    {
      Leave();
      FrameBoundary();
      OmcKitFind::Poll();
      CHECK(searches == 2 && !detail::PendingResume());
      omc_drv_free(peer);
      break;
    }
    // Suspend the peer. The real silence timer must void the match without a LEAVE.
    CHECK(!notices);
    silent = Timer::now();
    for (int i = 0; InMatch(); ++i)
    {
      CHECK(i < 12);
      g.Set32(frame, step);
      FrameBoundary();
    }
    const auto elapsed = [](Timer::time_point at) {
      return std::chrono::duration_cast<std::chrono::milliseconds>(at - silent).count();
    };
    std::fprintf(stderr, "notices=%d first=%lldms end=%lldms\n", notices,
                 notices ? static_cast<long long>(elapsed(first_notice)) : -1LL,
                 static_cast<long long>(elapsed(Timer::now())));
    CHECK(notices > 1);
    CHECK(first_notice - silent >= std::chrono::seconds(1));
    CHECK(first_notice - silent < std::chrono::seconds(2));
    CHECK(Timer::now() - silent >= std::chrono::milliseconds(6500));
    CHECK(detail::PendingResume() && detail::MatchEnd().outcome.reason == "timeout");
    CHECK(ends == 1 && system.determinism == std::vector<bool>({true, false}));
    CHECK(!GameSession::Active() && GameSession::Owned() && PPOM::Lobby().disconnected);
    ready = true;  // next() must not consume this until the previous stage is gone
    for (int i = 0; i < 150; ++i)
    {
      OmcKitFind::Poll();
      FrameBoundary();
      CHECK(ready && searches == 1 && ends == 1 && !OwnsPacing());
    }
    CHECK((g.U8(flags) & 0x70) == 0x70);
    omc_drv_free(peer);
    scene("scSelctCharacter");  // the guest consumes quit/stop and changes scene
    FrameBoundary();
    CHECK(!PPOM::Lobby().disconnected && GameSession::Read()->phase == OmcKitMenu::Phase::Searching);
    OmcKitFind::Poll();
    CHECK(OmcKitFind::Searching() && releases == 1 && searches == 2);
    std::lock_guard lock(guard);
    for (auto& in : packets)
      in.clear();
  }
  Detach();
  CHECK(ends == 2 && system.determinism == std::vector<bool>({true, false, true, false}));
}
