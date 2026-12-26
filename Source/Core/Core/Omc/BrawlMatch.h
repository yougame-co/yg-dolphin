// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Starts a Brawl (Project+ 3.2.1b) match from an Open Match Contract setup record (profile
// brawl-pplus@0) and writes its pads, so that every build simulates the same match from the same
// record. The match start, the barrier and the anchored pads are ported from Brawl Online's core
// (Gprb, the gameplay session).

#pragma once

#include <array>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/Omc/Picks.h"
#include "omc/brawl_pplus0.h"

namespace Omc
{
class Guest;

using Pads = std::array<std::array<u8, OMC_BPP0_PAD_BYTES>, 4>;
// The scheduler's lists, each the names of its tasks in order.
using TaskOrder = std::vector<std::vector<std::string>>;

// The order the record's start values give ("task_order."); empty when they give none.
TaskOrder TaskOrderOf(const omc_bpp0_setup& setup);
// A complete, canonically indexed scheduler record for team admission.
bool ValidTaskOrder(const omc_bpp0_setup& setup, size_t entries);
// BO needs the lists before conversion to a record and requires identical membership.
TaskOrder ReadTaskOrder(const Guest& g);
bool ApplyTaskOrder(const Guest& g, const TaskOrder& order);
void PinNetworkSubstage(const Guest& g, u32 seed, bool file_load);

u32 StageKind(const omc_bpp0_setup& setup);
// A start value: the match hands the GPU its commands at every frame's end (profile section 3a), as
// every live match does. Older records don't.
inline constexpr const char* FEEDS_GPU = "frame_end_present";
bool FeedsGpuEveryFrame(const omc_bpp0_setup& setup);
// Bit n: port n plays.
u32 PlayedPorts(const omc_bpp0_setup& setup);

// What the Versus setup reads (the select screen's players, rules, Code Menu...): call where the
// game enters it (VS_SETUP), with StageKind as its r4.
inline constexpr u32 VS_SETUP = 0x806DCE94;
// Keep the local cosmetics until the match and its results have finished.
struct CostumeTable
{
  u32 address;
  std::vector<u8> original;
  std::vector<u8> agreed;
};
using CostumeTables = std::vector<CostumeTable>;
bool CanLoadTeamCostumes(const Guest& g, const omc_bpp0_setup& setup);
void RestoreCostumes(const Guest& g, CostumeTables& tables);
bool WriteMatchSetup(const Guest& g, const omc_bpp0_setup& setup, CostumeTables* saved = nullptr);
// The select screen's players, which that replaces and the next select screen starts from.
inline constexpr u32 PLAYER_SIZE = 0x5C;
using SelectedPlayers = std::array<u8, 4 * PLAYER_SIZE>;
SelectedPlayers ReadSelectedPlayers(const Guest& g);
// After results, before the next select. The old team select can persist across rooms.
void ResetRoomSelection(const Guest& g, unsigned players);
void WriteSelectedPlayers(const Guest& g, const SelectedPlayers& players);
// Local singles menus only. A native tag number is meaningful on this machine alone.
// Neither the saved tag table nor the match setup is a source or destination.
class SinglesCards
{
public:
  // Once as the main menu requests a fresh fighter screen, before it draws the plates.
  void Prepare(const Guest& g, u8 own);
  bool HasSeat() const { return m_port.has_value(); }
  // After a game with friends at this computer this player's card is P1's again.
  void BackToP1()
  {
    if (m_port)
      m_port = 0;
  }
  // A port joining the live select can clear its own tag. Apply once, then leave it editable.
  void Frame(const Guest& g);

private:
  static constexpr u8 NONE = 120;
  std::optional<u8> m_port;
  u8 m_tag = NONE;
  bool m_joining = false;
};

// Every seat of an online match is a player's, whatever the select's plates said. Before a match's
// setup: the records it finds come back after the match (Match::RestoreOwnSettings), and with them
// a CPU. `ports`: the match's, as bits (bit n: port n).
void SeatPlayers(const Guest& g, u8 ports = 0b0011);
// Before a group's first select, on the way there. A CPU still seated from an offline game would
// begin as one. P1's is this player's own card with its plate turned round, so its fighter stays.
// The others were opponents: those cards start empty.
void ClearCpuSeats(const Guest& g, u8 ports);
// Before an online select: friends who played at this computer (P2 to P4) leave no card behind.
void ClearFriendSeats(const Guest& g);

// Host memory only. These values belong to the pairing, which can outlive
// a single match and its results. Never save the agreed values as our own.
struct OwnMatchMenu
{
  std::array<PadLayout, 4> layouts{};
  u8 runback = 0, skip = 0;
  std::map<u32, std::pair<std::string, u32>> lines;
};
std::optional<OwnMatchMenu> ReadOwnMatchMenu(const Guest& g, const omc_bpp0_setup& setup);
void WriteOwnMatchMenu(const Guest& g, const OwnMatchMenu& own);

// The player's own rules (gmSetRule with its special rows, item frequency, hazards), which an
// online match's setup writes over: kept before it and put back after, as the picks are.
struct OwnRules
{
  std::array<u8, 0x20> rule{};
  u8 items = 0;
  std::optional<u8> screen;
  u8 hazards_off = 0;  // the stage select's flag: 1 off
};
std::optional<OwnRules> ReadOwnRules(const Guest& g, bool capture_screen = false);
void WriteOwnRules(const Guest& g, const OwnRules& rules);

// Before the match scene loads anything: what the Versus setup made, as recorded, and the seeds.
bool WriteMatchStart(const Guest& g, const omc_bpp0_setup& setup, bool start_memory = false,
                     omc_bpp0_seed_phase phase = OMC_BPP0_LOOP_START);
// Repeat at the barrier, after scMelee has loaded its own tag controls.
bool WritePadLayouts(const Guest& g, const omc_bpp0_setup& setup);
// At the stage's construction, after WriteMatchStart.
bool SeedMatch(const Guest& g, const omc_bpp0_setup& setup, bool start_memory,
               omc_bpp0_seed_phase phase);
// Project+'s random substage, before its hook at the stage file's load or after it.
void PinSubstage(const Guest& g, const omc_bpp0_setup& setup, bool file_load);

// Who plays `port` on the select screen: character, costume and state.
omc_bpp0_port SelectedPlayer(const Guest& g, u32 port);
// Read the local panel while choosing, then the player record it left behind at lock-in.
PadLayout SelectedLayout(const Guest& g, u32 port, bool supported);
// Available files in the character select's order, without the R/Z alternates.
std::vector<u8> CostumeFiles(const Guest& g, u8 character);
// A character's costumes go by file number (FitX<NN>.pac). This one, or the character's first when
// this game has no such file: the game waits for a missing file forever.
u8 LoadableCostume(const Guest& g, u8 character, u8 costume);
// Another one of the character's costumes.
u8 OtherCostume(const Guest& g, u8 character, u8 costume);
// A costume's place in the character's list, which the character screen, the portraits and the stock
// icons go by (0 when the list has no such file), and the file at a place.
u8 CostumePlace(const Guest& g, u8 character, u8 costume);
u8 CostumeFile(const Guest& g, u8 character, u8 place);

// The character select names a character by its square (Project+'s character select slot), the match
// by the character's own id. Either way, from the game's own table.
std::optional<u8> SlotCharacter(const Guest& g, u32 slot);
std::optional<u32> CharacterSlot(const Guest& g, u8 character);

// Port `port`'s panel on the character select (muSelCharPlayerArea). Not readable elsewhere.
struct SelectPanel
{
  bool readable = false;
  u32 kind = 0;          // 0 nobody, 1 a human, 2 a CPU
  u32 character = 0x28;  // the square under the hand while it holds the token, else the token's
  u32 costume = 0;       // its place in the character's list
  bool in_hand = false;  // the token is in the hand
  bool flying = false;   // the token is flying to the hand
  bool hand = false;     // the hand could be read
  u32 hand_target = 0;   // what the hand is over: 7 the grid, holding the token
  float hand_x = 0, hand_y = 0;
  u32 hand_button = 0;     // over a button: which
  int hand_panel = -1;     // over a panel's button: whose (0-3)
  bool name_list = false;  // the panel's list of name tags is open
};
SelectPanel ReadSelectPanel(const Guest& g, u32 port);
// The stage select's stage, which the Versus setup plays when its r4 is 0.
u32 SelectedStage(const Guest& g);

// The running scene, when it is the one named.
std::optional<u32> CurrentScene(const Guest& g, std::string_view name);
// On the character select an Online -> Casual pick opened (sqVsMelee keeping pick 30, or Brawl
// Online's 32): Orca's online rules hide the second panel there and keep its A off the join button,
// so the second seat (SecondSeat.h) can never join and Start never leaves a one-player select. It
// becomes the plain versus select, as the main menu's Brawl opens: the pick it replaced, else nothing.
std::optional<u32> MakePlainVersusSelect(const Guest& g);
// First frame at the main menu or beyond. The caller owns the flag for one boot.
bool FirstMenuFrame(const Guest& g, bool& reached);
bool InMatchScene(const Guest& g);
// The scene that comes next, "" when there is none.
std::string PendingScene(const Guest& g);
bool MatchScenePending(const Guest& g);
// After a match: its results are up, or the game is between two scenes on the way to or from them.
bool AroundResults(const Guest& g);
// The match simulation's first loop top: the barrier.
bool AtBarrier(const Guest& g);
u32 GameFrame(const Guest& g);
// A player quit from the pause screen: from here on, builds end the match each in their own way.
bool QuitRequested(const Guest& g);
bool InFight(const Guest& g);
// The running fight and Project+'s HUD switch. Display only.
bool FightHudVisible(const Guest& g);
// At game set: the players are level, and Brawl plays a sudden death in the same match scene.
bool SuddenDeathFollows(const Guest& g);
// The scene's own game set, which sudden death takes back. The rule's stays set through it.
bool SceneShowsGameSet(const Guest& g);
// Project+, pausing off: START counts once held for START_HOLD frames, and at once on the pause screen.
inline constexpr u32 START_HOLD = 50;
bool StartNeedsHold(const Guest& g);
// As the pause screen's quit does.
void RequestQuit(const Guest& g);
// Where the match the game set up is not the recorded one. Empty when it is.
std::string SetupDifference(const Guest& g, const omc_bpp0_setup& setup);
// This game's own match at the barrier, its start values and task order included. The seeds,
// countdown pads and delay stay as they are. False when something could not be read.
bool ReadSetup(const Guest& g, omc_bpp0_setup* setup, bool start_memory = false);
// The start normalizer. Returns what could not be applied, empty when everything was; menu-only tasks
// one side lacks go to *skipped (when given) instead.
std::string WriteBarrier(const Guest& g, const omc_bpp0_setup& setup,
                         std::string* skipped = nullptr);
// A missing negotiated rule or failed memory write is fatal. Task-order differences
// remain diagnostics for singles, as before.
bool WriteBarrier(const Guest& g, const omc_bpp0_setup& setup, bool start_memory,
                  std::string* refused, std::string* skipped);
// The host's own rules as its game holds them before a match: gmSetRule, the record menu's item
// frequency, the stage select's hazards switch (read as hazards_off). False: the game's globals can't
// be read.
bool ReadHostRules(const Guest& g, std::array<u8, 0x10>* rule, u8* items, u8* hazards);
// What a "1v1-friends" match plays in place of the host's own rules, one line each for the host's
// screen, naming the value played. Empty when it plays them all.
std::vector<std::string> RulesLeft(std::array<u8, 0x10> rule, u8 items, u8 hazards);
// Test seats only: sets this game's own stocks, minutes, item frequency and hazards, as its
// player would on the rules screen.
void SetHostRulesForTest(const Guest& g, u8 stocks, u8 minutes, u8 items, bool hazards);

// Brawl's pause-screen quit mask, indexed by gfPadType.
u32 QuitButtons(const Guest& g, u32 type);
// Whether this pad, as a player's row in the match, holds them.
bool HoldsQuit(const Guest& g, const Pads::value_type& pad);
// Brawl Online Unranked. No ports can quit during countdown.
void ApplyNoPause(const Guest& g, Pads& pads, u32 live_ports);
// Once that match is over, whatever ended it. Its hold timers would let Start through at once.
void ClearNoPause(const Guest& g);
// At every loop top of the match and after each pass of the pad thread.
void WritePads(const Guest& g, const Pads& pads);
void StopPadQueue(const Guest& g);
}  // namespace Omc
