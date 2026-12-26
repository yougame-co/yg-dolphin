// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// BoProto: Orca's own engine speaking Brawl Online 0.2.49's wire protocol (online backend Bo).
// Orca runs the rollback, the session and the pacing; this namespace only speaks her protocol.
// Her core (Externals/BrawlOnlineCore) is a reference or a message library here, never the
// thing that runs rollback. Plan: the project plan/PLAN-orca-speaks-bo.md.
//
// Module ownership (one helper each; touch only your own files plus additive lines in CMake):
//   Wire.*, Mm.*             transport framing, GekkoNet messages, matchmaking client (codec)
//   Control.*, SetupHash.*   session control protocol: st, lock-in, setup, seed, barrier,
//                            countdown, leave, desync, rematch (session)
//   Scheduler.*, Pads.*,     Orca's rollback driven by her protocol: loop-top pads and her
//   Checksum.*, TimeSync.*   normalisation, frame numbering, CRC, time sync, backend glue (sched)
// Shared types live here only. Change this file only by agreement (the project integrates).

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace Orca::BoProto
{
// Her constants (a038bcc2). Pinned: a stock peer relies on each.
constexpr std::uint32_t NETCODE_VERSION = 2;          // core/include/BrawlOnline/Engine.h:56-61
constexpr std::uint8_t COUNTDOWN_INPUT_VERSION = 2;    // hashed into the barrier's SetupHash
constexpr int START_GAME_FRAME = 120;                  // GekkoNet frame 0 == game frame 120
constexpr int PREDICTION_WINDOW = 7;                   // MAX_ROLLBACK_FRAMES
constexpr int END_TAIL_FRAMES = 19;                    // 7 + 12 after game set or quit
constexpr std::size_t PAD_BYTES = 0x40;                // one gfPadStatus, guest big-endian
constexpr std::uint32_t LOOP_TOP = 0x800171B4;         // her frame boundary (main-loop top)
constexpr std::uint16_t DEFAULT_MM_PORT = 43113;

using Pad = std::array<std::uint8_t, PAD_BYTES>;

// A peer as matchmaking reports it (sec12 §2): where to send, which slot it plays.
struct Peer
{
  int slot = -1;  // 0-based port
  std::string ip;
  std::uint16_t port = 0;
  std::string connect_code;
  std::string display_name;
  bool local = false;
};

// Matchmaking's result (Mm.*) handed to Control and the Scheduler.
struct MatchFound
{
  int mode = 0;  // 0 Ranked, 1 Unranked, 2 Direct, 3 Teams/room, 5 Twos
  bool is_host = false;
  int local_slot = -1;
  std::uint16_t local_udp_port = 0;  // the bound port reused for P2P (hole punch)
  std::vector<Peer> peers;           // every player, the local one included
  std::string match_id;
};

// What Control decided for one game (sec3567 §3), given to the Scheduler at the barrier.
struct GameStart
{
  std::uint32_t session_seed = 0;
  std::uint32_t match_index = 0;
  std::array<std::uint32_t, 3> rng_words{};  // seed_seq{seed, match_index, 0x50502b31}
  std::uint64_t setup_hash = 0;              // XXH3-64 barrier value both sides compared
  int input_delay = 2;                       // this machine's own; never exchanged
  std::vector<std::uint8_t> sync_block;      // the host's block the joiner applies
};

// One game's end as both machines must agree on it.
struct GameEnd
{
  int end_frame = -1;  // GekkoNet frame
  int winner_slot = -1;
  bool desync = false;
  bool peer_left = false;
};
}  // namespace Orca::BoProto
