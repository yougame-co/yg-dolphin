// BO's PPOM variant of brawl-pplus@0. Included by BrawlPPlus.cpp only in a BO build.
// The game's GameBridge keeps reading LOCAL and writing SESSION. No second network session.
// Copyright 2026 Dolphin Emulator Project, YouGame
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "BrawlOnline/Rollback/GameplaySession.h"
#include "OmcKitSession.h"

namespace OmcKit
{
class BrawlOnline final : public BrawlPPlus
{
public:
  BrawlOnline() { game_owned = true; }

  size_t Picks(uint8_t* out, size_t cap) override
  {
    // Unranked locks game one as it searches. Never commit an old, partial or
    // pending-stage lock. The fork exposes it only once this pairing won.
#ifdef OMC_KIT_GAME_SESSION
    if (!GameSession::Active())
      return 0;
#endif
    const auto lock = Gprb::Session::GetLocalLock();
    if (!lock.ready || lock.game != 1 || !ValidCharacter(lock.char_kind) ||
        (lock.stage_pick != NO_STAGE && !ValidStage(lock.stage_pick)))
      return 0;

    picked_ = {};
    picked_.ready = true;
    picked_.character = lock.char_kind;
    picked_.stage = lock.stage_pick;
    if (lock.costume & Gprb::PeerData::COSTUME_ALT_Z)
      picked_.costume = ALT_Z;
    else if (lock.costume & Gprb::PeerData::COSTUME_ALT_R)
      picked_.costume = ALT_R;
    else if (const auto files = CostumeFiles(*guest, lock.char_kind); lock.costume < files.size())
      picked_.costume = files[lock.costume];
    if (lock.port_values[0] & 1)  // PPOM PV_TAG, PV_LAYOUT
      std::copy_n(lock.port_values.begin() + 12, picked_.layout.size(), picked_.layout.begin());
    pad_port_ = lock.local_pad < 4 ? lock.local_pad : 0;
    return BrawlPPlus::Picks(out, cap);
  }

  int Load(const uint8_t* bytes, size_t len) override
  {
    // Multi-port local playback retains the ordinary replay path.
    const auto local = kit->LocalPorts();
    if (local != 1 && local != 2)
      return local == 3 && !picked_.ready ? BrawlPPlus::Load(bytes, len) : 1;
    if (!picked_.ready || BrawlPPlus::Load(bytes, len) || PlayedPorts(*next_) != 3)
      return 1;

    Gprb::Session::Lobby lobby{};
    lobby.active = lobby.connected = lobby.setup_ready = lobby.remote_ready = true;
    lobby.local_port = local == 1 ? 0 : 1;
    lobby.num_players = 2;
    lobby.game = 1;
    lobby.stage = static_cast<u16>(StageKind(*next_));
    for (size_t i = 0; i < 2; ++i)
    {
      const auto& port = next_->ports[i];
      auto& player = lobby.players[i];
      player.present = true;
      player.char_kind = port.character;
      player.costume = port.costume == ALT_Z ? Gprb::PeerData::COSTUME_ALT_Z :
                       port.costume == ALT_R ? Gprb::PeerData::COSTUME_ALT_R :
                                               CostumePlace(*guest, port.character, port.costume);
      if (!std::equal(DEFAULT_LAYOUT.begin(), DEFAULT_LAYOUT.end(), next_->pad_layout[i]))
      {
        player.port_values[0] = 1;
        std::copy_n(next_->pad_layout[i], DEFAULT_LAYOUT.size(), player.port_values.begin() + 12);
      }
    }
    menu_setup = std::move(lobby);
    return 0;
  }
};
}  // namespace OmcKit
