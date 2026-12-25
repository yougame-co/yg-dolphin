// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Orca's game patches (Core/Orca/UX/GamePatches.h): the toggled groups (`when` ... `end`), which
// follow a condition on emulated memory both ways, and the plan every kind is applied through. The
// file format's other kinds and the shipped files are also covered in UXTest.cpp
// (OrcaUXGamePatches) and OnlineMenuTest.cpp.

#include <algorithm>
#include <filesystem>
#include <map>
#include <set>
#include <span>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "Common/FileUtil.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/UX/GamePatches.h"
#include "Core/Orca/Engine/GuestMemory.h"

using namespace Orca::UX;

namespace
{
// Emulated memory as a map of bytes (big-endian words); only what a test set is mapped.
class Memory final : public GuestMemory
{
public:
  bool Valid(u32 a) const override { return bytes.contains(a); }
  u8 Read8(u32 a) const override { return bytes.at(a); }
  u16 Read16(u32 a) const override { return static_cast<u16>(Read8(a) << 8 | Read8(a + 1)); }
  u32 Read32(u32 a) const override { return u32(Read16(a)) << 16 | Read16(a + 2); }
  void Write8(u32 a, u8 v) override { bytes[a] = v; }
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
  void Unmap(u32 a)
  {
    for (u32 i = 0; i < 4; ++i)
      bytes.erase(a + i);
  }

  std::map<u32, u8> bytes;
};

std::vector<GamePatch> Parse(const std::string& text)
{
  std::string error;
  const auto patches = ParseGamePatches(text, &error);
  EXPECT_TRUE(patches.has_value()) << error << "\n" << text;
  return patches.value_or(std::vector<GamePatch>{});
}

// The writes of one plan, as the frame hook makes them (every word, code or data alike, lands in
// emulated memory; the code flag only decides whether the JIT's copy is dropped).
void Write(const PatchPlan& plan, Memory& memory)
{
  for (const PatchWrite& w : plan.writes)
    memory.Write32(w.address, w.value);
}

std::vector<u32> Addresses(const std::vector<PatchPlan::Group>& groups)
{
  std::vector<u32> out;
  for (const PatchPlan::Group& g : groups)
    out.push_back(g.address);
  return out;
}

constexpr u32 MAGIC = 0x90001000;  // a stand-in for the match block's header
constexpr u32 MODE = 0x90001004;
constexpr u32 YGM1 = 0x59474D31;

// Two toggled groups (one with a guard word), a guarded group that lands once and a `*` line.
const char* const FILE_WITH_TOGGLES = "# toggled while the header says an online mode\n"
                                      "when 90001000 == 59474D31      # the magic\n"
                                      "when 90001004 & FF000000 != 0  # the mode: not none\n"
                                      "81001000 4082007C 4800007C     # bne -> b\n"
                                      "81001004 38600001 38600001     # guard only\n"
                                      "81001010 41820010 60000000     # beq -> nop\n"
                                      "81001014 38000000 38000000     # guard only\n"
                                      "end\n"
                                      "81002000 11111111 22222222     # lands once\n"
                                      "9017B640 * 000003FF            # data, every frame\n";

// What the module and the record hold before anything is patched, and a header saying `mode`.
Memory Booted(u32 mode)
{
  Memory m;
  m.Write32(0x81001000, 0x4082007C);
  m.Write32(0x81001004, 0x38600001);
  m.Write32(0x81001010, 0x41820010);
  m.Write32(0x81001014, 0x38000000);
  m.Write32(0x81002000, 0x11111111);
  m.Write32(0x9017B640, 0);
  m.Write32(MAGIC, YGM1);
  m.Write32(MODE, mode);
  return m;
}
}  // namespace

TEST(OrcaGamePatches, ParsesWhenBlocks)
{
  const auto p = Parse("80FFFFFC 1 2                 # before the block, 4 bytes before its first\n"
                       "when 90001000 == 59474D31\r\n"
                       "when 90001004 & ff000000 != 0  # lower-case hex too\n"
                       "81000000 4082007C 4800007C\n"
                       "81000004 38600001 38600001\n"
                       "81000010 11111111 22222222\n"
                       "81000014 33333333 33333333     # a guard\n"
                       "end   # a comment\n"
                       "81000018 44444444 55555555     # right after the block's last word\n"
                       "when 90001000 == 59474D31\n"
                       "8100001C 5 6                   # the same condition, a new block\n"
                       "81000020 7 7\n"
                       "end\n"
                       "81000024 8 9\n");
  ASSERT_EQ(p.size(), 9u);
  const std::vector<PatchCondition> when{{0x90001000, 0xFFFFFFFF, YGM1, true},
                                         {0x90001004, 0xFF000000, 0, false}};
  const std::vector<PatchCondition> magic{{0x90001000, 0xFFFFFFFF, YGM1, true}};
  EXPECT_TRUE(p[0].when.empty());
  for (size_t i = 1; i <= 4; ++i)
    EXPECT_EQ(p[i].when, when) << i;
  EXPECT_TRUE(p[5].when.empty());
  EXPECT_EQ(p[6].when, magic);
  EXPECT_EQ(p[7].when, magic);
  EXPECT_TRUE(p[8].when.empty());
  // A group never spans a `when` or an `end`, whatever the addresses; inside a block, groups form
  // as everywhere else.
  EXPECT_FALSE(p[0].joins_previous);
  EXPECT_FALSE(p[1].joins_previous);  // after `when`: not with the line before the block
  EXPECT_TRUE(p[2].joins_previous);
  EXPECT_FALSE(p[3].joins_previous);  // not consecutive
  EXPECT_TRUE(p[4].joins_previous);
  EXPECT_FALSE(p[5].joins_previous);  // after `end`
  EXPECT_FALSE(p[6].joins_previous);  // a second block, even with the same condition
  EXPECT_TRUE(p[7].joins_previous);
  EXPECT_FALSE(p[8].joins_previous);  // after `end`
  EXPECT_EQ(p[1].original, std::optional<u32>(0x4082007C));
  EXPECT_EQ(p[1].value, 0x4800007Cu);
  // A file without `when` blocks: every line untoggled.
  for (const GamePatch& g : Parse("81000000 1 2\n81000004 3 4\n9017B640 * 5\n"))
    EXPECT_TRUE(g.when.empty());
}

TEST(OrcaGamePatches, RefusesMalformedBlocks)
{
  struct Bad
  {
    const char* text;
    const char* line;  // the line the error names
  };
  for (const Bad& bad : std::initializer_list<Bad>{
           {"end\n", "line 1"},                                                      // no `when`
           {"81000000 1 2\nwhen 90001000 == 1\n81000008 1 2\n", "line 2"},            // no `end`
           {"when 90001000 == 1\nend\n", "line 2"},                                  // no line
           {"when 90001000 == 1\n9017B640 * 5\nend\n", "line 2"},                    // a `*` line
           {"when 90001000 == 1\n81000000 1 2\nwhen 90001004 == 1\nend\n", "line 3"},  // nested
           {"when 90001000 == 1\n81000000 1 2\nend 1\n", "line 3"},                  // `end` + more
           {"when 90001002 == 1\n81000000 1 2\nend\n", "line 1"},                    // unaligned
           {"when 70001000 == 1\n81000000 1 2\nend\n", "line 1"},                    // not RAM
           {"when 94000000 == 1\n81000000 1 2\nend\n", "line 1"},                    // past MEM2
           {"when 90001000 = 1\n81000000 1 2\nend\n", "line 1"},                     // operator
           {"when 90001000 1\n81000000 1 2\nend\n", "line 1"},                       // no operator
           {"when 90001000\n81000000 1 2\nend\n", "line 1"},                         // nothing
           {"when 90001000 == 1 2\n81000000 1 2\nend\n", "line 1"},                  // too much
           {"when 90001000 == G\n81000000 1 2\nend\n", "line 1"},                    // not hex
           {"when 90001000 == 123456789\n81000000 1 2\nend\n", "line 1"},            // > 32 bits
           {"when 90001000 & 0 == 0\n81000000 1 2\nend\n", "line 1"},                // mask 0
           {"when 90001000 & FF == 100\n81000000 1 2\nend\n", "line 1"},             // outside it
           {"when 90001000 | FF == 1\n81000000 1 2\nend\n", "line 1"},               // not `&`
           {"when 90001000 & FF ==\n81000000 1 2\nend\n", "line 1"},                 // no value
           {"WHEN 90001000 == 1\n81000000 1 2\nEND\n", "line 1"},                    // keywords
           // A condition may not read a word the file writes, before, inside or after its block.
           {"9017B640 * 5\nwhen 9017B640 == 5\n81000000 1 2\nend\n", "line 2"},
           {"when 81000000 == 1\n81000000 1 2\nend\n", "line 1"},
           {"when 90001000 == 1\n81000000 1 2\nend\nwhen 81000000 == 2\n81000010 1 2\nend\n",
            "line 4"},
           {"when 90001000 == 1\n81000000 1 2\nend\n90001000 * 3\n", "line 1"},
           // An address once, toggled or not.
           {"81000000 1 2\nwhen 90001000 == 1\n81000000 1 3\nend\n", "line 3"},
           // A toggled group of one word, or one that changes nothing.
           {"when 90001000 == 1\n81000000 1 2\nend\n", "line 2"},
           {"when 90001000 == 1\n81000000 1 2\n81000004 3 3\n81000010 5 6\nend\n", "line 4"},
           {"when 80000000 == 0\nwhen 90000000 == 0\n81000000 1 1\n81000004 2 2\nend\n",
            "line 3"},
       })
  {
    std::string error;
    EXPECT_FALSE(ParseGamePatches(bad.text, &error).has_value()) << bad.text;
    EXPECT_TRUE(error.starts_with(std::string(bad.line) + ":")) << bad.text << "\n" << error;
  }
  std::string error;
  for (const char* good : {"when 90001000 != 0\n81000000 1 2\n81000004 3 3\nend\n",
                           "when 93FFFFFC & 80000000 == 80000000\n817FFFF8 1 1\n817FFFFC 1 2\nend\n",
                           "when 80000000 == 0\nwhen 90000000 == 0\n81000000 1 1\n81000004 2 3\nend\n"})
  {
    EXPECT_TRUE(ParseGamePatches(good, &error).has_value()) << good << "\n" << error;
  }
}

TEST(OrcaGamePatches, ConditionsReadOneMaskedWordEach)
{
  Memory m;
  m.Write32(MAGIC, YGM1);
  m.Write32(MODE, 0x02000000);
  const auto holds = [&](std::vector<PatchCondition> when) { return ConditionsHold(when, m); };
  EXPECT_TRUE(holds({}));
  EXPECT_TRUE(holds({{MAGIC, 0xFFFFFFFF, YGM1, true}}));
  EXPECT_FALSE(holds({{MAGIC, 0xFFFFFFFF, YGM1 + 1, true}}));
  EXPECT_TRUE(holds({{MAGIC, 0xFFFFFFFF, YGM1 + 1, false}}));
  EXPECT_FALSE(holds({{MAGIC, 0xFFFFFFFF, YGM1, false}}));
  EXPECT_TRUE(holds({{MODE, 0xFF000000, 0x02000000, true}}));
  EXPECT_TRUE(holds({{MODE, 0xFF000000, 0, false}}));
  EXPECT_FALSE(holds({{MODE, 0x00FF0000, 0, false}}));
  // All of them.
  EXPECT_TRUE(holds({{MAGIC, 0xFFFFFFFF, YGM1, true}, {MODE, 0xFF000000, 0, false}}));
  EXPECT_FALSE(holds({{MAGIC, 0xFFFFFFFF, YGM1, true}, {MODE, 0xFF000000, 0, true}}));
  EXPECT_FALSE(holds({{MAGIC, 0xFFFFFFFF, 0, true}, {MODE, 0xFF000000, 0, false}}));
  // Unmapped memory never holds, either operator.
  EXPECT_FALSE(holds({{0x90002000, 0xFFFFFFFF, 0, true}}));
  EXPECT_FALSE(holds({{0x90002000, 0xFFFFFFFF, 0, false}}));
}

TEST(OrcaGamePatches, AToggledGroupOnlyEverMovesBetweenItsTwoStates)
{
  // Three words: a branch flip, a guard, a second flip.
  const auto p = Parse("when 90001000 == 1\n"
                       "81000000 1 A\n81000004 2 2\n81000008 3 C\n"
                       "end\n");
  ASSERT_EQ(p.size(), 3u);
  const auto toggle = [&](std::vector<u32> now, bool holds) { return ToggleGroup(p, now, holds); };
  EXPECT_EQ(toggle({1, 2, 3}, true), Toggle::On);     // originals, condition holds: values
  EXPECT_EQ(toggle({0xA, 2, 0xC}, true), Toggle::Leave);
  EXPECT_EQ(toggle({0xA, 2, 0xC}, false), Toggle::Off);  // values, condition gone: originals
  EXPECT_EQ(toggle({1, 2, 3}, false), Toggle::Leave);
  // Anything else is not this group's memory (another module, or the module not loaded): left
  // alone either way, as a guarded group is.
  for (const bool holds : {true, false})
  {
    SCOPED_TRACE(holds);
    EXPECT_EQ(toggle({1, 2, 0xC}, holds), Toggle::Leave);    // half and half
    EXPECT_EQ(toggle({0xA, 2, 3}, holds), Toggle::Leave);
    EXPECT_EQ(toggle({1, 9, 3}, holds), Toggle::Leave);      // the guard differs
    EXPECT_EQ(toggle({0xA, 9, 0xC}, holds), Toggle::Leave);
    EXPECT_EQ(toggle({1, 2, 9}, holds), Toggle::Leave);      // one word differs
    EXPECT_EQ(toggle({1, 2}, holds), Toggle::Leave);         // not all of it mapped
    EXPECT_EQ(toggle({}, holds), Toggle::Leave);
  }
  // A group of guards only (the parser refuses one) never writes.
  const std::vector<PatchCondition> when{{0x90001000, 0xFFFFFFFF, 1, true}};
  const std::vector<GamePatch> guards{{0x81000000, 7, 7, false, when},
                                      {0x81000004, 8, 8, true, when}};
  EXPECT_EQ(ToggleGroup(guards, std::vector<u32>{7, 8}, true), Toggle::Leave);
  EXPECT_EQ(ToggleGroup(guards, std::vector<u32>{7, 8}, false), Toggle::Leave);
  // GroupApplies (the shipped-file tests' check) reads a toggled group as landing on its
  // originals.
  EXPECT_TRUE(GroupApplies(p, std::vector<u32>{1, 2, 3}));
  EXPECT_FALSE(GroupApplies(p, std::vector<u32>{0xA, 2, 0xC}));
}

TEST(OrcaGamePatches, ToggledGroupsFollowTheirConditionBothWays)
{
  const auto patches = Parse(FILE_WITH_TOGGLES);
  ASSERT_EQ(patches.size(), 6u);
  Memory m = Booted(0);  // the header says none: friends play
  const auto toggled = [&] { return PlanGamePatches(patches, m, true); };

  // Off: nothing written, the module's code stays the game's.
  PatchPlan plan = toggled();
  EXPECT_TRUE(plan.writes.empty());
  EXPECT_TRUE(plan.on.empty() && plan.off.empty() && plan.landed.empty());

  // The header says an online mode: both groups land, every changed word (and only those)
  // through the code path, which drops the JIT's copy.
  m.Write32(MODE, 0x01000000);
  plan = toggled();
  EXPECT_EQ(Addresses(plan.on), (std::vector<u32>{0x81001000, 0x81001010}));
  EXPECT_EQ(plan.on[0].words, 2u);
  EXPECT_EQ(plan.on[1].words, 2u);
  EXPECT_TRUE(plan.off.empty() && plan.landed.empty());
  ASSERT_EQ(plan.writes.size(), 2u);
  EXPECT_EQ(plan.writes[0].address, 0x81001000u);
  EXPECT_EQ(plan.writes[0].value, 0x4800007Cu);
  EXPECT_EQ(plan.writes[1].address, 0x81001010u);
  EXPECT_EQ(plan.writes[1].value, 0x60000000u);
  for (const PatchWrite& w : plan.writes)
    EXPECT_TRUE(w.code) << std::hex << w.address;
  Write(plan, m);
  // Idempotent: the same boundary again (a re-run from the snapshot saved there) writes nothing.
  EXPECT_TRUE(toggled().writes.empty());
  // Another online mode: still on.
  m.Write32(MODE, 0x02000000);
  EXPECT_TRUE(toggled().writes.empty());

  // The header goes back to none (the opponent left a casual game): the originals come back, the
  // same way.
  m.Write32(MODE, 0);
  plan = toggled();
  EXPECT_EQ(Addresses(plan.off), (std::vector<u32>{0x81001000, 0x81001010}));
  EXPECT_TRUE(plan.on.empty());
  ASSERT_EQ(plan.writes.size(), 2u);
  EXPECT_EQ(plan.writes[0].value, 0x4082007Cu);
  EXPECT_EQ(plan.writes[1].value, 0x41820010u);
  for (const PatchWrite& w : plan.writes)
    EXPECT_TRUE(w.code) << std::hex << w.address;
  Write(plan, m);
  EXPECT_EQ(m.Read32(0x81001000), 0x4082007Cu);
  EXPECT_EQ(m.Read32(0x81001004), 0x38600001u);
  EXPECT_EQ(m.Read32(0x81001010), 0x41820010u);
  EXPECT_TRUE(toggled().writes.empty());

  // A header that isn't the block's (no magic) never holds, whatever its mode says.
  m.Write32(MAGIC, 0);
  m.Write32(MODE, 0x01000000);
  EXPECT_TRUE(toggled().writes.empty());
  m.Write32(MAGIC, YGM1);
  Write(toggled(), m);
  EXPECT_EQ(m.Read32(0x81001000), 0x4800007Cu);

  // The condition's memory unmapped: it doesn't hold, so the groups go back off.
  m.Unmap(MODE);
  plan = toggled();
  EXPECT_EQ(Addresses(plan.off), (std::vector<u32>{0x81001000, 0x81001010}));
  Write(plan, m);
  m.Write32(MODE, 0x01000000);
  Write(toggled(), m);

  // The module unloaded while on, something else in its memory: left alone both ways.
  m.Write32(0x81001000, 0xDEADBEEF);
  m.Write32(0x81001004, 0xDEADBEEF);
  m.Write32(0x81001010, 0xDEADBEEF);
  EXPECT_TRUE(toggled().writes.empty());
  m.Write32(MODE, 0);
  EXPECT_TRUE(toggled().writes.empty());
  // Loaded again (the game's own words) while the condition holds: it lands again, whole.
  m.Write32(MODE, 0x01000000);
  m.Write32(0x81001000, 0x4082007C);
  m.Write32(0x81001004, 0x38600001);
  m.Write32(0x81001010, 0x41820010);
  EXPECT_EQ(Addresses(toggled().on), (std::vector<u32>{0x81001000, 0x81001010}));
  // The guard differs (not the module the group was written for): the flip never lands.
  m.Write32(0x81001004, 0x38600002);
  EXPECT_EQ(Addresses(toggled().on), (std::vector<u32>{0x81001010}));
}

TEST(OrcaGamePatches, EachPassTakesItsOwnKind)
{
  const auto patches = Parse(FILE_WITH_TOGGLES);
  Memory m = Booted(0x01000000);
  // The first pass (the groups that land once and the `*` lines) never touches a toggled group,
  // whatever the condition says.
  PatchPlan plan = PlanGamePatches(patches, m, false);
  EXPECT_EQ(Addresses(plan.landed), (std::vector<u32>{0x81002000}));
  EXPECT_EQ(plan.landed[0].words, 1u);
  EXPECT_TRUE(plan.on.empty() && plan.off.empty());
  ASSERT_EQ(plan.writes.size(), 2u);
  EXPECT_EQ(plan.writes[0].address, 0x81002000u);
  EXPECT_EQ(plan.writes[0].value, 0x22222222u);
  EXPECT_TRUE(plan.writes[0].code);  // guarded: through the memory-patch path
  EXPECT_EQ(plan.writes[1].address, 0x9017B640u);
  EXPECT_EQ(plan.writes[1].value, 0x3FFu);
  EXPECT_FALSE(plan.writes[1].code);  // data: a plain write
  Write(plan, m);
  // The guarded group has landed for good; the `*` line is written again only when it differs.
  EXPECT_TRUE(PlanGamePatches(patches, m, false).writes.empty());
  m.Write32(0x9017B640, 7);
  plan = PlanGamePatches(patches, m, false);
  ASSERT_EQ(plan.writes.size(), 1u);
  EXPECT_EQ(plan.writes[0].address, 0x9017B640u);
  EXPECT_TRUE(plan.landed.empty());
  // The toggled pass never touches the other kinds.
  m = Booted(0x01000000);
  plan = PlanGamePatches(patches, m, true);
  for (const PatchWrite& w : plan.writes)
    EXPECT_TRUE(w.address >= 0x81001000 && w.address <= 0x81001010) << std::hex << w.address;
  EXPECT_TRUE(plan.landed.empty());
}

TEST(OrcaGamePatches, TogglesArePureFunctionsOfMemory)
{
  // Two machines at the same boundary: one played friends games and queue games back and forth
  // (every toggle on and off, the module reloaded), the other loaded a keyframe holding the same
  // bytes. Their plans are the same, frame after frame, and nothing outside memory decides them.
  const auto patches = Parse(FILE_WITH_TOGGLES);
  Memory played = Booted(0);
  for (int round = 0; round < 5; ++round)
  {
    played.Write32(MODE, round % 2 ? 0x01000000 : 0x02000000);
    Write(PlanGamePatches(patches, played, false), played);
    Write(PlanGamePatches(patches, played, true), played);
    played.Write32(MODE, 0);
    Write(PlanGamePatches(patches, played, false), played);
    Write(PlanGamePatches(patches, played, true), played);
  }
  played.Write32(MODE, 0x01000000);
  Memory keyframe;
  keyframe.bytes = played.bytes;
  for (int frame = 0; frame < 3; ++frame)
  {
    SCOPED_TRACE(frame);
    if (frame == 2)
    {
      played.Write32(MODE, 0);  // what both games' own code wrote this frame
      keyframe.Write32(MODE, 0);
    }
    for (const bool toggled : {false, true})
    {
      const PatchPlan a = PlanGamePatches(patches, played, toggled);
      const PatchPlan b = PlanGamePatches(patches, keyframe, toggled);
      ASSERT_EQ(a.writes.size(), b.writes.size());
      for (size_t i = 0; i < a.writes.size(); ++i)
      {
        EXPECT_EQ(a.writes[i].address, b.writes[i].address);
        EXPECT_EQ(a.writes[i].value, b.writes[i].value);
        EXPECT_EQ(a.writes[i].code, b.writes[i].code);
      }
      EXPECT_EQ(a.on, b.on);
      EXPECT_EQ(a.off, b.off);
      EXPECT_EQ(a.landed, b.landed);
      Write(a, played);
      Write(b, keyframe);
    }
    EXPECT_EQ(played.bytes, keyframe.bytes);
    // A re-run of this boundary, from what was saved here: nothing new.
    EXPECT_TRUE(PlanGamePatches(patches, played, false).writes.empty());
    EXPECT_TRUE(PlanGamePatches(patches, played, true).writes.empty());
  }
  // Planning only reads.
  const auto before = played.bytes;
  played.Write32(MODE, 0x01000000);
  const auto with_mode = played.bytes;
  (void)PlanGamePatches(patches, played, true);
  (void)PlanGamePatches(patches, played, false);
  EXPECT_EQ(played.bytes, with_mode);
  EXPECT_NE(before, with_mode);
}

namespace
{
std::vector<GamePatch> Shipped(const char* name)
{
  const std::string path =
      (std::filesystem::path(__FILE__).parent_path() / "../../../../Data/Sys/Orca" / name).string();
  std::string text;
  EXPECT_TRUE(File::ReadFileToString(path, text)) << path;
  return Parse(text);
}
}  // namespace

TEST(OrcaGamePatches, ProjectPlusBootSkipRequiresAnUnseededStockBoot)
{
  Orca::Profile profile;
  profile.game_id = "PPLUS321";
  Memory m;
  // Brawl's scene manager -> current scene -> name.
  m.Write32(0x805A0060, 0x81000000);
  m.Write32(0x81000004, 0x81000100);
  m.Write32(0x81000100, 0x81000200);
  const auto scene = [&](const char* name) {
    u32 at = 0x81000200;
    while (*name)
      m.Write8(at++, static_cast<u8>(*name++));
    m.Write8(at, 0);
  };
  scene("scBoot");
  EXPECT_TRUE(ShouldSkipProjectPlusSave(&profile, 0, m));
  EXPECT_FALSE(ShouldSkipProjectPlusSave(nullptr, 0, m));
  EXPECT_FALSE(ShouldSkipProjectPlusSave(&profile, 1, m));
  profile.mod.emplace();
  EXPECT_FALSE(ShouldSkipProjectPlusSave(&profile, 0, m));
  profile.mod.reset();
  profile.game_id = "PPLUS32";
  EXPECT_FALSE(ShouldSkipProjectPlusSave(&profile, 0, m));
  profile.game_id = "PPLUS321";
  for (const char* name : {"muMenuMain", "scMelee", "scBootExtra", ""})
  {
    scene(name);
    EXPECT_FALSE(ShouldSkipProjectPlusSave(&profile, 0, m)) << name;
  }
}

TEST(OrcaGamePatches, OfflineBootKeepsTheCreateSavePrompt)
{
  for (const char* file : {"RSBE01.patches", "PPLUS32.patches", "PPLUS321.patches"})
  {
    SCOPED_TRACE(file);
    const auto patches = Shipped(file);
    Memory memory;
    for (const auto& p : patches)
      memory.Write32(p.address, p.original.value_or(0));
    const auto offline = PlanGamePatches(patches, memory, false, false);
    const auto session = PlanGamePatches(patches, memory, false, true);
    EXPECT_EQ(offline.writes.size() + 6, session.writes.size());
    for (const auto& write : offline.writes)
      EXPECT_FALSE(write.address >= 0x811A6430 && write.address <= 0x811A6444);
  }
}

TEST(OrcaGamePatches, ProjectPlusBootSkipOnlyWritesTheIntactFirstGroup)
{
  auto patches = Shipped("PPLUS321.patches");
  ASSERT_GT(patches.size(), 6u);
  Memory m;
  for (const GamePatch& p : patches)
    m.Write32(p.address, p.original.value_or(0));

  const auto plan = [&] { return PlanProjectPlusBootSkip(patches, m); };
  const PatchPlan expected = plan();
  ASSERT_EQ(expected.writes.size(), 6u);
  for (size_t i = 0; i < 6; ++i)
  {
    const GamePatch& p = patches[i];
    ASSERT_TRUE(p.original);
    EXPECT_EQ(expected.writes[i].address, 0x811A6430 + i * 4);
    EXPECT_EQ(expected.writes[i].value, p.value);
    EXPECT_TRUE(expected.writes[i].code);
    m.Write32(p.address, *p.original ^ 1);
    EXPECT_TRUE(plan().writes.empty()) << i;
    m.Write32(p.address, *p.original);
  }

  patches[5].joins_previous = false;
  EXPECT_TRUE(plan().writes.empty());
  patches[5].joins_previous = true;
  patches[6].joins_previous = true;
  EXPECT_TRUE(plan().writes.empty());
  patches[6].joins_previous = false;
  Write(expected, m);
  EXPECT_TRUE(plan().writes.empty());

  // Even an exact match for all six words at a different base must be ignored.
  for (size_t i = 0; i < 6; ++i)
  {
    patches[i].address += 0x100;
    m.Write32(patches[i].address, *patches[i].original);
  }
  EXPECT_TRUE(plan().writes.empty());
}

TEST(OrcaGamePatches, TheShippedFilesLandAsBefore)
{
  // On memory holding every guarded line's original (and 0 under each `*` line), the first pass
  // writes exactly what each group's GroupApplies says. Every toggled group in the shipped files is
  // guarded, and its condition reads a word outside what the file writes.
  for (const char* name : {"RSBE01.patches", "PPLUS32.patches"})
  {
    SCOPED_TRACE(name);
    const auto patches = Shipped(name);
    ASSERT_FALSE(patches.empty());
    Memory m;
    std::set<u32> written;
    for (const GamePatch& p : patches)
    {
      m.Write32(p.address, p.original.value_or(0));
      written.insert(p.address);
    }
    std::set<u32> expected;
    for (size_t start = 0; start < patches.size();)
    {
      size_t end = start + 1;
      while (end < patches.size() && patches[end].joins_previous)
        ++end;
      const std::span<const GamePatch> group(patches.data() + start, end - start);
      start = end;
      if (!group[0].when.empty())
      {
        for (const GamePatch& p : group)
        {
          EXPECT_TRUE(p.original.has_value()) << std::hex << p.address;
          EXPECT_EQ(p.when, group[0].when) << std::hex << p.address;
        }
        for (const PatchCondition& c : group[0].when)
          EXPECT_FALSE(written.contains(c.address)) << std::hex << c.address;
        continue;
      }
      std::vector<u32> now;
      for (const GamePatch& p : group)
        now.push_back(p.original.value_or(0));
      if (!GroupApplies(group, now))
        continue;
      for (const GamePatch& p : group)
      {
        if (p.value != now[&p - group.data()])
          expected.insert(p.address);
      }
    }
    std::set<u32> planned;
    for (const PatchWrite& w : PlanGamePatches(patches, m, false).writes)
      planned.insert(w.address);
    EXPECT_EQ(planned, expected);
    EXPECT_GT(planned.size(), 10u);
  }
}

TEST(OrcaGamePatches, TheBrawlOnlineButtonIsRetiredInCode)
{
  // 12-15 (YouGame: one online path): the files still show the ONLINE page's Options button as Brawl
  // Online (li r3, 1), so their bytes and the keys they feed stay the same; loading changes exactly
  // that one line per file to li r3, 0, and nothing else.
  const std::map<std::string, u32> at{
      {"RSBE01.patches", 0x81179A08}, {"PPLUS32.patches", 0x8117AE88}, {"PPLUS321.patches", 0x8117AE88}};
  for (const auto& [name, address] : at)
  {
    SCOPED_TRACE(name);
    auto patches = Shipped(name.c_str());
    ASSERT_FALSE(patches.empty());
    const auto before = patches;
    const auto line = std::find_if(patches.begin(), patches.end(),
                                   [&](const GamePatch& p) { return p.address == address; });
    ASSERT_NE(line, patches.end());
    EXPECT_EQ(line->value, 0x38600001u);
    EXPECT_EQ(RetireGamePatchLines(patches), 1u);
    EXPECT_EQ(line->value, 0x38600000u);
    for (size_t i = 0; i < patches.size(); ++i)
    {
      if (patches[i].address != address)
        EXPECT_EQ(patches[i].value, before[i].value) << std::hex << patches[i].address;
    }
    EXPECT_EQ(RetireGamePatchLines(patches), 0u);  // only the exact original line, once
  }
}

TEST(OrcaGamePatches, RenderReorderWaitsForItsCave)
{
  // renderNormal's branch to the copy's cave, its call of the clear's cave and the copy without a
  // clear land only while sora_scene, which holds the caves, is loaded, and in the same boundary
  // as the caves.
  constexpr u32 CAVES_FIRST = 0x806F45B0;
  constexpr u32 CAVES_LAST = 0x806F466C;
  constexpr u32 COPY_CAVE_CALL = 0x806F45B4;      // the copy's cave calls sync
  constexpr u32 SORA_WORD = 0x806F45D0;           // sora_scene's own word, between the two caves
  constexpr u32 SORA_WORD_LOADED = 0x2C160007;    // cmpwi r22, 7
  constexpr u32 CLEAR_TRIGGER_HIGH = 0x806F4650;  // the clear's cave builds its copy trigger here
  constexpr u32 CLEAR_TRIGGER_LOW = 0x806F4654;
  // renderNormal
  constexpr u32 SYNC_ARGUMENT = 0x80017914;  // the word before the call, a guard
  constexpr u32 SYNC_CALL = 0x80017918;
  constexpr u32 EPILOGUE = 0x800179B8;
  // gfFrameBuffer
  constexpr u32 COPY_CLEAR_ARGUMENT = 0x80023FD0;  // transferXFB's GXCopyDisp(xfb, clear)
  constexpr u32 SYNC_CLEAR_CALL = 0x80023C38;      // sync, when it skips its copy
  // Instruction words
  constexpr u32 ADDI_R3_FRAME_BUFFER = 0x387E0058;  // addi r3, r30, 0x58
  constexpr u32 BL_SYNC = 0x4800C1CD;               // at SYNC_CALL
  constexpr u32 BL_CLEAR_CAVE = 0x486DCCBD;         // at SYNC_CALL
  constexpr u32 LWZ_R0_LR = 0x80010014;             // lwz r0, 0x14(r1), the epilogue's first word
  constexpr u32 B_COPY_CAVE = 0x486DCBF8;           // at EPILOGUE
  constexpr u32 BL_SYNC_FROM_CAVE = 0x4B92F531;     // at COPY_CAVE_CALL
  constexpr u32 LI_R4_CLEAR = 0x38800001;           // li r4, 1
  constexpr u32 LI_R4_NO_CLEAR = 0x38800000;        // li r4, 0
  constexpr u32 BL_CLEAR_EFB = 0x480003F5;          // at SYNC_CLEAR_CALL
  constexpr u32 NOP = 0x60000000;
  constexpr u32 LIS_R3_COPY_TRIGGER = 0x3C605200;  // lis r3, 0x5200 (BP register 0x52)
  constexpr u32 ORI_R3_CLEAR_BIT = 0x60630800;     // ori r3, r3, 0x800 (clear, no XFB copy)
  constexpr u32 BLR = 0x4E800020;
  for (const char* name : {"RSBE01.patches", "PPLUS321.patches"})
  {
    SCOPED_TRACE(name);
    const auto patches = Shipped(name);
    Memory m;
    for (const GamePatch& p : patches)
      m.Write32(p.address, p.original.value_or(0));
    const auto boundary = [&] {
      Write(PlanGamePatches(patches, m, false), m);
      Write(PlanGamePatches(patches, m, true), m);
    };
    const auto reordered = [&] {
      return m.Read32(SYNC_ARGUMENT) == ADDI_R3_FRAME_BUFFER &&
             m.Read32(SYNC_CALL) == BL_CLEAR_CAVE && m.Read32(EPILOGUE) == B_COPY_CAVE;
    };
    // Before sora_scene loads: other bytes at the cave and at its word.
    for (u32 a = CAVES_FIRST; a <= CAVES_LAST; a += 4)
      m.Write32(a, 0);
    boundary();
    EXPECT_EQ(m.Read32(SYNC_CALL), BL_SYNC);
    EXPECT_EQ(m.Read32(EPILOGUE), LWZ_R0_LR);
    EXPECT_EQ(m.Read32(COPY_CLEAR_ARGUMENT), LI_R4_CLEAR);
    // It loads: the cave lands and renderNormal switches over at the same boundary.
    for (const GamePatch& p : patches)
    {
      if (p.address >= CAVES_FIRST && p.address <= CAVES_LAST)
        m.Write32(p.address, *p.original);
    }
    m.Write32(SORA_WORD, SORA_WORD_LOADED);
    boundary();
    EXPECT_EQ(m.Read32(COPY_CAVE_CALL), BL_SYNC_FROM_CAVE);
    EXPECT_TRUE(reordered());
    // The copy leaves the picture in the EFB for gfKeepFrameBuffer::update, which shows it while a
    // scene loads (else plain white); the next renderNormal clears it, with a trigger that clears
    // and has no XFB copy, which would be shown.
    EXPECT_EQ(m.Read32(COPY_CLEAR_ARGUMENT), LI_R4_NO_CLEAR);
    EXPECT_EQ(m.Read32(SYNC_CLEAR_CALL), NOP);  // nor does sync clear when it skips its copy
    EXPECT_EQ(m.Read32(CLEAR_TRIGGER_HIGH), LIS_R3_COPY_TRIGGER);
    EXPECT_EQ(m.Read32(CLEAR_TRIGGER_LOW), ORI_R3_CLEAR_BIT);
    EXPECT_EQ(m.Read32(CAVES_LAST), BLR);
    // Gone again: renderNormal gets its own words back.
    m.Write32(SORA_WORD, 0);
    boundary();
    EXPECT_EQ(m.Read32(SYNC_ARGUMENT), ADDI_R3_FRAME_BUFFER);
    EXPECT_EQ(m.Read32(SYNC_CALL), BL_SYNC);
    EXPECT_EQ(m.Read32(EPILOGUE), LWZ_R0_LR);
    EXPECT_EQ(m.Read32(COPY_CLEAR_ARGUMENT), LI_R4_CLEAR);
    EXPECT_EQ(m.Read32(SYNC_CLEAR_CALL), BL_CLEAR_EFB);
  }
}
