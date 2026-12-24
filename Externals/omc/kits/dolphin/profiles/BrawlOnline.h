// BO's PPOM variant of brawl-pplus@0. Included by BrawlPPlus.cpp only in a BO build.
// The game's GameBridge keeps reading LOCAL and writing SESSION. No second network session.
// Copyright 2026 Dolphin Emulator Project, YouGame
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "BrawlOnline/Online/OnlineClient.h"
#include "BrawlOnline/Online/User.h"
#include "BrawlOnline/Rollback/GameplaySession.h"
#include "OmcKitSession.h"

namespace OmcKit
{
class BrawlOnline final : public BrawlPPlus
{
public:
  std::string GuestName(std::string& account) const override
  {
    account = "Brawl Online";
    const auto& user = Online::Client::GetUser();
    return user.IsLoggedIn() ? user.GetUserInfo().display_name : std::string{};
  }

  BrawlOnline()
  {
    game_owned = true;
    kit_private_setup = true;
    replay_main_button_ = ReplayMainButton;
  }

  // PPOnline redirects boot to ONLINE with With Friends selected. Repeated A
  // opens the Direct keypad. Follow the fork's test_offline_versus_results.py
  // instead: Back, Up to Group, Group, Brawl. The normal VS setup follows.
  static u16 ReplayMainButton(u32 frame)
  {
    constexpr u16 up = 0x0008;
    constexpr std::array<u16, 4> buttons{PAD_BUTTON_B, up, PAD_BUTTON_A, PAD_BUTTON_A};
    constexpr u32 ready = 120, interval = 68, hold = 4;
    if (frame < ready)
      return 0;
    const u32 elapsed = frame - ready;
    const u32 step = elapsed / interval;
    return step < buttons.size() && elapsed % interval < hold ? buttons[step] : 0;
  }

  size_t Picks(uint8_t* out, size_t cap) override
  {
    if (!GameOwnsSetup())
      return BrawlPPlus::Picks(out, cap);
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
    if (!GameOwnsSetup())
      return BrawlPPlus::Load(bytes, len);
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
