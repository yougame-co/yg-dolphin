// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// "Play by Join Code", over the game: host a match or type the code of one, or find an opponent through
// YouGame. While it is open it has the keyboard and the pads (UX/TextEntry.h). It only shows and asks;
// Live.cpp does the rest.

#pragma once

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/Omc/OnlineModes.h"

namespace Omc
{
class Peers;
}

namespace Omc::JoinPanel
{
enum class Choice
{
  None,
  Fighter,  // Open the local Versus select. Only START there can request a search.
  Find,
  Host,
  Join,
  SignOut,
  Cancel,   // no longer waiting for the other player
  Offline,  // closed
  Open,     // Reopen
  Retry,    // Try again: the friend's room the match failed in (AskRetry)
  Leave,    // leave this opponent and return to the game offline
  Lobby,    // Leave: the room (AskLobby, WaitLobby), back to where it was opened: this menu or the app's page
};
struct Answer
{
  Choice choice = Choice::None;
  std::string code;  // Join
  bool from_game = false;  // PLAY ONLINE: Cancel returns to character select.
  OnlineMode mode = OnlineMode::Unranked;
  bool over = false;  // Offline on AskOver's page: Back to the ONLINE menu.

  // After leaving the room or cancelling a search, resume the game with the panel closed.
  bool ClosesAfterLeave() const
  {
    return choice == Choice::Leave || (choice == Choice::Cancel && from_game);
  }
};

// The reminder after closing the panel is only useful on the game's offline menus.
bool CanShowHint(bool online, std::string_view scene, std::string_view sequence,
                 bool game_entry = false);

// Any thread.
// One press does one thing: an A, B, Enter or Escape still down when a page of this panel is replaced
// by another counts for nothing there until it is let go (TextEntry::Event::spent).
// With an opponent, offer Leave and open on Keep playing so a stray A or Enter can't leave.
// With a `message` the page opened by itself: A and Enter count only after its first second, the
// pad's only once that pad let go of every button. Its stick, D-pad and B wait that second out too,
// and a stick held on must come back to the centre first. Space is Enter too, but on every page only
// after its first second and never while held: it is also the app's key for A.
void Ask(std::string message = {}, std::string close = "Play offline", bool connected = false);
// After a match of an app-started game: Ask, with Back to the ONLINE menu as the other item.
void AskOver(std::string message);
// A match in a friend's room failed to start: Ask, opening on Try again, so a confirm press stays
// with the friend rather than going into public matchmaking.
void AskRetry(std::string message);
// After a match in a friend's lobby (the app's): Back to lobby where Find a match would be, so the
// player isn't sent into public matchmaking while the lobby is still open, and Close (not Play
// offline) as the other item.
void AskLobby(std::string message = {}, std::string close = "Close", bool connected = false);
// Waiting for the other player. `code`: what they type to join; `status` is shown when it is empty.
// `pad_to_game`: no match session is open (searching, waiting for the friend), so the panel leaves
// the pads to the game (TextEntry::SetPadToGame): the player can answer the game's own questions
// under it, a first start's save file. Its lone Cancel takes pad presses and Enter only once the
// panel keeps the pads, and only after its first second. Never over a session.
void Wait(std::string code, std::string status = "Connecting...", bool pad_to_game = false);
struct Seat
{
  u8 port, colour;
  bool local, ready;
  std::string name{};
};
std::vector<Seat> Seats(const Peers& peers, u8 ready_mask,
                        std::span<const std::string> names = {});
void TeamLineup(const Peers* peers, std::span<const std::string> names = {});
// Keep all pads in the game through boot and selection until this machine is READY.
void WaitRoster(const Peers& peers, u8 ready_mask, bool doubles = false);
void TeamPort(const Peers* lineup, std::string stage = {});
// The search press and the lock after pairing are two different actions.
constexpr std::string_view SearchHint(OnlineMode mode)
{
  if (mode == OnlineMode::Ranked)
    return "RANKED   Best of 3   START to search";
  if (mode == OnlineMode::Unranked)
    return "UNRANKED   START to search";
  return {};
}
void ShowSearchHint(bool active, OnlineMode mode = OnlineMode::Unranked);
// An ordinary search takes the pads after boot. A roster still needs them for picks.
void ReachMenus();

// The other player left a match in the app's friend lobby, still open: wait there for the next
// friend, in the same room again (YouGame::WaitInRoom), with Leave only. Escape or the pad's B hides
// it; Enter, the pad's A or a click presses Leave (a pad press only after the panel's first second,
// and once that pad let go of every button).
void WaitLobby(std::string status);
// Back leaves the results. The finder keeps the same room until the server answers.
void ConfirmSet(std::string score);
void PendingOnline(bool visible = true);
bool FinishPending(std::string score);
void Close();
// Escape in the game's window (it never stops the game). False: this run has no panel.
bool Reopen();
// This run has a panel, closed for now: Escape and Z and Start open it (crossplay.28).
void Arm();
// The game's PLAY ONLINE button opens the mode picker while the panel is closed.
void PlayOnline();
// The app sent a tournament code: open its box as PLAY ONLINE would, without a press. It takes no
// input in its first second, nor from a key held since before. False: no code, or a page is open.
bool OfferCup();
void BackFromFighters(OnlineMode mode, std::string code = {}, std::string message = {});
void OnlineMenu(std::string message);
void CupWaiting(std::string message);
// Too late to come back to the set just left: `line` says so if the box still holds `code`. The code
// stays, since the organizer can let the match go on.
void CupTooLate(std::string_view code, std::string_view line);
// The match of the last tournament code is confirmed. Until then the box keeps that code.
void ForgetCup();
void WaitForSearch(OnlineMode mode = OnlineMode::Unranked, std::string code = {});
void EnterRoomCode(std::string message = {});
bool JoiningRoom();
// A refused private ticket returns to the menu or code field that opened it.
bool RefuseSearch(OnlineMode mode, std::string_view reason, std::string message);
// CPU thread. Capture only decisions on a ranked pairing's own screens.
void RankedScreen(bool active, bool stages);
void SetOpponent(std::string name);
void VersionNotice(std::string line);
// Shown on the search's pages for a while. False: none is open.
bool NewVersion(std::string line);
// Whether a search from the game's own menu is on screen.
bool SearchingFromMenu();
void RankedDisconnected();
// The stage screen of every other 1v1 while `them` waits for this player's stage: the seconds left.
// Said again every second; 0 hides it.
void StagePick(std::string them, u32 seconds);
// What the player chose since the last call.
Answer Take();
// A choice on the open page, without a video thread to press it on.
void ChooseForTests(Choice choice);
// The line on the open page, "" when closed.
std::string MessageForTests();
// TOURNAMENT in the ONLINE menu.
void TournamentForTests();
// What stands in the code box, "" on any other page.
std::string CodeForTests();
// The keyboard can confirm and cancel through its GameCube A and B mappings, except while typing a
// join code: then the panel tells TextEntry::SetTyping, which every controller read honours
// (UX/DialogInput.h StandardPad).
bool WantsMappedA();

// Video thread, inside an ImGui frame.
void Draw();
// Same panel with an explicit app layout, also usable without starting the matchmaking service.
void Draw(bool by_app);
}  // namespace Omc::JoinPanel
