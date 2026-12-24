// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// BO mode's "orca" session backend (ORCA_BRAWL_ONLINE builds): on the YouGame network
// (ORCA_BO_YOUGAME, BoMode.h YouGameNet()) always; otherwise only with the test switch
// ORCA_TEST_BO_ORCA_SESSION=1.
//
// The core's matchmaking hands over a connected two-player match (OnlineSession.h). This backend
// keeps its link to the other player (YgRoomLink.h PeerLink):
//   - on the YouGame network, the match's YouGame room (TakeRoom(match_id), YgNet.h), as
//     YgRoomLink: control messages chunked under the room's 16 KB cap, session packets base64,
//     within the broker's rates;
//   - otherwise the core's ENet connection (control on channel 0, reliable; session packets on 1,
//     unsequenced): the loopback tests below.
// Over that link it checks that both sides name the same Orca launcher profile, hands seat 0's save
// to seat 1, arms a fixed-seat Orca session (Rollback/LinkSession.h) and boots the profile's
// launcher again in the same window as an Orca session (Orca/Reboot.h). At the session's first
// frame each side logs its session hash (Orca::Online::CompatibilityKey) and the profile, and sends
// the hash; different hashes end the session. When the session ends, the window boots what it
// booted first; over a room, the room is left and the core's search cleaned up
// (Online::Client::Cleanup), so the next search starts fresh.
//
// Settings (the packaging sets the first names; the old test switches still work):
//   ORCA_BO_SESSION_PROFILE   (ORCA_TEST_BO_SESSION_PROFILE)  a profile name in Data/Sys/Orca
//   ORCA_BO_SESSION_LAUNCHER  (ORCA_TEST_BO_SESSION_LAUNCHER) the launcher file the profile pins
//   ORCA_BO_SESSION_SD        (ORCA_TEST_BO_SESSION_SD)       optional: the SD card image; the
//       profile reads its card next to the launcher, so this must name that file or the match is
//       refused
// The profile or the launcher empty refuses the match.
//
// ORCA_TEST_BO_SESSION_LINK="host|join <local port> <peer port>" (with the test switch) skips
// matchmaking: once BO mode is up (after ORCA_TEST_BO_SESSION_DELAY seconds, default 15), the two
// processes connect on 127.0.0.1 and hand the backend a match of their own. The host ends the
// session after ORCA_TEST_BO_SESSION_SECONDS (default 60).
//
// This header carries none of the core's headers: Orca's own files include it.

#pragma once

namespace Orca::BoMode
{
// The backend is on: the YouGame network, or the test switch (ORCA_TEST_BO_ORCA_SESSION=1).
bool OrcaLinkEnabled();
// When it is on: registers the "orca" backend's factory with the core, and (test switch only)
// starts the ORCA_TEST_BO_SESSION_LINK hand-off if it is set. Called once BO mode's settings are
// loaded.
void RegisterOrcaLink();

// A Ranked match on the YouGame network: this seat's report of the set, {"t":"finish","winner":
// <the winner's room id>} on the match's room. Rooms rates the set once both seats' reports agree.
// Once per match; false when there is no Ranked room session (or it was already reported).
// Any thread.
//
// The session calls it when the match's first game with a winner ends, as Orca's results reader
// judges it (OrcaLink.cpp, RankedResultsHook); a match that ends before one reports nothing.
bool ReportRankedResult(bool i_won);
}  // namespace Orca::BoMode
