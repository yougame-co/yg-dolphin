// SPDX-License-Identifier: MIT OR Apache-2.0
#include "OmcKitEvents.h"
#include "ring/check.h"
#include <string_view>

int main()
{
  const std::string_view caps = OmcKit::ClientCaps();
#if OMC_KIT_V4
  CHECK(caps == "pads controls join omc1:0");
#else
  CHECK(caps == "pads controls join");
#endif
  for (std::string_view owners : {"010", "0101", "0120", "0123"})
  {
    omc_status_v4 s{};
    auto& r = s.roster;
    r.n_ports = uint8_t(owners.size());
    for (uint8_t i = 0; i < owners.size(); ++i)
    {
      const uint8_t peer = owners[i] - '0';
      r.n_peers = std::max(r.n_peers, uint8_t(peer + 1));
      r.port_mask[peer] |= 1 << i;
    }
    for (s.local_peer = 0; s.local_peer < r.n_peers; ++s.local_peer)
    {
      OmcKit::GroupStatus snapshot;
      snapshot.Update(s);
      s.state = "loading";
      std::any setup = 42;
      OmcKit::detail::GroupNote(s, "Players", &setup);
      const auto& menu = OmcKit::detail::game;
      CHECK(menu.group.local == s.local_peer && menu.group.roster.n_ports == owners.size());
      CHECK(menu.driver == OmcKit::DriverState::Loading && std::any_cast<int>(menu.setup) == 42);
      s.state = "playing";
      OmcKit::detail::GroupNote(s, "Players", nullptr);
      CHECK(menu.driver == OmcKit::DriverState::Playing && menu.host == !s.local_peer);
      CHECK(snapshot.RemotePorts() == (((1 << owners.size()) - 1) ^ r.port_mask[s.local_peer]));
      OmcKit::detail::PeerPicks picks;
      omc_event_v4 e{};
      uint8_t byte;
      e.data = &byte;
      e.len = 1;
      for (uint8_t peer = 0; peer < r.n_peers; ++peer)
      {
        e.type = OMC_PROPOSAL;
        byte = e.peer_id = peer;
        picks.Receive(e);
        byte = 99;
        e.type = OMC_SELECT;
        picks.Receive(e);
      }
      for (uint8_t peer = 0; peer < r.n_peers; ++peer)
      {
        bool final = false;
        CHECK(picks.Read(peer, &byte, 1, &final) == 1 && final && byte == peer);
      }
    }
  }
}
