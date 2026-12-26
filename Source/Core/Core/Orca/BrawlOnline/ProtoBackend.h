// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "BrawlOnline/Rollback/GameplaySession.h"
#include "Core/Orca/BoProto/Scheduler.h"

namespace Gprb::Session
{
// Access the core callbacks registered by Ranked and GameSetup (orca-ProtoSession.patch).
void ReportBoGame(const GameResult& result);
StageDecision DecideBoStage(u32 game);
picojson::object BoLocalExtra();
u32 BoDesyncLimit();
bool BoIgnoreQualityPing();
picojson::value BoRestore(int frame, const Orca::BoProto::RecoveryFrame* record,
                         const Restore& previous, u8 ports);
std::optional<Restore> ReadBoRestore(const picojson::value& value);
}  // namespace Gprb::Session

namespace Orca::BoProto
{
struct PortFinish;
}

namespace Orca::BoProto::Backend
{
Gprb::Session::LinkRoundTrip GetLinkRoundTrip();
bool PeerAnswered();
std::optional<Gprb::Session::LockIn> GetPlayerLock(int port);
picojson::object GetPlayerExtra(int port);
void FinishGame(const Outcome& outcome, const Checksum& final, int winner, u8 quit_by, bool runback,
                const PortFinish* finish);
// The game bridge keeps writing PPOnline.rel's LOCAL and SESSION records. Its
// network callbacks use these instead of the gameplay driver in Bo mode.
void Register();
// CPU thread, once the game hooks have released their transport reference.
void Leave(std::string_view reason = {});
void Shutdown();
// The Bo session's lobby, as the core's own gameplay session reports one: on the CPU thread the
// live one, on any other thread (the core's Rooms thread) the CPU thread's last view with the
// match flag current. Without the bo backend, the core's own.
Gprb::Session::Lobby GetLobby();
// True only with the bo backend while its session is active (any thread).
bool Active();
bool EnterBarrier();
std::optional<Gprb::Session::TwosEnd> TakeTwosEnd();
void TwosMatchOff(const std::string& match_id);
// The game socket's sends since the match started (any thread): packets sent, sends that failed
// and the last failure's OS error (errno, or WSAGetLastError on Windows; 0 none), and where they go.
struct SendStats
{
  std::uint64_t sent = 0, errors = 0;
  int last_error = 0;
  std::string targets;
};
SendStats GetSendStats();
// Tests only: the view other threads see (nullopt: no Bo session).
void SetSeenLobbyForTests(std::optional<Gprb::Session::Lobby> lobby);
// Tests only: this match's session, set up but without a transport, as the CPU thread's own and
// published (nullopt: none).
void SetActiveForTests(const std::optional<MatchFound>& match);
void SetLocalLock(const Gprb::Session::LockIn& lock);
void SetLocalSssCursor(const Gprb::Session::SssCursor& cursor);

// Alternate handoff for modes supporting the standalone worker. Call after ConnectPeers.
// The CPU thread takes exclusive ownership of the punched socket on the next loop top.
bool Attach(std::unique_ptr<Mm::Client> client, MatchFound match, ControlOptions options);
void Detach();
}  // namespace Orca::BoProto::Backend
