// Real driver pair and guest menu callback, with in-memory links and a minimal select scene.
// SPDX-License-Identifier: GPL-2.0-or-later
#include "queue_pair.h"

int main()
{
  using namespace OmcKit;
  using namespace std::chrono_literals;
  using Clock = std::chrono::steady_clock;
  SConfig::GetInstance().game_id = "RSBE01";
  auto& system = Core::System::GetInstance();
  system.ram.resize(0x600000);
  CHECK(Attach({}));
  PatchHooks(system);
  CHECK(profile && HasDriver());
  const Guest& g = *profile->guest;
  g.Set32(0x80017508, 0x4BFFFCAC);  // Loaded
  g.Set32(0x805A0060, 0x80001000);
  g.Set32(0x80001004, 0x80002000);
  g.Set32(0x80002000, 0x80003000);
  constexpr char scene[] = "scSelctCharacter";
  g.Write(0x80003000, scene, sizeof scene);
  // Offline character select has two human players and no synthetic second seat.
  g.Set32(0x80002400, 0x80004000);
  g.Set32(0x80004044, 0x80005000);
  g.Set32(0x80004048, 0x80006000);
  profile->Boundary(g);
  for (int port : {0, 1})
  {
    GCPadStatus pad{};
    pad.isConnected = true;
    pad.button = 0x100 << port;
    CHECK(!Pad(port, &pad) && pad.button == (0x100 << port));
  }
  OmcKitMenu::Search("unranked");
  for (std::string_view scenario : {"meeting", "select", "silence"})
  {
    const int before = searches;
    omc_drv_config c{};
    c.size = sizeof c;
    profile->Configure(&c);
    omc_drv_host h{};
    h.size = sizeof h;
    h.load = [](void*, const uint8_t*, size_t) { return 1; };
    h.hash = [](void*) { return uint64_t(0); };
    h.over = [](void*, uint32_t, omc_result*) { return 0; };
    auto* peer = omc_drv_new(&c, &h, nullptr);
    const auto link = Link(1);
    const auto ticket = Ticket(1);
    CHECK(peer && !omc_drv_link(peer, &link) && !omc_drv_ticket(peer, ticket.data(), ticket.size()));
    ready = true;
    OmcKitFind::Poll();
    CHECK(State() == DriverState::Meeting && OmcKitMenu::State().phase == OmcKitMenu::Phase::Connected);
    if (scenario != "meeting")
    {
      const auto deadline = Clock::now() + 2s;
      while (State() == DriverState::Meeting && Clock::now() < deadline)
      {
        omc_drv_frame(peer, nullptr);
        FrameBoundary();
        std::this_thread::sleep_for(1ms);
      }
      CHECK(State() == DriverState::Choosing);
      FrameBoundary();  // the game has seen the connected seat at select
    }
    const auto quit = Clock::now();
    // A crashed peer sends nothing. Let the real seven-second silence timer expire.
    const auto deadline = quit + (scenario == "silence" ? 10s : 2s);
    if (scenario != "silence")
      omc_drv_leave(peer);
    while (!OmcKitFind::Searching() && Clock::now() < deadline)
    {
      FrameBoundary();
      if (State() == DriverState::Over)
        CHECK(OmcKitMenu::State().phase == OmcKitMenu::Phase::Searching);
      OmcKitFind::Poll();
      if (!OmcKitFind::Searching())
        std::this_thread::sleep_for(1ms);
    }
    FrameBoundary();  // deliver Ended even if the UI already released the link
    std::fprintf(stderr, "%s: %lld ms, searches=%d, releases=%d, driver=%d, reason=%s\n",
                 scenario.data(),
                 static_cast<long long>((Clock::now() - quit) / 1ms), searches, releases,
                 int(State()), OmcKitFind::LastResult().reason.c_str());
    CHECK(Clock::now() < deadline && searches == before + 1);
    CHECK(OmcKitFind::LastResult().result == OmcKitFind::OMC_PEER_LEFT);
    CHECK(OSD::last == "The other player left. Searching again...");
    CHECK(OmcKitMenu::State().phase == OmcKitMenu::Phase::Searching);
    omc_drv_free(peer);  // joining the remote evidence writer is outside the guest's deadline
    for (int i = 0; i < 120; ++i)
    {
      GCPadStatus pad{};
      FrameBoundary();
      CHECK(!Pad(0, &pad));  // no automatic Back to the main menu
    }
    OmcKitFind::Poll();
    CHECK(searches == before + 1 && searches == releases + 1);
    std::lock_guard lock(guard);
    for (auto& inbox : packets)
      inbox.clear();
  }
  OmcKitMenu::Stop();
  CHECK(!OmcKitFind::Searching());
  Detach();
}
