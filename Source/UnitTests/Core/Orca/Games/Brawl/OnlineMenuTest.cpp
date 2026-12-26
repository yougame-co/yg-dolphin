// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// The Online menu (ORCA.md "Online menu"): the patch groups that open the game's own ONLINE page,
// Orca's texture pack, the menu text rewritten so nothing about going online is Nintendo's, and the
// reader that tells the app what the player picked.

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

#include <fmt/format.h>
#include <gtest/gtest.h>

#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/ScopeGuard.h"
#include "Core/Omc/FirstSave.h"
#include "Core/Omc/Hooks.h"
#include "Core/Omc/OwnUnlocks.h"
#include "Core/Omc/SelectExit.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/Games/Brawl/BrawlGame.h"
#include "Core/Orca/Games/Brawl/MenuText.h"
#include "Core/Orca/Games/Brawl/OnlineMenu.h"
#include "Core/Orca/PPlusSave.h"
#include "Core/Orca/Status.h"
#include "Core/Orca/UX/GamePatches.h"
#include "Core/Rollback/OnlineMatch.h"
#include "InputCommon/GCPadStatus.h"
#include "VideoCommon/HiresTextures.h"

using namespace Orca::UX;

namespace
{
std::filesystem::path SysOrca()
{
  // The source tree's Data/Sys/Orca, found from this file (tests run from the build directory).
  return std::filesystem::path(__FILE__).parent_path() / "../../../../../../Data/Sys/Orca";
}

std::vector<GamePatch> Shipped(const char* name)
{
  std::string text;
  EXPECT_TRUE(File::ReadFileToString((SysOrca() / name).string(), text)) << name;
  std::string error;
  const auto patches = ParseGamePatches(text, &error);
  EXPECT_TRUE(patches.has_value()) << name << ": " << error;
  return patches.value_or(std::vector<GamePatch>{});
}

// The group (consecutive guarded lines) that starts at `address`; empty if none starts there.
std::vector<GamePatch> GroupAt(const std::vector<GamePatch>& patches, u32 address)
{
  const auto first = std::find_if(patches.begin(), patches.end(),
                                  [&](const GamePatch& p) { return p.address == address; });
  if (first == patches.end() || first->joins_previous)
    return {};
  std::vector<GamePatch> group{*first};
  for (auto it = first + 1; it != patches.end() && it->joins_previous; ++it)
    group.push_back(*it);
  return group;
}

bool AnyLineIn(const std::vector<GamePatch>& patches, u32 from, u32 to)
{
  return std::any_of(patches.begin(), patches.end(),
                     [&](const GamePatch& p) { return p.address >= from && p.address <= to; });
}

// A PowerPC b/bl at `at`: where it goes (nullopt: not an I-form branch, or absolute).
std::optional<u32> BranchTarget(u32 at, u32 word)
{
  if ((word >> 26) != 18 || (word & 2))
    return std::nullopt;
  s32 offset = static_cast<s32>(word & 0x03FFFFFC);
  if (offset & 0x02000000)
    offset -= 0x04000000;
  return at + static_cast<u32>(offset);
}

std::vector<u32> Values(const std::vector<GamePatch>& group)
{
  std::vector<u32> out;
  for (const GamePatch& p : group)
    out.push_back(p.value);
  return out;
}

// What memory holds before the group lands, word by word.
std::vector<u32> Originals(const std::vector<GamePatch>& group)
{
  std::vector<u32> out;
  for (const GamePatch& p : group)
    out.push_back(p.original.value_or(0xDEADBEEF));
  return out;
}

// The gates of one game's file. `module` is where its sora_menu_main sits relative to Brawl's
// (Project+'s own copy of the module: 0x1480 higher).
void ExpectOnlineGates(const std::vector<GamePatch>& patches, u32 module)
{
  for (const GamePatch& p : patches)
    EXPECT_TRUE(p.original.has_value() || p.address >= 0x90000000) << std::hex << p.address;
  // G2: A on the Online button enters its page like the other buttons (two copies): the cursor
  // load and compare are guards, the bne becomes b, same displacement.
  for (const u32 at : {0x81178A58u, 0x81178C30u})
  {
    SCOPED_TRACE(at);
    const auto g = GroupAt(patches, at + module);
    ASSERT_EQ(g.size(), 3u);
    EXPECT_EQ(Originals(g), (std::vector<u32>{0xA01D0042, 0x28000002, 0x4082007C}));
    EXPECT_EQ(Values(g), (std::vector<u32>{0xA01D0042, 0x28000002, 0x4800007C}));
    EXPECT_TRUE(GroupApplies(g, Originals(g)));
    EXPECT_FALSE(GroupApplies(g, Values(g)));
  }
  // G3: the ONLINE page's update, two copies of one 39-word group each, so the redirect never
  // lands without its code. A on With Friends (cursor 0) leaves the menu as With Friends > FIGHT!
  // did (code 25), from the window code B no longer reaches: no With Friends page, whose buttons
  // all went to the same character select. B goes back with no disconnect window: the back
  // animation, next proc 0, sub-state 3, return 1, at the function's end.
  for (const u32 at : {0x81179F04u, 0x8117A104u})
  {
    SCOPED_TRACE(at);
    const u32 copy = at - 0x81179F04;  // the second copy sits 0x200 after the first
    const auto g = GroupAt(patches, at + module);
    ASSERT_EQ(g.size(), 39u);
    for (const GamePatch& p : g)
      EXPECT_TRUE(p.original.has_value());
    // A on With Friends: `li r0, 0x1A` (next proc: the With Friends page) branches to the code.
    EXPECT_EQ(*g[0].original, 0x3800001Au);
    EXPECT_EQ(BranchTarget(g[0].address, g[0].value), std::optional<u32>(g[26].address));
    EXPECT_EQ(g[0].value & 1, 0u);  // b, not bl
    // With Anyone (0x1B) still goes into its page; Options (0x1C), shown as Brawl Online, goes
    // into With Anyone's page too. Guards up to B's path.
    EXPECT_EQ(*g[3].original, 0x3800001Bu);
    EXPECT_EQ(*g[6].original, 0x3800001Cu);
    EXPECT_EQ(g[6].value, 0x3800001Bu);  // li r0, 0x1B
    for (size_t i = 1; i < 17; ++i)
    {
      if (i != 6)
        EXPECT_EQ(g[i].value, *g[i].original) << i;
    }
    // B's path.
    EXPECT_EQ(g[17].address, 0x81179F48u + copy + module);
    EXPECT_EQ(g[17].value, 0x7FA3EB78u);  // mr r3, r29
    EXPECT_EQ(g[18].value, 0x38800000u);  // li r4, 0
    EXPECT_EQ(BranchTarget(g[19].address, g[19].value), std::optional<u32>(0x806A5A58));
    EXPECT_EQ(g[19].value & 1, 1u);       // bl
    EXPECT_EQ(g[20].value, 0x38000000u);  // li r0, 0
    EXPECT_EQ(g[21].value, 0x901D0634u);  // stw r0, 0x634(r29): the top page
    EXPECT_EQ(g[22].value, 0x38000003u);  // li r0, 3
    EXPECT_EQ(g[23].value, 0x901D0664u);  // stw r0, 0x664(r29)
    EXPECT_EQ(g[24].value, 0x38600001u);  // li r3, 1
    EXPECT_EQ(BranchTarget(g[25].address, g[25].value), std::optional<u32>(0x8117A1D4 + module));
    EXPECT_EQ(g[25].value & 1, 0u);  // b, not bl
    // The original was the window's creation: a bl too, to the connection window.
    EXPECT_TRUE(BranchTarget(g[17].address, *g[17].original).has_value());
    // With Friends' way out, in that window's dead code: the proc's exit with 25 after the
    // button's decided animation (r5 0), the page's sound, then `li r3, 0` and the end (the window
    // code's own last word already branches there).
    EXPECT_EQ(g[26].value, 0x7FA3EB78u);  // mr r3, r29
    EXPECT_EQ(g[27].value, 0x38800019u);  // li r4, 25
    EXPECT_EQ(g[28].value, 0x38A00000u);  // li r5, 0
    EXPECT_EQ(BranchTarget(g[29].address, g[29].value), std::optional<u32>(0x806A5604));
    EXPECT_EQ(g[29].value & 1, 1u);
    EXPECT_EQ(g[30].value, 0x3C60805Au);  // lis r3, 0x805A
    EXPECT_EQ(g[31].value, 0x38800013u);  // li r4, 0x13
    EXPECT_EQ(g[32].value, 0x806301D0u);  // lwz r3, 0x1D0(r3)
    EXPECT_EQ(g[33].value, 0x38A0FFFFu);  // li r5, -1
    EXPECT_EQ(g[34].value, 0x38C00000u);  // li r6, 0
    EXPECT_EQ(g[35].value, 0x38E00000u);  // li r7, 0
    EXPECT_EQ(g[36].value, 0x3900FFFFu);  // li r8, -1
    EXPECT_EQ(BranchTarget(g[37].address, g[37].value), std::optional<u32>(0x800742B0));
    EXPECT_EQ(g[37].value & 1, 1u);
    EXPECT_EQ(g[38].value, *g[38].original);
    EXPECT_EQ(BranchTarget(g[38].address, g[38].value), std::optional<u32>(0x8117A1D0 + module));
    EXPECT_TRUE(GroupApplies(g, Originals(g)));
    EXPECT_FALSE(GroupApplies(g, Values(g)));
  }
  // The ONLINE page's Options button (proc 28) always shows, as Brawl Online; its other check and
  // With Anyone's Spectator (code 29) never do. Each isEnableButton check (0x8014FEDC) has its
  // answer: li r3, 1 or li r3, 0.
  using Calls = std::vector<std::pair<size_t, u32>>;
  for (const auto& [at, words, calls] : std::vector<std::tuple<u32, size_t, Calls>>{
           {0x81179A04, 8, {{1, 0x38600001}, {7, 0x38600000}}}, {0x81191D7C, 3, {{1, 0x38600000}}}})
  {
    SCOPED_TRACE(at);
    const auto g = GroupAt(patches, at + module);
    ASSERT_EQ(g.size(), words);
    for (size_t i = 0; i < g.size(); ++i)
    {
      const auto call = std::find_if(calls.begin(), calls.end(),
                                     [i](const std::pair<size_t, u32>& c) { return c.first == i; });
      if (call != calls.end())
      {
        EXPECT_EQ(BranchTarget(g[i].address, *g[i].original), std::optional<u32>(0x8014FEDC));
        EXPECT_EQ(g[i].value, call->second) << i;
      }
      else
      {
        EXPECT_EQ(g[i].value, *g[i].original);  // a guard
      }
    }
  }
  // Brawl Online's two rows are With Anyone's page's: its Casual and Ranked (two copies) branch to a
  // cave in sqNetAnyWatch's dead code (Games/Brawl/FreeSpace.h), which adds 2 to the code (32, 33)
  // while the ONLINE page's cursor is on Brawl Online, then joins the rows again.
  for (const auto& [at, cave] :
       std::vector<std::pair<u32, u32>>{{0x8119215C, 0x806F7748}, {0x81192398, 0x806F7780}})
  {
    SCOPED_TRACE(at);
    const auto g = GroupAt(patches, at + module);
    ASSERT_EQ(g.size(), 8u);
    EXPECT_EQ(Originals(g), (std::vector<u32>{0x3880001D, 0x48000018, 0x3880001E, 0x48000010,
                                              0x3880001F, 0x48000008, 0x3880002A, 0x2C04002A}));
    for (const size_t guard : {0u, 1u, 3u, 5u, 6u, 7u})
      EXPECT_EQ(g[guard].value, *g[guard].original) << guard;
    EXPECT_EQ(BranchTarget(g[2].address, g[2].value), std::optional<u32>(cave));
    EXPECT_EQ(BranchTarget(g[4].address, g[4].value), std::optional<u32>(cave + 8));
    EXPECT_EQ(g[2].value & 1, 0u);
    EXPECT_EQ(g[4].value & 1, 0u);
    // The cave's copy, then back to where every row joins (cmpwi r4, 42).
    const auto caves = GroupAt(patches, 0x806F7748);
    ASSERT_EQ(caves.size(), 28u);
    const size_t first = (cave - 0x806F7748) / 4;
    ASSERT_EQ(caves[first].address, cave);
    const std::vector<u32> code{0x3880001E, 0x48000008, 0x3880001F, 0x3D80805A, 0x818C0060,
                                0x818C0004, 0x818C0368, 0x280C0000, 0x41820014, 0xA18C0042,
                                0x280C0002, 0x40820008, 0x38840002};
    for (size_t i = 0; i < code.size(); ++i)
      EXPECT_EQ(caves[first + i].value, code[i]) << i;
    const GamePatch& back = caves[first + code.size()];
    EXPECT_EQ(BranchTarget(back.address, back.value), std::optional<u32>(g[7].address));
    EXPECT_EQ(back.value & 1, 0u);
    EXPECT_TRUE(GroupApplies(g, Originals(g)));
    EXPECT_TRUE(GroupApplies(caves, Originals(caves)));
  }
  // Back from With Anyone's page the ONLINE page's init sets its cursor to 1 (With Anyone); the
  // store branches to a cave that skips it while the cursor is 2 (Brawl Online), then returns.
  {
    const auto g = GroupAt(patches, 0x81179BD4 + module);
    ASSERT_EQ(g.size(), 8u);
    const std::vector<u32> originals = Originals(g);
    EXPECT_EQ(std::vector<u32>(originals.begin(), originals.end() - 1),
              (std::vector<u32>{0x38A00001, 0x3800001B, 0x90BE0664, 0x7FC3F378, 0x38800001,
                                0xB0BE0042, 0x901E0638}));
    EXPECT_EQ(BranchTarget(g[7].address, originals[7]), std::optional<u32>(0x806A5770));
    EXPECT_EQ(originals[7] & 1, 1u);  // bl: lights the cursor's button
    for (const size_t guard : {0u, 1u, 2u, 3u, 4u, 6u, 7u})
      EXPECT_EQ(g[guard].value, *g[guard].original) << guard;
    EXPECT_EQ(BranchTarget(g[5].address, g[5].value), std::optional<u32>(0x806F77C0));
    EXPECT_EQ(g[5].value & 1, 0u);
    const auto cave = GroupAt(patches, 0x806F77C0);
    ASSERT_EQ(cave.size(), 5u);
    EXPECT_EQ(Originals(cave),
              (std::vector<u32>{0x9421FFB0, 0x7C0802A6, 0x90010054, 0x39610050, 0x4BCF9B1D}));
    const std::vector<u32> code{0xA19E0042, 0x280C0002, 0x41820008, 0xB0BE0042};
    for (size_t i = 0; i < code.size(); ++i)
      EXPECT_EQ(cave[i].value, code[i]) << i;
    EXPECT_EQ(BranchTarget(cave[4].address, cave[4].value), std::optional<u32>(g[6].address));
    EXPECT_EQ(cave[4].value & 1, 0u);
    EXPECT_TRUE(GroupApplies(g, Originals(g)));
    EXPECT_TRUE(GroupApplies(cave, Originals(cave)));
  }
  // G4: sora_scene's exit table, the same in both games: every online code goes to Orca's block
  // (the friend list's old entry), which starts local Versus (sqVsMelee); code 28 untouched.
  {
    const auto g = GroupAt(patches, 0x80701A04);
    ASSERT_EQ(g.size(), 8u);
    EXPECT_EQ(Originals(g), (std::vector<u32>{0x806DC8C8, 0x806DC8C8, 0x806DC8C8, 0x806DC8C8,
                                              0x806DC940, 0x806DC8E0, 0x806DC8F8, 0x806DC910}));
    EXPECT_EQ(Values(g), (std::vector<u32>{0x806DC8C8, 0x806DC8C8, 0x806DC8C8, 0x806DC8C8,
                                           0x806DC940, 0x806DC8C8, 0x806DC8C8, 0x806DC8C8}));
    // Brawl Online's 32 and 33 go there too, only while setNext's bound (cmplwi r0, 41) says the
    // table reaches them; code 34's entry is the guard.
    const auto bo = GroupAt(patches, 0x80701A24);
    ASSERT_EQ(bo.size(), 3u);
    EXPECT_EQ(Originals(bo), (std::vector<u32>{0x806DC940, 0x806DC940, 0x806DC928}));
    EXPECT_EQ(Values(bo), (std::vector<u32>{0x806DC8C8, 0x806DC8C8, 0x806DC928}));
    for (const GamePatch& p : bo)
    {
      ASSERT_EQ(p.when.size(), 1u);
      EXPECT_EQ(p.when[0], (PatchCondition{0x806DC5E0, 0xFFFFFFFF, 0x28000029, true}));
    }
  }
  // G5: B out of that character select goes back to the page the pick came from. The block
  // starts sqVsMelee as Group > Brawl does and keeps the exit code in it; sqVsMelee's back out
  // asks the helper for sqMenuMain's argument instead of always 1.
  {
    const auto block = GroupAt(patches, 0x806DC8C8);
    ASSERT_EQ(block.size(), 24u);  // 0x806DC8C8-0x806DC924, the four online entries' old blocks
    // sqMenuMain::setNext's own entry for Group > Brawl (0x806DC618), apart from what follows.
    EXPECT_EQ(block[0].value, 0x7E439378u);  // mr r3, r18
    EXPECT_EQ(block[1].value, 0x38930030u);  // addi r4, r19, 48: "sqVsMelee"
    EXPECT_EQ(block[2].value, 0x38A00000u);  // li r5, 0
    EXPECT_EQ(BranchTarget(block[3].address, block[3].value), std::optional<u32>(0x8002D640));
    EXPECT_EQ(block[3].value & 1, 1u);       // bl setNextSequence
    EXPECT_EQ(block[4].value, 0x80720014u);  // lwz r3, 0x14(r18): the next sequence
    EXPECT_EQ(block[5].value, 0x80120284u);  // lwz r0, 0x284(r18): the menu's exit code
    EXPECT_EQ(block[6].value, 0x90030018u);  // stw r0, 0x18(r3)
    EXPECT_EQ(block[7].value, 0x93CF0008u);  // stw r30, 0x8(r15)
    EXPECT_EQ(BranchTarget(block[8].address, block[8].value), std::optional<u32>(0x806DC9D0));
    EXPECT_EQ(block[8].value & 1, 0u);  // b: setNext's loop, as every entry
    // The helper reads and clears it, and answers 1 for anything but an online code.
    EXPECT_EQ(block[9].address, 0x806DC8ECu);
    EXPECT_EQ(block[9].value, 0x80CF0018u);   // lwz r6, 0x18(r15)
    EXPECT_EQ(block[11].value, 0x900F0018u);  // stw r0, 0x18(r15), r0 = 0
    EXPECT_EQ(block[12].value, 0x3806FFE8u);  // subi r0, r6, 24
    EXPECT_EQ(block[13].value, 0x38A00001u);  // li r5, 1
    EXPECT_EQ(block[14].value, 0x28000009u);  // cmplwi r0, 9
    EXPECT_EQ(block[15].value, 0x4D810020u);  // bgtlr: not an online code
    // Brawl Online's 32-33 go back as 31, which sqMenuMain makes mode 35: the ONLINE page with the
    // cursor on With Anyone (no mode puts it on Brawl Online). With Anyone's 29-31 go back as 27-29
    // (its page on that button); With Friends' 24-27 as 30, mode 34: the ONLINE page with the
    // cursor on With Friends (there is no With Friends page to come back to).
    EXPECT_EQ(block[16].value, 0x38A0001Fu);  // li r5, 31
    EXPECT_EQ(block[17].value, 0x28000008u);  // cmplwi r0, 8
    EXPECT_EQ(block[18].value, 0x4C800020u);  // bgelr
    EXPECT_EQ(block[19].value, 0x38A6FFFEu);  // subi r5, r6, 2
    EXPECT_EQ(block[20].value, 0x28000004u);  // cmplwi r0, 4
    EXPECT_EQ(block[21].value, 0x4C800020u);  // bgelr
    EXPECT_EQ(block[22].value, 0x38A0001Eu);  // li r5, 30
    EXPECT_EQ(block[23].value, 0x4E800020u);  // blr
    const auto back = GroupAt(patches, 0x806DCE34);
    ASSERT_EQ(back.size(), 4u);
    EXPECT_EQ(*back[2].original, 0x38A00001u);  // li r5, 1: always Group
    EXPECT_EQ(BranchTarget(back[2].address, back[2].value), std::optional<u32>(0x806DC8EC));
    EXPECT_EQ(back[2].value & 1, 1u);  // bl the helper
    EXPECT_EQ(BranchTarget(back[3].address, back[3].value), std::optional<u32>(0x8002D640));
    for (const size_t guard : {0u, 1u, 3u})
      EXPECT_EQ(back[guard].value, *back[guard].original);
  }
  // Nothing patches the connection's own code: the window is never created, and nothing else of
  // Nintendo's online code is reached.
  EXPECT_FALSE(AnyLineIn(patches, 0x800C9B44, 0x800C9D40));
}
}  // namespace

TEST(OrcaOnlineMenuGates, BrawlOpensTheOnlinePageWithNoConnection)
{
  const auto patches = Shipped("RSBE01.patches");
  // G1: the main menu's cursor table is the game's own again (the button can be selected).
  EXPECT_FALSE(AnyLineIn(patches, 0x811A4070, 0x811A40CC));
  ExpectOnlineGates(patches, 0);
}

TEST(OrcaOnlineMenuGates, ProjectPlusOpensTheOnlinePageWithNoConnection)
{
  const auto patches = Shipped("PPLUS32.patches");
  // Every Project+ line is guarded: a group lands only while all its originals are there.
  for (const GamePatch& p : patches)
    EXPECT_TRUE(p.original.has_value()) << std::hex << p.address;
  // Project+'s cursor table (0x811A54FC) was never patched: its button was always selectable.
  EXPECT_FALSE(AnyLineIn(patches, 0x811A54FC, 0x811A5558));
  ExpectOnlineGates(patches, 0x1480);
}

// Project+ keeps Brawl's sora_scene: its groups there are Brawl's, word for word.
TEST(OrcaOnlineMenuGates, SceneGroupsAreTheSameInBothGames)
{
  const auto brawl = Shipped("RSBE01.patches");
  const auto pplus = Shipped("PPLUS32.patches");
  for (const u32 at : {0x80701A04u, 0x80701A24u, 0x806DC8C8u, 0x806DCE34u})
  {
    SCOPED_TRACE(at);
    const auto b = GroupAt(brawl, at);
    const auto p = GroupAt(pplus, at);
    ASSERT_FALSE(b.empty());
    EXPECT_EQ(Originals(b), Originals(p));
    EXPECT_EQ(Values(b), Values(p));
  }
}

namespace
{
// Options > Sound's balance slider (RSBE01.patches "Options > Sound"): the limits its input handler
// stops at, read from one game's two groups. `module` as in ExpectOnlineGates.
struct SliderLimits
{
  u32 left = 100;          // cmplwi r0, <left>; bge: no step left at or over it
  s32 right = 0;           // cmpwi r0, <right>; then the branch: no step right at (or under) it
  bool right_ble = false;  // the game's beq (stop only at it) became ble (stop at or under it)
};

SliderLimits SliderGroups(const std::vector<GamePatch>& patches, u32 module)
{
  const auto left = GroupAt(patches, 0x8117B43C + module);
  const auto right = GroupAt(patches, 0x8117B500 + module);
  // The words read in both games' RAM on the Sound page: the value's load, the compare, the branch.
  EXPECT_EQ(Originals(left), (std::vector<u32>{0xA003066C, 0x28000064, 0x408000B4}));
  EXPECT_EQ(Originals(right), (std::vector<u32>{0xA003066C, 0x2C000000, 0x418200B0}));
  if (left.size() != 3 || right.size() != 3)
  {
    ADD_FAILURE() << "no slider groups";
    return {};
  }
  // The loads and left's branch only guard; each compare keeps its opcode and register, and right's
  // branch keeps its target (the handler's end).
  EXPECT_EQ(left[0].value, *left[0].original);
  EXPECT_EQ(left[2].value, *left[2].original);
  EXPECT_EQ(right[0].value, *right[0].original);
  EXPECT_EQ(left[1].value & 0xFFFF0000, 0x28000000u);   // cmplwi r0, imm
  EXPECT_EQ(right[1].value & 0xFFFF0000, 0x2C000000u);  // cmpwi r0, imm
  EXPECT_EQ(right[2].value, 0x408100B0u);               // ble +0xB0
  return {left[1].value & 0xFFFF, static_cast<s16>(right[1].value & 0xFFFF),
          right[2].value == 0x408100B0};
}

// One frame of the handler (0x8117B424-0x8117B5B4) with directions held: left first (and right only
// when left can't step), a 20-frame pause in the middle. `pause` is the page's +0x66E.
u16 SliderFrame(u16 value, u16* pause, bool left, bool right, const SliderLimits& limits)
{
  const auto step = [&](int by) -> u16 {
    if (value == 50 && *pause < 20)
    {
      ++*pause;
      return value;
    }
    *pause = 0;
    return static_cast<u16>(value + by);
  };
  if (left && value < limits.left)
    return step(1);
  // lhz zero-extends, so cmpwi compares 0..65535.
  const s32 v = value;
  if (right && !(limits.right_ble ? v <= limits.right : v == limits.right))
    return step(-1);
  return value;
}

// The value after holding left, then right, for `frames` each, from `start`; every value on the
// way goes into `seen`.
std::pair<u16, u16> HoldBothWays(u16 start, int frames, const SliderLimits& limits,
                                 std::set<u16>* seen)
{
  u16 pause = 20, value = start;  // the page opens with the pause spent
  for (int i = 0; i < frames; ++i)
    seen->insert(value = SliderFrame(value, &pause, true, false, limits));
  const u16 after_left = value;
  for (int i = 0; i < frames; ++i)
    seen->insert(value = SliderFrame(value, &pause, false, true, limits));
  return {after_left, value};
}
}  // namespace

// In a room the host's balance was everyone's (a joiner plays on a copy of the host's machine), so
// at the MUSIC end it silenced the friend's music. Both games' handlers stop at 50 both ways: the
// value GameGlobal::init sets never moves, in any session.
TEST(OrcaOnlineMenuSound, TheBalanceSliderStaysInTheMiddleInBothGames)
{
  const auto brawl = Shipped("RSBE01.patches");
  const auto pplus = Shipped("PPLUS32.patches");
  for (const u32 at : {0x8117B43Cu, 0x8117B500u})
  {
    SCOPED_TRACE(at);
    EXPECT_EQ(Values(GroupAt(brawl, at)), Values(GroupAt(pplus, at + 0x1480)));
  }
  for (const auto& [name, patches, module] :
       {std::tuple{"RSBE01.patches", brawl, 0u}, std::tuple{"PPLUS32.patches", pplus, 0x1480u}})
  {
    SCOPED_TRACE(name);
    const SliderLimits limits = SliderGroups(patches, module);
    EXPECT_EQ(limits.left, 50u);
    EXPECT_EQ(limits.right, 50);
    std::set<u16> seen;
    EXPECT_EQ(HoldBothWays(50, 600, limits, &seen), (std::pair<u16, u16>{50, 50}));
    EXPECT_EQ(seen, std::set<u16>{50});
    // Both held at once: left can't step, right can't either.
    u16 both_pause = 0;
    EXPECT_EQ(SliderFrame(50, &both_pause, true, true, limits), 50);
    // Any other start (none in a session: no save) only ever comes to the middle, never past it
    // and never below 0.
    for (const u16 start : {u16{0}, u16{10}, u16{49}, u16{51}, u16{90}, u16{100}})
    {
      SCOPED_TRACE(start);
      std::set<u16> way;
      HoldBothWays(start, 600, limits, &way);
      EXPECT_GE(*way.begin(), std::min<u16>(start, 50));
      EXPECT_LE(*way.rbegin(), std::max<u16>(start, 50));
      // Right held from under the middle: ble stops it where it is (the game's beq would have gone
      // on through 0 into 65535).
      u16 pause = 20, value = start;
      for (int i = 0; i < 600; ++i)
        value = SliderFrame(value, &pause, false, true, limits);
      EXPECT_EQ(value, std::min<u16>(start, 50));
    }
  }
  // The same model with the game's own limits reaches both ends, as the game does (0x9017BE68 went
  // to 100 under the harness); with the clamp RSBE01.patches names instead (2800005A, 2C00000A),
  // 90 and 10.
  std::set<u16> seen;
  EXPECT_EQ(HoldBothWays(50, 600, SliderLimits{100, 0, false}, &seen),
            (std::pair<u16, u16>{100, 0}));
  EXPECT_EQ(HoldBothWays(50, 600, SliderLimits{0x5A, 0x0A, true}, &seen),
            (std::pair<u16, u16>{90, 10}));
}

namespace
{
// A PNG's size from its IHDR chunk.
std::optional<std::pair<u32, u32>> PngSize(const std::string& path)
{
  File::IOFile f(path, "rb");
  u8 head[24] = {};
  if (!f.ReadBytes(head, sizeof(head)))
    return std::nullopt;
  static constexpr u8 SIGNATURE[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
  if (!std::equal(std::begin(SIGNATURE), std::end(SIGNATURE), head) ||
      std::string(reinterpret_cast<const char*>(head + 12), 4) != "IHDR")
  {
    return std::nullopt;
  }
  const auto be32 = [&](int i) {
    return u32(head[i]) << 24 | u32(head[i + 1]) << 16 | u32(head[i + 2]) << 8 | head[i + 3];
  };
  return std::pair{be32(16), be32(20)};
}

struct TextureName
{
  u32 width = 0, height = 0;
  std::string hash, tlut, format;
};

// Dolphin's name for a texture without mipmaps: tex1_<w>x<h>_<16 hex>_<format>, or with a
// palette's hash (C4, C8, C14X2: formats 8, 9, 10) tex1_<w>x<h>_<16 hex>_<16 hex>_<format>.
std::optional<TextureName> ParseTextureName(const std::string& stem)
{
  TextureName n;
  char hash[17] = {}, tlut[17] = {}, format[4] = {};
  int used = 0;
  const bool plain = std::sscanf(stem.c_str(), "tex1_%ux%u_%16[0-9a-f]_%3[0-9]%n", &n.width,
                                 &n.height, hash, format, &used) == 4 &&
                     used == static_cast<int>(stem.size());
  if (!plain)
  {
    used = 0;
    if (std::sscanf(stem.c_str(), "tex1_%ux%u_%16[0-9a-f]_%16[0-9a-f]_%3[0-9]%n", &n.width,
                    &n.height, hash, tlut, format, &used) != 5 ||
        used != static_cast<int>(stem.size()) || std::string(tlut).size() != 16)
    {
      return std::nullopt;
    }
    n.tlut = tlut;
  }
  if (std::string(hash).size() != 16 || n.width == 0 || n.height == 0 || n.width > 1024 ||
      n.height > 1024)
  {
    return std::nullopt;
  }
  // A palette's hash with a paletted format, and only then.
  const std::string f = format;
  if (n.tlut.empty() == (f == "8" || f == "9" || f == "10"))
    return std::nullopt;
  n.hash = hash;
  n.format = format;
  return n;
}
}  // namespace

TEST(OrcaOnlineMenuTextures, TextureNamesParse)
{
  EXPECT_TRUE(ParseTextureName("tex1_127x96_fdd5334e5af7357c_2").has_value());
  EXPECT_TRUE(ParseTextureName("tex1_132x48_44a1dd712ec999f0_159b390ed5eec04d_9").has_value());
  // A palette's hash goes with a paletted format, and a paletted format with one.
  EXPECT_FALSE(ParseTextureName("tex1_132x48_44a1dd712ec999f0_159b390ed5eec04d_5").has_value());
  EXPECT_FALSE(ParseTextureName("tex1_132x48_44a1dd712ec999f0_9").has_value());
  EXPECT_FALSE(ParseTextureName("tex1_132x48_44a1dd712ec999f0_159b390ed5eec04_9").has_value());
  for (const char* bad : {"tex1_127x96_fdd5334e5af7357_2", "tex1_127x96_m_fdd5334e5af7357c_2",
                          "tex1_127x96_fdd5334e5af7357C_2", "tex1_0x96_fdd5334e5af7357c_2",
                          "tex1_127x96_fdd5334e5af7357c_2_arb", "tex1_127x96_fdd5334e5af7357c_",
                          "tex2_127x96_fdd5334e5af7357c_2", "tex1_127x96_fdd5334e5af7357c_14x"})
  {
    EXPECT_FALSE(ParseTextureName(bad).has_value()) << bad;
  }
}

TEST(OrcaOnlineMenuTextures, EveryShippedTextureIsAnIntegerMultipleOfItsName)
{
  const std::filesystem::path root = SysOrca() / "Textures";
  // Each texture's size, and its mip levels' (<name>_mip<N>) by level.
  std::map<std::string, std::pair<u32, u32>> bases;
  std::map<std::string, std::map<u32, std::pair<u32, u32>>> levels;
  for (const auto& entry : std::filesystem::recursive_directory_iterator(root))
  {
    if (!entry.is_regular_file())
      continue;
    const std::string path = entry.path().string();
    SCOPED_TRACE(path);
    // Only PNGs, in a folder named for the game ID the game loads its textures as.
    EXPECT_EQ(entry.path().extension(), ".png");
    EXPECT_EQ(entry.path().parent_path().filename(), "RSBE01");
    std::string stem = entry.path().stem().string();
    const auto size = PngSize(path);
    ASSERT_TRUE(size.has_value());
    if (const size_t mip = stem.rfind("_mip"); mip != std::string::npos)
    {
      levels[stem.substr(0, mip)][static_cast<u32>(std::stoul(stem.substr(mip + 4)))] = *size;
      continue;
    }
    const auto name = ParseTextureName(stem);
    ASSERT_TRUE(name.has_value());
    // A palette's hash only for the character select's title (C8, 9) and READY TO FIGHT! (C4, 8):
    // their marks (CssTitle.h, Relabel.h).
    EXPECT_EQ(!name->tlut.empty(), name->format == "9" || name->format == "8");
    const auto [w, h] = *size;
    EXPECT_EQ(w % name->width, 0u);
    EXPECT_EQ(h % name->height, 0u);
    EXPECT_EQ(w / name->width, h / name->height);  // one scale, the game's aspect
    EXPECT_GE(w / name->width, 1u);
    bases[stem] = *size;
  }
  // Brawl's PLAY ONLINE, ONLINE breadcrumb, CASUAL and RANKED; Project+'s CASUAL and RANKED; the
  // character select's title in each game, CASUAL, RANKED and FRIENDS, one name per mark: the
  // game's texture (Brawl's BRAWL, Project+'s VERSUS) with its palette marked for that mode. And
  // the texture relabels (Relabel.h): READY TO FIGHT!'s three in each game, STAGE SELECT's
  // thirteen in each, the stage select's RANKED and CASUAL in each, Project+'s legend's two, and
  // the ONLINE page's Brawl Online button in each, and With Anyone's page reached through it (its
  // title and its With Friends row) in each.
  EXPECT_EQ(bases.size(), 12u + 6u + 26u + 4u + 2u + 2u + 4u);
  std::map<std::pair<u32, u32>, std::set<std::string>> titles;
  for (const auto& [stem, size] : bases)
  {
    const auto name = ParseTextureName(stem);
    if (name && !name->tlut.empty())
      titles[{name->width, name->height}].insert(name->hash);
  }
  // Brawl's 132x48 and Project+'s 128x56, three marks of one texture each; READY TO FIGHT!, 352x36
  // in both games, each game's own texture with three marks.
  ASSERT_EQ(titles.size(), 3u);
  EXPECT_EQ(titles[std::pair(132u, 48u)].size(), 1u);
  EXPECT_EQ(titles[std::pair(128u, 56u)].size(), 1u);
  EXPECT_EQ(titles[std::pair(352u, 36u)].size(), 2u);
  size_t marked = 0;
  for (const auto& [stem, size] : bases)
    marked += !ParseTextureName(stem)->tlut.empty();
  EXPECT_EQ(marked, 12u);
  // Each has its mip levels, every one half the last (Dolphin drops a level of any other size),
  // down to the game's own size, so a label drawn small is never the 4x one read every fourth
  // texel. No level without its texture.
  for (const auto& [stem, size] : bases)
  {
    SCOPED_TRACE(stem);
    const auto name = ParseTextureName(stem);
    ASSERT_TRUE(name.has_value());
    auto [w, h] = size;
    u32 level = 0;
    for (const auto& [n, mip] : levels[stem])
    {
      EXPECT_EQ(n, ++level);
      w /= 2;
      h /= 2;
      EXPECT_EQ(mip, std::pair(w, h)) << "level " << n;
    }
    EXPECT_EQ(std::pair(w, h), std::pair(name->width, name->height));
  }
  EXPECT_EQ(levels.size(), bases.size());
}

TEST(OrcaOnlineMenuTextures, OrcasPackKeepsItsOwnNamesAndThePlayersPackTheRest)
{
  // A player's own pack for the game (<user>/Load/Textures/RSBE01): a Brawl HD pack that holds
  // two of the textures Orca replaces (the "NINTENDO WFC" title, the Wi-Fi button's label as an
  // _arb file in a subfolder) and one Orca doesn't touch.
  const std::string root = File::CreateTempDir();
  ASSERT_FALSE(root.empty());
  Common::ScopeGuard remove_root([&] { File::DeleteDirRecursively(root); });
  const std::string player = root + "/Load/Textures/RSBE01";
  const std::string player2 = root + "/Load/Textures/RSBE01-more";
  const std::string title = "tex1_120x16_a56825159146a723_0";
  const std::string button = "tex1_127x96_fdd5334e5af7357c_2";
  const std::string other = "tex1_64x64_0123456789abcdef_5";
  for (const std::string& path :
       {player + "/" + title + ".png", player + "/" + title + "_mip1.png",
        player + "/hd/" + button + "_arb.png", player + "/" + other + ".png",
        player + "/" + other + "_mip1.png", player + "/notes.png", player2 + "/" + other + ".dds"})
  {
    ASSERT_TRUE(File::CreateFullPath(path));
    ASSERT_TRUE(File::WriteStringToFile(path, "not decoded here"));
  }
  const std::string orca = (SysOrca() / "Textures" / "RSBE01").lexically_normal().string();
  const auto by_id = [](const std::vector<HiresTextureFile>& files) {
    std::map<std::string, HiresTextureFile> out;
    for (const HiresTextureFile& f : files)
      EXPECT_TRUE(out.emplace(f.id, f).second) << "two files for " << f.id;
    return out;
  };
  const auto under = [](const std::string& path, const std::string& directory) {
    return std::filesystem::path(path).lexically_normal().string().starts_with(
        std::filesystem::path(directory + "/").lexically_normal().string());
  };

  // In a session: Orca's fifty-six names are Orca's, wherever else they are; every other name is the
  // player's. Mip level files (<name>_mip<N>) load with their texture, never as one of their own.
  {
    const auto files = by_id(CollectHiresTextureFiles({player, player2}, {orca}));
    ASSERT_EQ(files.size(), 57u);
    for (const auto& [id, f] : files)
    {
      SCOPED_TRACE(id);
      EXPECT_EQ(f.orca_pack, id != other);
      EXPECT_TRUE(under(f.path, f.orca_pack ? orca : player));
      EXPECT_FALSE(f.has_arbitrary_mipmaps);
    }
    EXPECT_TRUE(files.contains(title) && files.contains(button));
    // The player's first directory still wins over its second (Dolphin's rule).
    EXPECT_EQ(std::filesystem::path(files.at(other).path).extension(), ".png");
  }
  // Outside a session Orca's pack isn't loaded: the player's pack has every name it holds.
  {
    const auto files = by_id(CollectHiresTextureFiles({player, player2}, {}));
    ASSERT_EQ(files.size(), 3u);
    for (const auto& [id, f] : files)
    {
      EXPECT_FALSE(f.orca_pack);
      EXPECT_TRUE(under(f.path, player)) << f.path;
    }
    EXPECT_TRUE(files.at(button).has_arbitrary_mipmaps);
    EXPECT_FALSE(files.at(title).has_arbitrary_mipmaps);
  }
  // A session with no pack of the player's: Orca's alone.
  EXPECT_EQ(CollectHiresTextureFiles({}, {orca}).size(), 56u);
}

namespace
{
using Where = MenuState::Where;
MenuState Menu()
{
  return {Where::Menu, 0};
}
MenuState Leaving(u32 code)
{
  return {Where::Leaving, code};
}
MenuState Other()
{
  return {Where::Other, 0};
}

// Feeds boundaries (first runs, alone, no resync unless given) and collects what is announced.
struct Feed
{
  OnlineMenuReader reader;
  u64 resyncs = 0;
  std::vector<OnlinePick> picks;
  void Step(const MenuState& s, bool alone = true, bool resimulating = false)
  {
    if (const auto pick = reader.Boundary(s, resimulating, alone, resyncs))
      picks.push_back(*pick);
  }
};
}  // namespace

TEST(OrcaOnlineMenuReader, EachPickIsAnnouncedOnceAsTheMenuLeaves)
{
  for (const auto& [code, pick] :
       std::vector<std::pair<u32, OnlinePick>>{{30, OnlinePick::Casual},
                                               {31, OnlinePick::Ranked},
                                               {24, OnlinePick::Friends},
                                               {25, OnlinePick::Friends},
                                               {26, OnlinePick::Friends},
                                               {27, OnlinePick::Friends},
                                               {32, OnlinePick::Casual},
                                               {33, OnlinePick::Friends}})
  {
    SCOPED_TRACE(code);
    Feed r;
    r.Step(Other());
    r.Step(Menu());
    r.Step(Menu());
    EXPECT_TRUE(r.picks.empty());
    // The code shows from the first boundary between scenes, and stays there for a few.
    r.Step(Leaving(code));
    r.Step(Leaving(code));
    r.Step(Leaving(code));
    r.Step(Other());  // the character select: the code reads 0 again
    r.Step(Other());
    EXPECT_EQ(r.picks, std::vector<OnlinePick>{pick});
  }
  EXPECT_EQ(MenuEventText(OnlinePick::Casual), "online casual local");
  EXPECT_EQ(MenuEventText(OnlinePick::Ranked), "online ranked local");
  EXPECT_EQ(MenuEventText(OnlinePick::Friends), "online friends");
  for (const bool queue : {false, true})
    EXPECT_EQ(MenuEventText(OnlinePick::BrawlOnline, queue), "online brawlonline");
}

TEST(OrcaOnlineMenuReader, PickForExitCodeKnowsEveryOnlineCode)
{
  const std::map<u32, OnlinePick> picks{
      {24, OnlinePick::Friends}, {25, OnlinePick::Friends},
      {26, OnlinePick::Friends}, {27, OnlinePick::Friends},
      {30, OnlinePick::Casual},  {31, OnlinePick::Ranked},
      // Brawl Online's rows play on YouGame's servers: its Casual is the queue's, its With Friends a
      // room's.
      {32, OnlinePick::Casual},  {33, OnlinePick::Friends}};
  for (u32 code = 0; code < 64; ++code)
  {
    SCOPED_TRACE(code);
    const auto it = picks.find(code);
    EXPECT_EQ(PickForExitCode(code),
              it == picks.end() ? std::nullopt : std::optional<OnlinePick>(it->second));
    // Only Casual and Ranked are a queue's: never With Friends.
    const bool queue = code == 30 || code == 31 || code == 32;
    EXPECT_EQ(QueuePickForCssCode(code).has_value(), queue);
  }
  EXPECT_EQ(PickForExitCode(0xFFFFFFFF), std::nullopt);
  for (const OnlinePick pick : {OnlinePick::Friends, OnlinePick::BrawlOnline})
  {
    EXPECT_FALSE(QueuePick(pick));
    // No queue searches With Friends or the Brawl Online page's opening, whatever the app's caps.
    EXPECT_FALSE(PickSearchable(pick));
  }
  EXPECT_TRUE(QueuePick(OnlinePick::Casual));
  EXPECT_TRUE(QueuePick(OnlinePick::Ranked));
}

TEST(OrcaOnlineMenuReader, OnlyOnlineExitsFromTheMenu)
{
  Feed r;
  r.Step(Menu());
  r.Step(Leaving(0));  // the code can show a boundary later
  r.Step(Leaving(30));
  r.Step(Other());
  ASSERT_EQ(r.picks, std::vector<OnlinePick>{OnlinePick::Casual});
  r.picks.clear();
  // Group > Brawl (1), Spectator (29, never shown) and anything else: no pick.
  for (const u32 code : {1u, 2u, 23u, 28u, 29u, 34u, 0xFFFFFFFFu})
  {
    r.Step(Menu());
    r.Step(Leaving(code));
    r.Step(Other());
  }
  // A code seen between two other scenes was not the menu's.
  r.Step(Other());
  r.Step(Leaving(30));
  r.Step(Other());
  EXPECT_TRUE(r.picks.empty());
  // Back to the menu and out again: a new exit.
  r.Step(Menu());
  r.Step(Leaving(31));
  EXPECT_EQ(r.picks, std::vector<OnlinePick>{OnlinePick::Ranked});
}

TEST(OrcaOnlineMenuReader, NeverOnReRunFrames)
{
  Feed r;
  r.Step(Menu());
  // A re-run of the exit frame (a rollback) says nothing and changes nothing...
  r.Step(Leaving(30), true, true);
  EXPECT_TRUE(r.picks.empty());
  // ...and a re-run that went elsewhere doesn't hide the first run that follows.
  r.Step(Other(), true, true);
  r.Step(Leaving(30));
  EXPECT_EQ(r.picks, std::vector<OnlinePick>{OnlinePick::Casual});
  r.Step(Leaving(30), true, true);
  r.Step(Leaving(30));
  EXPECT_EQ(r.picks.size(), 1u);
}

TEST(OrcaOnlineMenuReader, APickMadeWhileNotAloneIsNeverAnnouncedLater)
{
  // The stale case: the pick happens while friends play (or one catches up); it is tracked, not
  // announced, and once the game is alone again nothing about it comes out.
  Feed r;
  r.Step(Menu(), false);
  r.Step(Leaving(30), false);
  r.Step(Leaving(30), true);  // alone again while the code still shows: still the same exit
  r.Step(Leaving(30), true);
  r.Step(Other(), true);
  EXPECT_TRUE(r.picks.empty());
  // A later pick while alone is announced.
  r.Step(Menu());
  r.Step(Leaving(25));
  EXPECT_EQ(r.picks, std::vector<OnlinePick>{OnlinePick::Friends});
}

TEST(OrcaOnlineMenuReader, APickMadeWithFriendsGoesToTheSessionOnce)
{
  // A Casual or Ranked pick made while friends play is not announced; TakeBusyPick hands it to the
  // session once, at the boundary that saw it, so a host can leave for the queue (OnlineMatch.cpp).
  Feed r;
  r.Step(Menu(), false);
  EXPECT_FALSE(r.reader.TakeBusyPick());
  r.Step(Leaving(31), false);
  EXPECT_TRUE(r.picks.empty());
  EXPECT_EQ(r.reader.TakeBusyPick(), OnlinePick::Ranked);
  EXPECT_FALSE(r.reader.TakeBusyPick());
  // The same exit at later boundaries is not handed over again, alone or not.
  r.Step(Leaving(31), false);
  EXPECT_FALSE(r.reader.TakeBusyPick());
  r.Step(Leaving(31), true);
  EXPECT_FALSE(r.reader.TakeBusyPick());
  r.Step(Other());
  EXPECT_TRUE(r.picks.empty());
  // A pick not taken at its boundary is dropped at the next.
  r.Step(Menu(), false);
  r.Step(Leaving(30), false);
  r.Step(Other(), false);
  EXPECT_FALSE(r.reader.TakeBusyPick());
  // Never on a re-run. With Friends is handed over too.
  r.Step(Menu(), false);
  r.Step(Leaving(30), false, true);
  EXPECT_FALSE(r.reader.TakeBusyPick());
  r.Step(Leaving(25), false);
  EXPECT_EQ(r.reader.TakeBusyPick(), OnlinePick::Friends);
  // Alone, a pick is announced and never handed over.
  r.Step(Menu());
  r.Step(Leaving(30));
  EXPECT_EQ(r.picks, std::vector<OnlinePick>{OnlinePick::Casual});
  EXPECT_FALSE(r.reader.TakeBusyPick());
}

TEST(OrcaOnlineMenuReader, AloneMeansNoFriendIsAboutToLand)
{
  using Rollback::OnlineMatch::AloneAt;
  using Rollback::OnlineMatch::KEYFRAME_FRESH_FRAMES;
  EXPECT_EQ(KEYFRAME_FRESH_FRAMES, 30 * 60);  // 30 s
  // Solo, nothing of drop-in under way or waiting, no keyframe stored: alone.
  EXPECT_TRUE(AloneAt(5000, true, false, std::nullopt));
  // Not solo and idle (a friend plugged in or on the way, joining, catching up, a keyframe wanted
  // or being made).
  EXPECT_FALSE(AloneAt(5000, false, false, std::nullopt));
  // Drop-in work this boundary will take: a friend's arrival, a prepare-join, the app's join or
  // leave.
  EXPECT_FALSE(AloneAt(5000, true, true, std::nullopt));
  // A keyframe stored for an invite nobody took yet: a friend who arrives within 30 s of it
  // replays every frame since.
  EXPECT_FALSE(AloneAt(5000, true, false, 5000));
  EXPECT_FALSE(AloneAt(5000 + KEYFRAME_FRESH_FRAMES, true, false, 5000));
  // Older than that, an arrival gets a keyframe of its own, taken after this frame.
  EXPECT_TRUE(AloneAt(5000 + KEYFRAME_FRESH_FRAMES + 1, true, false, 5000));
  EXPECT_FALSE(AloneAt(5000 + KEYFRAME_FRESH_FRAMES + 1, true, true, 5000));
}

TEST(OrcaOnlineMenuReader, APickWhileAFriendIsAboutToLandIsNeverAnnounced)
{
  using Rollback::OnlineMatch::AloneAt;
  using Rollback::OnlineMatch::KEYFRAME_FRESH_FRAMES;
  {
    // The app invites a friend (prepare-join): the host stores a keyframe at frame 1000 and plays
    // on. The player picks Casual 10 s later: a friend who lands now replays that pick, so it is
    // never announced, not even once the keyframe is stale and the game alone again.
    Feed r;
    const std::optional<int> invite = 1000;
    int frame = 1600;
    const auto step = [&](const MenuState& s) {
      r.Step(s, AloneAt(frame, true, false, invite));
      frame += 50;
    };
    step(Menu());
    step(Leaving(30));
    step(Leaving(30));
    frame = 1000 + KEYFRAME_FRESH_FRAMES + 1;
    step(Leaving(30));
    step(Other());
    EXPECT_TRUE(r.picks.empty());
    // Back on the menu once the invite's keyframe is stale: the next pick is the player's.
    step(Menu());
    step(Leaving(31));
    EXPECT_EQ(r.picks, std::vector<OnlinePick>{OnlinePick::Ranked});
  }
  {
    // A friend's arrival waits for the boundary the menu leaves at: the pick is the friend's too.
    Feed r;
    r.Step(Menu(), AloneAt(2000, true, false, std::nullopt));
    r.Step(Leaving(24), AloneAt(2001, true, true, std::nullopt));
    r.Step(Leaving(24), AloneAt(2002, false, false, std::nullopt));  // taken: a keyframe is wanted
    r.Step(Other(), AloneAt(2003, false, false, std::nullopt));
    EXPECT_TRUE(r.picks.empty());
  }
}

TEST(OrcaOnlineMenuReader, AResyncStartsOverWithoutAnnouncing)
{
  {
    // Seen on the menu during a session; the session ends (GoSolo) and the game's state is
    // what it is: an exit already under way is not news.
    Feed r;
    r.Step(Menu(), false);
    ++r.resyncs;
    r.Step(Leaving(30));
    r.Step(Leaving(30));
    r.Step(Other());
    EXPECT_TRUE(r.picks.empty());
  }
  {
    // A friend's keyframe loaded: the host's game sits on its menu, about to leave it. The first
    // boundary after the load is where the reader starts; what follows is new.
    Feed r;
    r.Step(Other(), false);
    ++r.resyncs;
    r.Step(Menu(), false);
    r.Step(Leaving(30), false);  // the joiner, catching up: not alone
    EXPECT_TRUE(r.picks.empty());
    ++r.resyncs;  // it leaves the host (BecomeSolo) and plays on alone
    r.Step(Other());
    r.Step(Menu());
    r.Step(Leaving(31));
    EXPECT_EQ(r.picks, std::vector<OnlinePick>{OnlinePick::Ranked});
  }
  {
    // A resync that lands on the menu itself: the next exit counts.
    Feed r;
    r.Step(Other());
    ++r.resyncs;
    r.Step(Menu());
    r.Step(Leaving(24));
    EXPECT_EQ(r.picks, std::vector<OnlinePick>{OnlinePick::Friends});
  }
  {
    // The very first boundary is a start too: a process that boots into an exit announces nothing.
    Feed r;
    r.Step(Leaving(30));
    r.Step(Other());
    EXPECT_TRUE(r.picks.empty());
  }
}

namespace
{
// Emulated memory as a map of bytes (big-endian words).
class FakeMemory final : public GuestMemory
{
public:
  bool Valid(u32 a) const override { return bytes.contains(a); }
  u8 Read8(u32 a) const override { return bytes.at(a); }
  u16 Read16(u32 a) const override { return static_cast<u16>(Read8(a) << 8 | Read8(a + 1)); }
  u32 Read32(u32 a) const override { return u32(Read16(a)) << 16 | Read16(a + 2); }
  void Write8(u32 a, u8 v) override
  {
    bytes[a] = v;
    if (track_writes)
      recorded.push_back(a);
    ++writes;
  }
  void Write16(u32 a, u16 v) override
  {
    Write8(a, static_cast<u8>(v >> 8));
    Write8(a + 1, static_cast<u8>(v));
  }
  void Write32(u32 a, u32 v) override
  {
    Write16(a, static_cast<u16>(v >> 16));
    Write16(a + 2, static_cast<u16>(v));
  }
  void Fill(u32 a, u32 n)
  {
    for (u32 i = 0; i < n; ++i)
      bytes[a + i] = 0;
  }
  void Text(u32 a, std::string_view s)
  {
    for (size_t i = 0; i < s.size(); ++i)
      bytes[a + static_cast<u32>(i)] = static_cast<u8>(s[i]);
    bytes[a + static_cast<u32>(s.size())] = 0;
  }
  bool track_writes = false;
  std::vector<u32> recorded;
  std::map<u32, u8> bytes;
  int writes = 0;
};

// Brawl's scene manager at 0x805A0060 -> 0x80900000; its scene at +4 -> 0x80910000, named at
// 0x80920000; the exit code at +0x284.
FakeMemory Scene(std::string_view name, u32 exit_code)
{
  FakeMemory m;
  m.Fill(0x805A0060, 4);
  m.Fill(0x80900000, 0x300);
  m.Fill(0x80910000, 4);
  m.Write32(0x805A0060, 0x80900000);
  m.Write32(0x80900004, 0x80910000);
  m.Write32(0x80910000, 0x80920000);
  m.Text(0x80920000, name);
  m.Write32(0x80900284, exit_code);
  m.writes = 0;
  return m;
}
}  // namespace

TEST(OrcaOnlineMenuReader, ReadsTheSceneAndTheExitCode)
{
  {
    const FakeMemory m = Scene("muMenuMain", 0);
    const MenuState s = ReadMenuState(m);
    EXPECT_EQ(s.where, Where::Menu);
    EXPECT_EQ(s.exit_code, 0u);
  }
  {
    const FakeMemory m = Scene("scMemoryChange", 30);
    const MenuState s = ReadMenuState(m);
    EXPECT_EQ(s.where, Where::Leaving);
    EXPECT_EQ(s.exit_code, 30u);
  }
  {
    const FakeMemory m = Scene("scSelctCharacter", 30);
    EXPECT_EQ(ReadMenuState(m).where, Where::Other);
    EXPECT_EQ(ReadMenuState(m).exit_code, 0u);  // only read on the menu or between scenes
  }
  {
    // Not mapped, or a name that never ends: nothing.
    FakeMemory m;
    EXPECT_EQ(ReadMenuState(m).where, Where::Other);
    FakeMemory n = Scene("muMenuMain", 0);
    for (u32 i = 0; i < 40; ++i)
      n.bytes[0x80920000 + i] = 'x';
    EXPECT_EQ(ReadMenuState(n).where, Where::Other);
    FakeMemory p = Scene("muMenuMain", 0);
    p.Write32(0x80900004, 0x80910001);  // a misaligned scene pointer
    EXPECT_EQ(ReadMenuState(p).where, Where::Other);
  }
  // Reading never writes.
  FakeMemory m = Scene("scMemoryChange", 30);
  (void)ReadMenuState(m);
  EXPECT_EQ(m.writes, 0);
}

namespace
{
// Scene("muMenuMain") with its pages: the page showing at +0x3D0, the ONLINE page's proc (proc 3,
// at +0x35C + 3 * 4) at 0x80930000 with its cursor at +0x42.
FakeMemory MenuPages(std::string_view scene, u32 page, u16 online_cursor, bool online_proc = true)
{
  FakeMemory m = Scene(scene, 0);
  m.Fill(0x80910000, 0x400);
  m.Write32(0x80910000, 0x80920000);
  m.Fill(0x80930000, 0x50);
  m.Write32(0x80910000 + 0x35C + 3 * 4, online_proc ? 0x80930000 : 0);
  m.Write16(0x80930042, online_cursor);
  m.Write32(0x80910000 + 0x3D0, page);
  m.writes = 0;
  return m;
}
}  // namespace

TEST(OrcaOnlineMenuReader, TheBrawlOnlinePageIsWithAnyonesFromTheThirdButton)
{
  EXPECT_TRUE(OnBrawlOnlinePage(MenuPages("muMenuMain", 0x1B, 2)));
  // With Anyone's page from its own button, or after a back-out put the cursor elsewhere.
  EXPECT_FALSE(OnBrawlOnlinePage(MenuPages("muMenuMain", 0x1B, 1)));
  EXPECT_FALSE(OnBrawlOnlinePage(MenuPages("muMenuMain", 0x1B, 0)));
  // The ONLINE page itself, with the cursor on Brawl Online.
  EXPECT_FALSE(OnBrawlOnlinePage(MenuPages("muMenuMain", 3, 2)));
  // No ONLINE page built, or not the main menu.
  EXPECT_FALSE(OnBrawlOnlinePage(MenuPages("muMenuMain", 0x1B, 2, false)));
  EXPECT_FALSE(OnBrawlOnlinePage(MenuPages("scMemoryChange", 0x1B, 2)));
  EXPECT_FALSE(OnBrawlOnlinePage(FakeMemory{}));
  FakeMemory m = MenuPages("muMenuMain", 0x1B, 2);
  (void)OnBrawlOnlinePage(m);
  EXPECT_EQ(m.writes, 0);
}

TEST(OrcaOnlineMenuReader, TheBrawlOnlinePageOpensOnceWhileAlone)
{
  BrawlOnlinePageEdge edge;
  EXPECT_FALSE(edge.Step(false, true, 0));
  // The page appears: one opening, not again while it stays.
  EXPECT_TRUE(edge.Step(true, true, 0));
  EXPECT_FALSE(edge.Step(true, true, 0));
  EXPECT_FALSE(edge.Step(false, true, 0));
  EXPECT_TRUE(edge.Step(true, true, 0));
  // A resync: the page already open is read again, never a new opening.
  EXPECT_FALSE(edge.Step(true, true, 1));
  EXPECT_FALSE(edge.Step(true, true, 1));
}

TEST(OrcaOnlineMenuReader, TheBrawlOnlinePageNeverOpensForAGameThatIsNotAlone)
{
  // In a room every peer's menu follows the host's: the page shows on each guest, which must not
  // announce it (no "orca menu online brawlonline") or open the sign-in screen.
  BrawlOnlinePageEdge edge;
  EXPECT_FALSE(edge.Step(false, false, 0));
  EXPECT_FALSE(edge.Step(true, false, 0));
  EXPECT_FALSE(edge.Step(true, false, 0));
  // The room empties while the page is open: still the same page, not a new opening.
  EXPECT_FALSE(edge.Step(true, true, 0));
  // Opened again alone, it counts.
  EXPECT_FALSE(edge.Step(false, true, 0));
  EXPECT_TRUE(edge.Step(true, true, 0));
}

TEST(OrcaOnlineMenuReader, BrawlOnlineRowsAreYouGamesCasualAndRooms)
{
  // Brawl Online's character selects are the same picks as With Anyone's Casual and With
  // Friends': the queue's own (CssPick, PickStands) for its Casual, none for its With Friends.
  EXPECT_EQ(QueuePickForCssCode(32), OnlinePick::Casual);
  EXPECT_EQ(QueuePickForCssCode(33), std::nullopt);
  EXPECT_EQ(PickForExitCode(32), PickForExitCode(30));
  EXPECT_EQ(PickForExitCode(33), PickForExitCode(25));
}

namespace
{
// The main menu as MenuText.h finds it: Scene("muMenuMain") with its gfArchive* at +0xAC0, the
// archive object's third word pointing at the ARC image, whose MiscData 5 and 10 are message files
// (a u32 offset table, then single-byte text). Only the messages a test names are real; the rest
// are short placeholders.
constexpr u32 ARCHIVE_OBJECT = 0x81500000;
constexpr u32 IMAGE = 0x92000000;

struct ArcFile
{
  u16 index;
  std::vector<std::string> messages;
};

// Writes an ARC image at IMAGE: entry 100 (filler), then each file; returns where each file's data
// starts.
std::map<u16, u32> WriteArchive(FakeMemory& m, const std::vector<ArcFile>& files,
                                std::string_view name = "mu_menumain_en")
{
  m.Fill(IMAGE, 0x40);
  m.Write32(IMAGE, 0x41524300);  // "ARC\0"
  m.Write16(IMAGE + 6, static_cast<u16>(files.size() + 1));
  m.Text(IMAGE + 0x10, name);
  std::map<u16, u32> where;
  u32 entry = IMAGE + 0x40;
  auto add = [&](u16 index, const std::vector<u8>& data) {
    m.Fill(entry, 0x20);
    m.Write16(entry, 1);  // MiscData
    m.Write16(entry + 2, index);
    m.Write32(entry + 4, static_cast<u32>(data.size()));
    const u32 at = entry + 0x20;
    for (size_t i = 0; i < data.size(); ++i)
      m.bytes[at + static_cast<u32>(i)] = data[i];
    where[index] = at;
    entry = (at + static_cast<u32>(data.size()) + 31) & ~31u;
  };
  add(100, std::vector<u8>(0x40, 0xAA));
  for (const ArcFile& f : files)
  {
    std::vector<u8> data(4 * (f.messages.size() + 1), 0);
    u32 offset = static_cast<u32>(data.size());
    for (size_t k = 0; k <= f.messages.size(); ++k)
    {
      for (int b = 0; b < 4; ++b)
        data[4 * k + b] = static_cast<u8>(offset >> (24 - 8 * b));
      if (k < f.messages.size())
        offset += static_cast<u32>(f.messages[k].size());
    }
    for (const std::string& text : f.messages)
      data.insert(data.end(), text.begin(), text.end());
    add(f.index, data);
  }
  return where;
}

FakeMemory MainMenu()
{
  FakeMemory m = Scene("muMenuMain", 0);
  m.Fill(0x80910000, 0xAC4);
  m.Write32(0x80910000, 0x80920000);
  m.Write32(0x80910000 + 0xAC0, ARCHIVE_OBJECT);
  m.Fill(ARCHIVE_OBJECT, 0x80);
  m.Write32(ARCHIVE_OBJECT + 4, 0x92000004);  // not the image: misaligned
  m.Write32(ARCHIVE_OBJECT + 8, IMAGE);
  m.writes = 0;
  return m;
}

// The original of the first edit of `file`/`message` whose original starts with `prefix`.
const MenuTextEdit& Edit(u32 file, u32 message, std::string_view prefix)
{
  for (const MenuTextEdit& e : MenuTextEdits())
  {
    if (e.file == file && e.message == message &&
        e.original.substr(0, std::min(prefix.size(), e.original.size())) == prefix)
    {
      return e;
    }
  }
  ADD_FAILURE() << file << "." << message;
  return MenuTextEdits()[0];
}

std::string Bytes(const FakeMemory& m, u32 at, size_t n)
{
  std::string out;
  for (size_t i = 0; i < n; ++i)
    out.push_back(static_cast<char>(m.Read8(at + static_cast<u32>(i))));
  return out;
}

std::vector<std::string> Placeholders(size_t n)
{
  std::vector<std::string> out;
  for (size_t i = 0; i < n; ++i)
    out.push_back("x" + std::to_string(i) + std::string(1, '\x13'));
  return out;
}

constexpr char BRAWL_COLOUR[] = "\x12\x02\x0c"
                                "333\xff";
constexpr char PPLUS_COLOUR[] = "\x12\x02\x0c\xbf\xc7\xc4\xff";

// What the edits take out of the game's words.
constexpr const char* TAKEN_OUT[] = {
    "Nintendo WFC",   "(Discontinued)",   "(Project M not compatible!)",
    "(No names)",     "2-on-2",           "Register",
    "registered",     "defeat enemies",   "Home-Run Contest",
    "10 bosses",      "(2 players)",      "Smash Service"};
}  // namespace

TEST(OrcaOnlineMenuText, EveryEditFitsItsSlotAndSaysNothingOfNintendo)
{
  ASSERT_FALSE(MenuTextEdits().empty());
  for (const MenuTextEdit& e : MenuTextEdits())
  {
    SCOPED_TRACE(std::string(e.text));
    EXPECT_LE(e.text.size(), e.original.size());
    EXPECT_NE(e.text, e.original);
    // Single-byte text: the same colour code first, the colour's end last, nothing else below 0x20.
    EXPECT_EQ(e.text.substr(0, 7), e.original.substr(0, 7));
    EXPECT_EQ(e.text.back(), '\x13');
    for (size_t i = 7; i + 1 < e.text.size(); ++i)
      EXPECT_GE(static_cast<u8>(e.text[i]), 0x20) << i;
    for (const char* word : {"Nintendo", "WFC", "Wiimmfi", "Wi-Fi", "Discontinued", "Project M"})
      EXPECT_EQ(e.text.find(word), std::string_view::npos) << word;
    // Each original is one of the game's own: it names what we take out (Nintendo's service, or a
    // mode, a roster or a promise the page no longer leads to).
    const bool names_it =
        std::any_of(std::begin(TAKEN_OUT), std::end(TAKEN_OUT), [&](const char* what) {
          return e.original.find(what) != std::string_view::npos;
        });
    EXPECT_TRUE(names_it);
    for (const char* what : TAKEN_OUT)
      EXPECT_EQ(e.text.find(what), std::string_view::npos) << what;
    // A Brawl Online variant follows the same rules.
    if (!e.brawl_online.empty())
    {
      EXPECT_LE(e.brawl_online.size(), e.original.size());
      EXPECT_EQ(e.brawl_online.substr(0, 7), e.original.substr(0, 7));
      EXPECT_EQ(e.brawl_online.back(), '\x13');
      for (size_t i = 7; i + 1 < e.brawl_online.size(); ++i)
        EXPECT_GE(static_cast<u8>(e.brawl_online[i]), 0x20) << i;
      EXPECT_NE(e.brawl_online.find("YouGame"), std::string_view::npos);
      for (const char* what : TAKEN_OUT)
        EXPECT_EQ(e.brawl_online.find(what), std::string_view::npos) << what;
    }
  }
}

TEST(OrcaOnlineMenuText, TheThirdButtonSaysBrawlOnlineNotOptions)
{
  // The ONLINE page's third button opens Brawl Online, so its description (message 20) no longer
  // speaks of Spectator Mode and the Smash Service. Both games, the same words.
  for (const char* colour : {BRAWL_COLOUR, PPLUS_COLOUR})
  {
    SCOPED_TRACE(colour == BRAWL_COLOUR ? "Brawl" : "Project+");
    const auto it = std::find_if(MenuTextEdits().begin(), MenuTextEdits().end(),
                                 [&](const MenuTextEdit& e) {
                                   return e.file == 5 && e.message == 20 &&
                                          e.original.substr(0, 7) == colour;
                                 });
    ASSERT_NE(it, MenuTextEdits().end());
    EXPECT_EQ(it->original, std::string(colour) + "About Spectator Mode & the Smash Service.\x13");
    EXPECT_EQ(it->text, std::string(colour) + "Play online on YouGame's servers.\x13");
    EXPECT_TRUE(it->brawl_online.empty());
  }
}

TEST(OrcaOnlineMenuText, TheOnlinePagesWithFriendsPromisesNoRoster)
{
  // The ONLINE page's With Friends (message 18) goes straight to the local Versus character select,
  // where invited friends drop in, so the game's text about registered friends named a roster that
  // isn't there. Both games, the same words.
  for (const char* colour : {BRAWL_COLOUR, PPLUS_COLOUR})
  {
    SCOPED_TRACE(colour == BRAWL_COLOUR ? "Brawl" : "Project+");
    const MenuTextEdit& e = Edit(5, 18, colour);
    EXPECT_EQ(e.original,
              std::string(colour) + "Play with people you've registered as Friends!\x13");
    EXPECT_EQ(e.text, std::string(colour) + "Play with friends you invite! (2-4 players)\x13");
    std::vector<std::string> five = Placeholders(50);
    five[18] = std::string(e.original);
    FakeMemory m = MainMenu();
    const auto where = WriteArchive(m, {{5, five}});
    EXPECT_EQ(ApplyMenuText(m, MenuTextEdits()), 1);
    const u32 file = where.at(5);
    EXPECT_EQ(Bytes(m, file + m.Read32(file + 4 * 18), e.text.size()), e.text);
  }
}

TEST(OrcaOnlineMenuText, WithFriendsSaysWhereEachButtonGoes)
{
  // Every With Friends button leaves for the local Versus character select, where friends drop in
  // (2-4 players: Orca's four seats). Friend Roster (45), Team Multi-Man (47), Home-Run Contest
  // (48) and the Boss Battles text no button shows (49) are rewritten in both games; the Brawl /
  // FIGHT! button's own (46) already says just that.
  for (const char* colour : {BRAWL_COLOUR, PPLUS_COLOUR})
  {
    SCOPED_TRACE(colour == BRAWL_COLOUR ? "Brawl" : "Project+");
    std::vector<std::string> five = Placeholders(50);
    five[46] = std::string(colour) + "Take on your friends! (2-4 players)\x13";
    for (const u32 k : {45u, 47u, 48u, 49u})
    {
      const MenuTextEdit& e = Edit(5, k, colour);
      ASSERT_EQ(e.original.substr(0, 7), colour);
      five[k] = std::string(e.original);
      std::string lower(e.text);
      std::transform(lower.begin(), lower.end(), lower.begin(),
                     [](char c) { return static_cast<char>(std::tolower(static_cast<u8>(c))); });
      EXPECT_NE(lower.find("friends"), std::string::npos) << k;
      EXPECT_NE(e.text.find("(2-4 players)"), std::string_view::npos) << k;
      // Each game's own word for a Versus match.
      EXPECT_NE(lower.find(colour == BRAWL_COLOUR ? "brawl" : "fight"), std::string::npos) << k;
    }
    FakeMemory m = MainMenu();
    const auto where = WriteArchive(m, {{5, five}});
    EXPECT_EQ(ApplyMenuText(m, MenuTextEdits()), 4);
    const u32 file = where.at(5);
    for (const u32 k : {45u, 47u, 48u, 49u})
    {
      const MenuTextEdit& e = Edit(5, k, colour);
      EXPECT_EQ(Bytes(m, file + m.Read32(file + 4 * k), e.text.size()), e.text) << k;
    }
    EXPECT_EQ(Bytes(m, file + m.Read32(file + 4 * 46), five[46].size()), five[46]);
  }
}

namespace
{
// The description box as MenuText.h finds it: muMenuMain +0x7BC -> the panel (the message shown at
// +0x40), +0x48 -> its window (its message file at +0x4), +0x8 -> +0x9C -> the text, whose buffer
// (+0x50) holds `formatted` (+0x4C its length, +0x48 its capacity), then the game's 0x01 after it.
constexpr u32 PANEL = 0x81510000, WINDOW = 0x81511000, TEXT = 0x81512000, MSG = 0x81513000;
constexpr u32 BUFFER = 0x81514000;

void WriteDescription(FakeMemory& m, u32 messages, u32 shown, const std::string& formatted)
{
  m.Write32(0x80910000 + 0x7BC, PANEL);
  m.Fill(PANEL, 0x80);
  m.Write32(PANEL + 0x40, shown);
  m.Write32(PANEL + 0x48, WINDOW);
  m.Write32(PANEL + 0x5C, 0x92000040);  // the layout's file (MiscData 3), not the messages
  m.Fill(WINDOW, 0x10);
  m.Write32(WINDOW + 0x4, messages);
  m.Write32(WINDOW + 0x8, TEXT);
  m.Fill(TEXT, 0xA0);
  m.Write32(TEXT + 0x9C, MSG);
  m.Fill(MSG, 0x60);
  m.Write32(MSG + 0x48, 0x200);
  m.Write32(MSG + 0x4C, static_cast<u32>(formatted.size()));
  m.Write32(MSG + 0x50, BUFFER);
  m.Fill(BUFFER, 0x200);
  for (size_t i = 0; i < formatted.size(); ++i)
    m.bytes[BUFFER + static_cast<u32>(i)] = static_cast<u8>(formatted[i]);
  m.bytes[BUFFER + static_cast<u32>(formatted.size())] = 0x01;
  m.writes = 0;
}

// The box's own control codes before the message, as the game writes them (Brawl's With Anyone
// page, read in RAM).
const std::string BOX_PREFIX("\x17\xfe}\x00\x0c\x01\x83\xff\xf4\x18\x01\x03\x18\x10"
                             "0\x1d \x1c\x00\xcc\r@@\x0f\xff\x00\x05\x01\x02\x08\x0c/..\xff"
                             "\x04/..\xff\x03\x00\x00",
                             0x2B);
}  // namespace

TEST(OrcaOnlineMenuText, RewritesTheDescriptionBoxsCopy)
{
  // A menu that opened straight on With Anyone with Ranked selected: the box formatted message 52
  // before it was rewritten. The boundary rewrites the message and the box's copy, which then
  // holds what the game formats from the rewritten message: the new words, the slot's zeros, and
  // its own length and 0x01 after them unchanged.
  for (const char* colour : {BRAWL_COLOUR, PPLUS_COLOUR})
  {
    SCOPED_TRACE(colour == BRAWL_COLOUR ? "Brawl" : "Project+");
    const MenuTextEdit& ranked = Edit(5, 52, colour);
    std::vector<std::string> five = Placeholders(53);
    five[52] = std::string(ranked.original);
    FakeMemory m = MainMenu();
    const auto where = WriteArchive(m, {{5, five}});
    const std::string formatted = BOX_PREFIX + std::string(ranked.original);
    WriteDescription(m, where.at(5), 52, formatted);
    const MenuDescription d = FindMenuDescription(m, where.at(5));
    EXPECT_EQ(d.buffer, BUFFER);
    EXPECT_EQ(d.length, formatted.size());
    EXPECT_EQ(d.message, 52u);

    int in_box = -1;
    EXPECT_EQ(ApplyMenuText(m, MenuTextEdits(), &in_box), 2);  // the message and the box's copy
    EXPECT_EQ(in_box, 1);
    const u32 at = BUFFER + static_cast<u32>(BOX_PREFIX.size());
    EXPECT_EQ(Bytes(m, BUFFER, BOX_PREFIX.size()), BOX_PREFIX);
    EXPECT_EQ(Bytes(m, at, ranked.text.size()), ranked.text);
    for (size_t i = ranked.text.size(); i < ranked.original.size(); ++i)
      EXPECT_EQ(m.Read8(at + static_cast<u32>(i)), 0) << i;
    EXPECT_EQ(m.Read8(BUFFER + static_cast<u32>(formatted.size())), 0x01);
    EXPECT_EQ(m.Read32(MSG + 0x4C), formatted.size());
    // The same bytes as the archive's rewritten slot: what the box formats from it.
    const u32 file = where.at(5);
    EXPECT_EQ(Bytes(m, at, ranked.original.size()),
              Bytes(m, file + m.Read32(file + 4 * 52), ranked.original.size()));

    // Done: nothing matches any more.
    m.writes = 0;
    EXPECT_EQ(ApplyMenuText(m, MenuTextEdits()), 0);
    EXPECT_EQ(m.writes, 0);
  }
}

TEST(OrcaOnlineMenuText, LeavesTheBoxAloneUnlessItShowsThatMessage)
{
  const MenuTextEdit& ranked = Edit(5, 52, BRAWL_COLOUR);
  const MenuTextEdit& casual = Edit(5, 51, BRAWL_COLOUR);
  std::vector<std::string> five = Placeholders(53);
  five[51] = std::string(casual.original);
  five[52] = std::string(ranked.original);
  const std::string formatted = BOX_PREFIX + std::string(ranked.original);
  {
    // The panel says another message is shown (the cursor moved on): the copy is not that edit's.
    FakeMemory m = MainMenu();
    const auto where = WriteArchive(m, {{5, five}});
    WriteDescription(m, where.at(5), 51, formatted);
    EXPECT_EQ(ApplyMenuDescription(m, where.at(5), MenuTextEdits()), 0);
    EXPECT_EQ(m.writes, 0);
  }
  {
    // A window that prints from another file is not the description box.
    FakeMemory m = MainMenu();
    const auto where = WriteArchive(m, {{5, five}});
    WriteDescription(m, where.at(5) + 0x20, 52, formatted);
    EXPECT_EQ(FindMenuDescription(m, where.at(5)).buffer, 0u);
    EXPECT_EQ(ApplyMenuDescription(m, where.at(5), MenuTextEdits()), 0);
  }
  {
    // A length past the capacity, or a broken chain: nothing.
    FakeMemory m = MainMenu();
    const auto where = WriteArchive(m, {{5, five}});
    WriteDescription(m, where.at(5), 52, formatted);
    m.Write32(MSG + 0x4C, 0x201);
    EXPECT_EQ(FindMenuDescription(m, where.at(5)).buffer, 0u);
    WriteDescription(m, where.at(5), 52, formatted);
    m.Write32(WINDOW + 0x8, TEXT + 2);
    EXPECT_EQ(FindMenuDescription(m, where.at(5)).buffer, 0u);
    m.writes = 0;
    EXPECT_EQ(ApplyMenuDescription(m, where.at(5), MenuTextEdits()), 0);
    EXPECT_EQ(m.writes, 0);
  }
  {
    // The box already shows the new words (the page formatted the rewritten message).
    FakeMemory m = MainMenu();
    const auto where = WriteArchive(m, {{5, five}});
    std::string rewritten(ranked.text);
    rewritten.resize(ranked.original.size(), '\0');
    WriteDescription(m, where.at(5), 52, BOX_PREFIX + rewritten);
    EXPECT_EQ(ApplyMenuDescription(m, where.at(5), MenuTextEdits()), 0);
    EXPECT_EQ(m.writes, 0);
  }
}

TEST(OrcaOnlineMenuText, NativePlayOnlineOnlyRewritesTheProjectPlusFooter)
{
  // Project+ 3.2.1b's mu_menumain.pac, MiscData 5, message 2.
  auto five = Placeholders(21);
  five[2] = std::string(PPLUS_COLOUR) + "Play different modes online. (Discontinued)\x13";
  five[18] = std::string(Edit(5, 18, PPLUS_COLOUR).original);
  FakeMemory m = MainMenu();
  const u32 file = WriteArchive(m, {{5, five}}).at(5);
  WriteDescription(m, file, 2, BOX_PREFIX + five[2]);
  EXPECT_EQ(ApplyPlayOnlineFooter(m), 2);
  std::string wanted = std::string(PPLUS_COLOUR) + "Play different modes online.\x13";
  wanted.resize(five[2].size(), '\0');
  EXPECT_EQ(Bytes(m, file + m.Read32(file + 4 * 2), wanted.size()), wanted);
  EXPECT_EQ(Bytes(m, BUFFER, BOX_PREFIX.size() + wanted.size()), BOX_PREFIX + wanted);
  EXPECT_EQ(Bytes(m, file + m.Read32(file + 4 * 18), five[18].size()), five[18]);
  EXPECT_EQ(ApplyPlayOnlineFooter(m), 0);
}

TEST(OrcaOnlineMenuText, RewritesTheGamesOwnWordsInPlace)
{
  const MenuTextEdit& footer = Edit(5, 2, BRAWL_COLOUR);
  const MenuTextEdit& record = Edit(10, 48, "");
  std::vector<std::string> five = Placeholders(80);
  five[1] = std::string(BRAWL_COLOUR) + "Play this mode solo or challenge it cooperatively.\x13";
  five[2] = std::string(footer.original);
  std::vector<std::string> ten = Placeholders(50);
  ten[48] = std::string(record.original);
  FakeMemory m = MainMenu();
  const auto where = WriteArchive(m, {{5, five}, {9, Placeholders(3)}, {10, ten}});
  const u32 file5 = where.at(5), file10 = where.at(10);
  ASSERT_EQ(FindMenuArchive(m), IMAGE);
  EXPECT_EQ(FindArchiveFile(m, IMAGE, 5), file5);
  EXPECT_EQ(FindArchiveFile(m, IMAGE, 10), file10);
  EXPECT_EQ(FindArchiveFile(m, IMAGE, 11), 0u);
  const FakeMemory before = m;

  EXPECT_EQ(ApplyMenuText(m, MenuTextEdits()), 2);
  // Message 2: the new words, then zeros to the end of the same slot; its neighbours untouched.
  const u32 at = file5 + m.Read32(file5 + 4 * 2);
  EXPECT_EQ(m.Read32(file5 + 4 * 3) - m.Read32(file5 + 4 * 2), footer.original.size());
  EXPECT_EQ(Bytes(m, at, footer.text.size()), footer.text);
  for (size_t i = footer.text.size(); i < footer.original.size(); ++i)
    EXPECT_EQ(m.Read8(at + static_cast<u32>(i)), 0) << i;
  const u32 at10 = file10 + m.Read32(file10 + 4 * 48);
  EXPECT_EQ(Bytes(m, at10, record.text.size()), record.text);
  size_t changed = 0;
  for (const auto& [address, value] : before.bytes)
    changed += m.bytes.at(address) != value;
  EXPECT_LE(changed, footer.original.size() + record.original.size());
  EXPECT_EQ(Bytes(m, file5 + m.Read32(file5 + 4), five[1].size()), five[1]);

  // Once rewritten, nothing matches any more: no writes at later boundaries.
  m.writes = 0;
  EXPECT_EQ(ApplyMenuText(m, MenuTextEdits()), 0);
  EXPECT_EQ(m.writes, 0);
}

TEST(OrcaOnlineMenuText, WritesNothingUnlessItIsTheMenusOwnText)
{
  const MenuTextEdit& footer = Edit(5, 2, BRAWL_COLOUR);
  std::vector<std::string> five = Placeholders(4);
  five[2] = std::string(footer.original);
  {
    // A word of difference (another version of the game, or a mod's own text): left alone.
    std::vector<std::string> other = five;
    other[2][10] ^= 0x20;
    FakeMemory m = MainMenu();
    WriteArchive(m, {{5, other}});
    m.writes = 0;
    EXPECT_EQ(ApplyMenuText(m, MenuTextEdits()), 0);
    EXPECT_EQ(m.writes, 0);
  }
  {
    // The same words in a slot of another size (the offset table says so): left alone.
    std::vector<std::string> longer = five;
    longer[2] += '\0';
    FakeMemory m = MainMenu();
    WriteArchive(m, {{5, longer}});
    EXPECT_EQ(ApplyMenuText(m, MenuTextEdits()), 0);
  }
  {
    // Another archive in the menu's place, or no archive yet.
    FakeMemory m = MainMenu();
    WriteArchive(m, {{5, five}}, "mu_menumain_jp");
    EXPECT_EQ(FindMenuArchive(m), 0u);
    EXPECT_EQ(ApplyMenuText(m, MenuTextEdits()), 0);
    FakeMemory n = MainMenu();
    EXPECT_EQ(ApplyMenuText(n, MenuTextEdits()), 0);
  }
  {
    // Not the main menu (the archive's memory may hold anything once the menu is gone).
    FakeMemory m = MainMenu();
    WriteArchive(m, {{5, five}});
    m.Text(0x80920000, "scSelctCharacter");
    m.writes = 0;
    EXPECT_EQ(FindMenuArchive(m), 0u);
    EXPECT_EQ(ApplyMenuText(m, MenuTextEdits()), 0);
    EXPECT_EQ(m.writes, 0);
  }
  {
    // A file still loading: its offset table runs past what is there.
    FakeMemory m = MainMenu();
    const auto where = WriteArchive(m, {{5, five}});
    m.Write32(where.at(5) + 4 * 3, 0x7FFFFFF0);
    m.writes = 0;
    EXPECT_EQ(ApplyMenuText(m, MenuTextEdits()), 0);
    EXPECT_EQ(m.writes, 0);
    // An entry whose size runs off the end of memory ends the walk.
    FakeMemory n = MainMenu();
    WriteArchive(n, {{5, five}});
    n.Write32(IMAGE + 0x40 + 4, 0xFFFFFF00);
    EXPECT_EQ(FindArchiveFile(n, IMAGE, 5), 0u);
  }
}

namespace
{
// The ONLINE page's proc (muMenuMain proc 3, scene +0x35C + 4 * 3) at 0x80930000, its cursor at +0x42.
void OnlineCursor(FakeMemory& m, u16 cursor)
{
  m.Fill(0x80930000, 0x50);
  m.Write32(0x80910000 + 0x35C + 3 * 4, 0x80930000);
  m.Write16(0x80930042, cursor);
  m.writes = 0;
}
}  // namespace

TEST(OrcaOnlineMenuText, WithAnyonesRowsSayBrawlOnlineWhenReachedThroughIt)
{
  // With Anyone's page opened from the ONLINE page's third button is Brawl Online's: its rows
  // (messages 51 and 52) say so while that button keeps the cursor, and With Anyone's words come
  // back as soon as it leaves, in the same slots.
  for (const char* colour : {BRAWL_COLOUR, PPLUS_COLOUR})
  {
    SCOPED_TRACE(colour == BRAWL_COLOUR ? "Brawl" : "Project+");
    const MenuTextEdit& casual = Edit(5, 51, colour);
    const MenuTextEdit& second = Edit(5, 52, colour);
    EXPECT_NE(casual.brawl_online.find("quick"), std::string_view::npos);
    EXPECT_NE(second.brawl_online.find("friends on YouGame"), std::string_view::npos);
    std::vector<std::string> five = Placeholders(53);
    five[51] = std::string(casual.original);
    five[52] = std::string(second.original);
    FakeMemory m = MainMenu();
    const auto where = WriteArchive(m, {{5, five}});
    const u32 file = where.at(5);
    const auto slot = [&](u32 message, size_t n) {
      return Bytes(m, file + m.Read32(file + 4 * message), n);
    };
    const auto padded = [](std::string_view text, size_t n) {
      std::string out(text);
      out.resize(n, '\0');
      return out;
    };
    const FakeMemory pristine = m;

    // No ONLINE page proc: With Anyone's words.
    EXPECT_EQ(ApplyMenuText(m, MenuTextEdits()), 2);
    EXPECT_EQ(slot(51, casual.original.size()), padded(casual.text, casual.original.size()));
    EXPECT_EQ(slot(52, second.original.size()), padded(second.text, second.original.size()));

    // The cursor comes onto Brawl Online: both rows swap, once.
    OnlineCursor(m, 2);
    EXPECT_EQ(ApplyMenuText(m, MenuTextEdits()), 2);
    EXPECT_EQ(slot(51, casual.original.size()), padded(casual.brawl_online, casual.original.size()));
    EXPECT_EQ(slot(52, second.original.size()), padded(second.brawl_online, second.original.size()));
    m.writes = 0;
    EXPECT_EQ(ApplyMenuText(m, MenuTextEdits()), 0);
    EXPECT_EQ(m.writes, 0);

    // Back on With Anyone (cursor 1) or With Friends (0): With Anyone's words again.
    for (const u16 cursor : {u16{1}, u16{0}})
    {
      OnlineCursor(m, 2);
      ApplyMenuText(m, MenuTextEdits());
      OnlineCursor(m, cursor);
      EXPECT_EQ(ApplyMenuText(m, MenuTextEdits()), 2);
      EXPECT_EQ(slot(51, casual.original.size()), padded(casual.text, casual.original.size()));
      EXPECT_EQ(slot(52, second.original.size()), padded(second.text, second.original.size()));
    }

    // Straight from the game's own words to Brawl Online's.
    m = pristine;
    OnlineCursor(m, 2);
    EXPECT_EQ(ApplyMenuText(m, MenuTextEdits()), 2);
    EXPECT_EQ(slot(52, second.original.size()), padded(second.brawl_online, second.original.size()));

    // Anything else in the slot is never touched, whichever way the page was reached.
    m = pristine;
    m.bytes[file + m.Read32(file + 4 * 52) + 9] ^= 1;
    OnlineCursor(m, 2);
    EXPECT_EQ(ApplyMenuText(m, MenuTextEdits()), 1);
    EXPECT_NE(slot(52, second.brawl_online.size()), second.brawl_online);
  }
}

TEST(OrcaOnlineMenuText, TheBoxTakesTheBrawlOnlineWordsToo)
{
  // A box that formatted the Ranked row from the game's own words while the page was reached
  // through Brawl Online gets Brawl Online's words, as the slot does.
  const MenuTextEdit& second = Edit(5, 52, BRAWL_COLOUR);
  std::vector<std::string> five = Placeholders(53);
  five[52] = std::string(second.original);
  FakeMemory m = MainMenu();
  const auto where = WriteArchive(m, {{5, five}});
  WriteDescription(m, where.at(5), 52, BOX_PREFIX + std::string(second.original));
  OnlineCursor(m, 2);
  int in_box = -1;
  EXPECT_EQ(ApplyMenuText(m, MenuTextEdits(), &in_box), 2);
  EXPECT_EQ(in_box, 1);
  const u32 at = BUFFER + static_cast<u32>(BOX_PREFIX.size());
  EXPECT_EQ(Bytes(m, at, second.brawl_online.size()), second.brawl_online);
  EXPECT_EQ(m.Read8(at + static_cast<u32>(second.brawl_online.size())), 0);
}

// Both games boot to the main menu. Brawl's boot goes there through its own
// sequences; Project+'s codeset's "Boot Directly to CSS" takes its Start case's path instead (the
// title, then the main menu), and the title is skipped the same way in both.
TEST(OrcaOnlineMenuBoot, BothGamesBootToTheMainMenu)
{
  const auto brawl = Shipped("RSBE01.patches");
  const auto pplus = Shipped("PPLUS32.patches");
  for (const u32 at : {0x806CA1F8u, 0x806CA204u})
  {
    SCOPED_TRACE(at);
    const auto b = GroupAt(brawl, at);
    const auto p = GroupAt(pplus, at);
    ASSERT_EQ(b.size(), 1u);
    EXPECT_EQ(Originals(b), Originals(p));
    EXPECT_EQ(Values(b), Values(p));
    EXPECT_EQ(b[0].value, 0x38000010u);  // li r0, 16: the title's exit
  }
  // NETBOOST.GCT's "Boot Directly to CSS" in Project+'s memory (0x80550010 + 0x9C10): its
  // no-special-input case becomes its Start case (sqPrizeCheck with 0x14), between two guards.
  const auto boot = GroupAt(pplus, 0x80559C20);
  ASSERT_EQ(boot.size(), 4u);
  EXPECT_EQ(Originals(boot), (std::vector<u32>{0x41A0FF84, 0x38951B54, 0x38A00000, 0x48000038}));
  EXPECT_EQ(Values(boot), (std::vector<u32>{0x41A0FF84, 0x38951C94, 0x38A00014, 0x48000038}));
  // The code's own Start case, which the new words copy (addi r4, r21, 0x1C94; li r5, 0x14).
  EXPECT_FALSE(AnyLineIn(brawl, 0x80550000, 0x80570000));
}

TEST(OrcaOnlineMenuDropIn, SingleTrackModesHoldAFriendsJoin)
{
  for (const char* held : {"sqSingleSimple", "sqSingleAllstar", "sqSingleBoss", "sqEvent",
                           "sqTraining", "sqHomerun", "sqTargetBreak", "sqKumite", "sqAdventure",
                           "sqCoinShooter", "sqEdit", "sqReplay", "sqTyFigDisp"})
  {
    EXPECT_TRUE(SequenceHoldsDropIn(held)) << held;
  }
  for (const char* open : {"sqMenuMain", "sqVsMelee", "sqSpMelee", "sqToMelee", "sqQuMelee",
                           "sqPrizeCheck", "sqTitle", "sqBoot", "sqButton", ""})
  {
    EXPECT_FALSE(SequenceHoldsDropIn(open)) << open;
  }
}

namespace
{
using FriendsMove::Decide;
using FriendsMove::Inputs;
using FriendsMove::Outputs;

// The main menu running with its pages built, port 1 alone, the block's bytes kept.
Inputs OnMenu(int frame)
{
  Inputs in;
  in.present = true;
  in.plugged = 0x01;
  in.scene = "muMenuMain";
  in.sequence = "sqMenuMain";
  in.step = FriendsMove::STEP_RUNNING;
  in.menu_built = true;
  in.frame = frame;
  in.tag = 0xF5;
  in.seen = 0x01;
  return in;
}

// The next boundary's inputs: what `out` wrote (and the menu's exit, if it moved).
Inputs After(Inputs in, const Outputs& out, int frames = 1)
{
  if (!out.keep)
  {
    in.frame += frames;
    return in;
  }
  in.tag = 0xF5;
  in.seen = out.seen;
  in.pending = out.pending;
  in.menu_since = out.menu_since;
  if (out.move)
  {
    in.exit_code = FriendsMove::EXIT_WITH_FRIENDS;
    in.step = FriendsMove::STEP_EXIT;
  }
  in.frame += frames;
  return in;
}

// The same boundary run again on what it wrote (a re-run from the snapshot saved there): the same
// writes, and no second move.
void ExpectIdempotent(const Inputs& in, const Outputs& out)
{
  Inputs again = After(in, out, 0);
  const Outputs second = Decide(again);
  EXPECT_EQ(second.keep, out.keep);
  EXPECT_EQ(second.seen, out.seen);
  EXPECT_EQ(second.pending, out.pending);
  EXPECT_EQ(second.menu_since, out.menu_since);
  EXPECT_FALSE(second.move);
}
}  // namespace

namespace
{
// Runs boundaries from `in` until a move (at most `limit`); the frame it moved at, or -1.
int RunUntilMove(Inputs& in, int limit)
{
  for (int i = 0; i < limit; ++i)
  {
    const Outputs out = Decide(in);
    ExpectIdempotent(in, out);
    const int frame = in.frame;
    in = After(in, out);
    if (out.move)
      return frame;
  }
  return -1;
}
}  // namespace

TEST(OrcaOnlineMenuDropIn, AFriendOnTheMainMenuTakesTheHostToWithFriends)
{
  Inputs in = OnMenu(1000);
  Outputs out = Decide(in);
  EXPECT_TRUE(out.keep);
  EXPECT_EQ(out.menu_since, 0u);  // nobody waiting: nothing counted
  EXPECT_FALSE(out.move);
  ExpectIdempotent(in, out);
  // The friend plugs in at 1100: both see the menu for MENU_SETTLE_FRAMES, then go.
  in = After(in, out, 100);
  in.plugged = 0x03;
  out = Decide(in);
  EXPECT_EQ(out.pending, 1);
  EXPECT_EQ(out.seen, 0x03);
  EXPECT_EQ(out.menu_since, 1101u);
  EXPECT_FALSE(out.move);
  ExpectIdempotent(in, out);
  in = After(in, out);
  EXPECT_EQ(RunUntilMove(in, 100), 1100 + static_cast<int>(FriendsMove::MENU_SETTLE_FRAMES));
  // The scene change: nothing more, with the friend still in.
  in.scene = "scMemoryChange";
  out = Decide(in);
  EXPECT_FALSE(out.move);
  EXPECT_EQ(out.pending, 0);
  in = After(in, out);
  in.scene = "scSelctCharacter";
  in.sequence = "sqVsMelee";
  in.step = FriendsMove::STEP_RUNNING;
  in.exit_code = 0;
  out = Decide(in);
  EXPECT_FALSE(out.move);
  // B back to the main menu with the friend still plugged in: they stay there.
  in = After(in, out, 600);
  in.scene = "muMenuMain";
  in.sequence = "sqMenuMain";
  EXPECT_EQ(RunUntilMove(in, 120), -1);
}

TEST(OrcaOnlineMenuDropIn, AFriendWhoPluggedInDuringTheBootWaitsForTheMenu)
{
  // The friend plugged in during the boot (pending), and the main menu starts at 2000.
  Inputs in = OnMenu(1500);
  in.tag = 0x3A;  // nothing kept yet: the friend's first boundary
  in.scene = "scStrap";
  in.sequence = "sqBoot";
  in.plugged = 0x01;
  Outputs out = Decide(in);
  EXPECT_FALSE(out.keep);  // solo: nothing written
  in.plugged = 0x03;
  out = Decide(in);
  EXPECT_TRUE(out.keep);
  EXPECT_EQ(out.pending, 1);
  EXPECT_FALSE(out.move);
  ExpectIdempotent(in, out);
  in = After(in, out, 500);
  in.scene = "muMenuMain";
  in.sequence = "sqMenuMain";
  EXPECT_EQ(RunUntilMove(in, 100), 2000 + static_cast<int>(FriendsMove::MENU_SETTLE_FRAMES));
}

TEST(OrcaOnlineMenuDropIn, AMenuStillLoadingIsNeverLeft)
{
  // The boot's case (Brawl, measured): the friend plugged in during the boot, the menu starts (its
  // step goes 1) around 1444 and builds its pages at 1502. Leaving it before then destroys a proc
  // table of the heap's fill (Brawl's invalid read at 0x806CEC6C). The menu counts from its build:
  // the move comes MENU_SETTLE_FRAMES after 1502, never MENU_SETTLE_FRAMES after the start.
  Inputs in = OnMenu(1000);
  in.scene = "scTitle";
  in.sequence = "sqTitle";
  in.plugged = 0x03;
  Outputs out = Decide(in);
  EXPECT_EQ(out.pending, 1);
  in = After(in, out, 444);
  // The menu's scene before its start (step 0): the last menu's byte may still read built.
  in.scene = "muMenuMain";
  in.sequence = "sqMenuMain";
  in.step = 0;
  in.menu_built = true;
  out = Decide(in);
  EXPECT_EQ(out.menu_since, 0u);
  EXPECT_EQ(out.pending, 1);
  in = After(in, out);
  // Running and loading: never left, however long it takes.
  in.step = FriendsMove::STEP_RUNNING;
  in.menu_built = false;
  for (; in.frame < 1502;)
  {
    out = Decide(in);
    ExpectIdempotent(in, out);
    EXPECT_FALSE(out.move) << in.frame;
    EXPECT_EQ(out.menu_since, 0u) << in.frame;
    EXPECT_EQ(out.pending, 1) << in.frame;
    in = After(in, out);
  }
  // Built: half a second of it, then both go.
  in.menu_built = true;
  EXPECT_EQ(RunUntilMove(in, 100), 1502 + static_cast<int>(FriendsMove::MENU_SETTLE_FRAMES));

  // A menu coming back from the character select took 121 frames to build: the same, from its
  // build, with the friend who plugged in on the way back.
  in = OnMenu(3000);
  in.menu_built = false;
  in.plugged = 0x03;
  out = Decide(in);
  EXPECT_EQ(out.pending, 1);
  EXPECT_EQ(out.menu_since, 0u);
  in = After(in, out);
  for (int i = 0; i < 120; ++i)
  {
    out = Decide(in);
    ExpectIdempotent(in, out);
    EXPECT_FALSE(out.move) << in.frame;
    EXPECT_EQ(out.menu_since, 0u) << in.frame;
    EXPECT_EQ(out.pending, 1) << in.frame;
    in = After(in, out);
  }
  in.menu_built = true;
  EXPECT_EQ(RunUntilMove(in, 100), 3121 + static_cast<int>(FriendsMove::MENU_SETTLE_FRAMES));
}

TEST(OrcaOnlineMenuDropIn, TheNameKeypadIsNeverLeft)
{
  // Project+, Orca 0.3.38 (reports 6c4ed71a, d3e6d812): the host typed a name (Options > Controls >
  // New entry) when the friend plugged in; leaving the menu with the keypad open crashed both games
  // at 0x80677f54. With the keypad open the friend waits, however long; once it closes, the built
  // menu counts its half second again.
  Inputs in = OnMenu(700);
  in.keypad = true;
  in.plugged = 0x03;
  Outputs out = Decide(in);
  EXPECT_EQ(out.pending, 1);
  EXPECT_EQ(out.menu_since, 0u);
  EXPECT_FALSE(out.move);
  in = After(in, out);
  for (; in.frame < 2000;)
  {
    out = Decide(in);
    ExpectIdempotent(in, out);
    EXPECT_FALSE(out.move) << in.frame;
    EXPECT_EQ(out.menu_since, 0u) << in.frame;
    EXPECT_EQ(out.pending, 1) << in.frame;
    in = After(in, out);
  }
  in.keypad = false;
  EXPECT_EQ(RunUntilMove(in, 100), 2000 + static_cast<int>(FriendsMove::MENU_SETTLE_FRAMES));

  // Opened during the half second: the count starts over once it closes.
  in = OnMenu(3000);
  in.plugged = 0x03;
  out = Decide(in);
  EXPECT_EQ(out.menu_since, 3001u);
  in = After(in, out, 10);
  in.keypad = true;
  out = Decide(in);
  EXPECT_FALSE(out.move);
  EXPECT_EQ(out.menu_since, 0u);
  EXPECT_EQ(out.pending, 1);
  in = After(in, out, 100);
  in.keypad = false;
  EXPECT_EQ(RunUntilMove(in, 100), 3110 + static_cast<int>(FriendsMove::MENU_SETTLE_FRAMES));
}

TEST(OrcaOnlineMenuDropIn, NoMoveForQueueRoomsVersusOrAFriendWhoLeft)
{
  {
    // A queue room's header: never.
    Inputs in = OnMenu(1000);
    in.menu_since = 1;
    in.pending = 1;
    in.plugged = 0x03;
    in.queue = true;
    const Outputs out = Decide(in);
    EXPECT_FALSE(out.move);
    EXPECT_EQ(out.pending, 0);
  }
  {
    // Plugged in on Versus' character select: already there; nothing later on the menu.
    Inputs in = OnMenu(1000);
    in.scene = "scSelctCharacter";
    in.sequence = "sqVsMelee";
    in.plugged = 0x03;
    Outputs out = Decide(in);
    EXPECT_EQ(out.pending, 0);
    in = After(in, out, 300);
    in.scene = "muMenuMain";
    in.sequence = "sqMenuMain";
    for (int i = 0; i < 60; ++i)
    {
      out = Decide(in);
      EXPECT_FALSE(out.move);
      in = After(in, out);
    }
  }
  {
    // Pending, then the friend leaves before the host's menu: nothing.
    Inputs in = OnMenu(1000);
    in.scene = "scMelee";
    in.sequence = "sqSingleSimple";
    in.plugged = 0x03;
    Outputs out = Decide(in);
    EXPECT_EQ(out.pending, 1);
    in = After(in, out, 100);
    in.plugged = 0x01;
    out = Decide(in);
    EXPECT_EQ(out.pending, 0);
  }
  {
    // The block's bytes not kept yet (the dead code, as in every solo game): a friend who plugs in
    // is news, kept from then on.
    Inputs in = OnMenu(1000);
    in.tag = 0x3A;
    in.seen = 0x20;
    in.pending = 0x00;
    in.menu_since = 0x3A200000;
    in.plugged = 0x03;
    Outputs out = Decide(in);
    EXPECT_TRUE(out.keep);
    EXPECT_EQ(out.seen, 0x03);
    EXPECT_EQ(out.pending, 1);
    EXPECT_EQ(out.menu_since, 1001u);
    EXPECT_FALSE(out.move);
    ExpectIdempotent(in, out);
    // Ports plugged in before FIRST_FRIEND_FRAME were there from the start (test ports): no news.
    in.frame = FriendsMove::FIRST_FRIEND_FRAME - 1;
    out = Decide(in);
    EXPECT_TRUE(out.keep);
    EXPECT_EQ(out.seen, 0x03);
    EXPECT_EQ(out.pending, 0);
    // Solo, nothing kept: nothing written at all.
    in.frame = 1000;
    in.plugged = 0x01;
    EXPECT_FALSE(Decide(in).keep);
  }
  {
    // The menu already leaving (its own exit, or a step that isn't running): no move over it.
    Inputs in = OnMenu(1000);
    in.menu_since = 1;
    in.pending = 1;
    in.plugged = 0x03;
    in.exit_code = 1;
    EXPECT_FALSE(Decide(in).move);
    in.exit_code = 0;
    in.step = FriendsMove::STEP_EXIT;
    EXPECT_FALSE(Decide(in).move);
  }
}

// ---- The friends lobby and the queue (ORCA.md "Drop-in", "Online menu") ----

namespace
{
// The main menu with its process step and its "pages built" byte (FriendsMove::MENU_BUILT).
FakeMemory MainMenu(bool built, u32 step = FriendsMove::STEP_RUNNING, u32 exit_code = 0)
{
  FakeMemory m = Scene("muMenuMain", exit_code);
  m.Fill(0x80910000, FriendsMove::MENU_BUILT + 4);
  m.Write32(0x80910000, 0x80920000);
  m.bytes[0x80910000 + FriendsMove::MENU_BUILT] = built ? 1 : 0;
  m.Write32(0x80900288, step);
  m.writes = 0;
  return m;
}

// A character select whose task (scene +0x400) and panels (+0x44) can be read.
FakeMemory CharacterSelect(bool readable)
{
  FakeMemory m = Scene("scSelctCharacter", 30);
  m.Fill(0x80910000, 0x404);
  m.Write32(0x80910000, 0x80920000);
  if (readable)
  {
    m.Fill(0x80930000, 0x50);
    m.Write32(0x80910400, 0x80930000);
  }
  m.writes = 0;
  return m;
}
}  // namespace

namespace
{
// A gfTask at `task` named `name` (its string at task + 0x100), linked to `prev` and `next`.
void Task(FakeMemory& m, u32 task, std::string_view name, u32 prev, u32 next)
{
  m.Fill(task, 0x40);
  m.Write32(task, task + 0x100);
  m.Text(task + 0x100, name);
  m.Write32(task + FriendsMove::TASK_PREV, prev);
  m.Write32(task + FriendsMove::TASK_NEXT, next);
}

// The main menu's process list as Project+ has it on Options > Controls (measured, 0.3.38):
// MainMenuTask, muPanelCtrl, Menu, Menu, and with the keypad open MuName and MuNameRemoteTask.
FakeMemory MenuWithTasks(bool keypad)
{
  FakeMemory m = MainMenu(true);
  m.Write32(0x80910000 + FriendsMove::MENU_TASK, 0x81000000);
  Task(m, 0x81000000, "MainMenuTask", 0, 0x81001000);
  Task(m, 0x81001000, "muPanelCtrl", 0x81000000, 0x81002000);
  Task(m, 0x81002000, "Menu", 0x81001000, 0x81003000);
  Task(m, 0x81003000, "Menu", 0x81002000, keypad ? 0x81004000 : 0);
  if (keypad)
  {
    Task(m, 0x81004000, "MuName", 0x81003000, 0x81005000);
    Task(m, 0x81005000, "MuNameRemoteTask", 0x81004000, 0);
  }
  m.writes = 0;
  return m;
}
}  // namespace

TEST(OmcUnlocks, WaitForProjectPlusAndTheRecord)
{
  FakeMemory m;
  m.Write32(0x805A00E0, 0x90100000);
  m.Write32(0x8004F4A0, 0x38600001);
  m.writes = 0;
  Omc::Hooks::UnlockBrawl(m);
  EXPECT_EQ(m.writes, 0);
  m.Write32(0x90100024, 0x9017B640);
  m.Fill(0x9017B640, 0x1600);
  m.Write32(0x8004F4A0, 0x9421FFF0);  // Brawl before the codes land.
  m.writes = 0;
  Omc::Hooks::UnlockBrawl(m);
  EXPECT_EQ(m.writes, 0);
}

TEST(OmcUnlocks, LiveBoKeepsStageFlags)
{
  constexpr u32 record = 0x9017B640;
  FakeMemory m;
  m.Write32(0x805A00E0, 0x90100000);
  m.Write32(0x90100024, record);
  m.Write32(0x8004F4A0, 0x38600001);
  m.Fill(record, 0x1600);
  m.Write32(record + 0x18, 0x00000005);
  Omc::Hooks::UnlockBrawl(m, false);
  EXPECT_EQ(m.Read32(record + 0x18), 0x00000005u);
  EXPECT_EQ(m.Read32(record), 0xFFFFFFFFu);
  EXPECT_EQ(m.Read32(record + 0x1528), 0x02020202u);
  Omc::Hooks::UnlockBrawl(m);
  EXPECT_EQ(m.Read32(record + 0x18) & 0xFFF, 0xFFFu);
}

namespace
{
constexpr u32 OWN_RECORD = 0x9017B640;
FakeMemory PlayerRecord()
{
  FakeMemory m;
  m.Write32(0x805A00E0, 0x90100000);
  m.Write32(0x90100024, OWN_RECORD);
  m.Write32(0x8004F4A0, 0x38600001);
  m.Fill(OWN_RECORD, 0x1600);
  // A player partway: some fighters, stages and prizes, challenge 1 met and 5 done.
  m.Write32(OWN_RECORD, 0x00000FFF);
  m.Write32(OWN_RECORD + 4, 0xABCD0007);
  m.Write32(OWN_RECORD + 0x18, 0x12340003);
  m.Write32(OWN_RECORD + 0x250, 0x80000001);
  m.Write8(OWN_RECORD + 0x1528, 1);
  m.Write8(OWN_RECORD + 0x152C, 2);
  return m;
}
}  // namespace

TEST(OmcUnlocks, ThePlayersOwnValuesComeBackExactly)
{
  FakeMemory m = PlayerRecord();
  const auto own_bytes = m.bytes;
  FakeMemory unlocked = m;
  Omc::Hooks::UnlockBrawl(unlocked);

  Omc::OwnUnlocks own;
  // Every boundary: unlocked for whatever session opens there, then the player's own again.
  for (int boundary = 0; boundary < 3; ++boundary)
  {
    Omc::Hooks::UnlockBrawl(m, true, &own);
    EXPECT_EQ(m.bytes, unlocked.bytes);
    EXPECT_TRUE(own.Held());
    ASSERT_TRUE(own.Restore(m));
    EXPECT_EQ(m.bytes, own_bytes);
    EXPECT_FALSE(own.Held());
  }
  // What the game changes in between is the player's, also in the words we share with it.
  m.Write8(OWN_RECORD + 0x1529, 1);
  m.Write32(OWN_RECORD + 4, 0xABCE000F);
  const auto changed = m.bytes;
  Omc::Hooks::UnlockBrawl(m, true, &own);
  m.Write32(OWN_RECORD + 0x100, 77);  // a counter, while everything is unlocked
  ASSERT_TRUE(own.Restore(m));
  EXPECT_EQ(m.Read32(OWN_RECORD + 0x100), 77u);
  m.Write32(OWN_RECORD + 0x100, 0);
  EXPECT_EQ(m.bytes, changed);
}

// The save's check reads the same words from the file. One it doesn't know would let ours in.
TEST(OmcUnlocks, EveryWordWeChangeIsSeenInTheRecordsFile)
{
  const auto file = [](const FakeMemory& m) {
    std::vector<u8> bytes(50816);
    bytes[6] = 0xC6;
    bytes[7] = 0x60;
    for (u32 i = 0; i < 0x1600; ++i)
      bytes[8 + i] = m.Read8(OWN_RECORD + i);
    return Orca::ReadRecordUnlocks(bytes.data(), bytes.size());
  };
  const FakeMemory player = PlayerRecord();
  const auto own = file(player);
  ASSERT_TRUE(own);
  FakeMemory unlocked = player;
  Omc::Hooks::UnlockBrawl(unlocked);
  int changed = 0;
  for (u32 at = OWN_RECORD; at < OWN_RECORD + 0x1600; at += 4)
  {
    if (unlocked.Read32(at) == player.Read32(at))
      continue;
    ++changed;
    FakeMemory one = player;
    one.Write32(at, unlocked.Read32(at));
    EXPECT_NE(file(one), own) << std::hex << at - OWN_RECORD;
  }
  EXPECT_EQ(changed, 42);
  // Bits of the player's own beside ours, and everything else, don't count.
  FakeMemory other = player;
  other.Write32(OWN_RECORD + 4, 0x12340007);
  other.Write32(OWN_RECORD + 0x100, 77);
  EXPECT_EQ(file(other), own);
}

TEST(OmcUnlocks, ASaveLoadedOverTheUnlocksMakesTheRunUncertain)
{
  // Seen at the next unlock, and seen when the values should go back.
  for (const bool unlock_again : {true, false})
  {
    FakeMemory m = PlayerRecord();
    Omc::OwnUnlocks own;
    Omc::Hooks::UnlockBrawl(m, true, &own);
    m.Write8(OWN_RECORD + 0x1528, 0);
    if (unlock_again)
      Omc::Hooks::UnlockBrawl(m, true, &own);
    const auto before = m.bytes;
    EXPECT_FALSE(own.Restore(m));
    EXPECT_TRUE(own.Uncertain());
    EXPECT_EQ(m.bytes, before);
    Omc::Hooks::UnlockBrawl(m, true, &own);
    EXPECT_FALSE(own.Restore(m));  // for good
  }
  // A session opened while the save could still load: a fully unlocked save would look like ours.
  FakeMemory m = PlayerRecord();
  Omc::OwnUnlocks own;
  Omc::Hooks::UnlockBrawl(m, true, &own);
  own.LoseTrack();
  EXPECT_FALSE(own.Restore(m));
}

// A start straight into a room: the save loads over the player's own values, then everything is
// open for the match, and afterwards the player's own values can still come back.
TEST(OmcUnlocks, ASaveThatLoadsWhileARoomIsOpenIsStillThePlayersOwn)
{
  FakeMemory m = PlayerRecord();
  const auto saved = m.bytes;
  m.Fill(OWN_RECORD, 0x1600);  // the game's blank record, before its save is there
  Omc::OwnUnlocks own;
  EXPECT_FALSE(own.Loose(m));
  Omc::Hooks::UnlockBrawl(m, true, &own);
  ASSERT_TRUE(own.Restore(m));
  EXPECT_TRUE(own.Loose(m));
  m.bytes = saved;  // loaded
  Omc::Hooks::UnlockBrawl(m, true, &own);
  EXPECT_FALSE(own.Loose(m));
  EXPECT_FALSE(own.Uncertain());
  FakeMemory unlocked = PlayerRecord();
  Omc::Hooks::UnlockBrawl(unlocked);
  EXPECT_EQ(m.bytes, unlocked.bytes);
  ASSERT_TRUE(own.Restore(m));
  EXPECT_EQ(m.bytes, saved);
}

TEST(OmcUnlocks, CharacterSelectNeverOpensOnThePlayersOwnUnlocks)
{
  EXPECT_FALSE(Omc::OwnValuesBelong("muMenuMain", FriendsMove::STEP_EXIT, "", false));
  for (const auto pending : {"", "scSelctCharacter", "scMelee", "scVsResult"})
    EXPECT_FALSE(Omc::OwnValuesBelong("scMemoryChange", 1, pending, false)) << pending;
  EXPECT_FALSE(Omc::OwnValuesBelong("scMemoryChange", 1, "scSelctCharacter", true));
  for (const auto scene : {"", "scTitle", "scSelctCharacter", "scSelStage", "scMelee", "scVsResult",
                           "scPrizeInfo", "scClearGetter"})
    EXPECT_FALSE(Omc::OwnValuesBelong(scene, 1, "muMenuMain", false)) << scene;
}

TEST(OmcUnlocks, SettingUpATagAndGoingBackKeepsThePlayersOwnValuesInPlace)
{
  EXPECT_TRUE(Omc::OwnValuesBelong("scBoot", 1, "", false));
  EXPECT_TRUE(Omc::OwnValuesBelong("muMenuMain", FriendsMove::STEP_RUNNING, "", false));
  EXPECT_TRUE(Omc::OwnValuesBelong("scMemoryChange", 1, "scButton", false));
  for (const u32 step : {0u, 1u, 2u})
    EXPECT_TRUE(Omc::OwnValuesBelong("scButton", step, "", true)) << step;
  EXPECT_TRUE(Omc::OwnValuesBelong("scMemoryChange", 1, "", true));
  EXPECT_TRUE(Omc::OwnValuesBelong("scMemoryChange", 1, "muMenuMain", true));
  EXPECT_TRUE(Omc::OwnValuesBelong("muMenuMain", 0, "", false));  // its files still load
}

TEST(OmcUnlocks, WithASessionOpenTheyReturnOnlyBetweenMatches)
{
  EXPECT_TRUE(Omc::OwnValuesMayReturn(false, true, false));
  EXPECT_FALSE(Omc::OwnValuesMayReturn(false, false, false));  // being set up, or loading
  EXPECT_FALSE(Omc::OwnValuesMayReturn(false, true, true));    // over, still in the match scene
  EXPECT_FALSE(Omc::OwnValuesMayReturn(false, false, true));
  for (const bool waiting : {false, true})
    EXPECT_TRUE(Omc::OwnValuesMayReturn(true, waiting, false));
}

// B on an online character select: the session closes a frame after the menu opened when a game was
// already over, else a second later. The game writes the tag made there about a second after B.
TEST(OmcUnlocks, ATagMadeOnAnOnlineCharacterSelectCountsAfterLeavingWithB)
{
  constexpr auto RECORD = "/title/00010000/52534245/data/autosv0.bin";
  using Op = Orca::PPlusWrites::Op;
  FakeMemory unlocked = PlayerRecord();
  Omc::Hooks::UnlockBrawl(unlocked);
  for (const int open_for : {1, 60, 1000})
  {
    SCOPED_TRACE(open_for);
    FakeMemory m = PlayerRecord();
    const auto own_bytes = m.bytes;
    Omc::OwnUnlocks own;
    Orca::PPlusWrites writes("session", true);
    u64 tick = 0;
    // As Hooks::FrameBoundary: everything is open for the session, the player's own only after it.
    const auto boundary = [&](std::string_view scene, u32 step, std::string_view pending,
                              bool alone) {
      Omc::Hooks::UnlockBrawl(m, true, &own);
      EXPECT_EQ(m.bytes, unlocked.bytes);
      if (Omc::OwnValuesMayReturn(alone, true, false) &&
          Omc::OwnValuesBelong(scene, step, pending, false))
      {
        EXPECT_TRUE(own.Restore(m));
      }
      writes.Unlocks(!own.Held(), ++tick, 60, scene == "muMenuMain");
    };
    for (int i = 0; i < 100; ++i)
      boundary("scSelctCharacter", 1, "", false);
    EXPECT_EQ(m.bytes, unlocked.bytes);
    for (int i = 0; i < 20; ++i)
      boundary("scMemoryChange", 1, "muMenuMain", false);
    for (int i = 0; i < 40; ++i)
      boundary("muMenuMain", FriendsMove::STEP_RUNNING, "", i >= open_for);
    EXPECT_EQ(m.bytes, own_bytes);
    writes.Observe("session", RECORD, Op::Write, 1, tick, 0, 50816);
    writes.Observe("session", RECORD, Op::Close, 1, tick);
    EXPECT_TRUE(writes.Unsure().empty());
    EXPECT_EQ(writes.LastUnsure(), nullptr);

    // On to the next select, still or again in a session: open well before it builds its screen.
    boundary("muMenuMain", FriendsMove::STEP_EXIT, "", false);
    EXPECT_EQ(m.bytes, unlocked.bytes);
    boundary("scMemoryChange", 1, "scSelctCharacter", false);
    EXPECT_EQ(m.bytes, unlocked.bytes);
    EXPECT_FALSE(own.Uncertain());
  }
}

TEST(OmcUnlocks, AFullyUnlockedPlayerIsNeverTouched)
{
  FakeMemory m = PlayerRecord();
  Omc::Hooks::UnlockBrawl(m);
  m.writes = 0;
  Omc::OwnUnlocks own;
  Omc::Hooks::UnlockBrawl(m, true, &own);
  EXPECT_FALSE(own.Held());
  own.LoseTrack();
  EXPECT_TRUE(own.Restore(m));
  EXPECT_EQ(m.writes, 0);
}

namespace
{
FakeMemory SaveQuestion()
{
  FakeMemory m;
  constexpr std::array<u32, 6> words{0x80030068, 0x83E3005C, 0x2C000000,
                                     0x4182001C, 0x7C030378, 0x4AF193ED};
  for (u32 i = 0; i < words.size(); ++i)
    m.Write32(0x811A6430 + 4 * i, words[i]);
  return m;
}
}  // namespace

TEST(OmcFirstSave, AnswersBothPagesOutOfSightUntilTheMenu)
{
  const FakeMemory m = SaveQuestion();
  Omc::FirstSave first;
  int presses = 0;
  const auto frame = [&](std::string_view scene, bool written, bool writing) {
    EXPECT_TRUE(first.Frame(m, scene, written, writing));
    ASSERT_TRUE(first.Input().has_value());
    presses += *first.Input();
  };
  for (int i = 0; i < 100; ++i)
    frame("scBoot", false, false);
  EXPECT_EQ(presses, 2);
  first.Release();  // a frame that belongs to a session
  EXPECT_FALSE(first.Input().has_value());
  // The game writes, however long it takes: no more presses, and none of the player's either.
  presses = 0;
  for (int i = 0; i < 900; ++i)
    frame("scBoot", true, true);
  EXPECT_EQ(presses, 0);
  // "A new save file was created."
  for (int i = 0; i < 40; ++i)
    frame("scBoot", true, false);
  EXPECT_EQ(presses, 1);
  presses = 0;
  frame("", true, false);
  frame("scTitle", true, false);
  EXPECT_EQ(presses, 0);
  EXPECT_FALSE(first.Done());
  EXPECT_FALSE(first.Frame(m, "muMenuMain", true, false));
  EXPECT_FALSE(first.Input().has_value());
  EXPECT_TRUE(first.Done());
  // Never a second time in this run.
  EXPECT_FALSE(first.Frame(m, "scBoot", false, false));
  EXPECT_FALSE(first.Input().has_value());
}

TEST(OmcFirstSave, HandsThePadBackWhenNothingIsWritten)
{
  const FakeMemory m = SaveQuestion();
  Omc::FirstSave first;
  for (u32 frame = 0; frame < Omc::FirstSave::LAST_PRESS_FRAME; ++frame)
    EXPECT_TRUE(first.Frame(m, "scBoot", false, false));
  EXPECT_FALSE(first.Frame(m, "scBoot", false, false));
  EXPECT_FALSE(first.Input().has_value());
}

// Every try writes a little and fails: the counts go on, so the player sees the game's page.
TEST(OmcFirstSave, HandsThePadBackWhenTheGameFailsAgainAndAgain)
{
  const FakeMemory m = SaveQuestion();
  Omc::FirstSave first;
  EXPECT_TRUE(first.Frame(m, "scBoot", false, false));
  int hidden = 0;
  while (hidden < 10000 && first.Frame(m, "scBoot", true, hidden % 100 < 50))
    ++hidden;
  EXPECT_LT(hidden, 600);
  EXPECT_FALSE(first.Input().has_value());
}

TEST(OmcFirstSave, AnAbandonedWriterCannotHoldThePadForever)
{
  const FakeMemory m = SaveQuestion();
  Omc::FirstSave first;
  for (int i = 0; i < 4000 && !first.Done(); ++i)
    first.Frame(m, "scBoot", true, true);
  EXPECT_TRUE(first.Done());
  EXPECT_FALSE(first.Input());
  Orca::PPlusWrites writes("session", false);
  writes.Observe("session", std::string(Orca::PPlusWrites::DATA) + "/collect.vff",
                 Orca::PPlusWrites::Op::Write, 1, 100);
  ASSERT_TRUE(writes.Writing(5000));
  EXPECT_EQ(first.MenuNotice(writes, 5000, false, false, true), Omc::FirstSave::NOT_MADE);
  EXPECT_FALSE(first.MenuNotice(writes, 5001, false, false, true));
}

TEST(OmcFirstSave, NeverStaysOutOfSightWithoutTheBootScene)
{
  Omc::FirstSave first;
  for (u32 frame = 0; frame < Omc::FirstSave::LAST_FRAME_ELSEWHERE; ++frame)
  {
    EXPECT_TRUE(first.Frame(FakeMemory{}, "scSomething", false, false));
    EXPECT_FALSE(first.Input().has_value());
  }
  EXPECT_FALSE(first.Frame(FakeMemory{}, "scSomething", false, false));
}

TEST(OmcFirstSave, OnlyTheQuestionWeKnow)
{
  Omc::FirstSave first;
  EXPECT_TRUE(first.Frame(FakeMemory{}, "scBoot", false, false));  // the module isn't loaded yet
  EXPECT_FALSE(first.Input().has_value());
  FakeMemory skipped = SaveQuestion();
  skipped.Write32(0x811A6430, 0x38000000);
  EXPECT_TRUE(first.Frame(skipped, "scBoot", false, false));
  EXPECT_FALSE(first.Input().has_value());
  EXPECT_FALSE(first.Asked());
  EXPECT_TRUE(first.Frame(SaveQuestion(), "scBoot", false, false));
  EXPECT_TRUE(first.Asked());
  EXPECT_TRUE(first.Input().has_value());

  Omc::FirstSave menu;
  EXPECT_FALSE(menu.Frame(SaveQuestion(), "muMenuMain", false, false));
  EXPECT_FALSE(menu.Frame(SaveQuestion(), "scBoot", false, false));
}

TEST(OmcUnlocks, NewRecordAndLaterSaveLoadChangeOnlyUnlocks)
{
  constexpr u32 record = 0x9017B640;
  FakeMemory m;
  m.Write32(0x805A00E0, 0x90100000);
  m.Write32(0x90100024, record);
  m.Write32(0x8004F4A0, 0x38600001);
  for (const u8 fill : {u8{0}, u8{0xA5}})
  {
    for (u32 i = 0; i < 0x1600; ++i)
      m.Write8(record + i, fill);
    FakeMemory expected = m;
    expected.Write32(record, 0xFFFFFFFF);
    expected.Write32(record + 4, fill ? 0xA5A5A7FF : 0x3FF);
    expected.Write32(record + 0x18, fill ? 0xA5A5AFFF : 0xFFF);
    for (u32 i = 0x24C; i < 0x264; ++i)
      expected.Write8(record + i, 0xFF);
    expected.Write32(record + 0x264, fill ? 0xA5A5AFFF : 0xFFF);
    for (u32 i = 0; i < 128; ++i)
      expected.Write8(record + 0x1528 + i, 2);

    Omc::Hooks::UnlockBrawl(m);
    EXPECT_EQ(m.bytes, expected.bytes);
    m.writes = 0;
    Omc::Hooks::UnlockBrawl(m);
    EXPECT_EQ(m.writes, 0);
  }
}

namespace
{
void SetSequence(FakeMemory& m, std::string_view name)
{
  m.Write32(0x80900010, 0x80930000);
  m.Write32(0x80930000, 0x80940000);
  m.Text(0x80940000, name);
  m.writes = 0;
}
}  // namespace

TEST(OmcPlayOnline, PairingOverAnUnlockReachesVersus)
{
  namespace Exit = Omc::SelectExit;
  Exit::Entry entry;
  for (const auto scene : {"scVsResult", "scClearGetter", "scPrizeInfo"})
  {
    auto m = Scene(scene, 0);
    SetSequence(m, "sqPrizeCheck");
    const bool board = std::string_view(scene) == "scClearGetter";
    if (board)
    {
      m.Write32(0x80910014, 1);
      m.Write32(0x80910008, 0x80950000);
      m.Write32(0x8095003C, 0x80456CAC);
      m.Write32(0x809500F8, 1);
      m.writes = 0;
    }
    bool pressed = false, released = false;
    for (int frame = 0; frame < 40; ++frame)
    {
      EXPECT_FALSE(entry.Advance(m));
      ASSERT_TRUE(Exit::Pad());
      pressed |= Exit::Pad()->button == (board ? PAD_BUTTON_B : PAD_BUTTON_A);
      released |= pressed && Exit::Pad()->button == 0;
    }
    EXPECT_TRUE(pressed && released);
    EXPECT_EQ(m.writes, board ? 4 : 0);
    if (board)
      EXPECT_EQ(m.Read32(0x809500F8), 0u);
  }
  // The last match's select may come back first. Leave it without starting a pick.
  for (const auto scene : {"scSelStage", "scSelctCharacter"})
  {
    auto m = Scene(scene, 0);
    SetSequence(m, "sqVsMelee");
    EXPECT_FALSE(entry.Advance(m));
    ASSERT_TRUE(Exit::Pad());
    EXPECT_EQ(Exit::Pad()->button, PAD_BUTTON_B);
  }
  for (auto m : {Scene("scMemoryChange", 0), MainMenu(false)})
  {
    SetSequence(m, "sqMenuMain");
    EXPECT_FALSE(entry.Advance(m));
    EXPECT_FALSE(Exit::Pad());
    EXPECT_EQ(m.writes, 0);
  }
  auto menu = MenuWithTasks(false);
  SetSequence(menu, "sqMenuMain");
  EXPECT_FALSE(entry.Advance(menu));
  EXPECT_TRUE(entry.requested);
  EXPECT_FALSE(Exit::Pad());
  EXPECT_EQ(menu.Read32(0x80900284), 1u);
  EXPECT_FALSE(entry.Advance(menu));
  auto select = Scene("scSelctCharacter", 0);
  SetSequence(select, "sqTraining");
  entry.deadline_us = Exit::Entry::TIMEOUT_US;
  entry.pad_frames = Exit::LIMIT_FRAMES;
  EXPECT_FALSE(entry.Advance(select));
  EXPECT_TRUE(Exit::Pad());
  SetSequence(select, "sqVsMelee");
  EXPECT_TRUE(entry.Advance(select));
  EXPECT_FALSE(Exit::Pad());
}

TEST(OmcPlayOnline, BackOutOfMusicAndControlsBeforeLeavingOrSwitchingRooms)
{
  namespace Exit = Omc::SelectExit;
  for (bool enter : {false, true})
  {
    Exit::Entry entry;
    auto music = MainMenu(true);
    music.Write32(0x809103D0, 12);
    for (auto menu : {music, MenuWithTasks(true)})
    {
      SetSequence(menu, "sqMenuMain");
      EXPECT_FALSE(entry.Advance(menu, enter));
      ASSERT_TRUE(Exit::Pad());
      EXPECT_EQ(Exit::Pad()->button, PAD_BUTTON_B);
      EXPECT_EQ(menu.writes, 0);
    }
    auto menu = MainMenu(true);
    SetSequence(menu, "sqMenuMain");
    EXPECT_EQ(entry.Advance(menu, enter), !enter);
    EXPECT_EQ(menu.Read32(0x80900284), enter ? 1u : 0u);
    EXPECT_FALSE(Exit::Pad());
  }
}

// w5x4g: the room's next offer found every machine on a 2v2's results, and the way out pressed
// only P1 (the second seat P2), so P3 and P4 kept them up for good. Each machine drives every
// fighter between matches: the way out confirms each port the last match played, then leaves the
// select it comes to with port 0 alone, as before, and takes the main menu's Versus exit.
TEST(OmcPlayOnline, AGroupsResultsArePressedThroughForEveryFighter)
{
  namespace Exit = Omc::SelectExit;
  // Each port's presses and let-gos over 40 frames of `screen`.
  const auto press = [](Exit::Entry& entry, FakeMemory& screen) {
    std::array<int, 4> presses{}, held{};
    for (int frame = 0; frame < 40; ++frame)
    {
      EXPECT_FALSE(entry.Advance(screen));
      for (int port = 0; port < 4; ++port)
      {
        const auto pad = Exit::Pad(port);
        if (!pad)
          continue;
        EXPECT_EQ(pad->button & ~PAD_BUTTON_A, 0) << port;
        presses[port] += (pad->button & PAD_BUTTON_A) && !held[port];
        held[port] = pad->button & PAD_BUTTON_A;
      }
    }
    return presses;
  };

  Exit::Entry entry;
  entry.results = Exit::ResultsPorts(true, 0b1111);
  auto results = Scene("scVsResult", 0);
  SetSequence(results, "sqVsMelee");
  const auto presses = press(entry, results);
  // Pressed and let go again and again, as port 0 always was.
  const int n = presses[0];
  EXPECT_GE(n, 2);
  EXPECT_EQ(presses, (std::array<int, 4>{n, n, n, n}));
  EXPECT_EQ(results.writes, 0);

  // The next select: hold B on P1 alone. The others' tokens stay where they are.
  auto select = Scene("scSelctCharacter", 0);
  SetSequence(select, "sqVsMelee");
  EXPECT_FALSE(entry.Advance(select));
  ASSERT_TRUE(Exit::Pad(0));
  EXPECT_EQ(Exit::Pad(0)->button, PAD_BUTTON_B);
  for (int port = 1; port < 4; ++port)
    EXPECT_FALSE(Exit::Pad(port)) << port;

  auto menu = MenuWithTasks(false);
  SetSequence(menu, "sqMenuMain");
  EXPECT_FALSE(entry.Advance(menu));
  EXPECT_TRUE(entry.requested);
  EXPECT_EQ(menu.Read32(0x80900284), 1u);
  for (int port = 0; port < 4; ++port)
    EXPECT_FALSE(Exit::Pad(port)) << port;

  // Ports 1 and 3 only (a group 1v1 there): the others stay the player's, or nobody's.
  Exit::Entry pair;
  pair.results = Exit::ResultsPorts(true, 0b0101);
  results = Scene("scVsResult", 0);
  SetSequence(results, "sqVsMelee");
  EXPECT_EQ(press(pair, results), (std::array<int, 4>{n, 0, n, 0}));

  // An OMC0 pairing as before: port 0 alone; its second seat confirms port 1.
  Exit::Entry plain;
  results = Scene("scVsResult", 0);
  SetSequence(results, "sqVsMelee");
  EXPECT_EQ(press(plain, results), (std::array<int, 4>{n, 0, 0, 0}));
  Exit::Stop();
}

TEST(OmcPlayOnline, UnknownScreensKeepThePadAndAStubbornScreenGetsItBack)
{
  namespace Exit = Omc::SelectExit;
  Exit::Entry entry;
  for (const auto scene : {"scClearGetter", "scMelee", "scMemoryChange", "unknown"})
  {
    auto m = Scene(scene, 0);
    SetSequence(m, "sqTraining");
    EXPECT_FALSE(entry.Advance(m));
    EXPECT_FALSE(Exit::Pad());
    EXPECT_EQ(m.writes, 0);
  }
  auto title = Scene("scTitle", 0);
  SetSequence(title, "sqTitle");
  EXPECT_FALSE(entry.Advance(title));
  ASSERT_TRUE(Exit::Pad());
  EXPECT_EQ(Exit::Pad()->button, PAD_BUTTON_START);
  for (u32 frame = 1; frame <= Exit::LIMIT_FRAMES; ++frame)
    EXPECT_FALSE(entry.Advance(title));
  EXPECT_FALSE(Exit::Pad());
  auto menu = MenuWithTasks(false);
  SetSequence(menu, "sqMenuMain");
  EXPECT_FALSE(entry.Advance(menu));
  EXPECT_TRUE(entry.requested);
}

TEST(OmcPlayOnline, ReadyOpponentTakesTheBuiltMainMenuToLocalVersusOnce)
{
  FakeMemory menu = MenuWithTasks(false);
  SetSequence(menu, "sqMenuMain");
  menu.track_writes = true;
  EXPECT_TRUE(RequestVersus(menu));
  EXPECT_EQ(menu.Read32(0x80900284), 1u);  // Group > Brawl, no online pick.
  EXPECT_EQ(menu.Read32(0x80900288), FriendsMove::STEP_EXIT);
  EXPECT_FALSE(RequestVersus(menu));
  EXPECT_EQ(menu.recorded, (std::vector<u32>{0x80900284, 0x80900285, 0x80900286, 0x80900287,
                                             0x80900288, 0x80900289, 0x8090028A, 0x8090028B}));

  for (auto m : {MainMenu(false), MainMenu(true, 0), MainMenu(true, FriendsMove::STEP_EXIT),
                 MainMenu(true, FriendsMove::STEP_RUNNING, 30), MenuWithTasks(true),
                 Scene("scMelee", 0), Scene("scVsResult", 0), CharacterSelect(true)})
  {
    SetSequence(m, "sqMenuMain");
    EXPECT_FALSE(RequestVersus(m));
    EXPECT_EQ(m.writes, 0);
  }
  menu = MainMenu(true);
  SetSequence(menu, "sqVsMelee");
  EXPECT_FALSE(RequestVersus(menu));
  EXPECT_EQ(menu.writes, 0);
}

TEST(OrcaOnlineMenuDropIn, ReadsTheNameKeypadFromTheMenusTasks)
{
  using FriendsMove::KeypadOpen;
  EXPECT_TRUE(KeypadOpen(MenuWithTasks(true), 0x80910000));
  EXPECT_FALSE(KeypadOpen(MenuWithTasks(false), 0x80910000));
  // Linked before the menu's task: found the other way.
  {
    FakeMemory m = MenuWithTasks(false);
    Task(m, 0x81004000, "MuName", 0, 0x81000000);
    m.Write32(0x81000000 + FriendsMove::TASK_PREV, 0x81004000);
    EXPECT_TRUE(KeypadOpen(m, 0x80910000));
  }
  // Only that exact name: another task whose name starts with it is not the keypad.
  {
    FakeMemory m = MenuWithTasks(false);
    Task(m, 0x81004000, "MuNameRemoteTask", 0x81003000, 0);
    m.Write32(0x81003000 + FriendsMove::TASK_NEXT, 0x81004000);
    EXPECT_FALSE(KeypadOpen(m, 0x80910000));
  }
  // A loop in the links, unmapped links or names, no task: false, and the walk ends.
  {
    FakeMemory m = MenuWithTasks(false);
    m.Write32(0x81003000 + FriendsMove::TASK_NEXT, 0x81001000);
    EXPECT_FALSE(KeypadOpen(m, 0x80910000));
    m.Write32(0x81003000 + FriendsMove::TASK_NEXT, 0x8F000000);
    EXPECT_FALSE(KeypadOpen(m, 0x80910000));
    m.Write32(0x81003000 + FriendsMove::TASK_NEXT, 0x81004000);
    Task(m, 0x81004000, "MuName", 0x81003000, 0);
    m.Write32(0x81004000, 0x8F000000);
    EXPECT_FALSE(KeypadOpen(m, 0x80910000));
  }
  EXPECT_FALSE(KeypadOpen(MainMenu(true), 0x80910000));
  EXPECT_FALSE(KeypadOpen(FakeMemory{}, 0x80910000));
  // Reading never writes.
  FakeMemory m = MenuWithTasks(true);
  (void)KeypadOpen(m, 0x80910000);
  EXPECT_EQ(m.writes, 0);
}

TEST(OrcaOnlineMenuFresh, LocalVersusExcludesOnlinePicksAndOtherSequences)
{
  for (const auto scene : {"scSelctCharacter", "scSelctStage", "scMelee", "scVsResult"})
  {
    FakeMemory m = Scene(scene, 0);
    m.Write32(0x80900010, 0x80930000);
    m.Write32(0x80930000, 0x80940000);
    m.Write32(0x80930018, 0xCCCCCCCC);
    m.Text(0x80940000, "sqTraining");
    EXPECT_FALSE(FreshMove::Read(m).local_versus);
    m.Text(0x80940000, "sqVsMelee");
    EXPECT_TRUE(FreshMove::Read(m).local_versus);
    for (u32 pick : {24u, 25u, 26u, 27u, 30u, 31u, 32u, 33u})
    {
      m.Write32(0x80930018, pick);
      EXPECT_FALSE(FreshMove::Read(m).local_versus) << pick;
    }
  }
}

TEST(OrcaOnlineMenuFresh, ReadsTheBuiltMainMenuAndTheCharacterSelect)
{
  using FreshMove::Read;
  EXPECT_TRUE(Read(MainMenu(true)).menu_built);
  EXPECT_FALSE(Read(MainMenu(true)).css);
  // Still loading, leaving, or an exit already chosen: not a menu to leave.
  EXPECT_FALSE(Read(MainMenu(false)).menu_built);
  EXPECT_FALSE(Read(MainMenu(true, FriendsMove::STEP_EXIT)).menu_built);
  EXPECT_FALSE(Read(MainMenu(true, FriendsMove::STEP_RUNNING, 30)).menu_built);
  EXPECT_FALSE(Read(Scene("scMemoryChange", 30)).menu_built);
  EXPECT_TRUE(Read(CharacterSelect(true)).css);
  EXPECT_FALSE(Read(CharacterSelect(false)).css);
  EXPECT_FALSE(Read(CharacterSelect(true)).menu_built);
  EXPECT_EQ(Read(FakeMemory{}), FreshMove::Seen{});
  // Reading never writes.
  FakeMemory m = MainMenu(true);
  (void)Read(m);
  EXPECT_EQ(m.writes, 0);
}

TEST(OrcaOnlineMenuFresh, AFreshStartLeavesOnlyABuiltMainMenuWithItsExit)
{
  for (const u32 exit : {25u, 30u, 31u})
  {
    SCOPED_TRACE(exit);
    FakeMemory m = MainMenu(true);
    ASSERT_TRUE(FreshMove::Apply(m, exit));
    // The menu's own exit: the code, then the step.
    EXPECT_EQ(m.Read32(0x80900284), exit);
    EXPECT_EQ(m.Read32(0x80900288), FriendsMove::STEP_EXIT);
    EXPECT_EQ(ReadMenuState(m).exit_code, exit);
    // The same frame again (a re-run) writes nothing more.
    const int writes = m.writes;
    EXPECT_FALSE(FreshMove::Apply(m, exit));
    EXPECT_EQ(m.writes, writes);
  }
  // Only the exits a fresh start takes.
  for (const u32 exit : {0u, 24u, 26u, 27u, 29u, 32u})
  {
    FakeMemory m = MainMenu(true);
    EXPECT_FALSE(FreshMove::Apply(m, exit)) << exit;
    EXPECT_EQ(m.writes, 0);
  }
  // Only a built main menu with no exit chosen, never anywhere else.
  for (FakeMemory m : {MainMenu(false), MainMenu(true, FriendsMove::STEP_EXIT),
                       MainMenu(true, FriendsMove::STEP_RUNNING, 25), CharacterSelect(true),
                       Scene("scMemoryChange", 30)})
  {
    EXPECT_FALSE(FreshMove::Apply(m, 30));
    EXPECT_EQ(m.writes, 0);
  }
}

namespace
{
// Brawl's two mtRand objects at their addresses: the vtable word, then the seed.
FakeMemory Generators(u32 default_seed, u32 menu_seed)
{
  FakeMemory m;
  for (const auto& [rng, seed] :
       {std::pair{FreshMove::RNG_DEFAULT, default_seed}, std::pair{FreshMove::RNG_MENU, menu_seed}})
  {
    m.Fill(rng, 8);
    m.Write32(rng, FreshMove::RNG_VTABLE);
    m.Write32(rng + FreshMove::RNG_SEED, seed);
  }
  m.writes = 0;
  return m;
}
}  // namespace

TEST(OrcaOnlineMenuFresh, AHistorysSeedStartsBothRandomNumberGenerators)
{
  // The canonical boot's own numbers (2026-10-09, P+ through the app: the menus' 207d5b71).
  FakeMemory m = Generators(0x4C561667, 0x207D5B71);
  ASSERT_TRUE(FreshMove::ApplySeed(m, 0x12345678));
  const u32 fight = m.Read32(FreshMove::RNG_DEFAULT + FreshMove::RNG_SEED);
  const u32 menu = m.Read32(FreshMove::RNG_MENU + FreshMove::RNG_SEED);
  EXPECT_EQ(fight, FreshMove::RngSeed(0x12345678, FreshMove::RNG_DEFAULT));
  EXPECT_EQ(menu, FreshMove::RngSeed(0x12345678, FreshMove::RNG_MENU));
  // Two different seeds, 31 bits each as the game keeps them; the vtables untouched.
  EXPECT_NE(fight, menu);
  EXPECT_LE(fight, 0x7FFFFFFFu);
  EXPECT_LE(menu, 0x7FFFFFFFu);
  EXPECT_EQ(m.Read32(FreshMove::RNG_DEFAULT), FreshMove::RNG_VTABLE);
  EXPECT_EQ(m.Read32(FreshMove::RNG_MENU), FreshMove::RNG_VTABLE);
  // A re-run of the frame ends as the first run did.
  EXPECT_TRUE(FreshMove::ApplySeed(m, 0x12345678));
  EXPECT_EQ(m.Read32(FreshMove::RNG_DEFAULT + FreshMove::RNG_SEED), fight);
  EXPECT_EQ(m.Read32(FreshMove::RNG_MENU + FreshMove::RNG_SEED), menu);
  // Another history starts elsewhere, from any state.
  FakeMemory n = Generators(1, 2);
  ASSERT_TRUE(FreshMove::ApplySeed(n, 0x12345679));
  EXPECT_NE(n.Read32(FreshMove::RNG_MENU + FreshMove::RNG_SEED), menu);
  EXPECT_NE(n.Read32(FreshMove::RNG_DEFAULT + FreshMove::RNG_SEED), fight);
  // 0 is the canonical boot's own numbers: nothing written.
  FakeMemory zero = Generators(5, 6);
  EXPECT_FALSE(FreshMove::ApplySeed(zero, 0));
  EXPECT_EQ(zero.writes, 0);
  // Never where the generators aren't what Brawl's are: unmapped, or another vtable on either.
  FakeMemory none;
  EXPECT_FALSE(FreshMove::ApplySeed(none, 7));
  EXPECT_EQ(none.writes, 0);
  for (const u32 rng : {FreshMove::RNG_DEFAULT, FreshMove::RNG_MENU})
  {
    FakeMemory other = Generators(5, 6);
    other.Write32(rng, 0x80001234);
    other.writes = 0;
    EXPECT_FALSE(FreshMove::ApplySeed(other, 7)) << std::hex << rng;
    EXPECT_EQ(other.writes, 0);
  }
}

TEST(OrcaOnlineMenuFresh, TheCharacterSelectsRandomDrawsDependOnTheSeed)
{
  // The game's own generator (mtRand::generate, 0x8003FAC4) and the character select's first draw
  // for panel 1 (0x806857F0: randf() * 42, into Project+'s table): from the canonical boot's state
  // it is the same every match; from different histories' seeds it is not.
  const auto next = [](u32 seed) { return (seed * 0x41C64E6Du + 12345u) & 0x7FFFFFFFu; };
  const auto first_draw = [&](u32 menu_seed) {
    const u32 drawn = next(menu_seed);
    return static_cast<int>(static_cast<double>(drawn) / 2147483648.0 * 42);
  };
  std::set<int> draws;
  for (u32 seed = 1; seed <= 64; ++seed)
    draws.insert(first_draw(FreshMove::RngSeed(seed, FreshMove::RNG_MENU)));
  // 64 histories reach many of the 42 entries; the canonical boot's state reaches one.
  EXPECT_GT(draws.size(), 10u);
}

TEST(OrcaOnlineMenuLobby, TheMenusAreTheMainMenuAndACharacterSelect)
{
  EXPECT_TRUE(MenusScene("muMenuMain", "sqMenuMain"));
  EXPECT_TRUE(MenusScene("scSelctCharacter", "sqVsMelee"));
  EXPECT_TRUE(MenusScene("scSelctCharacter", "sqSpMelee"));
  // Not a fight, a stage select, a results screen, or between two scenes.
  for (const char* scene : {"scMelee", "scSelStage", "scVsResult", "scMemoryChange", "", "scTitle"})
  {
    SCOPED_TRACE(scene);
    EXPECT_FALSE(MenusScene(scene, "sqVsMelee"));
  }
  // Not inside a single-player mode, including its own character select.
  EXPECT_FALSE(MenusScene("scSelctCharacter", "sqSingleSimple"));
  EXPECT_FALSE(MenusScene("scSelctCharacter", "sqTraining"));
  EXPECT_FALSE(MenusScene("muMenuMain", "sqHomerun"));
}

// A queue room's match still being decided when the opponent breaks the session, or when the wait
// for its verdict runs out with the room still open: this game reports it void before it goes, so
// its leave or its silence never settles the set for the opponent. Not in a friends room, not once
// the set is over or the room has ended, and not for this machine's own failures.
TEST(OrcaOnlineMenuLobby, APeerFaultOrAVerdictThatNeverCameVoidsFirst)
{
  using Rollback::OnlineMatch::VerdictWaitInputs;
  using Rollback::OnlineMatch::VoidFirst;
  VerdictWaitInputs in;
  in.queue_room = true;
  in.match_live = true;
  in.from_peer = true;
  EXPECT_TRUE(VoidFirst(in));
  in.from_peer = false;
  EXPECT_FALSE(VoidFirst(in)) << "this machine's own failure";
  in.waited_out = true;
  EXPECT_TRUE(VoidFirst(in));
  const auto with = [&in](auto change) {
    VerdictWaitInputs other = in;
    change(other);
    return VoidFirst(other);
  };
  EXPECT_FALSE(with([](VerdictWaitInputs& o) { o.queue_room = false; }));
  EXPECT_FALSE(with([](VerdictWaitInputs& o) { o.match_live = false; }));
  EXPECT_FALSE(with([](VerdictWaitInputs& o) { o.set_over = true; }));
  EXPECT_FALSE(with([](VerdictWaitInputs& o) { o.room_ended = true; }));
}

// A peer that lets one input through just before each silence limit (10 s) restarts every single
// stall, but not the budget across them: the game counts it as silent once it has been held for
// STALL_BUDGET of the last STALL_WINDOW, so the trickle can't freeze the game for good.
TEST(OrcaStallBudget, ATrickleUnderTheSilenceLimitRunsTheBudgetOut)
{
  using Rollback::OnlineMatch::StallBudget;
  using namespace std::chrono_literals;
  const StallBudget::Clock::time_point t0{};
  StallBudget budget;
  auto t = t0 + 100s;
  // Two stalls of 9.9 s, a frame of play between them: the second runs the budget out mid-stall.
  budget.Add(t, t + 9900ms);
  t += 9900ms + 17ms;
  EXPECT_FALSE(budget.Spent(t, t));
  EXPECT_FALSE(budget.Spent(t + 5s, t));
  EXPECT_TRUE(budget.Spent(t + 5200ms, t));
  // An honest link that stalls a second at a time, every 10 s, never runs it out.
  StallBudget honest;
  for (auto at = t0 + 100s; at < t0 + 400s; at += 10s)
  {
    honest.Add(at, at + 1s);
    EXPECT_FALSE(honest.Spent(at + 1s)) << (at - t0) / 1s;
  }
  // Stalls leave the window: 14 s an hour ago counts for nothing.
  StallBudget old;
  old.Add(t0 + 100s, t0 + 114s);
  EXPECT_EQ(old.Stalled(t0 + 3700s), StallBudget::Clock::duration::zero());
  EXPECT_FALSE(old.Spent(t0 + 3700s, t0 + 3699s));
  // A stall partly in the window counts the part in it.
  EXPECT_EQ(old.Stalled(t0 + 170s), 4s);
}

// A slower computer (about 21 fps against 60) holds the faster one ~35 ms on every frame it
// sends: past STALL_BUDGET in a minute, but the game keeps moving, so it is slow, not silent. A
// trickle that moves a frame every few seconds still runs the budget out.
TEST(OrcaStallBudget, ASlowButSteadySeatIsNotSilent)
{
  using Rollback::OnlineMatch::StallBudget;
  using namespace std::chrono_literals;
  const StallBudget::Clock::time_point t0{};
  StallBudget slow;
  auto t = t0 + 100s;
  int frame = 229;
  for (int i = 0; i < 21 * 60; ++i)
  {
    slow.Add(t, t + 35ms);
    t += 47ms;
    slow.Progress(t, ++frame);
    // A rollback re-runs lower frames now and then: not a fresh start.
    if (i % 10 == 0)
      slow.Progress(t, frame - 7);
  }
  EXPECT_GE(slow.Stalled(t), StallBudget::STALL_BUDGET);
  EXPECT_TRUE(slow.Steady(t));
  EXPECT_FALSE(slow.Spent(t));
  EXPECT_FALSE(slow.Poll(t, t, false));

  StallBudget trickle;
  t = t0 + 100s;
  frame = 229;
  trickle.Progress(t, frame);
  for (int i = 0; i < 3; ++i)
  {
    trickle.Add(t, t + 9900ms);
    t += 9900ms + 17ms;
    trickle.Progress(t, ++frame);
  }
  EXPECT_FALSE(trickle.Steady(t));
  EXPECT_TRUE(trickle.Spent(t));

  // Six frames a second is too slow to count as steady.
  StallBudget crawl;
  t = t0 + 100s;
  frame = 229;
  for (int i = 0; i < 6 * 30; ++i)
  {
    crawl.Add(t, t + 150ms);
    t += 166ms;
    crawl.Progress(t, ++frame);
  }
  EXPECT_FALSE(crawl.Steady(t));
  EXPECT_TRUE(crawl.Spent(t));
  // A fresh session starts the pace over.
  crawl.Clear();
  EXPECT_FALSE(crawl.Steady(t));
}

// A silent friend ends a slow match in the page's words; any other silence stays plain.
TEST(OrcaSlowPace, SilenceAfterASlowMatchSaysWhy)
{
  using Rollback::OnlineMatch::PeerSilentSentence;
  using Rollback::OnlineMatch::SlowPace;
  EXPECT_STREQ(PeerSilentSentence(SlowPace::Verdict::Mine),
               "This match couldn't keep running smoothly between your two computers.");
  EXPECT_STREQ(PeerSilentSentence(SlowPace::Verdict::Theirs),
               "The other player's computer couldn't keep up with this match.");
  EXPECT_STREQ(PeerSilentSentence(SlowPace::Verdict::Normal),
               "Your friend's game stopped responding");
}

// The slow notice: ten whole seconds under 45 fps in a row show it, on the slow side as "mine"
// and on the side held waiting as "theirs"; a single hitch never does; full speed clears it.
TEST(OrcaSlowPace, TenSlowSecondsShowItOneHitchNever)
{
  using Rollback::OnlineMatch::SlowPace;
  using namespace std::chrono_literals;
  const SlowPace::Clock::time_point t0{};
  const auto run = [](SlowPace& pace, SlowPace::Clock::time_point& t, int& frame,
                      SlowPace::Clock::duration& held, int fps, SlowPace::Clock::duration held_per_s,
                      std::chrono::seconds for_s) {
    const auto step = std::chrono::microseconds{1'000'000 / fps};
    const auto until = t + for_s;
    while (t < until)
    {
      t += step;
      held += held_per_s / fps;
      pace.Update(t, ++frame, held);
      if (frame % 9 == 0)
        pace.Update(t, frame - 6, held);  // a rollback's re-run
    }
  };
  // The slow computer: 21 fps, never held.
  SlowPace mine;
  auto t = t0 + 100s;
  int frame = 229;
  SlowPace::Clock::duration held{};
  run(mine, t, frame, held, 21, 0ms, 9s);
  EXPECT_EQ(mine.Current(), SlowPace::Verdict::Normal);
  run(mine, t, frame, held, 21, 0ms, 3s);
  EXPECT_EQ(mine.Current(), SlowPace::Verdict::Mine);
  // Back to full speed: still shown until ten good seconds, then over.
  run(mine, t, frame, held, 60, 0ms, 5s);
  EXPECT_EQ(mine.Current(), SlowPace::Verdict::Mine);
  run(mine, t, frame, held, 60, 0ms, 7s);
  EXPECT_EQ(mine.Current(), SlowPace::Verdict::Normal);

  // The fast computer held on the slow one 600 ms of every second.
  SlowPace theirs;
  t = t0 + 100s;
  held = {};
  run(theirs, t, frame, held, 21, 600ms, 12s);
  EXPECT_EQ(theirs.Current(), SlowPace::Verdict::Theirs);

  // Full speed with one 3 s hitch (the whole window averages 42 fps): never shown.
  SlowPace hitch;
  t = t0 + 100s;
  held = {};
  run(hitch, t, frame, held, 60, 0ms, 4s);
  t += 3s;
  run(hitch, t, frame, held, 60, 0ms, 12s);
  EXPECT_EQ(hitch.Current(), SlowPace::Verdict::Normal);
  hitch.Clear();
  EXPECT_EQ(hitch.Current(), SlowPace::Verdict::Normal);
}

TEST(OrcaStallBudget, ARecoveredOutageIsExcusedAFewTimesOnly)
{
  using Rollback::OnlineMatch::StallBudget;
  using namespace std::chrono_literals;
  const StallBudget::Clock::time_point t0{};
  StallBudget budget;
  // A 15 s blackout the room recovered (held), then play resumes and stalls 40 ms: still alive.
  auto t = t0 + 100s;
  EXPECT_TRUE(budget.ExcuseRecovered(t + 15s));
  t += 15s + 2s;
  budget.Add(t, t + 40ms);
  EXPECT_FALSE(budget.Spent(t + 40ms));
  // At most MAX_RECOVERIES in RECOVERY_WINDOW: a flapping connection counts again after that.
  for (int i = 1; i < StallBudget::MAX_RECOVERIES; ++i)
    EXPECT_TRUE(budget.ExcuseRecovered(t + std::chrono::seconds(i)));
  EXPECT_FALSE(budget.ExcuseRecovered(t + 10s));
  // Old recoveries leave the window.
  EXPECT_TRUE(budget.ExcuseRecovered(t + StallBudget::RECOVERY_WINDOW + 20s));
}

TEST(OrcaStallBudget, RoomHoldsExcuseOnlyTheOngoingStall)
{
  using Rollback::OnlineMatch::StallBudget;
  using namespace std::chrono_literals;
  const StallBudget::Clock::time_point t0{};
  StallBudget budget;
  auto start = t0 + 100s;
  // One input every 9.9 seconds starts a new room hold on each stall. The third
  // stall must end immediately because the completed stalls already spent 19.8 seconds.
  for (int input = 0; input < 2; ++input)
  {
    EXPECT_FALSE(budget.Spent(start + 9900ms, start, true));
    budget.Add(start, start + 9900ms);
    start += 9900ms + 17ms;
  }
  EXPECT_TRUE(budget.Spent(start, start, true));
  StallBudget outage;
  EXPECT_FALSE(outage.Spent(t0 + 160s, t0 + 100s, true));
  EXPECT_TRUE(outage.Spent(t0 + 160s, t0 + 100s, false));
}

// The host decides every port's values so every machine writes the same bytes, but a joiner's own
// controls, queue identity (its pick) and name are what it sent: the joiner checks the entries for
// its own port, and a host that rewrites them ends the session (OwnValuesKept).
TEST(OrcaOnlineMenuLobby, AJoinersOwnPortValuesAreItsOwn)
{
  using Orca::Net::KeyframeInfo;
  using Orca::Net::NEVER;
  using Rollback::OnlineMatch::OwnValues;
  using Rollback::OnlineMatch::OwnValuesKept;
  const std::vector<u8> controls{0x10, 0x20, 0x30};
  const std::vector<u8> queue{0x01, 0xff, 0xff, 0x05, 0x00, 0, 0, 0, 0, 0, 0, 0, 0};
  const OwnValues own{"bo", controls, queue};
  const KeyframeInfo::Name host{0, 1524, "ada", {}, {}};
  const KeyframeInfo::Name honest{1, 1730, "bo", controls, queue};
  // An honest host: the joiner's entry from its plug-in frame is what it sent.
  EXPECT_TRUE(OwnValuesKept({host, honest}, 1, NEVER, own));
  EXPECT_TRUE(OwnValuesKept({host, honest}, 1, 1730, own));
  // An earlier stay's entry before this plug-in frame plays no frame of this stay.
  KeyframeInfo::Name earlier = honest;
  earlier.from = 300;
  earlier.controls = {0x99};
  EXPECT_TRUE(OwnValuesKept({host, earlier, honest}, 1, 1730, own));
  // Another pick (a character the joiner never chose), other controls, another name: refused.
  KeyframeInfo::Name forced = honest;
  forced.queue[3] = 0x11;
  EXPECT_FALSE(OwnValuesKept({host, forced}, 1, NEVER, own));
  EXPECT_FALSE(OwnValuesKept({host, forced}, 1, 1730, own));
  KeyframeInfo::Name remapped = honest;
  remapped.controls = {0x10, 0x20, 0x31};
  EXPECT_FALSE(OwnValuesKept({host, remapped}, 1, 1730, own));
  KeyframeInfo::Name renamed = honest;
  renamed.name = "bob";
  EXPECT_FALSE(OwnValuesKept({host, renamed}, 1, 1730, own));
  // A name the joiner doesn't know yet isn't checked.
  EXPECT_TRUE(OwnValuesKept({host, renamed}, 1, 1730, OwnValues{"", controls, queue}));
  // A pick added for a joiner that sent none, or the joiner's values dropped.
  EXPECT_FALSE(OwnValuesKept({host, honest}, 1, 1730, OwnValues{"bo", controls, {}}));
  KeyframeInfo::Name bare = honest;
  bare.controls.clear();
  bare.queue.clear();
  EXPECT_FALSE(OwnValuesKept({host, bare}, 1, 1730, own));
  EXPECT_FALSE(OwnValuesKept({host}, 1, 1730, own));
  EXPECT_TRUE(OwnValuesKept({host}, 1, 1730, OwnValues{"bo", {}, {}}));
  // The right values later, the wrong ones in force at the plug-in frame; or a later change.
  KeyframeInfo::Name moved = honest;
  moved.from = 1800;
  EXPECT_FALSE(OwnValuesKept({host, forced, moved}, 1, 1730, own));
  KeyframeInfo::Name later = forced;
  later.from = 2400;
  EXPECT_FALSE(OwnValuesKept({host, honest, later}, 1, 1730, own));
  // Other ports are the host's to name.
  KeyframeInfo::Name other = forced;
  other.seat = 2;
  EXPECT_TRUE(OwnValuesKept({host, honest, other}, 1, 1730, own));
}

TEST(OrcaOnlineMenuLobby, AFormerJoinerComesHomeOnTheMenusAlone)
{
  using Rollback::OnlineMatch::HomeInputs;
  using Rollback::OnlineMatch::MayComeHome;
  // Port 2 after its host left, no room, solo and idle, on the menus: back home to port 1.
  HomeInputs in;
  in.local_seat = 1;
  in.solo_idle = true;
  in.on_menus = true;
  EXPECT_TRUE(MayComeHome(in));
  // Port 3 or 4 likewise.
  in.local_seat = 3;
  EXPECT_TRUE(MayComeHome(in));
  in.local_seat = 1;
  const auto without = [&in](auto change) {
    HomeInputs other = in;
    change(other);
    return MayComeHome(other);
  };
  // Already on port 1 (a host): nothing to do.
  EXPECT_FALSE(without([](HomeInputs& i) { i.local_seat = 0; }));
  // Not while joining, in a session, mid drop-in, or with the app's join waiting (that wins).
  EXPECT_FALSE(without([](HomeInputs& i) { i.joining = true; }));
  EXPECT_FALSE(without([](HomeInputs& i) { i.session = true; }));
  EXPECT_FALSE(without([](HomeInputs& i) { i.solo_idle = false; }));
  EXPECT_FALSE(without([](HomeInputs& i) { i.drop_in_pending = true; }));
  // Off the menus (fight, stage select, results, between scenes, single-player): later.
  EXPECT_FALSE(without([](HomeInputs& i) { i.on_menus = false; }));
  // Still in a room (a ranked set's verdict): the room's end takes it home.
  EXPECT_FALSE(without([](HomeInputs& i) { i.room_up = true; }));
  EXPECT_FALSE(without([](HomeInputs& i) { i.lingering = true; }));
  // A queue room already put its own game back (on port 1, in a room of its own).
  EXPECT_FALSE(without([](HomeInputs& i) { i.queue_image = true; }));
}

TEST(OrcaOnlineMenuLobby, CasualOrRankedWithFriendsLeavesTheFriendsLobby)
{
  using Rollback::OnlineMatch::DecideLobbyPick;
  using Rollback::OnlineMatch::LobbyPickInputs;
  using Rollback::OnlineMatch::LobbyPickStep;
  // A host (port 1) in a session with a friend, whose page has the queue (host cap) and can search
  // the picked queue now (pick cap).
  LobbyPickInputs host;
  host.host_cap = true;
  host.pick_cap = true;
  host.session = true;
  const auto step = [](const LobbyPickInputs& in) { return DecideLobbyPick(in).step; };
  const auto with = [&host](auto change) {
    LobbyPickInputs other = host;
    change(other);
    return other;
  };
  // Friends in its game (or on their way): it leaves for the queue.
  EXPECT_EQ(step(host), LobbyPickStep::Leave);
  EXPECT_FALSE(DecideLobbyPick(host).drop_keyframe);
  // A friend waiting for a keyframe, plugging in, or seated before a session counts as coming.
  EXPECT_EQ(step(with([](LobbyPickInputs& i) {
              i.session = false;
              i.drop_in_friends = true;
            })),
            LobbyPickStep::Leave);
  // So does an arrival the host hasn't taken yet, also in an idling session (left in, it would
  // land in the queue's game and refuse it).
  EXPECT_EQ(step(with([](LobbyPickInputs& i) {
              i.session = false;
              i.arrival_pending = true;
            })),
            LobbyPickStep::Leave);
  EXPECT_EQ(step(with([](LobbyPickInputs& i) {
              i.session_idle = true;
              i.arrival_pending = true;
            })),
            LobbyPickStep::Leave);
  // A joiner ignores it: the pick is the host's, and the joiner comes home on that pick's select
  // once the host leaves (AnnounceHomePick).
  EXPECT_EQ(step(with([](LobbyPickInputs& i) {
              i.joining = true;
              i.local_seat = 1;
            })),
            LobbyPickStep::Ignore);
  EXPECT_EQ(step(with([](LobbyPickInputs& i) {
              i.joining = true;
              i.local_seat = 1;
              i.session = false;
            })),
            LobbyPickStep::Ignore);
  // A queue room's menus are locked: never.
  EXPECT_EQ(step(with([](LobbyPickInputs& i) { i.queue_room = true; })), LobbyPickStep::Ignore);
  EXPECT_EQ(step(with([](LobbyPickInputs& i) {
              i.queue_room = true;
              i.session = false;
            })),
            LobbyPickStep::Ignore);
  // Without the page's queue (host cap) nothing would search: the friends stay, whatever the pick
  // cap says.
  EXPECT_EQ(step(with([](LobbyPickInputs& i) { i.host_cap = false; })), LobbyPickStep::Ignore);
  // A former joiner hosts nobody.
  EXPECT_EQ(step(with([](LobbyPickInputs& i) { i.local_seat = 1; })), LobbyPickStep::Ignore);
}

TEST(OrcaOnlineMenuLobby, WithFriendsAQueueThePageCantSearchKeepsThem)
{
  using Rollback::OnlineMatch::DecideLobbyPick;
  using Rollback::OnlineMatch::LobbyPickInputs;
  using Rollback::OnlineMatch::LobbyPickPlan;
  using Rollback::OnlineMatch::LobbyPickStep;
  // A host with a friend but no pick cap (Ranked signed out, or the queue off) stays rather than
  // drop its friends for nothing, and announces the pick unarmed so the page says why.
  LobbyPickInputs host;
  host.host_cap = true;
  host.session = true;
  const auto with = [&host](auto change) {
    LobbyPickInputs other = host;
    change(other);
    return other;
  };
  const auto stays = [](const LobbyPickPlan& plan) {
    return plan.step == LobbyPickStep::Announce && !plan.arm && !plan.drop_keyframe;
  };
  EXPECT_TRUE(stays(DecideLobbyPick(host)));
  // Friends on their way are kept too, with their drop-in state: no keyframe dropped, and nothing
  // of the queue armed (they would refuse its header).
  EXPECT_TRUE(stays(DecideLobbyPick(with([](LobbyPickInputs& i) {
    i.session = false;
    i.drop_in_friends = true;
    i.keyframe_kept = true;
  }))));
  EXPECT_TRUE(stays(DecideLobbyPick(with([](LobbyPickInputs& i) {
    i.session = false;
    i.arrival_pending = true;
  }))));
  EXPECT_TRUE(stays(DecideLobbyPick(with([](LobbyPickInputs& i) {
    i.session_idle = true;
    i.arrival_pending = true;
  }))));
  // With the cap: it leaves (armed).
  const LobbyPickPlan leave = DecideLobbyPick(with([](LobbyPickInputs& i) { i.pick_cap = true; }));
  EXPECT_EQ(leave.step, LobbyPickStep::Leave);
  EXPECT_TRUE(leave.arm);
  // Without the host cap nothing searches: ignored, pick cap or not.
  EXPECT_EQ(DecideLobbyPick(with([](LobbyPickInputs& i) { i.host_cap = false; })).step,
            LobbyPickStep::Ignore);
  // A joiner, a former joiner and a queue room: ignored, cap or none.
  EXPECT_EQ(DecideLobbyPick(with([](LobbyPickInputs& i) {
              i.joining = true;
              i.local_seat = 1;
            })).step,
            LobbyPickStep::Ignore);
  EXPECT_EQ(DecideLobbyPick(with([](LobbyPickInputs& i) { i.local_seat = 1; })).step,
            LobbyPickStep::Ignore);
  EXPECT_EQ(DecideLobbyPick(with([](LobbyPickInputs& i) { i.queue_room = true; })).step,
            LobbyPickStep::Ignore);
  // Nobody left to leave: announced armed like any alone pick, pick cap or not.
  const LobbyPickPlan alone = DecideLobbyPick(with([](LobbyPickInputs& i) { i.session = false; }));
  EXPECT_EQ(alone.step, LobbyPickStep::Announce);
  EXPECT_TRUE(alone.arm);
}

TEST(OrcaOnlineMenuLobby, APickKeptWithFriendsIsArmedOnceTheyAreGone)
{
  using Rollback::OnlineMatch::DecideKeptPick;
  using Rollback::OnlineMatch::KeptPickInputs;
  using Rollback::OnlineMatch::KeptPickStep;
  // A pick announced unarmed to keep the friends, still on the character select it opened.
  KeptPickInputs in;
  in.stands = true;
  // The friends still in (or on their way): it waits.
  EXPECT_EQ(DecideKeptPick(in), KeptPickStep::Wait);
  // Once alone there it is armed, so Start readies it instead of doing nothing.
  in.alone = true;
  EXPECT_EQ(DecideKeptPick(in), KeptPickStep::Arm);
  // Once the game moves on (main menu, stage select, fight) it is dropped, alone or not.
  in.stands = false;
  EXPECT_EQ(DecideKeptPick(in), KeptPickStep::Drop);
  in.alone = false;
  EXPECT_EQ(DecideKeptPick(in), KeptPickStep::Drop);
  // Dropped when a queue or search is already under way (another armed pick): never twice.
  in.stands = true;
  in.queue_or_search = true;
  EXPECT_EQ(DecideKeptPick(in), KeptPickStep::Drop);
  in.alone = true;
  EXPECT_EQ(DecideKeptPick(in), KeptPickStep::Drop);
}

TEST(OrcaOnlineMenuLobby, EveryCapFitsTheAppsCapsLine)
{
  // Apps before the Music switch's release read at most 16 caps words; desktop 0.12.39 and later
  // read 24. With "gfx" (17) Orca needs at least that app; its manifest asks for 0.12.41, the app
  // that sends "gfx". "talk" (18), "rumble" (19), "record" (20), then "hostui" (21).
  // The most any profile offers is all of them.
  const std::string all = fmt::format(
      "{} {} {} {} {} {} {} {} {} {}", Orca::Status::CAPS, Orca::Status::MUSIC_CAP,
      Orca::Status::RESULTS_CAP, Orca::Status::LOCKS_CAP, Orca::Status::QUEUE2_CAP,
      Orca::Status::PICK_CAPS, Orca::Status::TALK_CAP, Orca::Status::RUMBLE_CAP,
      Orca::Status::RECORD_CAP, Orca::Status::HOSTUI_CAP);
  std::istringstream words{all};
  int count = 0;
  for (std::string word; words >> word;)
  {
    ++count;
    EXPECT_LE(word.size(), 24u) << word;
  }
  EXPECT_LE(count, 24);
  EXPECT_EQ(count, 21);
  const std::string offered = Orca::Status::OfferedCaps();
  const std::string tail = fmt::format(" {} {} {} {}", Orca::Status::TALK_CAP,
                                       Orca::Status::RUMBLE_CAP, Orca::Status::RECORD_CAP,
                                       Orca::Status::HOSTUI_CAP);
  ASSERT_GE(offered.size(), tail.size());
  EXPECT_EQ(offered.substr(offered.size() - tail.size()), tail);
}

TEST(OrcaOnlineMenuLobby, APickWithNobodyToLeaveIsAnnounced)
{
  using Rollback::OnlineMatch::DecideLobbyPick;
  using Rollback::OnlineMatch::LobbyPickInputs;
  using Rollback::OnlineMatch::LobbyPickStep;
  // Nobody to leave (the app's own leave went first): announced as an alone pick, with or without
  // the page's queue, on any port.
  LobbyPickInputs in;
  in.host_cap = true;
  EXPECT_EQ(DecideLobbyPick(in).step, LobbyPickStep::Announce);
  EXPECT_TRUE(DecideLobbyPick(in).arm);
  in.host_cap = false;
  EXPECT_EQ(DecideLobbyPick(in).step, LobbyPickStep::Announce);
  in.local_seat = 1;
  EXPECT_EQ(DecideLobbyPick(in).step, LobbyPickStep::Announce);
  // The last friend left and the session is idling out: nobody is left behind, so no new room;
  // the session ends a few frames later.
  in = {};
  in.host_cap = true;
  in.session = true;
  in.session_idle = true;
  EXPECT_EQ(DecideLobbyPick(in).step, LobbyPickStep::Announce);
  // Never drops a keyframe with the session still running.
  in.keyframe_kept = true;
  EXPECT_FALSE(DecideLobbyPick(in).drop_keyframe);
  // A keyframe kept for an untaken invite (or a prepare-join) is no player: the pick is announced
  // and that keyframe, made before the pick, is dropped.
  in = {};
  in.host_cap = true;
  in.keyframe_kept = true;
  EXPECT_EQ(DecideLobbyPick(in).step, LobbyPickStep::Announce);
  EXPECT_TRUE(DecideLobbyPick(in).drop_keyframe);
  // Nothing kept, nothing dropped; an ignored pick drops nothing either.
  in.keyframe_kept = false;
  EXPECT_FALSE(DecideLobbyPick(in).drop_keyframe);
  in.keyframe_kept = true;
  in.queue_room = true;
  EXPECT_EQ(DecideLobbyPick(in).step, LobbyPickStep::Ignore);
  EXPECT_FALSE(DecideLobbyPick(in).drop_keyframe);
  in.queue_room = false;
  in.joining = true;
  EXPECT_FALSE(DecideLobbyPick(in).drop_keyframe);
  // A host leaving its friends drops all drop-in state anyway (the room goes).
  in = {};
  in.host_cap = true;
  in.pick_cap = true;
  in.drop_in_friends = true;
  in.keyframe_kept = true;
  EXPECT_EQ(DecideLobbyPick(in).step, LobbyPickStep::Leave);
}

TEST(OrcaOnlineMenuLobby, AFriendHomeOnThePicksCharacterSelectTakesThePickToo)
{
  using Rollback::OnlineMatch::AnnounceHomePick;
  // A former joiner home on the Casual or Ranked select its host left for: announced, so Start
  // readies it. With or without the pick cap, the page answers it like any alone pick.
  EXPECT_TRUE(AnnounceHomePick(true, true, false));
  // Not on any other character select or the main menu.
  EXPECT_FALSE(AnnounceHomePick(false, true, false));
  // Without the page's queue nothing would search.
  EXPECT_FALSE(AnnounceHomePick(true, false, false));
  // Never twice: not with a queue or search already under way.
  EXPECT_FALSE(AnnounceHomePick(true, true, true));
  // The pick a character select was opened for: Casual (30, and Brawl Online's Casual row 32)
  // and Ranked (31) only. Brawl Online's With Friends row (33) is a room, not a queue.
  EXPECT_EQ(QueuePickForCssCode(30), OnlinePick::Casual);
  EXPECT_EQ(QueuePickForCssCode(32), OnlinePick::Casual);
  EXPECT_EQ(QueuePickForCssCode(31), OnlinePick::Ranked);
  for (const u32 code : {0u, 24u, 25u, 26u, 27u, 28u, 29u, 33u, 0xCCCCCCCCu})
  {
    SCOPED_TRACE(code);
    EXPECT_FALSE(QueuePickForCssCode(code));
  }
}

TEST(OrcaOnlineMenuLobby, AFormerJoinersMoveToPort1NeverTakesTheMenuToWithFriends)
{
  // A former joiner keeps its host's friends bytes (ports 1-2 seen). After the host leaves it is
  // solo on port 2, then home on port 1; neither change is a friend plugging in.
  {
    // On the main menu with a move pending from the shared game: port 1 alone cancels it, so the
    // game stays on the menu.
    Inputs in = OnMenu(5000);
    in.seen = 0x03;
    in.pending = 1;
    in.menu_since = 4990;
    in.plugged = 0x01;
    const Outputs out = Decide(in);
    EXPECT_FALSE(out.move);
    EXPECT_EQ(out.pending, 0);
    EXPECT_EQ(out.menu_since, 0u);
    ExpectIdempotent(in, out);
    Inputs next = After(in, out);
    EXPECT_EQ(RunUntilMove(next, 120), -1);
  }
  {
    // On the character select solo on port 2, then port 1, then the main menu: no move.
    Inputs in = OnMenu(5000);
    in.scene = "scSelctCharacter";
    in.sequence = "sqVsMelee";
    in.seen = 0x03;
    in.plugged = 0x02;
    Outputs out = Decide(in);
    EXPECT_EQ(out.pending, 0);
    in = After(in, out);
    in.plugged = 0x01;
    out = Decide(in);
    EXPECT_EQ(out.pending, 0);
    EXPECT_EQ(out.seen, 0x01);
    ExpectIdempotent(in, out);
    in = After(in, out, 300);
    in.scene = "muMenuMain";
    in.sequence = "sqMenuMain";
    EXPECT_EQ(RunUntilMove(in, 120), -1);
  }
}

// ---- Play again after a ranked set (ORCA.md "Drop-in") ----

TEST(OrcaOnlineMenuLobby, AFriendOnTheWayEndsTheHostsQueue)
{
  using Rollback::OnlineMatch::FriendEndsQueue;
  using Rollback::OnlineMatch::FriendQueueInputs;
  // On its own Ranked select after a set, hosting a friends room; an invite or an arrival ends it.
  FriendQueueInputs in;
  in.friend_coming = true;
  in.queue_or_search = true;
  in.friends_room = true;
  EXPECT_TRUE(FriendEndsQueue(in));
  const auto without = [&in](auto change) {
    FriendQueueInputs other = in;
    change(other);
    return FriendEndsQueue(other);
  };
  // Nobody on the way (the queue's own character select as it is).
  EXPECT_FALSE(without([](FriendQueueInputs& i) { i.friend_coming = false; }));
  // Not on the queue: nothing to end (With Friends' character select, the menus).
  EXPECT_FALSE(without([](FriendQueueInputs& i) { i.queue_or_search = false; }));
  // A matched room, or one whose welcome hasn't come yet.
  EXPECT_FALSE(without([](FriendQueueInputs& i) { i.friends_room = false; }));
  // Not a host: joining, or on another port.
  EXPECT_FALSE(without([](FriendQueueInputs& i) { i.joining = true; }));
  EXPECT_FALSE(without([](FriendQueueInputs& i) { i.local_seat = 1; }));
}

TEST(OrcaOnlineMenuLobby, JoiningAFriendsRoomEndsTheJoinersQueue)
{
  using Rollback::OnlineMatch::JoinEndsQueue;
  // From its own Ranked select, from the set's room (game kept), or searching: all of it ends.
  EXPECT_TRUE(JoinEndsQueue(false, true, true));
  EXPECT_TRUE(JoinEndsQueue(false, true, false));
  EXPECT_TRUE(JoinEndsQueue(false, false, true));
  // Nothing of the queue: nothing to do.
  EXPECT_FALSE(JoinEndsQueue(false, false, false));
  // A queue room's keyframe is the match: the queue and the kept game stay.
  EXPECT_FALSE(JoinEndsQueue(true, true, true));
  EXPECT_FALSE(JoinEndsQueue(true, false, true));
}

TEST(OrcaOnlineMenuLobby, AHostsPickIsArmedAgainOnceTheFriendsItEndedForAreGone)
{
  using Rollback::OnlineMatch::DecideFriendsPick;
  using Rollback::OnlineMatch::FriendsPickInputs;
  using Rollback::OnlineMatch::FriendsPickStep;
  // The friend came in, played and left; alone again on the Ranked select: armed, Start searches.
  FriendsPickInputs in;
  in.played = true;
  in.alone = true;
  in.on_pick_select = true;
  in.host_cap = true;
  EXPECT_EQ(DecideFriendsPick(in), FriendsPickStep::Arm);
  const auto with = [&in](auto change) {
    FriendsPickInputs other = in;
    change(other);
    return DecideFriendsPick(other);
  };
  // An invite nobody took yet: wait for the friend.
  EXPECT_EQ(with([](FriendsPickInputs& i) { i.played = false; }), FriendsPickStep::Wait);
  // A friend still in or on the way, or the game elsewhere.
  EXPECT_EQ(with([](FriendsPickInputs& i) { i.alone = false; }), FriendsPickStep::Wait);
  EXPECT_EQ(with([](FriendsPickInputs& i) { i.on_pick_select = false; }), FriendsPickStep::Wait);
  // A queue or search under way, no cap, or joined elsewhere.
  EXPECT_EQ(with([](FriendsPickInputs& i) { i.queue_or_search = true; }), FriendsPickStep::Drop);
  EXPECT_EQ(with([](FriendsPickInputs& i) { i.host_cap = false; }), FriendsPickStep::Drop);
  EXPECT_EQ(with([](FriendsPickInputs& i) { i.elsewhere = true; }), FriendsPickStep::Drop);
}

TEST(OrcaOnlineMenuReader, SceneExitWritesOnlyItsDeclaredSingletonWords)
{
  FakeMemory m = Scene("muMenuMain", 0);
  constexpr u32 manager = 0x805B8BA0;
  m.Fill(manager, 0x300);
  m.Write32(0x805A0060, manager);
  m.Write32(manager + 4, 0x80910000);
  m.Write32(manager + 0x288, FriendsMove::STEP_RUNNING);
  m.Fill(0x80910000, FriendsMove::MENU_BUILT + 1);
  m.Write32(0x80910000, 0x80920000);
  m.Write8(0x80910000 + FriendsMove::MENU_BUILT, 1);
  m.track_writes = true;
  ASSERT_TRUE(FreshMove::Apply(m, 25));
  EXPECT_EQ(m.Read32(0x805B8E24), 25u);
  EXPECT_EQ(m.recorded.size(), 8u);
  const auto regions = BrawlGame::Regions();
  for (const u32 address : m.recorded)
    EXPECT_TRUE(std::any_of(regions.begin(), regions.end(),
                           [&](const auto& region) { return region.Contains(address, 1); }))
        << std::hex << address;
}

TEST(OrcaOnlineMenuDropIn, VersusFightAndResultsHoldUntilTheSelectOrMenus)
{
  for (const char* sequence : {"sqVsMelee", "sqSpMelee"})
  {
    EXPECT_TRUE(FightHoldsDropIn("scMelee", sequence, false));
    EXPECT_TRUE(FightHoldsDropIn("scVsResult", sequence, false));
    EXPECT_TRUE(FightHoldsDropIn("scMemoryChange", sequence, true));
    EXPECT_TRUE(FightHoldsDropIn("", "", true));
    EXPECT_FALSE(FightHoldsDropIn("scSelctCharacter", sequence, true));
    EXPECT_FALSE(FightHoldsDropIn("muMenuMain", "sqMenuMain", true));
    // A stage select before the first fight is still open to a friend.
    EXPECT_FALSE(FightHoldsDropIn("scSelStage", sequence, false));
  }
  EXPECT_FALSE(FightHoldsDropIn("scMelee", "sqTraining", false));
  EXPECT_FALSE(FightHoldsDropIn("scMelee", "sqSingleSimple", false));
}

TEST(OrcaOnlineMenuDropIn, TourneyAndRotationKeepImmediateJoins)
{
  for (const char* sequence : {"sqToMelee", "sqQuMelee"})
  {
    EXPECT_FALSE(FightHoldsDropIn("scMelee", sequence, false));
    EXPECT_FALSE(FightHoldsDropIn("scVsResult", sequence, false));
    EXPECT_FALSE(FightHoldsDropIn("scMemoryChange", sequence, true));
  }
}

TEST(OrcaOnlineMenuDropIn, FreshStartDiscardsTheOldFightEvenBeforeTheNextSelect)
{
  for (const char* scene : {"scTitle", "scMemoryChange", ""})
  {
    FightHoldLatch latch;
    latch.Observe("scMelee", "sqVsMelee");
    ASSERT_TRUE(latch.Held());
    latch.Reset();  // Successful FreshStart, before its reset/menu tail.
    latch.Observe(scene, "");
    EXPECT_FALSE(latch.Held()) << scene;
    latch.Observe("scMelee", "sqVsMelee");
    EXPECT_TRUE(latch.Held());  // A later real fight still holds a new friend.
  }
}
