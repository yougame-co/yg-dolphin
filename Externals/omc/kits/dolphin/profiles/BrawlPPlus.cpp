// Profile brawl-pplus@0 for the OMC Dolphin kit: Brawl (RSBE01) with Project+ 3.2.1b, the game's side
// of an OMC match. Ported from Orca's contract match (Source/Core/Core/Omc: BrawlMatch, Picks, Match,
// LoadWait, LocalPad, Hooks and the brawl parts of Live), whose match start, barrier, anchored pads and
// load waits were in turn ported from Brawl Online's core (Gprb, the gameplay session). It talks to the
// emulator only through the kit's Guest, Cpu and Kit (OmcProfile.h).
//
// Copyright 2026 Dolphin Emulator Project, YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "OmcProfile.h"
#include "omc/brawl_pplus0.h"
#if OMC_KIT_CARD
#include "gpl/CardFingerprint.h"
#endif

namespace OmcKit
{
namespace
{
using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;
using s64 = int64_t;

std::optional<u32> P(const Guest& g, u32 address)
{
  u32 value = 0;
  if (!g.Ptr(address, &value))
    return std::nullopt;
  return value;
}

void* Ctx(const Guest& g)
{
  return const_cast<Guest*>(&g);
}

// ---- the game's addresses (Orca BrawlMatch.cpp) ----

constexpr u32 SCENE_MANAGER_PTR = 0x805A0060;
constexpr u32 SCENE_OPERATOR_INFO = 0x68, INFO_FLAGS = 0x11B, INFO_QUIT = 0x30, INFO_STOP = 0x40;
constexpr u32 GAME_FRAME = 0x901812A0;
constexpr u32 OBJECT_SERIAL_COUNTER = 0x8059C668;
constexpr std::array<u32, 3> RNGS{0x805A00BC, 0x805A0424, 0x8059FF58};
constexpr u32 PAD_CONFIG = 0x805B7480;
constexpr u32 PAD_STATUS = 0x805BAD00, PAD_STRIDE = 0x40, WII_PADS = 4;
constexpr u32 PAD_ERROR = 0x38, PAD_TYPE = 0x3F;
constexpr u32 PAD_SYSTEM_PTR = 0x805A0040;
constexpr u32 TASK_SCHEDULER_PTR = 0x805A0068;

constexpr u32 GAME_GLOBAL_PTR = 0x805A00E0;
constexpr u32 GG_MODE_MELEE = 0x08, GG_SELECT_CHARS = 0x10, GG_SELECT_STAGE = 0x14;
constexpr u32 GG_SET_RULE = 0x1C, GG_RECORD = 0x24;
constexpr u32 RECORD_MENU = 0x810, RECORD_SCREEN = 0x28;
constexpr u8 SCREEN_BITS = 0xC0, SCREEN_WIDE = 0xC0;
constexpr u32 SELECT_STAGE_PICK = 0x22;
constexpr u32 SELECT_STAGE_HAZARDS = 0x25;  // 1: off
constexpr u32 SPECIAL_ROWS = 0x18, SPECIAL_ROWS_SIZE = 8;

constexpr u32 SELECT_TEAMS = 0x33, SELECT_PLAYERS = 0xB8, MATCH_PLAYERS = 0x98;
constexpr u32 MATCH_INIT = 0x08, MATCH_HAZARDS = 0x29, HAZARDS_OFF = 0x20, MATCH_ITEM_SWITCH = 0x30;
constexpr u32 INIT_TEAMS = 0x0B, INIT_STAGE_KIND = 0x12, INIT_VARIANT = 0x14;
constexpr u32 ALT_COSTUMES = 0x901C4618;  // Project+: a word per player, 1 the Z alt, 2 the R alt
constexpr u32 STAGE_BUTTONS = 0x800B9EA2;  // Project+: the buttons held on the stage picked
constexpr u32 PLAYER_SIZE = 0x5C;

constexpr u32 CODE_MENU = 0x804E0000, CODE_MENU_SIZE = 0x2520, CODE_MENU_VALUE = 8;

constexpr u32 STEX = 0x8053F000, STEX_MAGIC = 0x53544558;
constexpr u32 STEX_STAGE = STEX - 0x80, STEX_PICKED = STEX - 0x7E;
constexpr u32 STEX_FLAGS = STEX + 0x14, STEX_OPERATION = STEX + 0x16, STEX_RANGE = STEX + 0x17;
constexpr u16 STEX_KEEP_SUBSTAGE = 0x20, STEX_DUAL_LOAD = 0x08;

constexpr u32 SERIAL_COUNTER_START = 0x10000;

// Orca Hooks.h FIXED_HOOKS, LoadWait::LOOP_TOP, and Rollback's frame boundary.
constexpr u32 PACING_ELAPSED = 0x800172D0, PACING_STEPS = 0x8001730C, PAD_THREAD = 0x8002BA84;
constexpr u32 STAGE_CREATE = 0x809435F0, STAGE_FILE = 0x80949C20, VS_SETUP = 0x806DCE94;
constexpr u32 LOOP_TOP = 0x800171B4;  // `li r25, 1`
constexpr u32 LI_R25_1 = 0x3B200001;
constexpr u32 FRAME_END = 0x80017504;
constexpr u32 LOOP_BRANCH = 0x80017508, LOOP_BRANCH_WORD = 0x4BFFFCAC;

constexpr const char* FEEDS_GPU = "frame_end_present";
constexpr u32 START_HOLD = 50, PAUSE_RULE = 0x80584084, HOLD_TIMERS = 0x80584080;
constexpr u32 ALONE_FRAMES = 120;
constexpr u32 FRAME_US = 16683;

// GCPadStatus's buttons (InputCommon/GCPadStatus.h).
constexpr u16 PAD_TRIGGER_R = 0x0020, PAD_TRIGGER_L = 0x0040, PAD_BUTTON_START = 0x1000;

using Pad = std::array<u8, OMC_BPP0_PAD_BYTES>;
using Pads = std::array<Pad, 4>;
using SelectedPlayers = std::array<u8, 4 * PLAYER_SIZE>;
using TaskOrder = std::vector<std::vector<std::string>>;

// ---- picks (Orca Picks.cpp) ----

constexpr u16 NO_STAGE = 0xFFFF;
constexpr u8 NO_TEAM = 0xFF;
constexpr std::array<u8, 12> DEFAULT_LAYOUT{0x03, 0x03, 0x04, 0x0A, 0x0B, 0x0C,
                                            0x00, 0x01, 0x05, 0x02, 0x02, 0x80};
constexpr size_t PICK_PORT = 3, PICK_LAYOUT = PICK_PORT + 4, PICK_STAGE = PICK_LAYOUT + 12,
                 PICKS_BYTES = PICK_STAGE + 2;

struct Picks
{
  bool ready = false;
  u8 character = 0xFF, costume = 0;  // the costume: its file's number
  std::array<u8, 12> layout = DEFAULT_LAYOUT;
  u16 stage = NO_STAGE;
};

bool ValidCharacter(u8 character)
{
  return character <= 0x11 || (character >= 0x13 && character <= 0x2B) || character == 0x32 ||
         character == 0x33 || character == 0x35;
}

bool ValidStage(u32 stage)
{
  return stage >= 0x01 && stage <= 0x7F && !(stage >= 0x26 && stage <= 0x28) &&
         !(stage >= 0x34 && stage <= 0x36) && !(stage >= 0x38 && stage <= 0x3F);
}

u16 ChooseStage(u16 host, u16 guest)
{
  constexpr u16 BATTLEFIELD = 0x01;
  return host != NO_STAGE ? host : guest != NO_STAGE ? guest : BATTLEFIELD;
}

std::vector<u8> EncodePicks(const Picks& p, u8 port)
{
  std::vector<u8> out{0, p.ready ? u8{1} : u8{0}, 1, port, p.character, p.costume, NO_TEAM};
  out.insert(out.end(), p.layout.begin(), p.layout.end());
  out.push_back(static_cast<u8>(p.stage >> 8));
  out.push_back(static_cast<u8>(p.stage));
  return out;
}

Picks DecodePicks(std::span<const u8> in)
{
  Picks p;
  if (in.size() < PICKS_BYTES || in[0] != 0 || in[2] != 1)
    return p;
  if (!ValidCharacter(in[PICK_PORT + 1]))
    return p;
  p.ready = in[1] == 1;
  p.character = in[PICK_PORT + 1];
  p.costume = in[PICK_PORT + 2];
  std::copy_n(in.begin() + PICK_LAYOUT, p.layout.size(), p.layout.begin());
  const u16 stage = static_cast<u16>(in[PICK_STAGE] << 8 | in[PICK_STAGE + 1]);
  if (ValidStage(stage))
    p.stage = stage;
  return p;
}

// The substage each stage loads with no buttons held on its pick, on both games (Orca Picks.cpp). A host's
// setup that says another is refused at its own start barrier. P+'s stage loader (Net-StageFiles.asm,
// HOOK @ $80949C20) loads the param's +0x17 byte for operation 0 or 0xFF and DUAL_LOAD stages, rolls
// below it for operation 1 (pinned by PinSubstage), and keeps the game's own for KEEP_SUBSTAGE. Only
// these three versus stages are non-zero in 3.2.1b's default params.
u8 FixedSubstage(u16 stage)
{
  switch (stage)
  {
  case 0x21:  // Smashville: KEEP_SUBSTAGE, the clock pinned to midnight
    return 6;
  case 0x13:  // Lylat Cruise: DUAL_LOAD, operation 0xFF, +0x17 = 4
    return 4;
  case 0x19:  // Castle Siege: DUAL_LOAD, operation 0xFF, +0x17 = 1
    return 1;
  default:
    return 0;
  }
}

// The rules a host's match plays. "1v1-friends": the values its setup took from the host's own Rules menu
// (the result of omc_bpp0_friends_rules, so applying them again gives the same setup); else 1v1's.
struct MatchRules
{
  bool friends = false;
  std::array<u8, 0x10> rule{};
  u8 items = 0, hazards = 0x20;
  bool stage_hazards = false;  // 1v1, and both sides know stage 31 has them on
};

void ApplyRules(omc_bpp0_setup* s, const MatchRules& rules)
{
  if (rules.friends)
    omc_bpp0_friends_rules(s, rules.rule.data(), rules.items, rules.hazards);
  else
  {
    omc_bpp0_rules(s);
    if (rules.stage_hazards)
      omc_bpp0_stage_hazards(s);
  }
}

std::vector<u8> BuildSetup(std::span<const Picks> picks, u16 stage, const MatchRules& rules,
                           u32 seed, const omc_roster_v4* roster = nullptr)
{
  auto s = std::make_unique<omc_bpp0_setup>();
  s->session_seed = seed;
  s->init_block[0x05] = 0x20;
  s->init_block[0x12] = static_cast<u8>(stage >> 8);
  s->init_block[0x13] = static_cast<u8>(stage);
  s->init_block[0x14] = FixedSubstage(stage);
  for (size_t port = 0; port < 4; ++port)
  {
    const bool plays = port < picks.size();
    s->ports[port].state = plays ? 0 : 3;
    if (plays)
    {
      s->ports[port].character = picks[port].character;
      s->ports[port].costume = picks[port].costume;
    }
    const auto& layout = plays ? picks[port].layout : DEFAULT_LAYOUT;
    std::copy(layout.begin(), layout.end(), s->pad_layout[port]);
    if (!plays)
      s->countdown_pad[port][0x38] = 0xFF;  // no controller
  }
  ApplyRules(s.get(), rules);
  // Defaults clear every team. Apply the signed layout last, just as Orca does.
  if (roster && roster->ports[0].team_id != NO_TEAM)
  {
    s->init_block[INIT_TEAMS] = 1;
    s->set_rule[9] = 1;  // team attack in Doubles
    for (u8 i = 0; i < roster->n_ports; ++i)
      s->ports[i].team = roster->ports[i].team_id;
  }
  std::vector<u8> out(OMC_BPP0_MAX_SETUP);
  out.resize(omc_bpp0_setup_encode(s.get(), out.data(), out.size()));
  return out;
}

// ---- the match in memory (Orca BrawlMatch.cpp) ----

u32 Global(const Guest& g, u32 offset)
{
  const auto gg = P(g, GAME_GLOBAL_PTR);
  return gg ? P(g, *gg + offset).value_or(0) : 0;
}

// The host's own rules as its game holds them before a match: gmSetRule, the record menu's item
// frequency, the stage select's hazards switch (1: off; read as hazards_off). False: the game's
// globals can't be read.
bool ReadHostRules(const Guest& g, std::array<u8, 0x10>* rule, u8* items, u8* hazards)
{
  const u32 r = Global(g, GG_SET_RULE), record = Global(g, GG_RECORD);
  const u32 stage = Global(g, GG_SELECT_STAGE);
  if (!r || !record || !g.Read(r, rule->data(), static_cast<u32>(rule->size())))
    return false;
  *items = g.U8(record + RECORD_MENU);
  const u8 off = stage ? g.U8(stage + SELECT_STAGE_HAZARDS) : 1;  // no stage select: as 1v1, off
  *hazards = off == 0 ? 0 : off == 1 ? HAZARDS_OFF : 0xFF;
  return true;
}

std::string Stocks(u32 n)
{
  return std::to_string(n) + (n == 1 ? " stock" : " stocks");
}

// What the host's friends match plays in place of its own rules, one line each, naming the value
// played: what omc_bpp0_friends_rules left at 1v1's value, each set to 1v1's in turn until it takes
// the rest.
std::vector<std::string> RulesLeft(std::array<u8, 0x10> rule, u8 items, u8 hazards)
{
  auto s = std::make_unique<omc_bpp0_setup>();
  std::vector<std::string> left;
  for (int i = 0; i < 8; ++i)
  {
    const char* why = omc_bpp0_friends_rules(s.get(), rule.data(), items, hazards);
    if (!why)
      break;
    const std::string_view w(why);
    left.emplace_back(w);
    if (w == "time match")
      rule[0x02] = static_cast<u8>((rule[0x02] & ~7) | 1);
    else if (w == "stocks")
      rule[0x04] = 4;
    else if (w == "time limit" || w == "no time limit")
      rule[0x08] = 8;
    else if (w == "damage ratio")
      rule[0x06] = 10;
    else if (w == "items")
      items = 0;
    else if (w == "hazards")
      hazards = HAZARDS_OFF;
    else if (w == "handicap")
      rule[0x05] = 0;
    else
      break;
  }
  omc_bpp0_friends_rules(s.get(), rule.data(), items, hazards);
  const std::string stocks = Stocks(s->set_rule[0x04]);
  const std::string minutes = std::to_string(s->set_rule[0x08]) + " minutes";
  std::vector<std::string> lines;
  for (const std::string& w : left)
  {
    if (w == "time match")
      lines.push_back("Time matches aren't supported online yet; playing " + stocks);
    else if (w == "no time limit")
      lines.push_back("Matches with no time limit aren't supported online yet; playing " + minutes);
    else if (w == "time limit")
      lines.push_back("That time limit isn't supported online; playing " + minutes);
    else if (w == "stocks")
      lines.push_back("That stock count isn't supported online; playing " + stocks);
    else if (w == "damage ratio")
      lines.push_back("That damage ratio isn't supported online; playing 1.0x");
    else if (w == "items")
      lines.push_back("That item frequency isn't supported online; playing with no items");
    else if (w == "hazards")
      lines.push_back("That hazards setting isn't supported online; playing with hazards off");
    else if (w == "handicap")
      lines.push_back("Handicap isn't supported online yet; playing without it");
    else
      lines.push_back(w + " isn't supported online yet; playing the standard rules");
  }
  return lines;
}

const u32* StartValue(const omc_bpp0_setup& setup, std::string_view name)
{
  for (u32 i = 0; i < setup.n_start; ++i)
  {
    if (name == setup.start[i].name)
      return &setup.start[i].value;
  }
  return nullptr;
}

bool Plays(const omc_bpp0_port& port)
{
  return port.state == 0 || port.state == 1;
}

u32 PlayedPorts(const omc_bpp0_setup& setup)
{
  u32 ports = 0;
  for (u32 i = 0; i < 4; ++i)
    ports |= Plays(setup.ports[i]) ? 1u << i : 0;
  return ports;
}

u32 StageKind(const omc_bpp0_setup& setup)
{
  return u32{setup.init_block[INIT_STAGE_KIND]} << 8 | setup.init_block[INIT_STAGE_KIND + 1];
}

bool FeedsGpuEveryFrame(const omc_bpp0_setup& setup)
{
  const u32* const value = StartValue(setup, FEEDS_GPU);
  return value && *value != 0;
}

// The value lines of Project+'s Code Menu: their address and name.
std::vector<std::pair<u32, std::string>> CodeMenuLines(const Guest& g)
{
  std::vector<std::pair<u32, std::string>> out;
  std::vector<u8> menu(CODE_MENU_SIZE);
  if (!g.Read(CODE_MENU, menu.data(), CODE_MENU_SIZE))
    return out;
  for (u32 o = 0; o + 0x20 <= CODE_MENU_SIZE; o += 4)
  {
    const u8* l = menu.data() + o;
    const u32 size = u32(l[0]) << 8 | l[1];
    const u32 type = l[2], text = l[6];
    if ((size & 3) || size < 0x20 || size > 0x400 || o + size > CODE_MENU_SIZE)
      continue;
    if (type > 2 || text < 0x1C || text >= size)
      continue;
    const u32 options = u32(l[0x18]) << 24 | u32(l[0x19]) << 16 | u32(l[0x1A]) << 8 | l[0x1B];
    if (type == 0 ? (options < CODE_MENU || options >= CODE_MENU + CODE_MENU_SIZE) : text != 0x20)
      continue;
    const std::string_view t(reinterpret_cast<const char*>(l) + text, size - text);
    const size_t percent = t.find('%');
    if (!std::isalpha(static_cast<unsigned char>(t[0])) || percent == std::string_view::npos ||
        std::any_of(t.begin(), t.begin() + percent, [](char c) {
          return static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) >= 0x7F;
        }))
    {
      continue;
    }
    const std::string_view name = t.substr(0, percent);
    if (name.find("Character Select") == std::string_view::npos)
      out.emplace_back(CODE_MENU + o, std::string(name));
  }
  return out;
}

void WriteCodeMenu(const Guest& g, const omc_bpp0_setup& setup)
{
  std::map<std::string_view, std::deque<u32>> values;
  for (u32 i = 0; i < setup.n_code_menu; ++i)
    values[setup.code_menu[i].name].push_back(setup.code_menu[i].value);
  for (const auto& [address, name] : CodeMenuLines(g))
  {
    const auto it = values.find(name);
    if (it == values.end() || it->second.empty())
      continue;
    g.Set32(address + CODE_MENU_VALUE, it->second.front());
    it->second.pop_front();
  }
  // Its salty runback and results skip read each machine's own pads: off.
  g.Set8(CODE_MENU + 0x08, 1);
  g.Set8(CODE_MENU + 0x0C, 1);
}

struct TaskListKind
{
  u32 head_base, prev_off, next_off, count;
};
constexpr std::array<TaskListKind, 3> TASK_LISTS{
    {{0x14, 4, 8, 17}, {0x58, 0xC, 0x10, 40}, {0xF8, 0x14, 0x18, 14}}};

std::vector<std::vector<std::pair<u32, std::string>>> ReadTaskLists(const Guest& g, u32 scheduler)
{
  std::vector<std::vector<std::pair<u32, std::string>>> out;
  for (const auto& kind : TASK_LISTS)
  {
    for (u32 i = 0; i < kind.count; ++i)
    {
      auto& seq = out.emplace_back();
      auto task = P(g, scheduler + kind.head_base + 4 * i);
      while (task && seq.size() < 4096)
      {
        const auto name = P(g, *task);
        seq.emplace_back(*task, name ? g.Str(*name, 48) : std::string());
        task = P(g, *task + kind.next_off);
      }
    }
  }
  return out;
}

TaskOrder TaskOrderOf(const omc_bpp0_setup& setup)
{
  constexpr std::string_view PREFIX = "task_order.";
  constexpr u32 MAX_LISTS = 128;
  TaskOrder out;
  for (u32 i = 0; i < setup.n_start; ++i)
  {
    const std::string_view name = setup.start[i].name;
    const u32 place = setup.start[i].value;
    if (!name.starts_with(PREFIX) || place >= std::size(setup.start))
      continue;
    const std::string_view rest = name.substr(PREFIX.size());
    u32 list = 0;
    const auto [end, error] = std::from_chars(rest.data(), rest.data() + rest.size(), list);
    if (error != std::errc{} || list >= MAX_LISTS || end == rest.data() + rest.size() || *end != '.')
      continue;
    std::string_view task = rest.substr(static_cast<size_t>(end + 1 - rest.data()));
    task = task.substr(0, task.find('#'));
    if (out.size() <= list)
      out.resize(list + 1);
    if (out[list].size() <= place)
      out[list].resize(place + 1);
    out[list][place] = task;
  }
  return out;
}

// Tasks that live only in the menus and never touch a match: one side may have one the other lacks
// (Brawl Online creates the Wi-Fi menu task in its online menus), and a match plays the same either way
// (a full 8:00 clock BO vs Orca, 996 checkpoints equal, 12-08). Skipped by name, never a refusal.
// "muWifiIterface" is the game's own spelling, as the task lists record it.
bool MenuOnlyTask(std::string_view name)
{
  return name == "muWifiIterface" || name == "muWifiInterfaceTask";
}

// Relinks the scheduler's lists into the record's order. Returns the tasks only one side has, but for
// menu-only tasks, which go to *skipped.
std::string WriteTaskOrder(const Guest& g, TaskOrder want, std::string* skipped)
{
  const auto scheduler = P(g, TASK_SCHEDULER_PTR);
  if (!scheduler)
    return "no task scheduler; ";
  const auto lists = ReadTaskLists(g, *scheduler);
  want.resize(lists.size());
  std::string difference;
  size_t li = 0;
  for (const auto& kind : TASK_LISTS)
  {
    for (u32 i = 0; i < kind.count; ++i, ++li)
    {
      std::map<std::string, std::deque<u32>> pools;
      for (const auto& [address, name] : lists[li])
        pools[name].push_back(address);
      std::vector<u32> shared;
      for (const auto& name : want[li])
      {
        auto& pool = pools[name];
        if (pool.empty())
        {
          (MenuOnlyTask(name) ? *skipped : difference) +=
              "task list " + std::to_string(li) + ": " + name + " only in the record; ";
          continue;
        }
        shared.push_back(pool.front());
        pool.pop_front();
      }
      std::vector<u32> order;
      auto next = shared.begin();
      for (const auto& [address, name] : lists[li])
      {
        const auto& left = pools[name];
        if (std::find(left.begin(), left.end(), address) == left.end())
        {
          order.push_back(*next++);
          continue;
        }
        order.push_back(address);
        (MenuOnlyTask(name) ? *skipped : difference) +=
            "task list " + std::to_string(li) + ": " + name + " not in the record; ";
      }
      bool same = order.size() == lists[li].size();
      for (size_t k = 0; same && k < order.size(); ++k)
        same = order[k] == lists[li][k].first;
      if (same || order.empty())
        continue;
      g.Set32(*scheduler + kind.head_base + 4 * i, order.front());
      for (size_t k = 0; k < order.size(); ++k)
      {
        g.Set32(order[k] + kind.prev_off, k ? order[k - 1] : 0);
        g.Set32(order[k] + kind.next_off, k + 1 < order.size() ? order[k + 1] : 0);
      }
    }
  }
  return difference;
}

// Project+'s character select slots: a character's costume files. Ported from Brawl Online's core.
std::vector<u8> CostumeFiles(const Guest& g, u8 character, u32* address = nullptr)
{
  constexpr u32 SLOTS = 0x80585B00, SLOT_SIZE = 0x10, SLOT_COSTUMES = 0x08, NUM_SLOTS = 0x39;
  constexpr u32 MAX_COSTUMES = 32;
  constexpr u8 LIST_END = 0x0C;
  for (u32 slot = SLOTS; slot < SLOTS + NUM_SLOTS * SLOT_SIZE; slot += SLOT_SIZE)
  {
    const auto list = g.U8(slot) == character ? P(g, slot + SLOT_COSTUMES) : std::nullopt;
    if (!list)
      continue;
    std::vector<u8> files;
    for (u32 i = 0; i < MAX_COSTUMES && g.U8(*list + 2 * i) != LIST_END; ++i)
      files.push_back(g.U8(*list + 2 * i + 1));
    if (!files.empty())
    {
      if (address)
        *address = *list;
      return files;
    }
  }
  return {};
}

constexpr u8 ALT_R = 61, ALT_Z = 62;

omc_bpp0_port SelectedPlayer(const Guest& g, u32 port)
{
  const u32 p = Global(g, GG_SELECT_CHARS) + SELECT_PLAYERS + port * PLAYER_SIZE;
  const u8 character = g.U8(p), place = g.U8(p + 5);
  const std::vector<u8> files = CostumeFiles(g, character);
  u8 costume = place < files.size() ? files[place] : place;
  if (const u32 alt = g.U32(ALT_COSTUMES + port * PLAYER_SIZE); alt == 1 || alt == 2)
    costume = alt == 1 ? ALT_Z : ALT_R;
  return {character, g.U8(p + 1), 0, costume, 0xFF};
}

u8 LoadableCostume(const Guest& g, u8 character, u8 costume)
{
  const std::vector<u8> files = CostumeFiles(g, character);
  if (files.empty() || costume == ALT_R || costume == ALT_Z ||
      std::find(files.begin(), files.end(), costume) != files.end())
  {
    return costume;
  }
  return files.front();
}

u8 CostumePlace(const Guest& g, u8 character, u8 costume)
{
  const std::vector<u8> files = CostumeFiles(g, character);
  const auto it = std::find(files.begin(), files.end(), costume);
  return it == files.end() ? 0 : static_cast<u8>(it - files.begin());
}

u8 OtherCostume(const Guest& g, u8 character, u8 costume)
{
  for (const u8 file : CostumeFiles(g, character))
  {
    if (file != costume)
      return file;
  }
  return costume;
}

// One controller per machine. The signed rows, never a menu index, assign ports.
bool GroupMode(const omc_roster_v4& r, std::string_view mode)
{
  const bool teams = mode == "2v2" || mode == "teams";
  if (r.n_peers < 2 || r.n_peers > 4 || r.n_ports != r.n_peers ||
      (teams ? r.n_ports != 4 : mode != (r.n_ports == 2 ? "1v1" : "ffa")))
    return false;
  unsigned blue = 0;
  for (u8 i = 0; i < r.n_ports; ++i)
  {
    const auto& row = r.ports[i];
    if (row.port != i || row.peer_id != i || row.local_seat || r.port_mask[i] != (1u << i) ||
        (teams ? row.team_id > 1 : row.team_id != NO_TEAM))
      return false;
    blue += row.team_id == 1;
  }
  return !teams || blue == 2;
}

int CheckGroupPick(void*, const omc_roster_v4* r, const omc_pick_v4* p, int)
{
  if (p->peer_id >= r->n_peers || p->len != PICKS_BYTES || !p->data)
    return 1;
  const std::span bytes{p->data, p->len};
  const auto pick = DecodePicks(bytes);
  // Orca validates previews with the same complete per-port encoding as a lock.
  return !pick.ready || pick.costume > ALT_Z || !std::ranges::equal(EncodePicks(pick, p->peer_id), bytes);
}

// The host uses its spare files. A guest reconstructs exactly that choice from
// the offered palette, without substituting its own local costume order.
std::vector<u8> GroupSetup(const omc_roster_v4& r, std::span<const omc_pick_v4> picks,
                           const Guest* game, const omc_bpp0_setup* offer)
{
  if (picks.size() != r.n_ports || picks.size() > 4)
    return {};
  std::vector<Picks> players;
  u16 stage = NO_STAGE;
  for (const auto& p : picks)
  {
    if (p.peer_id != players.size() || CheckGroupPick(nullptr, &r, &p, 1))
      return {};
    players.push_back(DecodePicks({p.data, p.len}));
    if (stage == NO_STAGE)
      stage = players.back().stage;
  }
  for (auto it = players.begin(); it != players.end(); ++it)
  {
    const auto duplicate = [&](const Picks& p) {
      return p.character == it->character && p.costume == it->costume;
    };
    if (!std::any_of(players.begin(), it, duplicate))
      continue;
    std::vector<u8> files;
    if (offer)
    {
      for (const auto& p : offer->ports)
        if (Plays(p) && p.character == it->character)
          files.push_back(p.costume);
    }
    else if (game)
      files = CostumeFiles(*game, it->character);
    std::sort(files.begin(), files.end());
    const auto spare = std::ranges::find_if(files, [&](u8 file) {
      return file < ALT_R && std::ranges::none_of(players, [&](const Picks& other) {
        return other.character == it->character && other.costume == file;
      });
    });
    if (spare == files.end())
      return {};
    it->costume = *spare;
  }
  return BuildSetup(players, ChooseStage(stage, NO_STAGE), {},
                    offer ? offer->session_seed : std::random_device{}(), &r);
}

bool GroupStart(const omc_bpp0_setup& setup)
{
  // No unrecognized start fields or alternative spellings of a scheduler slot.
  static constexpr std::string_view fixed[]{
      "frame_delta", "game_frame", FEEDS_GPU, "app_frame", "persistent_frame", "serial",
      "rng.0", "rng.1", "rng.2", "start_point.0", "start_point.1", "start_point.2",
      "start_point.3", "stage_buttons", "alt_costume.0", "alt_costume.1", "alt_costume.2",
      "alt_costume.3"};
  for (const auto name : fixed)
  {
    const u32* v = StartValue(setup, std::string(name));
    if (!v || (name == "frame_delta" ? *v != 0x3f800000 :
               name == "game_frame" || name == FEEDS_GPU ? *v != 1 :
               name.starts_with("alt_costume.") || name == "stage_buttons" ? *v != 0 :
               !name.starts_with("rng.") && *v > 0xffffff))
      return false;
  }
  const auto tasks = TaskOrderOf(setup);
  if (tasks.empty() || tasks.size() > TASK_LISTS[0].count + TASK_LISTS[1].count + TASK_LISTS[2].count)
    return false;
  size_t checked = std::size(fixed);
  for (size_t i = 0; i < tasks.size(); ++i)
  {
    std::map<std::string_view, u32> seen;
    for (size_t j = 0; j < tasks[i].size(); ++j)
    {
      const auto& name = tasks[i][j];
      const auto nth = ++seen[name];
      const auto value = StartValue(setup, "task_order." + std::to_string(i) + "." + std::string(name) +
                                    (nth > 1 ? "#" + std::to_string(nth) : ""));
      if (name.empty() || !value || *value != j)
        return false;
      ++checked;
    }
  }
  return checked == setup.n_start;
}

int CheckGroupSetup(void*, const omc_roster_v4* r, const omc_pick_v4* picks, size_t n,
                    const void* bytes, size_t len, const void* initial, size_t initial_len)
{
  auto setup = std::make_unique<omc_bpp0_setup>();
  if (!len || len > OMC_BPP0_MAX_SETUP ||
      omc_bpp0_setup_decode(setup.get(), static_cast<const u8*>(bytes), len))
    return 1;
  if (!initial)
  {
    const auto expected = GroupSetup(*r, {picks, n}, nullptr, setup.get());
    return expected.size() != len || std::memcmp(expected.data(), bytes, len);
  }
  if (!GroupStart(*setup))
    return 1;
  setup->n_start = 0;
  std::vector<u8> plain(OMC_BPP0_MAX_SETUP);
  const auto size = omc_bpp0_setup_encode(setup.get(), plain.data(), plain.size());
  return !size || size != initial_len || std::memcmp(plain.data(), initial, size);
}

// Project+ resolves a costume through the local CSS list. Use a compact sorted
// palette during a team match so the same colour means the same file on every build.
class GroupCostumes
{
public:
  bool Install(const Guest& g, const omc_bpp0_setup& setup)
  {
    Restore(g);
    std::map<u8, std::vector<u8>> colours;
    for (const auto& p : setup.ports)
      if (Plays(p))
        colours[p.character].push_back(p.costume);
    for (auto& [character, picks] : colours)
    {
      u32 address = 0;
      const auto files = CostumeFiles(g, character, &address);
      if (files.size() < picks.size())
        return false;
      const u32 size = static_cast<u32>(files.size() * 2 + 1);
      std::vector<u8> saved(size);
      if (!g.Read(address, saved.data(), size) || saved.back() != 0x0c)
        return false;
      for (const auto& [other, bytes] : originals)
        if (address < other + bytes.size() && other < address + size)
          return false;
      originals.emplace(address, saved);
      std::fill(saved.begin(), saved.end(), 0);
      std::sort(picks.begin(), picks.end());
      for (u8 i = 0; i < picks.size(); ++i)
      {
        if (picks[i] < ALT_R && std::find(files.begin(), files.end(), picks[i]) == files.end())
          return false;
        saved[2 * i] = i;
        saved[2 * i + 1] = picks[i];
      }
      saved[2 * picks.size()] = 0x0c;
      if (!g.Write(address, saved.data(), size))
        return false;
    }
    return true;
  }

  void Restore(const Guest& g)
  {
    for (const auto& [address, bytes] : originals)
      g.Write(address, bytes.data(), static_cast<u32>(bytes.size()));
    originals.clear();
  }

private:
  std::map<u32, std::vector<u8>> originals;
};

bool LoadedGroup(const Guest& g, const omc_bpp0_setup& expected, const omc_bpp0_setup& actual)
{
  const auto same = [](const auto& a, const auto& b) { return !std::memcmp(&a, &b, sizeof a); };
  if (!same(expected.init_block, actual.init_block) || !same(expected.ports, actual.ports) ||
      !same(expected.handicap, actual.handicap) || !same(expected.pad_layout, actual.pad_layout) ||
      !same(expected.player_pad, actual.player_pad) || !same(expected.set_rule, actual.set_rule) ||
      !same(expected.item_switch, actual.item_switch) || expected.hazards_off != actual.hazards_off)
    return false;
  if (expected.init_block[INIT_TEAMS])
  {
    const u32 players = Global(g, GG_MODE_MELEE) + MATCH_PLAYERS;
    for (u8 i = 0; i < 4; ++i)
    {
      const auto& p = expected.ports[i];
      const auto files = CostumeFiles(g, p.character);
      const auto colour = g.U8(players + i * PLAYER_SIZE + 6);
      if (colour >= files.size() || files[colour] != p.costume)
        return false;
    }
  }
  std::map<std::string_view, std::deque<u32>> menu;
  for (u32 i = 0; i < expected.n_code_menu; ++i)
    menu[expected.code_menu[i].name].push_back(expected.code_menu[i].value);
  for (u32 i = 0; i < actual.n_code_menu; ++i)
  {
    auto& values = menu[actual.code_menu[i].name];
    if (values.empty() || values.front() != actual.code_menu[i].value)
      return false;
    values.pop_front();
  }
  return true;
}

u32 SelectedStage(const Guest& g)
{
  return g.U16(Global(g, GG_SELECT_STAGE) + SELECT_STAGE_PICK);
}

SelectedPlayers ReadSelectedPlayers(const Guest& g)
{
  SelectedPlayers players{};
  if (const u32 select = Global(g, GG_SELECT_CHARS))
    g.Read(select + SELECT_PLAYERS, players.data(), sizeof(players));
  return players;
}

void WriteSelectedPlayers(const Guest& g, const SelectedPlayers& players)
{
  if (const u32 select = Global(g, GG_SELECT_CHARS))
    g.Write(select + SELECT_PLAYERS, players.data(), sizeof(players));
}

void PinSubstage(const Guest& g, const omc_bpp0_setup& setup, bool file_load)
{
  const u32 match = Global(g, GG_MODE_MELEE);
  if (!match || g.U32(STEX) != STEX_MAGIC ||
      g.U16(STEX_STAGE) != g.U16(match + MATCH_INIT + INIT_STAGE_KIND))
  {
    return;
  }
  const u8 agreed = setup.init_block[INIT_VARIANT];
  const u8 operation = g.U8(STEX_OPERATION);
  if ((g.U16(STEX_FLAGS) & (STEX_KEEP_SUBSTAGE | STEX_DUAL_LOAD)) || operation == 0 ||
      operation == 0xFF || agreed >= g.U8(STEX_RANGE))
  {
    return;
  }
  const u8 picked = g.U8(STEX_PICKED);
  const u8 now = file_load || picked == 0xFF ? agreed : picked;
  g.Set8(STEX_PICKED, now);
  g.Set8(match + MATCH_INIT + INIT_VARIANT, now);
}

// What the Versus setup reads: call at VS_SETUP, with StageKind as its r4.
void WriteMatchSetup(const Guest& g, const omc_bpp0_setup& setup)
{
  const u32 select = Global(g, GG_SELECT_CHARS), rule = Global(g, GG_SET_RULE);
  const u32 stage = Global(g, GG_SELECT_STAGE), record = Global(g, GG_RECORD);
  if (!select || !rule || !stage || !record)
    return;
  const bool teams = setup.init_block[INIT_TEAMS] != 0;
  for (u32 i = 0; i < 4; ++i)
  {
    const omc_bpp0_port& port = setup.ports[i];
    std::array<u8, PLAYER_SIZE> p{};
    p[0x00] = Plays(port) ? port.character : 0x28;
    p[0x01] = Plays(port) ? port.state : 3;
    p[0x18] = 0x78;
    p[0x1F] = 0x08;
    p[0x25] = 0x96;
    if (Plays(port))
    {
      p[0x05] = p[0x06] = CostumePlace(g, port.character, port.costume);
      p[0x07] = static_cast<u8>(i);
      p[0x0B] = teams ? port.team : 0;
    }
    g.Write(select + SELECT_PLAYERS + i * PLAYER_SIZE, p.data(), PLAYER_SIZE);
    const u32* alt = StartValue(setup, "alt_costume." + std::to_string(i));
    g.Set32(ALT_COSTUMES + i * PLAYER_SIZE, alt ? *alt : 0);
  }
  g.Set8(select + SELECT_TEAMS, teams ? 1 : 0);
  const u32* buttons = StartValue(setup, "stage_buttons");
  g.Set16(STAGE_BUTTONS, static_cast<u16>(buttons ? *buttons : 0));
  g.Write(rule, setup.set_rule, sizeof(setup.set_rule));
  const std::array<u8, SPECIAL_ROWS_SIZE> no_special{};
  g.Write(rule + SPECIAL_ROWS, no_special.data(), SPECIAL_ROWS_SIZE);
  g.Set8(record + RECORD_MENU, setup.set_rule[0x0C]);  // item frequency (1v1: 0, none)
  g.Set8(stage + SELECT_STAGE_HAZARDS, setup.hazards_off ? 1 : 0);
  WriteCodeMenu(g, setup);
}

void SeedMatch(const Guest& g, const omc_bpp0_setup& setup)
{
  u32 seeds[3];
  omc_bpp0_match_seeds(setup.session_seed, setup.match_index, seeds);
  for (u32 i = 0; i < 3; ++i)
    g.Set32(RNGS[i], seeds[i]);
}

// Before the match scene loads anything: what the Versus setup made, as recorded, and the seeds.
void WriteMatchStart(const Guest& g, const omc_bpp0_setup& setup)
{
  const u32 match = Global(g, GG_MODE_MELEE);
  if (!match)
    return;
  g.Write(match + MATCH_INIT, setup.init_block, sizeof(setup.init_block));
  for (u32 i = 0; i < 4; ++i)
  {
    const omc_bpp0_port& port = setup.ports[i];
    const u32 p = match + MATCH_PLAYERS + i * PLAYER_SIZE;
    g.Set8(p + 0x00, port.character);
    g.Set8(p + 0x01, port.state);
    g.Set8(p + 0x04, port.stocks);
    g.Set8(p + 0x05, port.costume);
    if (Plays(port))
      g.Set8(p + 0x06, CostumePlace(g, port.character, port.costume));
    if (port.team != 0xFF)
      g.Set8(p + 0x0B, port.team);
    if (Plays(port))
      g.Set8(p + 0x07, static_cast<u8>(i + 1));
    if (setup.set_rule[5] == 2)
      g.Set16(p + 0x26, setup.handicap[i]);
  }
  const u8 hazards = g.U8(match + MATCH_HAZARDS);
  g.Set8(match + MATCH_HAZARDS,
         static_cast<u8>((hazards & ~HAZARDS_OFF) | (setup.hazards_off ? HAZARDS_OFF : 0)));
  g.Write(match + MATCH_ITEM_SWITCH, setup.item_switch, sizeof(setup.item_switch));
  PinSubstage(g, setup, false);
  WriteCodeMenu(g, setup);
  // A screen KO places the fighter from the camera, framed with the screen setting: 16:9 always.
  if (const u32 record = Global(g, GG_RECORD))
  {
    const u32 screen = record + RECORD_MENU + RECORD_SCREEN;
    g.Set8(screen, static_cast<u8>((g.U8(screen) & ~SCREEN_BITS) | SCREEN_WIDE));
  }
  g.Write(PAD_CONFIG, setup.pad_layout, sizeof(setup.pad_layout));
  if (std::popcount(PlayedPorts(setup)) > 2)
    g.Write(PAD_CONFIG + 0xb5, setup.player_pad, sizeof(setup.player_pad));
  SeedMatch(g, setup);
  g.Set32(OBJECT_SERIAL_COUNTER, SERIAL_COUNTER_START);
}

std::string SceneName(const Guest& g, u32 which)
{
  const auto manager = P(g, SCENE_MANAGER_PTR);
  const auto scene = manager ? P(g, *manager + which) : std::nullopt;
  const auto name = scene ? P(g, *scene) : std::nullopt;
  return name ? g.Str(*name, 32) : std::string();
}

std::optional<u32> CurrentScene(const Guest& g, std::string_view name)
{
  if (SceneName(g, 4) != name)
    return std::nullopt;
  const auto manager = P(g, SCENE_MANAGER_PTR);
  return manager ? P(g, *manager + 4) : std::nullopt;
}

bool InMatchScene(const Guest& g)
{
  return SceneName(g, 4) == "scMelee";
}

bool MatchScenePending(const Guest& g)
{
  return SceneName(g, 8) == "scMelee";
}

u32 GameFrame(const Guest& g)
{
  return g.U32(GAME_FRAME + 4);
}

std::optional<u32> MatchInfo(const Guest& g)
{
  const auto scene = CurrentScene(g, "scMelee");
  const auto info = scene ? P(g, *scene + SCENE_OPERATOR_INFO) : std::nullopt;
  const auto name = info ? P(g, *info) : std::nullopt;
  return name && g.Str(*name, 32) == "StOperatorInfoMelee" ? info : std::nullopt;
}

bool QuitRequested(const Guest& g)
{
  const auto info = MatchInfo(g);
  return info && (g.U8(*info + INFO_FLAGS) & INFO_QUIT) != 0;
}

bool InFight(const Guest& g)
{
  return MatchInfo(g).has_value();
}

// After Brawl Online's core (GPL-2.0-or-later, commit 051ceb8d), as is SceneShowsGameSet.
bool SuddenDeathFollows(const Guest& g)
{
  constexpr u32 SCENE_RULE = 0x54, RULE_MODE = 0x44, RULE_RESULT = 0xCC;
  const auto scene = CurrentScene(g, "scMelee");
  const auto rule = scene ? P(g, *scene + SCENE_RULE) : std::nullopt;
  const auto mode = rule ? P(g, *rule + RULE_MODE) : std::nullopt;
  const auto result = rule ? P(g, *rule + RULE_RESULT) : std::nullopt;
  if (!mode || !result)
    return false;
  const u32 kind = g.U8(*mode + 8) >> 2 & 0x3F;
  constexpr std::array<u32, 6> KINDS{0x00, 0x01, 0x0E, 0x17, 0x18, 0x1C};
  if (std::find(KINDS.begin(), KINDS.end(), kind) == KINDS.end() || g.U8(*mode + 0x14) != 0)
    return false;
  const bool teams = g.U8(*result + 2) != 0;
  return g.U8(*result + (teams ? 0x10 : 0xF)) > 1;
}

bool SceneShowsGameSet(const Guest& g)
{
  const auto scene = CurrentScene(g, "scMelee");
  return scene && (g.U8(*scene + 0xD8) & 0x80) != 0;
}

bool StartNeedsHold(const Guest& g)
{
  constexpr u32 HOLD_TO_PAUSE = 2, PAUSE_STATUS = 0x805A00D0;
  if (g.U32(PAUSE_RULE) != HOLD_TO_PAUSE)
    return false;
  const auto manager = P(g, PAUSE_STATUS);
  const auto status = manager ? P(g, *manager + 0x18) : std::nullopt;
  return !status || g.U32(*status + 0x3C) != 1;
}

void RequestQuit(const Guest& g)
{
  if (const auto info = MatchInfo(g))
    g.Set8(*info + INFO_FLAGS, static_cast<u8>(g.U8(*info + INFO_FLAGS) | INFO_QUIT | INFO_STOP));
}

// The match simulation's first loop top: the barrier.
bool AtBarrier(const Guest& g)
{
  return GameFrame(g) == 1 && g.U32(GAME_FRAME + 0x14) > 1;
}

// This game's own match at the barrier, its start values and task order included.
bool ReadSetup(const Guest& g, omc_bpp0_setup* setup)
{
  bool ok = omc_bpp0_setup_from_ram(setup, Guest::ReadFn, Ctx(g)) == 0 &&
            omc_bpp0_start_from_ram(setup, Guest::ReadFn, Ctx(g)) == 0;
  const auto add = [&](const std::string& name, u32 value) {
    ok &= omc_bpp0_add_value(setup->start, &setup->n_start, name.c_str(), value) == 0;
  };
  add("stage_buttons", g.U16(STAGE_BUTTONS));
  for (u32 i = 0; i < 4; ++i)
    add("alt_costume." + std::to_string(i), g.U32(ALT_COSTUMES + i * PLAYER_SIZE));
  const auto scheduler = P(g, TASK_SCHEDULER_PTR);
  if (!scheduler)
    return false;
  const auto lists = ReadTaskLists(g, *scheduler);
  for (size_t list = 0; list < lists.size(); ++list)
  {
    std::map<std::string_view, u32> seen;
    for (size_t place = 0; place < lists[list].size(); ++place)
    {
      const std::string& name = lists[list][place].second;
      const u32 nth = ++seen[name];
      add("task_order." + std::to_string(list) + "." + name +
              (nth > 1 ? "#" + std::to_string(nth) : std::string()),
          static_cast<u32>(place));
    }
  }
  return ok;
}

// The start normalizer. Returns what could not be applied, empty when everything was; menu-only tasks
// one side lacks go to *skipped.
std::string WriteBarrier(const Guest& g, const omc_bpp0_setup& setup, std::string* skipped)
{
  std::string refused;
  if (omc_bpp0_start_to_ram(&setup, Guest::ReadFn, Guest::WriteFn, Ctx(g)) != 0)
    refused += "start values; ";
  if (TaskOrder tasks = TaskOrderOf(setup); !tasks.empty())
    refused += WriteTaskOrder(g, std::move(tasks), skipped);
  return refused;
}

// Each player's record into their GameCube pad, or their Wii Remote pad for a Wii controller; the
// other of the two reads as unplugged.
void WritePads(const Guest& g, const Pads& pads)
{
  for (u32 port = 0; port < 4; ++port)
  {
    const Pad& record = pads[port];
    const bool wii = record[PAD_TYPE] >= 1 && record[PAD_TYPE] <= 3 && !record[0x3C] &&
                     !record[0x3D] && !record[0x3E];
    std::array<u8, PAD_STRIDE> none{};
    none[PAD_ERROR] = 0xFF;
    none[PAD_TYPE] = wii ? 0 : 2;
    const u32 gc = PAD_STATUS + port * PAD_STRIDE;
    const u32 remote = PAD_STATUS + (WII_PADS + port) * PAD_STRIDE;
    g.Write(wii ? remote : gc, record.data(), PAD_STRIDE);
    g.Write(wii ? gc : remote, none.data(), PAD_STRIDE);
  }
}

// Brawl's quit table at 0x80408C28, indexed by the row's own gfPadType, as Brawl Online and Orca
// do. The wire cleaner zeroes that type, so every player in a shared match uses L+R+A+Start.
bool HoldsQuit(const Pad& pad)
{
  constexpr u32 quit_masks[] = {0x1160, 0x1160, 0x1340, 0x11210};
  const u32 mask = quit_masks[pad[PAD_TYPE] < 4 ? pad[PAD_TYPE] : 0];
  const u32 held = u32{pad[1]} << 16 | u32{pad[2]} << 8 | pad[3];
  return (held & mask) == mask;
}

// Brawl Online's clientPause, before Brawl copies the agreed slots into gfPadSystem.
// Keep the driver row intact. The pad thread and loop top both rewrite these copies.
void NoPause(const Guest& g, Pads& pads, bool quit)
{
  g.Set32(PAUSE_RULE, 0);
  for (u32 i = 0; i < 4; ++i)
    g.Set32(HOLD_TIMERS + 8 * i, START_HOLD);

  if (const auto info = quit ? MatchInfo(g) : std::nullopt)
  {
    const u8 flags = g.U8(*info + INFO_FLAGS);
    if (!(flags & (INFO_QUIT | INFO_STOP)))
      g.Set8(*info + INFO_FLAGS, flags | INFO_QUIT);  // stop only after confirmation
  }

  // Start/Plus is bit 12 in each of six big-endian words. Clear the cached
  // arrays too, including sys pads, without rewriting unrelated guest state.
  constexpr u8 start = PAD_BUTTON_START >> 8;
  for (auto& pad : pads)
    for (u32 byte = 2; byte < 24; byte += 4)
      pad[byte] &= ~start;
  if (const auto system = P(g, PAD_SYSTEM_PTR))
  {
    std::array<u8, 0x900> cached;
    if (g.Read(*system + 0x44, cached.data(), static_cast<u32>(cached.size())))
      for (u32 off = 0; off < cached.size(); off += PAD_STRIDE)
        for (u32 byte = 2; byte < 24; byte += 4)
          if (cached[off + byte] & start)
            g.Set8(*system + 0x44 + off + byte, cached[off + byte] & ~start);
  }
}

// Without this bit the game fills its pads from the slots WritePads wrote, not the pad thread's queue.
void StopPadQueue(const Guest& g)
{
  if (const auto pads = P(g, PAD_SYSTEM_PTR))
    g.Set8(*pads + 0x34, static_cast<u8>(g.U8(*pads + 0x34) & ~0x08));
}

// ---- this player's controller (Orca LocalPad.cpp) ----

Pad GamePad(const PadState& status, std::span<const u8, 12> layout)
{
  constexpr u16 STANDARD_BUTTONS = 0x1F7F;
  constexpr u8 LIGHT_PRESS = 45, SHIELD = 3;
  Pad pad{};
  if (!status.connected)
  {
    pad[0x38] = 0xFF;
    return pad;
  }
  const u16 buttons = status.button & STANDARD_BUTTONS;
  pad[2] = static_cast<u8>(buttons >> 8);
  pad[3] = static_cast<u8>(buttons);
  pad[0x30] = static_cast<u8>(status.stick_x - 128);
  pad[0x31] = static_cast<u8>(status.stick_y - 128);
  pad[0x32] = static_cast<u8>(status.substick_x - 128);
  pad[0x33] = static_cast<u8>(status.substick_y - 128);
  pad[0x34] = status.trigger_l;
  pad[0x35] = status.trigger_r;
  // Project+: a light press of a trigger that is not shield is a press of its button.
  if (layout[0] != SHIELD && pad[0x34] >= LIGHT_PRESS)
    pad[3] |= PAD_TRIGGER_L;
  if (layout[1] != SHIELD && pad[0x35] >= LIGHT_PRESS)
    pad[3] |= PAD_TRIGGER_R;
  pad[6] = pad[2];
  pad[7] = pad[3];
  return pad;
}

// ---- load waits (Orca LoadWait.cpp) ----

constexpr u32 FILE_IO_MANAGER_PTR = 0x8059FFF4;
constexpr u32 FILE_IO_UPDATE = 0x80022F84;
constexpr u32 VI_WAIT_FOR_RETRACE = 0x801E892C;
constexpr u32 SOUND_SYSTEM_PTR = 0x805A01D0, SOUND_LOADER = 0xB98;
constexpr u32 MAX_RETRACES = 600;
constexpr size_t SAVES = 33;  // max_prediction (at most 32) + 1

// Sudden death starts the music again and rebuilds the stage once the stream is prepared.
bool PreparingStream(const Guest& g)
{
  constexpr u32 STREAMS = 0x18C + 0x60 + 0x8, STREAM_LINK = 0xB8;
  constexpr u32 STREAM_FLAGS = 0x190, STREAM_FAILED = 0x194;
  const auto sound = P(g, SOUND_SYSTEM_PTR);
  if (!sound)
    return false;
  const u32 end = *sound + STREAMS;
  auto node = P(g, end);
  for (u32 i = 0; i < 16 && node && *node != end; ++i, node = P(g, *node))
  {
    const u32 stream = *node - STREAM_LINK;
    const u32 flags = g.U32(stream + STREAM_FLAGS);
    if ((flags >> 24) != 0 && (flags >> 16 & 0xFF) != 0 && (flags & 0xFF) == 0 &&
        g.U8(stream + STREAM_FAILED) == 0)
    {
      return true;
    }
  }
  return false;
}
// ---- proof rows (Orca Replay.cpp) ----
//
// A fighter's memory, as Brawl Online's replays record it every frame (FTSP): each chain step but the
// last adds and reads a pointer, the last only adds; zeros where one does not resolve.
struct ProofBlock
{
  const char* name;
  bool from_fighter;
  std::array<int32_t, 6> chain;  // -1 ends it
  u16 size;
};
constexpr int32_t CHAIN_END = -1;
constexpr ProofBlock ProofModule(const char* name, int32_t index, u16 size)
{
  return {name, true, {0x60, 0xD8, 4 * index, 0, CHAIN_END, CHAIN_END}, size};
}
constexpr std::array PROOF_BLOCKS{
    ProofBlock{"entry", false, {0, CHAIN_END, CHAIN_END, CHAIN_END, CHAIN_END, CHAIN_END}, 0x80},
    ProofBlock{"owner", false, {0x28, 0, 0, CHAIN_END, CHAIN_END, CHAIN_END}, 0x100},
    ProofBlock{"fighter", true, {0, CHAIN_END, CHAIN_END, CHAIN_END, CHAIN_END, CHAIN_END}, 0x180},
    ProofModule("motion", 2, 0x170),
    ProofModule("posture", 3, 0x78),
    ProofModule("ground", 4, 0x58),
    ProofModule("situation", 5, 0x3C),
    ProofModule("collisionAttack", 7, 0xA0),
    ProofModule("collisionHit", 8, 0x80),
    ProofModule("collisionShield", 9, 0x54),
    ProofModule("damage", 14, 0xAC),
    ProofModule("stop", 17, 0x24),
    ProofModule("controller", 23, 0x14),
    ProofModule("workManage", 25, 0x30),
    ProofModule("status", 28, 0xA4),
    ProofModule("kinetic", 31, 0x20),
    ProofBlock{"lCancel", true, {0x60, 0xD8, 100, 0x20, 0x14, 0xA8}, 8},
};

// Orca Replay.cpp AppendFighter: the blocks of the fighter playing `port`, appended to `row`.
void AppendFighter(const Guest& g, u32 port, std::vector<u8>& row)
{
  const auto entries = P(g, 0x80624780);
  const u32 count = std::min<u32>(g.U32(0x80624784), 16);
  std::optional<u32> entry;
  for (u32 k = 0; entries && k < count && !entry; ++k)
  {
    const u32 e = *entries + k * 0x244;
    if (g.U32(e + 0x58) == port && P(g, e + 0x28))
      entry = e;
  }
  const auto fighter = entry ? P(g, *entry + 0x34 + 8 * (g.U8(*entry + 0x0A) & 3)) : std::nullopt;
  for (const ProofBlock& block : PROOF_BLOCKS)
  {
    const size_t at = row.size();
    row.resize(at + block.size);
    std::optional<u32> a = block.from_fighter ? fighter : entry;
    size_t i = 0;
    for (; a && i + 1 < block.chain.size() && block.chain[i + 1] != CHAIN_END; ++i)
      a = P(g, *a + static_cast<u32>(block.chain[i]));
    if (a)
      g.Read(*a + static_cast<u32>(block.chain[i]), row.data() + at, block.size);
  }
}

// ---- the select screens (Orca BrawlMatch ReadSelectPanel, SecondSeat, SelectExit, Policy/Queue) ----

constexpr u16 PAD_BUTTON_A = 0x0100, PAD_BUTTON_B = 0x0200, PAD_BUTTON_X = 0x0400;
constexpr u8 STICK_CENTER = 0x80;

// A pad as a controller plugged in and let go gives it (GCPadStatus's defaults).
PadState NeutralPad()
{
  PadState pad;
  pad.connected = true;
  return pad;
}

// The character select's id for no character and for Random (Selch_SelectNone, Selch_Random). The
// game resolves Random from its own emulated RNG, and X does not change its colour.
constexpr u32 NO_CHARACTER = 0x28, RANDOM_CHARACTER = 0x29;
// What a hand is over: 7 the grid, holding the token (A places it). Orca Policy/CssRules.h.
constexpr u32 CSS_HAND_GRID_HOLDING = 7;

// Port `port`'s panel on the character select (muSelCharPlayerArea). Not readable elsewhere.
struct SelectPanel
{
  bool readable = false;
  u32 kind = 0;                 // 0 nobody, 1 a human, 2 a CPU
  u32 character = NO_CHARACTER;  // the square under the hand while it holds the token, else the token's
  u32 costume = 0;              // its place in the character's list
  bool in_hand = false;         // the token is in the hand
  bool flying = false;          // the token is flying to the hand
  bool hand = false;            // the hand could be read
  u32 hand_target = 0;          // what the hand is over: 7 the grid, holding the token
  float hand_x = 0, hand_y = 0;
};

SelectPanel ReadSelectPanel(const Guest& g, u32 port)
{
  // muSelCharTask and its players' areas (BrawlHeaders' muSelCharPlayerArea), and an area's hand.
  constexpr u32 SCENE_TASK = 0x400, TASK_AREAS = 0x44;
  constexpr u32 AREA_HAND = 0x1A8, AREA_KIND = 0x1B4, AREA_CHARACTER = 0x1B8, AREA_COSTUME = 0x1BC;
  constexpr u32 AREA_IN_HAND = 0x1F8, AREA_FLYING = 0x1F9;
  constexpr u32 HAND_TARGET = 0x80, HAND_X = 0x90, HAND_Y = 0x94;
  SelectPanel panel;
  const auto scene = CurrentScene(g, "scSelctCharacter");
  const auto task = scene ? P(g, *scene + SCENE_TASK) : std::nullopt;
  const auto area = task && port < 4 ? P(g, *task + TASK_AREAS + 4 * port) : std::nullopt;
  if (!area)
    return panel;
  panel.readable = true;
  panel.kind = g.U32(*area + AREA_KIND);
  panel.character = g.U32(*area + AREA_CHARACTER);
  panel.costume = g.U32(*area + AREA_COSTUME);
  panel.in_hand = g.U8(*area + AREA_IN_HAND) != 0;
  panel.flying = g.U8(*area + AREA_FLYING) != 0;
  if (const auto hand = P(g, *area + AREA_HAND))
  {
    panel.hand = true;
    panel.hand_target = g.U32(*hand + HAND_TARGET);
    panel.hand_x = std::bit_cast<float>(g.U32(*hand + HAND_X));
    panel.hand_y = std::bit_cast<float>(g.U32(*hand + HAND_Y));
  }
  return panel;
}

// The select's square for `character`, from Project+'s character select slots.
std::optional<u32> CharacterSlot(const Guest& g, u8 character)
{
  constexpr u32 SLOTS = 0x80585B00, SLOT_SIZE = 0x10, NUM_SLOTS = 0x39;
  for (u32 slot = 0; slot < NUM_SLOTS; ++slot)
  {
    if (g.U8(SLOTS + slot * SLOT_SIZE) == character)
      return slot;
  }
  return std::nullopt;
}

// The fighter on the select's square `slot`, or none (Random, an empty square).
std::optional<u8> SlotCharacter(const Guest& g, u32 slot)
{
  constexpr u32 SLOTS = 0x80585B00, SLOT_SIZE = 0x10, NUM_SLOTS = 0x39;
  if (slot >= NUM_SLOTS)
    return std::nullopt;
  const u8 character = g.U8(SLOTS + slot * SLOT_SIZE);
  return ValidCharacter(character) ? std::optional<u8>(character) : std::nullopt;
}

// ---- steering a hand on the select (Orca Policy/Queue: fixed point, SteerToward, HandStill,
// StepOwnPick, PickPlaces) ----
//
// Integer only: host floating point differs between compilers (ARM64 clang fuses a multiply-add that
// x86-64 MSVC does not). Positions are in FIXED_ONEs, 1/65536 of a unit.
constexpr int FIXED_BITS = 16;
constexpr s64 FIXED_ONE = s64{1} << FIXED_BITS;
// Positions this far out are invalid (the character select spans about -30..30, -20..20).
constexpr s64 FIXED_LIMIT = s64{4096} << FIXED_BITS;
// Give up steering after this long; the select is then left as it is.
constexpr int STEER_LIMIT_FRAMES = 10 * 60;
// Keep the stick centred this long first: the game calibrates a newly plugged pad's stick centre
// from its first reading.
constexpr int STEER_SETTLE_FRAMES = 20;
// Give up turning the costume (X) after this long; the pick stands in any colour.
constexpr int COSTUME_LIMIT_FRAMES = 3 * 60;

// A float in FIXED_ONEs, truncated toward zero, decoded from its bits with no float instructions.
// nullopt for NaN, infinity, or a magnitude of FIXED_LIMIT or more.
std::optional<s64> ToFixed(float value)
{
  const u32 bits = std::bit_cast<u32>(value);
  const u32 exponent = (bits >> 23) & 0xFF;
  if (exponent == 0xFF)
    return std::nullopt;  // an infinity or a NaN
  if (exponent == 0)
    return 0;  // zero or a denormal (far below one FIXED_ONE)
  // value = mantissa * 2^(exponent - 150), so value * 2^FIXED_BITS = mantissa * 2^shift.
  const u64 mantissa = (bits & 0x7FFFFF) | 0x800000;
  const int shift = static_cast<int>(exponent) - 150 + FIXED_BITS;
  u64 magnitude;
  if (shift >= 0)
  {
    if (shift > 16)
      return std::nullopt;  // 2^40 and more: far past FIXED_LIMIT
    magnitude = mantissa << shift;
  }
  else
  {
    magnitude = shift <= -24 ? 0 : mantissa >> -shift;  // truncated toward zero
  }
  if (magnitude >= static_cast<u64>(FIXED_LIMIT))
    return std::nullopt;
  const s64 v = static_cast<s64>(magnitude);
  return (bits >> 31) ? -v : v;
}

// floor(sqrt(n)), exactly.
u64 IntSqrt(u64 n)
{
  // Digit by digit, two bits at a time.
  u64 root = 0;
  u64 bit = u64{1} << 62;
  while (bit > n)
    bit >>= 2;
  while (bit != 0)
  {
    if (n >= root + bit)
    {
      n -= root + bit;
      root = (root >> 1) + bit;
    }
    else
    {
      root >>= 1;
    }
    bit >>= 2;
  }
  return root;
}

// The stick to move a hand from (x, y) to (tx, ty): full tilt when far, gentler when near, centred
// when close enough or on an invalid position.
std::pair<u8, u8> SteerToward(float x, float y, float tx, float ty)
{
  constexpr std::pair<u8, u8> centred{STICK_CENTER, STICK_CENTER};
  const std::optional<s64> fx = ToFixed(x), fy = ToFixed(y), ftx = ToFixed(tx), fty = ToFixed(ty);
  if (!fx || !fy || !ftx || !fty)
    return centred;
  // In FIXED_ONEs: |dx|, |dy| < 2^29, so dx * dx + dy * dy < 2^59.
  const s64 dx = *ftx - *fx, dy = *fty - *fy;
  const s64 d = static_cast<s64>(IntSqrt(static_cast<u64>(dx * dx) + static_cast<u64>(dy * dy)));
  if (d * 10 < FIXED_ONE)  // within 0.1
    return centred;
  // Full tilt from 3 units out, slower nearer. The larger component is at least 30, just past the
  // game's dead zone (about 0.06 units a frame), so the hand always closes in. Divisions truncate
  // toward zero.
  const s64 mag = std::clamp(100 * d / 3, 30 * FIXED_ONE, 100 * FIXED_ONE);
  s64 cx = dx * mag / d, cy = dy * mag / d;
  const s64 larger = std::max(cx < 0 ? -cx : cx, cy < 0 ? -cy : cy);
  if (larger > 0 && larger < 30 * FIXED_ONE)
  {
    cx = cx * (30 * FIXED_ONE) / larger;
    cy = cy * (30 * FIXED_ONE) / larger;
  }
  // Round centre + c half up, matching lround for positive values (the shift is a floor).
  const auto axis = [](s64 c) {
    const s64 v = (s64{STICK_CENTER} * FIXED_ONE + c + FIXED_ONE / 2) >> FIXED_BITS;
    return static_cast<u8>(std::clamp<s64>(v, 1, 255));
  };
  return {axis(cx), axis(cy)};
}

// Whether a hand has nearly stopped: under 0.05 a frame on both axes (Brawl's hand creeps about 0.03
// a frame after the stick is released).
bool HandStill(float x, float y, float prev_x, float prev_y)
{
  const std::optional<s64> fx = ToFixed(x), fy = ToFixed(y), px = ToFixed(prev_x),
                           py = ToFixed(prev_y);
  if (!fx || !fy || !px || !py)
    return false;
  // |d| < 0.05, written as 20 * |d| < 1.
  const auto under = [](s64 d) { return 20 * (d < 0 ? -d : d) < FIXED_ONE; };
  return under(*fx - *px) && under(*fy - *py);
}

// A panel as the steering sees it (Orca Queue::CssPort).
struct CssPort
{
  bool readable = false;
  bool human = false;
  int character = static_cast<int>(NO_CHARACTER);  // under the hand while holding the token, else the token's
  bool placed = false;                             // the token is down on a character
  int costume = 0;
  u32 hand_target = 0;
  float hand_x = 0, hand_y = 0;
};

CssPort CssPortOf(const SelectPanel& panel)
{
  CssPort port;
  port.readable = panel.readable;
  port.human = panel.kind == 1;
  port.character = static_cast<int>(panel.character);
  port.costume = static_cast<int>(panel.costume);
  port.placed = port.human && panel.character != NO_CHARACTER && !panel.in_hand && !panel.flying;
  if (panel.hand)
  {
    port.hand_target = panel.hand_target;
    port.hand_x = panel.hand_x;
    port.hand_y = panel.hand_y;
  }
  return port;
}

// A pick to steer to: the select's id, the costume's place in its list, and where its square is.
struct SteerPick
{
  int character = -1;
  int costume = 0;
  float x = 0, y = 0;
  bool HasPick() const { return character >= 0 && character != static_cast<int>(NO_CHARACTER); }
};

struct OwnSteer
{
  int frames = 0;  // frames steered so far
  // The frame count when the token first lay on the pick in the wrong colour (-1: not yet).
  int costume_from = -1;
  bool has_prev = false;
  float prev_x = 0, prev_y = 0;
};

struct OwnStep
{
  bool done = false;
  u8 stick_x = STICK_CENTER, stick_y = STICK_CENTER;
  u16 buttons = 0;
};

// One frame of steering a panel onto `pick`: the hand to the square, A once it is still over it, B if
// the token landed on another, X until the costume matches. Done once the token is down on the pick
// in its colour, after STEER_LIMIT_FRAMES, after COSTUME_LIMIT_FRAMES of turning the colour, or at
// once with no pick.
OwnStep StepOwnPick(const CssPort& port, const SteerPick& pick, OwnSteer* st)
{
  OwnStep out;
  const int t = st->frames++;
  const float prev_x = st->has_prev ? st->prev_x : port.hand_x;
  const float prev_y = st->has_prev ? st->prev_y : port.hand_y;
  st->has_prev = true;
  st->prev_x = port.hand_x;
  st->prev_y = port.hand_y;
  if (!pick.HasPick() || t >= STEER_LIMIT_FRAMES)
  {
    out.done = true;
    return out;
  }
  // Press every fourth frame, released between.
  const bool edge = (t & 3) == 0;
  // The select's first frames: the hand may still be coming in.
  if (t < STEER_SETTLE_FRAMES)
    return out;
  if (port.placed)
  {
    if (port.character != pick.character)
    {
      st->costume_from = -1;
      out.buttons = edge ? PAD_BUTTON_B : 0;
      return out;
    }
    if (port.costume == pick.costume || pick.character == static_cast<int>(RANDOM_CHARACTER))
    {
      out.done = true;
      return out;
    }
    if (st->costume_from < 0)
      st->costume_from = t;
    if (t - st->costume_from >= COSTUME_LIMIT_FRAMES)
    {
      out.done = true;
      return out;
    }
    out.buttons = edge ? PAD_BUTTON_X : 0;
    return out;
  }
  if (port.hand_target == CSS_HAND_GRID_HOLDING && port.character == pick.character)
  {
    // Over the pick: A once the hand has nearly stopped (the character read lags the hand).
    out.buttons = edge && HandStill(port.hand_x, port.hand_y, prev_x, prev_y) ? PAD_BUTTON_A : 0;
    return out;
  }
  const auto [x, y] = SteerToward(port.hand_x, port.hand_y, pick.x, pick.y);
  out.stick_x = x;
  out.stick_y = y;
  return out;
}

// Where a pick's square is, learned from the hands: while a hand holds its token over a character,
// the first and last places it was seen there; when that token goes down on the same character, their
// midpoint is that character's place. Kept per character, from either panel (every select has the
// same grid).
class PickPlaces
{
public:
  void Frame(int port, const CssPort& css)
  {
    if (port < 0 || port >= 4)
      return;
    Hover& hover = hover_[port];
    if (!css.placed && css.hand_target == CSS_HAND_GRID_HOLDING &&
        css.character != static_cast<int>(NO_CHARACTER))
    {
      if (hover.character != css.character)
      {
        hover.character = css.character;
        hover.first_x = css.hand_x;
        hover.first_y = css.hand_y;
      }
      hover.last_x = css.hand_x;
      hover.last_y = css.hand_y;
    }
    if (css.placed && !was_placed_[port] && hover.character == css.character)
    {
      places_[css.character] = {(hover.first_x + hover.last_x) / 2,
                                (hover.first_y + hover.last_y) / 2};
    }
    was_placed_[port] = css.placed;
  }
  std::optional<std::pair<float, float>> Find(int character) const
  {
    const auto it = places_.find(character);
    if (it == places_.end())
      return std::nullopt;
    return it->second;
  }

private:
  struct Hover
  {
    int character = -1;
    float first_x = 0, first_y = 0, last_x = 0, last_y = 0;
  };
  std::array<Hover, 4> hover_{};
  std::array<bool, 4> was_placed_{};
  std::map<int, std::pair<float, float>> places_;
};

// ---- the second seat (Orca SecondSeat) ----
//
// The character select starts a match only for two players, and the other one is on another machine.
// While one is connected, the opposite port joins and shows the other player's pick as it comes: the
// hand goes to that character's square holding the token, so the panel previews their fighter. Once
// this player's own token is down it puts the token down there and turns its costume, as a player's
// own controller would. Only this machine's menus see it. The match is still set up from the picks
// both sides send as the select ends, which replace whatever the second seat shows.
//
// With no pick from the other player, the stand-in: once this player's own token is down, the second
// seat puts its token down where its hand is. A pick that comes later still replaces it. The results
// wait for the second seat too.
class SecondSeat
{
public:
  // The stand-in waits this long after this player's token is down, for a pick to come.
  static constexpr u32 STAND_IN_AFTER = 90;

  // The other player's pick in the select's own terms: their character's square, the costume's place
  // in its list, and where the square is.
  struct Target
  {
    u32 slot = NO_CHARACTER;
    u32 costume = 0;
    float x = 0, y = 0;
    bool operator==(const Target&) const = default;
  };

  // Once a frame outside a match: the second seat's pad, or none. `played`: the last match was against
  // them. `theirs`: the other player's last pick.
  std::optional<PadState> Frame(const Guest& g, u8 own_port, u8 other_port, bool connected, bool played,
                                const std::optional<Picks>& theirs);

private:
  struct State
  {
    u32 frames = 0;                // on this select
    u32 own_down = 0;              // frames this player's token has been down
    std::optional<Target> target;  // the pick being shown
    bool steering = false;
    OwnSteer steer;
  };

  static bool Down(const SelectPanel& panel)
  {
    return panel.kind == 1 && panel.character != NO_CHARACTER && !panel.in_hand && !panel.flying;
  }
  static PadState Step(const SelectPanel& seat, bool own_down, const std::optional<Target>& target,
                       State* s);
  std::optional<std::pair<float, float>> SquarePlace(u32 slot) const;

  u32 frames_ = 0;  // on the results
  State state_;
  PickPlaces places_;
};

// A press every half second; up the screen and back down until the hand is on a fighter.
constexpr u32 SEAT_PRESS_EVERY = 30, SEAT_PRESS_FOR = 3, SEAT_TURN_EVERY = 60;

PadState SecondSeat::Step(const SelectPanel& seat, bool own_down,
                          const std::optional<Target>& target, State* s)
{
  PadState pad = NeutralPad();
  const u32 t = s->frames++;
  const bool press = t % SEAT_PRESS_EVERY < SEAT_PRESS_FOR;
  s->own_down = own_down ? s->own_down + 1 : 0;
  if (seat.kind == 0)
  {
    // Joins.
    if (press)
      pad.button |= PAD_BUTTON_A;
    return pad;
  }
  if (target != s->target)
  {
    s->target = target;
    s->steer = {};
    s->steering = target.has_value();
  }
  if (s->steering)
  {
    // Until this player's own token is down, their pick is only previewed: the token stays in the
    // hand over it, so neither side waits on the other.
    if (!own_down && seat.in_hand && !seat.flying && seat.character == target->slot)
      return pad;
    SteerPick pick;
    pick.character = static_cast<int>(target->slot);
    pick.costume = static_cast<int>(target->costume);
    pick.x = target->x;
    pick.y = target->y;
    const OwnStep step = StepOwnPick(CssPortOf(seat), pick, &s->steer);
    if (!step.done)
    {
      pad.button = own_down ? step.buttons : static_cast<u16>(step.buttons & ~PAD_BUTTON_A);
      pad.stick_x = step.stick_x;
      pad.stick_y = step.stick_y;
      return pad;
    }
    s->steering = false;
  }
  // Shown, or as near as it got. A token left in the hand still has to go down.
  if (Down(seat) || (!target && s->own_down < STAND_IN_AFTER))
    return pad;
  // The stand-in: wherever the hand is.
  if (seat.in_hand && seat.character != NO_CHARACTER)
  {
    if (press)
      pad.button |= PAD_BUTTON_A;
  }
  else if (seat.in_hand && !seat.flying)
  {
    pad.stick_y = t / SEAT_TURN_EVERY % 2 == 0 ? 0xFF : 0;
  }
  return pad;
}

// Where a square is on Project+ 3.2.1's grid (hand coordinates), from the game's own hands where one
// was seen over it, else from a table measured once: both hands swept over the grid holding their
// tokens (5 rows, 9 and 8 squares; Random's, in the bottom row's middle, is never steered to).
std::optional<std::pair<float, float>> SecondSeat::SquarePlace(u32 slot) const
{
  struct Square
  {
    u32 slot;
    float x, y;
  };
  static constexpr std::array<Square, 42> SQUARES{{
      {0x00, -25.0f, 12.5f}, {0x01, 13.0f, 12.5f},  {0x02, -2.5f, 9.5f},   {0x03, 19.5f, 6.5f},
      {0x04, 25.5f, 6.5f},   {0x05, 0.5f, 12.5f},   {0x06, -9.0f, 3.5f},   {0x07, -22.0f, 9.5f},
      {0x08, -25.0f, 6.5f},  {0x09, -18.5f, 12.5f}, {0x0a, 25.5f, 12.5f},  {0x0b, -22.0f, 3.5f},
      {0x0c, 6.5f, 12.5f},   {0x0d, -12.5f, 12.5f}, {0x0e, 10.0f, 9.5f},   {0x0f, 16.5f, 9.5f},
      {0x10, -12.5f, 0.5f},  {0x11, 10.0f, 3.5f},   {0x12, -25.0f, 0.5f},  {0x13, -15.5f, 9.5f},
      {0x14, 22.5f, 9.5f},   {0x15, -6.0f, 12.5f},  {0x16, -2.5f, 3.5f},   {0x17, -6.0f, 0.5f},
      {0x18, 6.5f, 0.5f},    {0x19, -15.5f, 3.5f},  {0x1a, 19.5f, 12.5f},  {0x1f, 3.5f, 3.5f},
      {0x20, 13.0f, 6.5f},   {0x21, 22.5f, 3.5f},   {0x22, -18.5f, 0.5f},  {0x23, -18.5f, 6.5f},
      {0x24, 3.5f, 9.5f},    {0x25, -9.0f, 9.5f},   {0x26, 13.0f, 0.5f},   {0x27, 19.5f, 0.5f},
      {0x2a, 6.5f, 6.5f},    {0x2b, -6.0f, 6.5f},   {0x2c, 0.5f, 6.5f},    {0x2d, 16.5f, 3.5f},
      {0x2e, -12.5f, 6.5f},  {0x30, 25.5f, 0.5f},
  }};
  if (const auto seen = places_.Find(static_cast<int>(slot)))
    return seen;
  for (const Square& square : SQUARES)
  {
    if (square.slot == slot)
      return std::pair{square.x, square.y};
  }
  return std::nullopt;
}

std::optional<PadState> SecondSeat::Frame(const Guest& g, u8 own_port, u8 other_port, bool connected, bool played,
                                          const std::optional<Picks>& theirs)
{
  if (played && CurrentScene(g, "scVsResult"))
  {
    // Ready for the next battle: the results wait for both seats.
    PadState pad = NeutralPad();
    if (++frames_ % SEAT_PRESS_EVERY < SEAT_PRESS_FOR)
      pad.button |= PAD_BUTTON_A;
    return pad;
  }
  const SelectPanel seat = connected ? ReadSelectPanel(g, other_port) : SelectPanel{};
  if (!seat.readable)
  {
    frames_ = 0;
    state_ = {};
    return std::nullopt;
  }
  const SelectPanel own = ReadSelectPanel(g, own_port);
  // Where the squares are, from both hands.
  places_.Frame(own_port, CssPortOf(own));
  places_.Frame(other_port, CssPortOf(seat));

  std::optional<Target> target;
  const auto slot = theirs ? CharacterSlot(g, theirs->character) : std::nullopt;
  const auto place = slot ? SquarePlace(*slot) : std::nullopt;
  if (place)
  {
    target = Target{*slot, CostumePlace(g, theirs->character, theirs->costume), place->first,
                    place->second};
  }
  return Step(seat, Down(own), target, &state_);
}

// ---- the way out of a select that won't start a match (Orca SelectExit) ----
//
// Each player picks on their own screens, so the other player can be gone while this one is still
// picking. Then no match starts: this player is taken back out of the select screens to the main
// menu, as holding B would. The driver reports a leave or a pick timeout.
class SelectExit
{
public:
  // The longest the way out may take; then the controller is the player's again.
  static constexpr u32 LIMIT_FRAMES = 900;

  void Start()
  {
    frames_ = 0;
    buttons_ = 0;
    active_ = true;
  }
  void Stop()
  {
    active_ = false;
    buttons_ = 0;
  }
  // Once a frame.
  void Frame(const Guest& g)
  {
    if (!active_)
      return;
    // The stage select goes back at a press; the character select once B is held, a placed token
    // first going back to the hand at a press. So: taps on one, a long hold with a short let-go on
    // the other.
    constexpr u32 TAP_EVERY = 20, TAP_FOR = 4, HOLD_EVERY = 96, HOLD_FOR = 90;
    const bool characters = CurrentScene(g, "scSelctCharacter").has_value();
    const bool stages = !characters && CurrentScene(g, "scSelStage").has_value();
    if (++frames_ > LIMIT_FRAMES || CurrentScene(g, "muMenuMain"))
      return Stop();
    buttons_ = stages     ? (frames_ % TAP_EVERY < TAP_FOR ? PAD_BUTTON_B : 0) :
               characters ? (frames_ % HOLD_EVERY < HOLD_FOR ? PAD_BUTTON_B : 0) :
                            0;
  }
  // This player's controller while the exit is under way.
  std::optional<PadState> Pad() const
  {
    if (!active_)
      return std::nullopt;
    PadState pad = NeutralPad();
    pad.button = buttons_;
    return pad;
  }

private:
  bool active_ = false;
  u16 buttons_ = 0;
  u32 frames_ = 0;
};

// A replay (omc_drv_replay) has nobody at the select screens: the record holds the match from its
// start, and its setup goes in at the select's exit (MatchSetup). These presses take the game from
// boot to that exit on ports 1 and 2, as the Orca playback harness's menus script does (YG_INPUT
// menus.txt). Which characters and stage they land on doesn't matter: the record's setup replaces
// them.
class ReplayMenus
{
public:
  using MainButton = u16 (*)(u32 frame);

  void Start()
  {
    active_ = true;
    scene_.clear();
    frame_ = 0;
    main_visits_ = 0;
  }
  void Stop() { active_ = false; }
  bool Active() const { return active_; }
  // Once a frame on the way to the match: ports 1 and 2's controllers.
  std::array<std::optional<PadState>, 2> Frame(const Guest& g, MainButton main_button)
  {
    if (!active_)
      return {};
    std::string scene = SceneName(g, 4);
    if (scene != scene_)
    {
      scene_ = std::move(scene);
      frame_ = 0;
      main_visits_ += scene_ == "muMenuMain";
    }
    else
    {
      ++frame_;
    }
    std::array<std::optional<PadState>, 2> pads{NeutralPad(), NeutralPad()};
    const u32 f = frame_;
    const auto press = [&](u32 from, u32 to) { return f >= from && f <= to; };
    const bool first_menu = scene_ == "muMenuMain" && main_visits_ == 1;
    if (first_menu && main_button)
    {
      pads[0]->button = main_button(f);
    }
    else if (scene_ == "scBoot" || first_menu)
    {
      if (f >= 30 && (f - 30) % 40 < 3)
        pads[0]->button = PAD_BUTTON_A;
    }
    else if (scene_ == "scSelctCharacter")
    {
      // Each hand drops its token, steps up onto the grid, takes a character, then Start.
      if (press(60, 63) || press(140, 143))
        pads[0]->button = PAD_BUTTON_A;
      if (press(70, 73) || press(150, 153))
        pads[1]->button = PAD_BUTTON_A;
      if (press(90, 116))
        pads[0]->stick_y = pads[1]->stick_y = 0xFF;
      if (press(200, 203))
        pads[0]->button = PAD_BUTTON_START;
    }
    else if (scene_ == "scSelStage")
    {
      if (press(40, 44))
        pads[0]->stick_y = 0xFF;
      if (press(60, 63))
        pads[0]->button = PAD_BUTTON_A;
    }
    return pads;
  }

private:
  bool active_ = false;
  std::string scene_;
  u32 frame_ = 0, main_visits_ = 0;
};

// The other player, as their game names them, or "The other player".
std::string Them(std::string_view name)
{
  while (!name.empty() && name.front() == ' ')
    name.remove_prefix(1);
  while (!name.empty() && name.back() == ' ')
    name.remove_suffix(1);
  return name.empty() ? "The other player" : std::string(name);
}

// While this side waits for the other player's picks.
std::string WaitingText(std::string_view them)
{
  // "The other player" in the middle of a sentence.
  const std::string who = them == "The other player" ? "the other player" : std::string(them);
  return "Waiting for " + who + " to pick";
}
}  // namespace

class BrawlPPlus : public Profile
{
public:
  BrawlPPlus() : setup_(std::make_unique<omc_bpp0_setup>()) {}

  const char* Name() const override { return OMC_BPP0_PROFILE; }

  bool Plays(const std::string& game_id, const Guest&) const override
  {
    return game_id.rfind("RSBE01", 0) == 0;
  }

  void Configure(omc_drv_config* c) override
  {
    c->profile = OMC_BPP0_PROFILE;
    if (!c->mode)
      c->mode = OMC_BPP0_1V1;
    c->input_schema = OMC_BPP0_INPUT_SCHEMA;
    c->pad_bytes = OMC_BPP0_PAD_BYTES;
    c->first_frame = OMC_BPP0_START_FRAME;
    c->frame_us = FRAME_US;
    c->hash_every = OMC_BPP0_EVERY;
    c->clean = omc_bpp0_clean;
    c->check = omc_bpp0_check;
    c->refusal = omc_bpp0_refusal;
    // A match by code plays the host's own Rules menu when both builds can ("1v1-friends"), else 1v1.
    // A queue ticket plays c->mode.
    c->code_modes = OMC_BPP0_FRIENDS "," OMC_BPP0_1V1;
    // The picks say their seat count (n_ports, byte 2): they travel bare, as the session-API builds send them.
    c->picks_seats_at = 3;
    // Orca: max_prediction 7, delay 1 then from the round trip (the kit's and the driver's).
    // The gameplay fingerprint, as Orca's: the Project+ folder on Dolphin's Wii SD card. It wins over
    // the launcher's OMC_FINGERPRINT, as on Orca; when the card can't be read the driver falls back to
    // that (SelfTest says so). Reading the card takes a few seconds, once per boot.
#if OMC_KIT_CARD
    card_print_ = Card::CardFingerprint(Card::WiiSdImagePath(), "Project+", OMC_BPP0_PROFILE,
                                        omc_bpp0_fp_rules);
    if (card_print_)
      c->fingerprint = card_print_->data();
#endif
  }

  void OfferQueueFeatures(omc_session* session) const override { omc_offer_no_pause(session); }

  void OfferFeatures(omc_session* session) const override { omc_offer_stage_hazards(session); }

  void Connected(const omc_session* session, bool from_queue) override
  {
    stage_hazards_ = omc_stage_hazards(session);
    who_quit_ = Quit::None;
    quit_sent_ = 0;
    // Private Versus can also agree on 1v1. Only a shared queue runs BO's Unranked plugin.
    no_pause_ = false;
    omc_peer_info peer{};
    if (!from_queue || !session || omc_peer(session, &peer))
      return;
    // PPOM ran clientPause in Unranked even before the feature bit existed.
    const std::string_view build = peer.build;
    const bool bo = build.starts_with("BO ") && build.size() > 3 && std::isdigit(u8(build[3]));
    no_pause_ = omc_no_pause(session) || bo;
  }

  // In a shared match Brawl Online's own Unranked plugin turns pausing off, whoever the peer is.
  const char* PauseRule() const override
  {
    return group_count_ ? nullptr : no_pause_ || GameOwnsSetup() ? "1" : "0";
  }

  // The kit applies the rule in a replay, in Brawl Online too: its plugin only runs in its own matches.
  void Recorded(const omc_record& record) override
  {
    const auto is = [&](const char* key, std::string_view want) {
      const char* value = omc_record_get(&record, key);
      return value && value == want;
    };
    int ports = 0;
    no_pause_ = is("no_pause", "1") && is("contract", "omc-0") && is("mode", "1v1") &&
                !omc_record_inputs(&record, nullptr, nullptr, nullptr, &ports, nullptr) && ports == 2;
  }

  bool ConfigureGroup(omc_config_v4& c, omc_callbacks_v4& io) override
  {
    if (!c.mode || !GroupMode(c.roster, c.mode))
      return false;
    c.input_schema = OMC_BPP0_INPUT_SCHEMA;
    c.input_bytes = OMC_BPP0_PAD_BYTES;
    c.picks_schema = "brawl-port-picks-v1";
    c.first_frame = OMC_BPP0_START_FRAME;
    c.hash_every = OMC_BPP0_EVERY;
    c.frame_us = FRAME_US;
    c.shared_picks = 0;
    io.check_pick = CheckGroupPick;
    io.check_setup = CheckGroupSetup;
    io.clean = [](void*, u8, u8* pad, size_t) { omc_bpp0_clean(pad); };
    return true;
  }

  size_t SetupGroup(const omc_roster_v4& roster, const omc_pick_v4* picks, size_t count,
                    u8* out, size_t cap) override
  {
    const auto bytes = GroupSetup(roster, {picks, count}, guest, nullptr);
    if (bytes.empty() || bytes.size() > cap)
      return 0;
    std::copy(bytes.begin(), bytes.end(), out);
    return bytes.size();
  }

  const char* FingerprintRules() const override { return omc_bpp0_fp_rules; }

  std::vector<HookSpec> Hooks() const override
  {
    return {
        {PACING_ELAPSED, false, HOOK_PACING_ELAPSED}, {PACING_STEPS, false, HOOK_PACING_STEPS},
        {PAD_THREAD, false, HOOK_PAD_THREAD},         {STAGE_CREATE, false, HOOK_STAGE_CREATE},
        {STAGE_FILE, false, HOOK_STAGE_FILE},         {VS_SETUP, false, HOOK_MATCH_SETUP},
        {LOOP_TOP, true, HOOK_LOOP_TOP},
    };
  }

  uint32_t BoundaryAddress() const override { return FRAME_END; }

  bool Loaded(const Guest& g) const override { return g.U32(LOOP_BRANCH) == LOOP_BRANCH_WORD; }

  void OnHook(int id, const Guest& g, Cpu& cpu) override
  {
    switch (id)
    {
    case HOOK_LOOP_TOP:
      LoopTop(g, cpu);
      break;
    case HOOK_PACING_ELAPSED:
      if (DrivesPacing())
        cpu.gpr[20] = 1;
      break;
    case HOOK_PACING_STEPS:
      if (DrivesPacing())
      {
        cpu.gpr[20] = 1;
        g.Set32(cpu.gpr[23] + 0xFC, g.U16(cpu.gpr[23] + 0xF8));
      }
      break;
    case HOOK_PAD_THREAD:
      if (DrivesPacing())
        WritePads(g, pads_);
      break;
    case HOOK_STAGE_CREATE:
      if (phase_ == Phase::SetUp)
      {
        WriteMatchStart(g, *setup_);
        phase_ = Phase::Started;
      }
      else if (phase_ == Phase::Started)
      {
        SeedMatch(g, *setup_);
        PinSubstage(g, *setup_, false);
      }
      break;
    case HOOK_STAGE_FILE:
      if (phase_ == Phase::SetUp || phase_ == Phase::Started)
        PinSubstage(g, *setup_, true);
      break;
    case HOOK_MATCH_SETUP:
      cpu.gpr[4] = MatchSetup(g, cpu.gpr[4]);
      break;
    default:
      break;
    }
  }

  // ---- the frame boundary (Orca Match::OnBoundary, Hooks::FrameBoundary) ----

  At Boundary(const Guest& g) override
  {
    // Before the state is saved, re-run frames too.
    if (feeds_gpu_ && DrivesPacing())
      kit->FlushGpu();
    if (phase_ == Phase::Countdown && GameFrame(g) + 1 >= setup_->start_frame)
    {
      // Nobody plays these ports: unplugged.
      for (Pad& pad : pads_)
      {
        pad.fill(0);
        pad[0x38] = 0xFF;
      }
      phase_ = Phase::Running;
      kit->Note("playing", "game frame " + std::to_string(GameFrame(g)) + ", first input");
    }
    SetMatchCode(g, DrivesPacing());
    if (phase_ == Phase::Running)
    {
      // Orca Live::QuitIsFinal (Live.cpp:1263, :1515): a pause-screen quit ends the match as soon as
      // no rollback can take it back.
      if (QuitIsFinal())
        kit->Leave("Match over: a player quit");
      MenuPads(std::nullopt, std::nullopt);
      return At::Frame;
    }
    if (phase_ == Phase::Countdown)
    {
      MenuPads(std::nullopt, std::nullopt);
      return At::Holding;
    }
    // A private VS result still waits for the second seat after the link
    // closes. Release it as soon as the game returns or a new match starts.
    if (room_return_)
    {
      if (kit->InMatch() || !own_players_ || CurrentScene(g, "muMenuMain") ||
          CurrentScene(g, "scSelctCharacter"))
      {
        room_return_ = false;
        MenuPads(std::nullopt, std::nullopt);
      }
      else
      {
        PlayerMenuPads(g, std::nullopt, false, true);
        LeaveAloneMatch(g);
      }
    }
    if (!GameOwnsSetup() || replaying_)
      SelectScreens(g);
    else if (returning_to_menu)
      LeaveAloneMatch(g);  // a game-owned queue skips the usual SelectScreens exit
    return At::Outside;
  }

  uint32_t NextFrame(const Guest& g) const override { return GameFrame(g) + 1; }

  void SetInputs(const Guest& g, uint32_t, const uint8_t* inputs, bool rolling_back) override
  {
    SetResimulating(rolling_back);
    // Counted in frames played, not pad reads: a stall reads the pads many times without a new frame.
    if (!rolling_back && quit_sent_ > 0)
      --quit_sent_;
    u32 n = 0;
    quit_held_ = 0;
    for (u32 port = 0; port < 4; ++port)
    {
      if (!(PlayedPorts(*setup_) >> port & 1))
        continue;
      std::memcpy(pads_[port].data(), inputs + OMC_BPP0_PAD_BYTES * n++, OMC_BPP0_PAD_BYTES);
      quit_held_ |= HoldsQuit(pads_[port]) << port;
    }
    if (no_pause_ && !group_count_ && (replaying_ || !GameOwnsSetup()))
    {
      NoPause(g, pads_, quit_held_ != 0);
      pause_words_set_ = true;
    }
    WritePads(g, pads_);
  }

  bool LocalPads(const Guest& g, uint8_t* out, size_t cap) override
  {
    return ReadPads(g, out, cap, true);
  }

  bool PreviewPads(const Guest& g, uint8_t* out, size_t cap) override
  {
    return ReadPads(g, out, cap, false);
  }

  bool ReadPads(const Guest& g, uint8_t* out, size_t cap, bool commit)
  {
    const u8 local = kit->LocalPorts();
    if (local & ~0x0f)
      return false;
    auto encode = [&](int port, PadState pad, u8* dest) {
      const auto held = (pad.button & PAD_BUTTON_START) != 0 ? start_held_[port] + 1 : 0;
      if (commit)
        start_held_[port] = held;
      if (!no_pause_ && held < START_HOLD && StartNeedsHold(g))
        pad.button &= static_cast<u16>(~PAD_BUTTON_START);
      const Pad input = GamePad(pad, std::span<const u8, 12>(setup_->pad_layout[port], 12));
      std::memcpy(dest, input.data(), input.size());
      if (commit && HoldsQuit(input))
        quit_sent_ = QUIT_SENT_FRAMES;
    };
    return kit->PackLocalPads(local ? local : 1u << MyPort(), OMC_BPP0_PAD_BYTES, out, cap, encode, pad_port_);
  }

  // The other side can run our quit buttons and leave before our own game reaches that frame.
  Quit WhoQuit() const override
  {
    const Quit who = who_quit_;
    return who == Quit::None && quit_sent_ > 0 ? Quit::Here : who;
  }

  void Saved(uint32_t frame) override { waited_[frame % SAVES] = waited_ticks_; }

  void Restored(uint32_t frame) override
  {
    if (!waited_before_load_)
      waited_before_load_ = waited_ticks_;
    waited_ticks_ = waited_[frame % SAVES];
    resimulating_ = true;
  }

  // ---- the driver's callbacks ----

  size_t Picks(uint8_t* out, size_t cap) override
  {
    // The driver asks only while the other player is there and the picks aren't out (Orca's
    // m_connected, for the select screens).
    connected_ = true;
    if (!picked_.ready)
      return 0;
    const auto bytes = EncodePicks(picked_, MyPort());
    if (bytes.size() > cap)
      return 0;
    std::memcpy(out, bytes.data(), bytes.size());
    return bytes.size();
  }

  // Host only: port 0 the host's picks, port 1 the guest's, the host's stage first.
  size_t Setup(const uint8_t* mine, size_t mine_len, const uint8_t* theirs, size_t theirs_len,
               uint8_t* out, size_t cap) override
  {
    const OmcKit::Picks m = DecodePicks({mine, mine_len});
    OmcKit::Picks t = DecodePicks({theirs, theirs_len});
    if (!m.ready || !t.ready)
      return 0;
    const Guest& g = *guest;
    t.costume = LoadableCostume(g, t.character, t.costume);
    // Two players with the same pick must still look different.
    if (t.character == m.character && t.costume == m.costume)
      t.costume = OtherCostume(g, t.character, t.costume);
    ChooseRules(g);
    const auto setup = BuildSetup(std::array{m, t}, ChooseStage(m.stage, t.stage), rules_, std::random_device{}());
    if (setup.empty() || setup.size() > cap)
      return 0;
    std::memcpy(out, setup.data(), setup.size());
    return setup.size();
  }

  int Load(const uint8_t* bytes, size_t len) override
  {
    auto setup = Decode(bytes, len);
    // The character and controls this player picked; the stage is the host's to say.
    // 1v1: this computer plays exactly one port (the driver sets LocalPorts before Load). A replay
    // (omc_drv_replay) plays every recorded port here, with no picks of its own.
    const u8 local = kit->LocalPorts();
    if (setup && (local & (local - 1)) != 0 && !picked_.ready && (PlayedPorts(*setup) & ~u32{local}) == 0)
    {
      next_ = std::move(setup);
      replay_menus_.Start();
      replaying_ = true;
      return 0;
    }
    replaying_ = false;
    const u32 port = MyPort();
    if (!setup || local == 0 || (local & (local - 1)) != 0 || !(PlayedPorts(*setup) >> port & 1) ||
        (picked_.ready && (setup->ports[port].character != picked_.character ||
                                     !std::equal(picked_.layout.begin(), picked_.layout.end(),
                                                 setup->pad_layout[port]))))
    {
      kit->Note("error", "The other player's game sent a match that can't be played");
      return 1;
    }
    group_count_ = kit->Group().roster.n_ports;
    next_ = std::move(setup);
    return 0;
  }

  int Barrier(uint8_t* out, size_t cap, size_t* len) override
  {
    *len = 0;
    if (!at_barrier_ || started_)
      return 0;
    if (!kit->Host())
      return 1;  // the host's record comes through Start
    const Guest& g = *guest;
    if (kit->Group().roster.n_ports)
    {
      auto loaded = std::make_unique<omc_bpp0_setup>();
      if (!ReadSetup(g, loaded.get()) || !LoadedGroup(g, *setup_, *loaded))
        return -1;
      // Preserve SETUP byte for byte. Only the start normalizers are loaded values.
      setup_->n_start = loaded->n_start;
      std::copy_n(loaded->start, loaded->n_start, setup_->start);
    }
    else
    {
      if (!ReadSetup(g, setup_.get()))
        return GiveUp("the match's start can't be read");
      ApplyRules(setup_.get(), rules_);
    }
    if (omc_bpp0_add_value(setup_->start, &setup_->n_start, FEEDS_GPU, 1) != 0)
    {
      return GiveUp("the match's start can't be read");
    }
    *len = omc_bpp0_setup_encode(setup_.get(), out, cap);
    if (*len == 0)
      return GiveUp("the match's start can't be written");
    if (kit->Group().roster.n_ports && !GroupStart(*setup_))
      return -1;
    return ApplyBarrier(g) ? 1 : -1;
  }

  int Start(const uint8_t* bytes, size_t len) override
  {
    auto setup = Decode(bytes, len);
    if (!setup)
    {
      GiveUp("the other player's game sent a match start that can't be played");
      return 1;
    }
    if (kit->Group().roster.n_ports)
    {
      auto loaded = std::make_unique<omc_bpp0_setup>();
      if (omc_bpp0_setup_from_ram(loaded.get(), Guest::ReadFn, Ctx(*guest)) ||
          !LoadedGroup(*guest, *setup, *loaded))
        return 1;
    }
    *setup_ = *setup;
    if (!ApplyBarrier(*guest))
      return 1;
    // reach_start sends READY as soon as Start returns. Exercise the agreed
    // layout now without consuming a tap or reusing a stale input at frame 120.
    if (!replaying_ && !group_count_)
    {
      Pad preview;
      if (!PreviewPads(*guest, preview.data(), preview.size()))
        return 1;
    }
    return 0;
  }

  uint64_t Hash() override
  {
    omc_bpp0_l1 l1;
    if (group_count_)
    {
      omc_bpp0_group_l1 state{};
      omc_bpp0_group_from_ram(&state, setup_.get(), Guest::ReadFn, Ctx(*guest));
      return omc_bpp0_group_hash(&state);
    }
    const uint64_t hash = ReadL1(*guest, &l1);
    // A quit from the pause screen: from here on builds end the match each in their own way.
    return QuitRequested(*guest) && !l1.game_set ? 0 : hash;
  }

  int Over(uint32_t frame, omc_result* out) override
  {
    const Guest& g = *guest;
    omc_bpp0_group_l1 state{};
    auto& l1 = state.base;
    if (group_count_)
      omc_bpp0_group_from_ram(&state, setup_.get(), Guest::ReadFn, Ctx(g));
    else
      ReadL1(g, &l1);
    const bool drawn = group_count_ > 2 ? GroupDraw(state, frame) :
                                        omc_bpp0_overtime_step(&overtime_, &l1, frame);
    // A KO wins over a quit on its own frame. A quit on an earlier frame stands: play runs on until
    // it is confirmed, so a KO can still follow.
    const bool quit_before = no_pause_ && quit_ && *quit_ < frame && QuitRequested(g);
    const bool over = (IsOver(g, l1, frame) || drawn) && !quit_before;
    const bool quit = !over && QuitRequested(g);
    if (quit && (!quit_ || frame <= *quit_))
    {
      quit_ = frame;
      who_quit_ = quit_held_ & kit->LocalPorts() ? Quit::Here :
                  quit_held_                     ? Quit::There :
                                                   Quit::Someone;
    }
    else if (!quit && quit_ && frame <= *quit_)
    {
      quit_.reset();  // a rollback took it back
      who_quit_ = Quit::None;
    }
    const bool test_end = !group_count_ && test_end_frame && frame == test_end_frame;
    if (!GameSetAt(over || test_end, frame))
      return 0;
    if ((drawn_ = drawn))
      kit->Note("overtime", "no stock or damage changed in " + std::to_string(OMC_BPP0_OVERTIME_LIMIT) +
                                " overtimes: a draw at " + std::to_string(frame));
    *out = {};
    const auto group = kit->Group();
    if (group.roster.n_ports)
    {
      if (omc_bpp0_results_from_ram(out, setup_.get(), Guest::ReadFn, Ctx(g)) ||
          out->n_ports != group.roster.n_ports)
        return -1;
      for (int i = 0; i < out->n_ports; ++i)
      {
        const auto& row = group.roster.ports[i];
        if (row.port != out->ports[i].port || setup_->ports[row.port].team != row.team_id)
          return -1;
      }
      omc_bpp0_place_teams(out, setup_.get(), drawn);
      return 1;
    }
    for (u32 port = 0; port < 4; ++port)
    {
      if (!(PlayedPorts(*setup_) >> port & 1) || out->n_ports >= 2)
        continue;
      const omc_bpp0_fighter& f = l1.fighter[out->n_ports];
      omc_port_result& p = out->ports[out->n_ports++];
      p.port = static_cast<u8>(port);
      p.stocks = static_cast<u8>(std::min<u32>(f.stocks, 255));
      p.damage_bits = f.damage;
    }
    // More stocks, then less damage; an overtime draw: both first (libomc, as every build places).
    omc_bpp0_place(out, drawn);
    return 1;
  }

  bool MenuReady(const Guest& g) const override
  {
    return CurrentScene(g, "scSelctCharacter") && !MatchScenePending(g);
  }

  void Ended(const char* how) override
  {
    const Guest& g = *guest;
    if (!own_players_)
      costumes_.Restore(g);
    if (room_menus_.Active() || reached_select_)
    {
      // The next search can hand control straight back to the game's menus.
      room_return_ = online_ && own_players_.has_value();
      room_menus_.Stop();
      reached_select_ = connected_ = chose_ = was_in_ = left_select_ = online_ = false;
      sent_live_.reset();
      seats_ = {};
      exit_.Stop();
      MenuPads(std::nullopt, std::nullopt);
    }
    // Already at character select. Keep the player's cursor here instead of
    // driving Back to the main menu while Find looks for another opponent.
    if (!game_owned && how && (!std::strcmp(how, "left:quit") || !std::strcmp(how, "left:timeout") ||
                               !std::strcmp(how, "left:pick-timeout")) &&
        phase_ == Phase::Waiting &&
        CurrentScene(g, "scSelctCharacter"))
    {
      chose_ = connected_ = was_in_ = false;
      left_select_ = true;  // don't start a local fight with the abandoned seat
      sent_live_.reset();   // the next peer needs the pick even if the cursor hasn't moved
      exit_.Stop();
    }
    // The session has closed. A predicted quit could not safely stop the operator earlier.
    if (no_pause_ && (replaying_ || !GameOwnsSetup()) && quit_ && QuitRequested(g))
      RequestQuit(g);
    no_pause_ = false;
    // Every end comes here, after the last rollback. Leave the words as P+'s win and loss codes and
    // Brawl Online's offMatch do: a leftover 2 deadens Start in the menus, a leftover 50 skips a hold.
    if (std::exchange(pause_words_set_, false))
    {
      g.Set32(PAUSE_RULE, 0);
      for (u32 i = 0; i < 4; ++i)
        g.Set32(HOLD_TIMERS + 8 * i, 0);
    }
    // Without the other player there is no match: back to the menus, once the player could read why.
    // A draw's game still runs its overtime: quit it the same way.
    left_alone_ = DrivesPacing() && (!game_set_ || drawn_) && InFight(g);
    alone_ = 0;
    group_count_ = 0;
    phase_ = Phase::Waiting;
    SetMatchCode(g, false);
    picked_ = {};
    pad_port_ = 0;
    menu_setup.reset();
    replaying_ = false;
    next_.reset();
    shown_.clear();
    at_barrier_ = started_ = load_checked_ = false;
    feeds_gpu_ = false;  // a load wait in progress is undone at the next loop top
    if (how && *how)
      kit->Note("over", how);
  }

  // Proof mode (Orca Replay::Record): omc_bpp0_proof_row, then each played port's fighter blocks,
  // ports ascending; the columns are omc_bpp0_proof_columns, then "p<port>.mem.<block>" per
  // PROOF_BLOCKS entry.
  size_t Proof(const Guest& g, uint32_t, uint8_t* out, size_t cap) override
  {
    omc_bpp0_l1 l1;
    ReadL1(g, &l1);
    std::vector<u8> row(OMC_BPP0_PROOF_BYTES);
    omc_bpp0_proof_row(&l1, row.data());
    for (u32 port = 0; port < 4; ++port)
    {
      if (PlayedPorts(*setup_) >> port & 1)
        AppendFighter(g, port, row);
    }
    if (row.size() > cap)
      return 0;
    std::memcpy(out, row.data(), row.size());
    return row.size();
  }

  std::vector<std::string> SelfTest(const Guest& g, const char* mode) override
  {
    std::vector<std::string> problems;
#if OMC_KIT_CARD
    if (!card_print_)
      problems.push_back("the SD card's Project+ files can't be read (Dolphin's Wii SD card image)");
#endif
    const std::string_view requested = mode ? mode : OMC_BPP0_1V1;
    const bool group = OMC_KIT_V4 && (requested == "2v2" || requested == "teams" || requested == "ffa");
    if (!group && requested != OMC_BPP0_1V1 && requested != OMC_BPP0_FRIENDS)
      problems.push_back(std::string("Unsupported Project+ mode ") + mode);
    if (!Loaded(g))
    {
      problems.push_back("Brawl's main loop isn't in memory (is Project+ loaded?)");
      return problems;
    }
    if (g.U32(LOOP_TOP) != LI_R25_1)
      problems.push_back("the main loop's top isn't Brawl's (li r25, 1)");
    if (!P(g, GAME_GLOBAL_PTR))
      problems.push_back("the game's globals can't be read");
    if (CodeMenuLines(g).empty())
      problems.push_back("Project+'s Code Menu isn't in memory (P+ 3.2.1b needed)");
    for (const CodeWord& word : match_code_)
    {
      if (g.U32(word.address) == 0)
        problems.push_back("the pause code at " + Hex(word.address) + " is missing");
    }
    return problems;
  }

private:
  enum
  {
    HOOK_LOOP_TOP = 1,
    HOOK_PACING_ELAPSED,
    HOOK_PACING_STEPS,
    HOOK_PAD_THREAD,
    HOOK_STAGE_CREATE,
    HOOK_STAGE_FILE,
    HOOK_MATCH_SETUP,
  };

  enum class Phase
  {
    Waiting,
    SetUp,
    Started,
    Countdown,
    Running,
  };

  struct CodeWord
  {
    u32 address;
    u32 in_match;
    u32 own = 0;
  };

  static std::string Hex(u32 v)
  {
    char buf[16];
    std::snprintf(buf, sizeof buf, "%08X", v);
    return buf;
  }

  bool DrivesPacing() const { return phase_ == Phase::Countdown || phase_ == Phase::Running; }

  // The port this computer plays: its lowest local port; before the setup, the 1v1's (host 0, guest 1).
  u8 MyPort() const
  {
    const u8 local = kit ? kit->LocalPorts() : 0;
    for (u8 port = 0; port < 4; ++port)
    {
      if (local >> port & 1)
        return port;
    }
    return kit && kit->Host() ? 0 : 1;
  }

  static std::unique_ptr<omc_bpp0_setup> Decode(const uint8_t* bytes, size_t len)
  {
    auto setup = std::make_unique<omc_bpp0_setup>();
    if (omc_bpp0_setup_decode(setup.get(), bytes, len) != 0 || !ValidStage(StageKind(*setup)))
      return nullptr;
    for (u32 port = 0; port < 4; ++port)
    {
      if ((PlayedPorts(*setup) >> port & 1) && !ValidCharacter(setup->ports[port].character))
        return nullptr;
    }
    return setup;
  }

  int GiveUp(const char* why)
  {
    kit->Leave(std::string("The match was ended: ") + why);
    return 0;
  }

  bool ApplyBarrier(const Guest& g)
  {
    std::string skipped;
    const std::string refused = WriteBarrier(g, *setup_, &skipped);
    omc_bpp0_l1 l1;
    char hash[24];
    std::snprintf(hash, sizeof hash, "%016llx",
                  static_cast<unsigned long long>(group_count_ ? Hash() : ReadL1(g, &l1)));
    kit->Note("start", std::string("at the start (") + hash +
                           "); refused: " + (refused.empty() ? "none" : refused) +
                           (skipped.empty() ? "" : "; menu task skipped: " + skipped));
    started_ = refused.empty() || !kit->Group().roster.n_ports;
    return started_;
  }

  // What could be read stays (Orca Match::ReadL1): both builds hash the same partial state.
  uint64_t ReadL1(const Guest& g, omc_bpp0_l1* l1) const
  {
    if (omc_bpp0_l1_from_ram(l1, setup_.get(), Guest::ReadFn, Ctx(g)) != 0 && !l1_unread_)
    {
      l1_unread_ = true;
      kit->Note("error", "the game's state could not be read at " + std::to_string(GameFrame(g)));
    }
    return omc_bpp0_l1_hash(l1);
  }

  // What a rollback can't take back, so no build does it in a match.
  void SetMatchCode(const Guest& g, bool in_match)
  {
    if (std::exchange(code_set_, in_match) == in_match)
      return;
    for (CodeWord& word : match_code_)
    {
      if (in_match)
        word.own = g.U32(word.address);
      g.Set32(word.address, in_match ? word.in_match : word.own);
      g.CodeChanged(word.address);
    }
  }

  // ---- the match's start (Orca Match::OnMatchSetup, Live::Prepare/Pick) ----

  u32 MatchSetup(const Guest& g, u32 stage_kind)
  {
    if (phase_ != Phase::Waiting)
      return stage_kind;
    // Orca Live::Prepare (Live.cpp:1081): a select the other player left starts no match of its own;
    // the game's is quit once it is in the fight (LeaveAloneMatch).
    alone_ = 0;
    online_ = kit->InMatch() || std::exchange(left_select_, false);
    left_alone_ = online_ && !kit->InMatch();
    if (!kit->InMatch())
      return stage_kind;
    // PPOM calls the same VS function once it consumes SESSION. Observe that edge
    // without touching its selections, blocking its CPU or changing its stage.
    const bool from_game = GameOwnsSetup() && !replaying_;
    if (from_game && (!next_ || stage_kind != StageKind(*next_)))
      return stage_kind;
    game_set_.reset();
    sudden_death_.clear();
    overtime_ = {};
    group_overtime_.clear();
    group_timers_ = {};
    drawn_ = false;
    quit_.reset();
    l1_unread_ = false;
    left_alone_ = false;
    start_held_.fill(0);
    at_barrier_ = started_ = load_checked_ = false;
    if (from_game)
    {
      setup_ = std::move(next_);
      phase_ = Phase::SetUp;
      return stage_kind;
    }
    // A replay's setup came in at its start (Load), and the driver doesn't hand it over again.
    if (!replay_menus_.Active())
      next_.reset();
    // The local player's choice. Watch drives both panels and replaces the dummy picks below.
    OmcKit::Picks mine;
    const omc_bpp0_port player = SelectedPlayer(g, replaying_ ? 0 : select_port_);
    if (!ValidCharacter(player.character))
      return stage_kind;
    mine.character = player.character;
    mine.costume = player.costume;
    mine.ready = true;
    const u32 stage = stage_kind == 0 ? SelectedStage(g) : stage_kind;
    if (ValidStage(stage))
      mine.stage = static_cast<u16>(stage);
    picked_ = mine;
    // The driver sends our pick now. The session bounds the wait for theirs.
    if (!next_)
      kit->Note("waiting", WaitingText(Them("")));
    if (!kit->WaitFor([&] { return next_ != nullptr; }))
    {
      picked_ = {};
      // They went while this one waited for their picks (Orca Live::Close while choosing, then
      // Prepare): out of the select screens, and the game's own match is quit.
      if (!kit->InMatch() && std::exchange(chose_, false))
      {
        was_in_ = false;
        exit_.Start();
        online_ = left_alone_ = true;
      }
      return stage_kind;
    }
    chose_ = false;  // this select ends in a match
    replay_menus_.Stop();
    *setup_ = *next_;
    next_.reset();
    if (setup_->init_block[INIT_TEAMS])
    {
      if (!costumes_.Install(g, *setup_))
      {
        costumes_.Restore(g);
        kit->Leave("A fighter's costume couldn't load.");
        return stage_kind;
      }
    }
    else if (!kit->Group().roster.n_ports)
    {
      for (omc_bpp0_port& port : setup_->ports)
        port.costume = LoadableCostume(g, port.character, port.costume);
    }
    own_players_ = ReadSelectedPlayers(g);
    results_shown_ = false;
    WriteMatchSetup(g, *setup_);
    phase_ = Phase::SetUp;
    kit->Note("loading", "match set up (stage " + Hex(StageKind(*setup_)) + ", the game's own " +
                             Hex(stage_kind) + ")");
    return StageKind(*setup_);
  }

  // ---- the loop top (Orca Hooks::LoopTop, Match::OnLoopTop) ----

  void LoopTop(const Guest& g, Cpu& cpu)
  {
    // VIWaitForRetrace returned here. Restore even if the match ended during the wait.
    if (std::exchange(start_retrace_, false))
      kit->PutBackRegisters();
    // A match that ended in the middle of a load wait: the game's own registers back first.
    if (load_wait_.waiting && phase_ != Phase::Running &&
        !(phase_ == Phase::Started && InMatchScene(g) && AtBarrier(g) && kit->InMatch() &&
          P(g, FILE_IO_MANAGER_PTR)))
    {
      kit->PutBackRegisters();
      load_wait_.waiting = false;
      load_wait_.retraces = 0;
    }
    if (OnLoopTop(g, cpu))
      return;  // sent to wait for a load; it comes back here
    // The replaced instruction. The kit installs this hook once Loaded (a launcher has other code
    // here before); only Brawl's own word is run all the same.
    if (g.U32(LOOP_TOP) == LI_R25_1)
      cpu.gpr[25] = 1;
    *cpu.npc = LOOP_TOP + 4;
  }

  bool OnLoopTop(const Guest& g, Cpu& cpu)
  {
    if (phase_ == Phase::Waiting)
    {
      // Back to the player's own picks, after the results screen and before the character screen.
      if (!own_players_)
        return false;
      if (CurrentScene(g, "scVsResult"))
        results_shown_ = true;
      else if (results_shown_ || CurrentScene(g, "scSelctCharacter") || CurrentScene(g, "muMenuMain"))
      {
        costumes_.Restore(g);
        WriteSelectedPlayers(g, *std::exchange(own_players_, std::nullopt));
      }
      return false;
    }
    const bool in_match = InMatchScene(g);
    if (phase_ == Phase::SetUp)
    {
      if (!in_match && !MatchScenePending(g))
        return false;
      WriteMatchStart(g, *setup_);
      phase_ = Phase::Started;
    }
    if (!in_match)
    {
      if (DrivesPacing())
      {
        phase_ = Phase::Waiting;
        // The game took the match down (Orca Live::Left); a pause-screen quit has usually left at the
        // boundary already (QuitIsFinal).
        if (kit->InMatch() && !game_set_)
          kit->Leave(quit_ ? "Match over: a player quit" : "You left the match");
      }
      return false;
    }
    if (phase_ == Phase::Started)
    {
      if (!AtBarrier(g))
        return false;
      // Drain work left by stage creation before letting reach_start latch
      // the guest barrier. Pump control packets with at_barrier_ still false.
      // LoadWait returns through the guest file manager and VI, never a CPU wait.
      if (!load_checked_ && !replaying_ && !group_count_ && !kit->Host() && kit->InMatch() &&
          P(g, FILE_IO_MANAGER_PTR) && LoadWait(g, cpu))
      {
        kit->PollStart();
        return true;
      }
      load_checked_ = true;
      // The host can have applied its barrier long before the peer sends READY.
      // Hold the simulation here through GO, but let VI, audio and the other guest
      // threads run. Like LoadWait, return to this hook before executing the loop.
      at_barrier_ = true;
      const auto start = kit->PollStart();
      at_barrier_ = false;
      if (start == Kit::StartState::Waiting)
      {
        kit->KeepRegisters();
        start_retrace_ = true;
        *cpu.lr = LOOP_TOP;
        *cpu.npc = VI_WAIT_FOR_RETRACE;
        return true;
      }
      if (start == Kit::StartState::Ended || !started_)
      {
        phase_ = Phase::Waiting;
        return false;
      }
      for (u32 port = 0; port < 4; ++port)
        std::memcpy(pads_[port].data(), setup_->countdown_pad[port], OMC_BPP0_PAD_BYTES);
      phase_ = Phase::Countdown;
      feeds_gpu_ = FeedsGpuEveryFrame(*setup_);
    }
    // Files the last frame asked for are there before the next one runs, on every build.
    if (phase_ == Phase::Running && LoadWait(g, cpu))
      return true;
    WritePads(g, pads_);
    StopPadQueue(g);
    return false;
  }

  // ---- load waits (Orca LoadWait::Wait) ----
  //
  // Brawl loads files during a match on other threads (Zelda/Sheik's other form, a fighter's sounds,
  // sudden death's music), so every frame waits before it runs until what the last one asked for is
  // there, in the game's own time: the CPU is sent through the file manager's update and the retrace
  // wait, coming back to LOOP_TOP, with the registers put back when the load is done.
  // The game comes back to LOOP_TOP before the frame runs, so no state is ever saved in between.

  struct LoadWaitState
  {
    bool waiting = false, update = false;
    u32 retraces = 0;
    bool stream_stuck = false;
    s64 counted_to = 0;
  };

  bool Loading(const Guest& g)
  {
    const bool stream = PreparingStream(g);
    // A rollback to before a stuck stream started must not wait for it again.
    if (!stream && !resimulating_)
      load_wait_.stream_stuck = false;
    if (stream && !load_wait_.stream_stuck)
      return true;
    if (const auto manager = P(g, FILE_IO_MANAGER_PTR))
    {
      for (const u32 offset : {0x8u, 0xCu})
      {
        const auto queue = P(g, *manager + offset);
        const auto list = queue ? P(g, *queue + 0x18) : std::nullopt;
        if (list && g.U16(*list + 2) != 0)
          return true;
      }
    }
    const auto sound = P(g, SOUND_SYSTEM_PTR);
    const auto loader = sound ? P(g, *sound + SOUND_LOADER) : std::nullopt;
    if (!loader)
      return false;
    const u32 queued = g.U32(*loader + 0xCC8), loading = g.U32(*loader + 0xCCC);
    return queued <= 0x95 && loading <= 0x95 && queued + loading != 0;
  }

  void CountTime()
  {
    const s64 now = kit->Ticks();
    const s64 ticks = now - load_wait_.counted_to;
    load_wait_.counted_to = now;
    waited_ticks_ += ticks;
    // Re-runs are off the schedule; it is put right when the rollback ends.
    if (!resimulating_)
      kit->SkipOnSchedule(ticks);
  }

  bool LoadWait(const Guest& g, Cpu& cpu)
  {
    LoadWaitState& w = load_wait_;
    if (w.waiting)
      CountTime();
    if (w.retraces < MAX_RETRACES && Loading(g))
    {
      if (!w.waiting)
      {
        kit->KeepRegisters();
        w.waiting = w.update = true;
        w.counted_to = kit->Ticks();
      }
      if (w.update)
        cpu.gpr[3] = g.U32(FILE_IO_MANAGER_PTR);
      else
        ++w.retraces;
      *cpu.lr = LOOP_TOP;
      *cpu.npc = w.update ? FILE_IO_UPDATE : VI_WAIT_FOR_RETRACE;
      w.update = !w.update;
      return true;
    }
    if (w.waiting)
    {
      if (w.retraces >= MAX_RETRACES)
      {
        w.stream_stuck = PreparingStream(g);
        kit->Note("load-wait", "a load did not finish in 600 retraces; going on");
      }
      kit->PutBackRegisters();
      w.waiting = false;
    }
    w.retraces = 0;
    return false;
  }

  // The schedule is the one from before the load: the frames may have waited longer this time.
  void SetResimulating(bool on)
  {
    resimulating_ = on;
    if (on || !waited_before_load_)
      return;
    kit->SkipOnSchedule(waited_ticks_ - *waited_before_load_);
    waited_before_load_.reset();
  }

  // ---- the match's end (Orca Live::IsOver, LeaveAloneMatch) ----

  // Game set, but not a tie's: that goes on to sudden death.
  bool IsOver(const Guest& g, const omc_bpp0_l1& l1, u32 frame)
  {
    while (!sudden_death_.empty() && sudden_death_.back() >= frame)
      sudden_death_.pop_back();  // a rollback took it back
    const size_t step = sudden_death_.size();
    if (step == 0)
    {
      if (!l1.game_set || !SuddenDeathFollows(g))
        return l1.game_set;
    }
    else
    {
      const bool shown = SceneShowsGameSet(g);
      if (step == 3)
        return shown;
      if (shown != (step == 1))
        return false;
    }
    sudden_death_.push_back(frame);
    static constexpr const char* STEPS[] = {"a tie", "the tie's game set", "sudden death"};
    kit->Note("sudden-death", std::string(STEPS[step]) + " at " + std::to_string(frame));
    return false;
  }

  // The frame that ends the match (Orca Live::GameSetAt). A rollback can take that back.
  bool GameSetAt(bool over, u32 frame)
  {
    if (game_set_ && frame > *game_set_)
      return false;
    game_set_ = over ? std::optional<u32>(frame) : std::nullopt;
    return game_set_.has_value();
  }

  void LeaveAloneMatch(const Guest& g)
  {
    // A loading loss can precede the match operator. Wait for it to exist.
    if ((!left_alone_ && !returning_to_menu) || !InFight(g) || ++alone_ != ALONE_FRAMES)
      return;
    left_alone_ = false;
    if (!QuitRequested(g))
      RequestQuit(g);
  }

  // Orca Live::QuitIsFinal: frames that ran on a wrong guess still have to run again, and that may
  // take the quit back.
  bool QuitIsFinal() const
  {
    if (!quit_ || !kit->InMatch() || game_set_)
      return false;
    const Kit::Stats stats = kit->DriverStats();
    return stats.confirmed > *quit_ && stats.frame - stats.wrong_frames > *quit_;
  }

  // ---- the select screens (Orca Live::Open, Close, Idle; SelectExit, SecondSeat) ----

  void SelectScreens(const Guest& g)
  {
    if (replay_menus_.Active())
    {
      const auto pads = replay_menus_.Frame(g, replay_main_button_);
      MenuPads(pads[0], pads[1]);
      return;
    }
    const bool in = kit->InMatch();
    // A private game on a game-owned profile needs the offline route only
    // through the main menu. From character select on, the player chooses.
    if (game_owned && in && !reached_select_)
    {
      if (CurrentScene(g, "scSelctCharacter") || CurrentScene(g, "scSelStage"))
      {
        reached_select_ = true;
        room_menus_.Stop();
      }
      else if (CurrentScene(g, "scBoot") || CurrentScene(g, "muMenuMain"))
      {
        if (!room_menus_.Active())
          room_menus_.Start();
        const auto pads = room_menus_.Frame(g, replay_main_button_);
        MenuPads(pads[0], pads[1]);
        return;
      }
    }
    if (in && !std::exchange(was_in_, true))
    {
      // A new session (Orca Live::Open).
      const auto group = kit->Group();
      select_roster_ = group.roster;
      select_port_ = group.roster.n_ports ? group.local : replaying_ || kit->Host() ? 0 : 1;
      seats_ = {};
      sent_live_.reset();
      left_select_ = false;
      exit_.Stop();
    }
    else if (!in && std::exchange(was_in_, false) && chose_ && !returning_to_menu)
    {
      // The other player went while this one was on the select screens with them (Orca Live::Close):
      // no match starts without them, so back to the main menu.
      left_select_ = true;
      exit_.Start();
    }
    if (!in)
      connected_ = false;
    exit_.Frame(g);
    // Back out of the character select: there is no next match with this player.
    if (CurrentScene(g, "scSelctCharacter"))
    {
      chose_ = connected_;
    }
    else if (CurrentScene(g, "muMenuMain"))
    {
      left_select_ = false;
      // Join code or matchmade alike: the other side hears it now, not after its wait.
      if (std::exchange(chose_, false) && in)
        kit->Leave("You left the other player");
    }
    // One controller per side picks, and the second seat shows the other player's pick: their SELECTs
    // as they choose, then the PROPOSAL they commit to.
    if (in && select_roster_.n_ports && select_roster_.ports[0].team_id != NO_TEAM)
      PinTeams(g);
    SendLivePick(g, in);
    PlayerMenuPads(g, exit_.Pad(), connected_ && in, online_);
    LeaveAloneMatch(g);
  }

  // This player's pick as it changes on the character select, for the other side's second seat (Orca
  // Live::SendLivePick): the profile's picks with ready 0, hovering included. Never binding.
  void SendLivePick(const Guest& g, bool in)
  {
    const SelectPanel own = ReadSelectPanel(g, select_port_);
    if (!own.readable)
    {
      sent_live_.reset();  // each select sends it again: the other side may have a new one since
      return;
    }
    if (!in || !connected_ || own.kind != 1 || own.flying)
      return;
    const auto character = SlotCharacter(g, own.character);
    if (!character)
      return;  // over no fighter, or Random: the game picks it as the select ends
    // The token down: the exact pick. In the hand over a fighter: that fighter, costume 0, as Orca,
    // Brawlback and Brawl Online send it.
    OmcKit::Picks live;
    live.ready = select_roster_.n_ports != 0;  // OMC1 previews are canonical per-port picks
    live.character = *character;
    if (!own.in_hand)
    {
      const std::vector<u8> files = CostumeFiles(g, *character);
      live.costume = own.costume < files.size() ? files[own.costume] : static_cast<u8>(own.costume);
    }
    const std::pair<u8, u8> sent{live.character, live.costume};
    if (sent_live_ == sent)
      return;
    const auto bytes = EncodePicks(live, select_port_);
    if (kit->SendPick(bytes.data(), bytes.size()))
      sent_live_ = sent;  // refused while a setup is out: tried again next frame
  }

  // The other player's newest pick, for the second seat; none until one reads as a fighter.
  std::optional<OmcKit::Picks> TheirLivePick(u8 peer) const
  {
    std::array<u8, 64> bytes{};
    const size_t n = select_roster_.n_ports ? kit->PeerPick(peer, bytes.data(), bytes.size(), nullptr) :
                                               kit->TheirPick(bytes.data(), bytes.size(), nullptr);
    if (n == 0)
      return std::nullopt;
    const OmcKit::Picks theirs = DecodePicks({bytes.data(), n});
    if (!ValidCharacter(theirs.character))
      return std::nullopt;
    return theirs;
  }

  void PinTeams(const Guest& g) const
  {
    const auto scene = CurrentScene(g, "scSelctCharacter");
    const auto task = scene ? P(g, *scene + 0x400) : std::nullopt;
    if (!task)
      return;
    std::array<u32, 4> areas{};
    for (u8 i = 0; i < areas.size(); ++i)
    {
      const auto area = P(g, *task + 0x44 + i * 4);
      u32 colour;
      if (!area || !g.Read(*area + 0x1c0, &colour, sizeof colour))
        return;
      areas[i] = *area;
    }
    g.Set8(*task + 0x5c8, 1);
    g.Set8(*task + 0x5cb, 1);
    for (u8 i = 0; i < areas.size(); ++i)
      g.Set32(areas[i] + 0x1c0, select_roster_.ports[i].team_id);
  }

  // The first physical pad always controls our signed port. Each other panel
  // has its own preview and steering state, retained through the results.
  void PlayerMenuPads(const Guest& g, const std::optional<PadState>& exit, bool connected, bool played)
  {
    const u8 count = select_roster_.n_ports ? select_roster_.n_ports : 2;
    std::array<std::optional<PadState>, 4> pads;
    bool drive = exit.has_value();
    for (u8 port = 0; port < count; ++port)
    {
      if (port == select_port_)
        continue;
      pads[port] = seats_[port].Frame(g, select_port_, port, connected, played,
                                      connected ? TheirLivePick(port) : std::nullopt);
      drive |= pads[port].has_value();
    }
    if (!drive)
      return MenuPads(std::nullopt, std::nullopt);
    pads[select_port_] = exit;
    if (select_port_)
    {
      if (!pads[0])
        pads[0] = NeutralPad();
      if (!exit)
        pads[select_port_] = kit->HostPad(pad_port_);
    }
    for (u8 port = 0; port < pads.size(); ++port)
      kit->OverridePad(port, pads[port] ? &*pads[port] : nullptr);
    menu_pads_ = true;
  }

  // Physical port order, including the scripted boot and Watch menus.
  void MenuPads(const std::optional<PadState>& first, const std::optional<PadState>& second)
  {
    if (!first && !second && !menu_pads_)
      return;
    kit->OverridePad(0, first ? &*first : nullptr);
    kit->OverridePad(1, second ? &*second : nullptr);
    kit->OverridePad(2, nullptr);
    kit->OverridePad(3, nullptr);
    menu_pads_ = first || second;
  }

  // Host: the rules this match plays (ChooseRules at Setup, again at Barrier), and the lines about them
  // already on the screen this match.
  void ChooseRules(const Guest& g)
  {
    const bool friends = kit->Mode() == OMC_BPP0_FRIENDS;
    std::array<u8, 0x10> rule{};
    u8 items = 0, hazards = HAZARDS_OFF;
    const bool read = ReadHostRules(g, &rule, &items, &hazards);
    auto s = std::make_unique<omc_bpp0_setup>();
    std::vector<std::string> lines;
    rules_ = {};
    rules_.stage_hazards = !friends && stage_hazards_;
    if (friends)
    {
      rules_.friends = true;
      if (read)
      {
        omc_bpp0_friends_rules(s.get(), rule.data(), items, hazards);
        lines = RulesLeft(rule, items, hazards);
      }
      else
      {
        omc_bpp0_rules(s.get());
        lines.push_back("Your rules can't be read; playing the standard rules (4 stocks, 8 minutes, no items)");
      }
      std::copy(std::begin(s->set_rule), std::end(s->set_rule), rules_.rule.begin());
      rules_.items = s->set_rule[0x0C];
      rules_.hazards = s->hazards_off;
    }
    else if (read && ("," + kit->Offered() + ",").find("," OMC_BPP0_FRIENDS ",") != std::string::npos)
    {
      // A match by code with a build that plays only 1v1: say so when the host's own rules differ.
      auto standard = std::make_unique<omc_bpp0_setup>();
      omc_bpp0_rules(standard.get());
      const bool left = omc_bpp0_friends_rules(s.get(), rule.data(), items, hazards) != nullptr;
      if (left || std::memcmp(s->set_rule, standard->set_rule, sizeof s->set_rule) ||
          s->hazards_off != standard->hazards_off)
      {
        lines.push_back(Them(kit->TheirName()) +
                        "'s game plays the standard rules (4 stocks, 8 minutes, no items)");
      }
    }
    for (const std::string& line : lines)
    {
      if (std::find(shown_.begin(), shown_.end(), line) != shown_.end())
        continue;
      shown_.push_back(line);
      kit->Show(line);
    }
  }

protected:
  ReplayMenus::MainButton replay_main_button_ = nullptr;
  std::unique_ptr<omc_bpp0_setup> next_;
  OmcKit::Picks picked_;
  int pad_port_ = 0;

private:
  std::unique_ptr<omc_bpp0_setup> setup_;
  u8 group_count_ = 0;
  MatchRules rules_;
  GroupCostumes costumes_;
  std::vector<std::string> shown_;
  Phase phase_ = Phase::Waiting;
  Pads pads_{};
  bool start_retrace_ = false;
  bool at_barrier_ = false, started_ = false, feeds_gpu_ = false, load_checked_ = false;
  bool left_alone_ = false;
  // The select screens: the driver asked for picks (Orca m_connected), this player chose with the
  // other one there (m_chose), they went during the select (m_left_select), the last match was
  // against them (m_online), the session seen at the last boundary.
  bool connected_ = false, chose_ = false, left_select_ = false, online_ = false, was_in_ = false;
  bool menu_pads_ = false;
  u8 select_port_ = 0;  // retained through the results screen after the driver closes
  SelectExit exit_;
  ReplayMenus replay_menus_;
  ReplayMenus room_menus_;
  bool reached_select_ = false, room_return_ = false;
  omc_roster_v4 select_roster_{};
  std::array<SecondSeat, 4> seats_;
  std::optional<std::pair<u8, u8>> sent_live_;  // the pick SendLivePick last sent
  u32 alone_ = 0;
  std::array<u32, 4> start_held_{};
  std::optional<SelectedPlayers> own_players_;  // until the match and its results are over
  bool results_shown_ = false;
  std::optional<u32> game_set_, quit_;
  static constexpr int QUIT_SENT_FRAMES = 30;
  u8 quit_held_ = 0;  // ports whose pads hold the quit buttons in the frame that runs
  std::atomic<Quit> who_quit_{Quit::None};  // read as the driver ends, on any thread
  std::atomic<int> quit_sent_{0};
  std::vector<u32> sudden_death_;  // a tie, the scene's game set after it, the sudden death's start
  omc_bpp0_overtime overtime_{};
  struct ExtraTime
  {
    u32 frame;
    std::array<u32, 8> scores;
  };
  std::vector<ExtraTime> group_overtime_;
  std::array<std::pair<u32, u32>, SAVES> group_timers_{};

  bool GroupDraw(const omc_bpp0_group_l1& state, u32 frame)
  {
    while (!group_overtime_.empty() && group_overtime_.back().frame >= frame)
      group_overtime_.pop_back();
    const auto [last, timer] = group_timers_[(frame - 1) % SAVES];
    group_timers_[frame % SAVES] = {frame, state.base.timer};
    if (last == frame - 1 && timer <= 1 && state.base.timer > timer && !state.base.game_set)
    {
      ExtraTime entry{frame, {}};
      for (u8 i = 0; i < state.count; ++i)
      {
        const auto& f = i < 2 ? state.base.fighter[i] : state.extra[i - 2];
        entry.scores[i * 2] = f.stocks;
        entry.scores[i * 2 + 1] = f.damage;
      }
      group_overtime_.push_back(entry);
    }
    return group_overtime_.size() >= OMC_BPP0_OVERTIME_LIMIT &&
           std::all_of(group_overtime_.end() - OMC_BPP0_OVERTIME_LIMIT, group_overtime_.end(),
                       [&](const auto& t) { return t.scores == group_overtime_.back().scores; });
  }
  bool drawn_ = false, replaying_ = false;
  bool code_set_ = false, no_pause_ = false, stage_hazards_ = false;
  bool pause_words_set_ = false;  // NoPause ran in this match
  mutable bool l1_unread_ = false;  // noted once a match
  std::array<CodeWord, 2> match_code_{{
      {0x800F16DC, 0x4800004C},  // the pause screen's snapshot: on as if not pressed
      {0x800377D4, 0x4E800020},  // the HOME Menu, loaded at every pause: not at all
  }};
  LoadWaitState load_wait_;
#if OMC_KIT_CARD
  std::optional<Card::Fingerprint> card_print_;  // config->fingerprint points here
#endif
  bool resimulating_ = false;
  s64 waited_ticks_ = 0;
  std::array<s64, SAVES> waited_{};
  std::optional<s64> waited_before_load_;
};
}  // namespace OmcKit

// The kit's list of modules, made from the file names: omc_kit_make_BrawlPPlus.
#ifdef OMC_KIT_BRAWL_ONLINE
#include "BrawlOnline.h"
using BrawlPPlus = OmcKit::BrawlOnline;
#else
using OmcKit::BrawlPPlus;
#endif
OMC_KIT_PROFILE(BrawlPPlus)
