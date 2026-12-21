// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "BrawlOnline/Rollback/GameplaySession.h"
#include "Core/Orca/BoProto/Scheduler.h"

namespace Orca::BoProto::Backend
{
// The game bridge keeps writing PPOnline.rel's LOCAL and SESSION records. Its
// network callbacks use these instead of the gameplay driver in Bo mode.
void Register();
// CPU thread, once the game hooks have released their transport reference.
void Leave(std::string_view reason = {});
void Shutdown();
Gprb::Session::Lobby GetLobby();
void SetLocalLock(const Gprb::Session::LockIn& lock);
void SetLocalSssCursor(const Gprb::Session::SssCursor& cursor);

// Alternate handoff for the standalone ticket worker. Call after ConnectPeers.
// The CPU thread takes exclusive ownership of the punched socket on the next loop top.
bool Attach(std::unique_ptr<Mm::Client> client, MatchFound match, ControlOptions options);
void Detach();
}  // namespace Orca::BoProto::Backend
