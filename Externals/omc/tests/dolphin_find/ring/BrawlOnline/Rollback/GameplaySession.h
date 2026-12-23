// PPOM fields the kit consumes from BO 0.2.57.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <cstdint>

namespace Gprb::PeerData
{
constexpr uint32_t COSTUME_ALT_Z = 0x40, COSTUME_ALT_R = 0x80;
}
namespace Gprb::Session
{
struct LockIn
{
  bool ready = false;
  uint8_t char_kind = 0xff, costume = 0, local_pad = 0xff;
  uint16_t stage_pick = 0xffff;
  uint32_t game = 0;
  std::array<uint8_t, 60> port_values{};
};
inline LockIn local;
inline LockIn GetLocalLock() { return local; }
struct Lobby
{
  bool active{}, connected{}, setup_ready{}, remote_ready{}, in_match{}, disconnected{};
  int local_port{}, num_players{};
  uint32_t game{};
  uint16_t stage{};
  struct Player
  {
    bool present{};
    uint8_t char_kind{}, costume{};
    std::array<uint8_t, 60> port_values{};
  };
  std::array<Player, 4> players{};
};
inline Lobby GetLobby() { return {.game = 42}; }
}
