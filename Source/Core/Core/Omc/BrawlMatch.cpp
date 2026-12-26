// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/BrawlMatch.h"

#include <algorithm>
#include <bit>
#include <cctype>
#include <charconv>
#include <deque>
#include <map>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "Common/Contains.h"
#include "Common/Logging/Log.h"
#include "Common/Swap.h"
#include "Core/Omc/Guest.h"
#include "Core/Omc/Picks.h"
#include "Core/Omc/TeamSetup.h"
#include "Core/Orca/Games/Brawl/OnlineRules.h"
#include "Core/Orca/Games/Brawl/PPlus/TeamRules.h"

namespace Omc
{
namespace
{
constexpr u32 SCENE_MANAGER_PTR = 0x805A0060;
constexpr u32 SCENE_OPERATOR_INFO = 0x68, INFO_FLAGS = 0x11B, INFO_QUIT = 0x30,
              INFO_STOP = 0x40;
constexpr u32 GAME_FRAME = 0x901812A0;
constexpr u32 PAD_CONFIG = 0x805B7480;
constexpr u32 PAD_STATUS = 0x805BAD00, PAD_STRIDE = 0x40, WII_PADS = 4;
constexpr u32 PAD_ERROR = 0x38, PAD_TYPE = 0x3F;
constexpr u32 PAD_SYSTEM_PTR = 0x805A0040;
constexpr u32 TASK_SCHEDULER_PTR = 0x805A0068;

// GameGlobal.
constexpr u32 GAME_GLOBAL_PTR = 0x805A00E0;
constexpr u32 GG_MODE_MELEE = 0x08, GG_SELECT_CHARS = 0x10, GG_SELECT_STAGE = 0x14;
constexpr u32 GG_SET_RULE = 0x1C, GG_RECORD = 0x24;
constexpr u32 RECORD_MENU = 0x810, RECORD_SCREEN = 0x28;
constexpr u8 SCREEN_BITS = 0xC0, SCREEN_WIDE = 0xC0;

// gfCameraManager, made once at boot: the screen's shape, the picture's scale and six cameras.
constexpr u32 CAMERA_MANAGER_PTR = 0x8059FFC0, CAMERA_SHAPE = 0x738, CAMERA_SCALE = 0x73C;
constexpr u32 CAMERA_ASPECT = 0xE4, CAMERA_SIZE = 0x134, CAMERAS = 6;
// The video mode the game runs in, and the game's table of picture widths and scales for each:
// 4:3 first, then 16:9.
constexpr u32 RENDER_MODE_PTR = 0x805A0098, RENDER_VI_X = 0x0A, RENDER_VI_WIDTH = 0x0E,
              RENDER_SCALE = 0x44, RENDER_FLAGS = 0x4C, RENDER_KIND = 0x50;
constexpr u8 RENDER_WIDE = 0x20;
constexpr u32 VI_WIDTHS = 0x80423488, VI_ROW = 16, VI_WIDE = 8, VI_SCALE = 4, VI_KINDS = 6;
constexpr u32 VI_FULL_WIDTH = 720;

constexpr u32 SELECT_STAGE_PICK = 0x22;
constexpr u32 SELECT_STAGE_HAZARDS = 0x25;  // 1: off
constexpr u32 SPECIAL_ROWS = 0x18, SPECIAL_ROWS_SIZE = 8;

// The select screen's players (gmSelCharData) and the match's (gmGlobalModeMelee).
constexpr u32 SELECT_TEAMS = 0x33, SELECT_PLAYERS = 0xB8, MATCH_PLAYERS = 0x98;
constexpr u32 MATCH_INIT = 0x08, MATCH_HAZARDS = 0x29, HAZARDS_OFF = 0x20, MATCH_ITEM_SWITCH = 0x30;
constexpr u32 INIT_TEAMS = 0x0B, INIT_STAGE_KIND = 0x12, INIT_VARIANT = 0x14;
constexpr u32 ALT_COSTUMES = 0x901C4618;  // Project+: a word per player, 1 the Z alt, 2 the R alt
constexpr u32 STAGE_BUTTONS = 0x800B9EA2;  // Project+: the buttons held on the stage picked

constexpr u32 CODE_MENU = 0x804E0000, CODE_MENU_SIZE = 0x2520, CODE_MENU_VALUE = 8;

// Project+'s stage parameter file, and what it picked for its stage.
constexpr u32 STEX = 0x8053F000, STEX_MAGIC = 0x53544558;
constexpr u32 STEX_STAGE = STEX - 0x80, STEX_PICKED = STEX - 0x7E;
constexpr u32 STEX_FLAGS = STEX + 0x14, STEX_OPERATION = STEX + 0x16, STEX_RANGE = STEX + 0x17;
constexpr u16 STEX_KEEP_SUBSTAGE = 0x20, STEX_DUAL_LOAD = 0x08;

u32 Global(const Guest& g, u32 offset)
{
  const auto gg = g.Ptr(GAME_GLOBAL_PTR);
  return gg ? g.Ptr(*gg + offset).value_or(0) : 0;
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

// The value lines of Project+'s Code Menu: their address and name. Their text starts with it.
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

// Lines of the same name take the record's values of that name in order.
template <typename Visit>
void VisitCodeMenu(const Guest& g, const omc_bpp0_setup& setup, Visit visit)
{
  std::map<std::string_view, std::deque<u32>> values;
  for (u32 i = 0; i < setup.n_code_menu; ++i)
    values[setup.code_menu[i].name].push_back(setup.code_menu[i].value);
  for (const auto& [address, name] : CodeMenuLines(g))
  {
    const auto it = values.find(name);
    if (it == values.end() || it->second.empty())
      continue;
    visit(address, name, it->second.front());
    it->second.pop_front();
  }
}

void WriteCodeMenu(const Guest& g, const omc_bpp0_setup& setup)
{
  VisitCodeMenu(g, setup, [&](u32 address, const std::string&, u32 value) {
    g.Set32(address + CODE_MENU_VALUE, value);
  });
  // Its salty runback and results skip read each machine's own pads: off.
  g.Set8(CODE_MENU + 0x08, 1);
  g.Set8(CODE_MENU + 0x0C, 1);
}

// gfTaskScheduler's lists; a task's name pointer is its first word.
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
      auto task = g.Ptr(scheduler + kind.head_base + 4 * i);
      while (task && seq.size() < 4096)
      {
        const auto name = g.Ptr(*task);
        seq.emplace_back(*task, name ? g.Str(*name, 48) : std::string());
        task = g.Ptr(*task + kind.next_off);
      }
    }
  }
  return out;
}

// Tasks that live only in the menus and never touch a match: one side may have one the other lacks
// (Brawl Online creates its Wi-Fi menu task, which the lists spell "muWifiIterface", the game's own
// spelling), and a match plays the same either way (a full 8:00 clock BO vs Orca, 996 checkpoints
// equal, 12-08; omc PRs 77 and 78). Skipped by name, never a refusal.
bool MenuOnlyTask(std::string_view name)
{
  return name == "muWifiIterface" || name == "muWifiInterfaceTask";
}

// Relinks the lists so the tasks both have are in `want`'s order (tasks of one name keep theirs); a
// task the record does not have keeps its place. Returns the tasks only one of them has, but for
// menu-only tasks, which go to *skipped.
std::string WriteTaskOrder(const Guest& g, TaskOrder want, std::string* skipped)
{
  const auto scheduler = g.Ptr(TASK_SCHEDULER_PTR);
  if (!scheduler)
    return "no task scheduler; ";
  const auto lists = ReadTaskLists(g, *scheduler);
  want.resize(lists.size());  // the record leaves the last, empty lists out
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
              fmt::format("task list {}: {} only in the record; ", li, name);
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
            fmt::format("task list {}: {} not in the record; ", li, name);
      }
      if (std::ranges::equal(order, lists[li], {}, {}, &std::pair<u32, std::string>::first))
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
}  // namespace

TaskOrder ReadTaskOrder(const Guest& g)
{
  TaskOrder order;
  if (const auto scheduler = g.Ptr(TASK_SCHEDULER_PTR))
    for (const auto& list : ReadTaskLists(g, *scheduler))
    {
      auto& names = order.emplace_back();
      for (const auto& entry : list)
        names.push_back(entry.second);
    }
  return order;
}

static bool CoversScheduler(const Guest& g, const TaskOrder& order)
{
  const auto local = ReadTaskOrder(g);
  if (local.empty() || local.size() != order.size())
    return false;
  for (size_t i = 0; i < local.size(); ++i)
    if (!std::ranges::is_permutation(local[i], order[i]))
      return false;
  return true;
}

bool ApplyTaskOrder(const Guest& g, const TaskOrder& order)
{
  std::string skipped;
  return CoversScheduler(g, order) && WriteTaskOrder(g, order, &skipped).empty();
}

TaskOrder TaskOrderOf(const omc_bpp0_setup& setup)
{
  // "task_order.<list>.<task name>", "#2" and up after a name its list already has; the value is the
  // task's place in the list.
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
    if (error != std::errc{} || list >= MAX_LISTS || end == rest.data() + rest.size() ||
        *end != '.')
    {
      continue;
    }
    std::string_view task = rest.substr(end + 1 - rest.data());
    task = task.substr(0, task.find('#'));
    if (out.size() <= list)
      out.resize(list + 1);
    if (out[list].size() <= place)
      out[list].resize(place + 1);
    out[list][place] = task;
  }
  return out;
}

static std::string TaskKey(size_t list, std::string_view name, u32 nth)
{
  return fmt::format("task_order.{}.{}{}", list, name, nth > 1 ? fmt::format("#{}", nth) : "");
}

constexpr size_t TASK_LIST_COUNT = TASK_LISTS[0].count + TASK_LISTS[1].count + TASK_LISTS[2].count;

bool ValidTaskOrder(const omc_bpp0_setup& setup, size_t entries)
{
  // TaskOrderOf tolerates older replay records. For teams every position must
  // round-trip, including the exact list index and duplicate-name suffix.
  const TaskOrder order = TaskOrderOf(setup);
  if (order.empty() || order.size() > TASK_LIST_COUNT)
    return false;
  size_t checked = 0;
  for (size_t list = 0; list < order.size(); ++list)
  {
    std::map<std::string_view, u32> seen;
    for (size_t place = 0; place < order[list].size(); ++place)
    {
      const auto& name = order[list][place];
      const auto* value = StartValue(setup, TaskKey(list, name, ++seen[name]));
      if (name.empty() || !value || *value != place)
        return false;
      ++checked;
    }
  }
  return checked == entries;
}

u32 StageKind(const omc_bpp0_setup& setup)
{
  return u32{setup.init_block[INIT_STAGE_KIND]} << 8 | setup.init_block[INIT_STAGE_KIND + 1];
}

u32 PlayedPorts(const omc_bpp0_setup& setup)
{
  u32 ports = 0;
  for (u32 i = 0; i < 4; ++i)
    ports |= Plays(setup.ports[i]) ? 1u << i : 0;
  return ports;
}

namespace
{
// Project+'s character select slots, one per square of the select's grid (its character id, the
// panel's +0x1B8): the match's character at +0, the costume list at +8.
constexpr u32 SLOTS = 0x80585B00, SLOT_SIZE = 0x10, SLOT_COSTUMES = 0x08, NUM_SLOTS = 0x39;

}  // namespace

// From Project+'s character select slots. Ported from Brawl Online's core.
constexpr u8 LIST_END = 0x0C;
static std::vector<u8> ReadCostumes(const Guest& g, u8 character, u32* address)
{
  constexpr u32 MAX_COSTUMES = 32;
  for (u32 slot = SLOTS; slot < SLOTS + NUM_SLOTS * SLOT_SIZE; slot += SLOT_SIZE)
  {
    const auto list = g.U8(slot) == character ? g.Ptr(slot + SLOT_COSTUMES) : std::nullopt;
    if (!list)
      continue;
    std::vector<u8> files;
    // Pairs: a colour, then the file.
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

std::vector<u8> CostumeFiles(const Guest& g, u8 character)
{
  return ReadCostumes(g, character, nullptr);
}

// Project+'s R and Z alternates, which every character has and no list names.
constexpr u8 ALT_R = 61, ALT_Z = 62;

// The agreed port records define a compact per-character palette in file
// number order. The CSS must translate these indices back to the same files
// while Versus builds the match, even if the local cosmetic lists differ.
static u8 TeamColour(const omc_bpp0_setup& setup, const omc_bpp0_port& port)
{
  return static_cast<u8>(std::ranges::count_if(setup.ports, [&](const auto& other) {
    return Plays(other) && other.character == port.character && other.costume < port.costume;
  }));
}

static std::optional<CostumeTables> TeamTables(const Guest& g, const omc_bpp0_setup& setup)
{
  CostumeTables tables;
  for (const auto& port : setup.ports)
  {
    if (!Plays(port) || TeamColour(setup, port) != 0)
      continue;
    u32 address = 0;
    const auto files = ReadCostumes(g, port.character, &address);
    if (files.empty())
      return std::nullopt;
    const u32 bytes = static_cast<u32>(2 * files.size() + 1);
    CostumeTable table{address, std::vector<u8>(bytes), std::vector<u8>(bytes)};
    if (!g.Read(address, table.original.data(), bytes) || table.original.back() != LIST_END)
      return std::nullopt;
    for (const auto& other : tables)
      if (address < other.address + other.original.size() && other.address < address + bytes)
        return std::nullopt;

    size_t count = 0;
    for (const auto& pick : setup.ports)
    {
      if (!Plays(pick) || pick.character != port.character)
        continue;
      const u8 colour = TeamColour(setup, pick);
      const bool alt = pick.costume == ALT_R || pick.costume == ALT_Z;
      if (colour >= files.size() || (!alt && !Common::Contains(files, pick.costume)))
        return std::nullopt;
      table.agreed[2 * colour] = colour;
      table.agreed[2 * colour + 1] = pick.costume;
      ++count;
    }
    if (count > files.size())
      return std::nullopt;
    // Only overwrite bytes owned by this list, including its terminator.
    table.agreed[2 * count] = LIST_END;
    tables.push_back(std::move(table));
  }
  return tables;
}

bool CanLoadTeamCostumes(const Guest& g, const omc_bpp0_setup& setup)
{
  return TeamTables(g, setup).has_value();
}

void RestoreCostumes(const Guest& g, CostumeTables& tables)
{
  for (const auto& table : tables)
    g.Write(table.address, table.original.data(), static_cast<u32>(table.original.size()));
  tables.clear();
}

PadLayout SelectedLayout(const Guest& g, u32 port, bool supported)
{
  if (!supported || port >= 4)
    return DEFAULT_LAYOUT;
  // NameTags.h: an index belongs only to this machine. No name, rumble or other
  // controller type is included in a pick. Re-read the table even for a reused index.
  u32 index;
  if (const auto scene = CurrentScene(g, "scSelctCharacter"))
  {
    const auto task = g.Ptr(*scene + 0x400);
    const auto area = task ? g.Ptr(*task + 0x44 + 4 * port) : std::nullopt;
    if (!area || g.U32(*area + 0x1b0) != port || g.U32(*area + 0x1b4) != 1 ||
        !g.Read(*area + 0x1c8, &index, sizeof(index)))
      return DEFAULT_LAYOUT;
    index = Common::swap32(index);
  }
  else
  {
    const u32 select = Global(g, GG_SELECT_CHARS);
    u8 tag;
    if (!select || !g.Read(select + SELECT_PLAYERS + port * PLAYER_SIZE + 0x18, &tag, 1))
      return DEFAULT_LAYOUT;
    index = tag;
  }
  const u32 records = Global(g, 0x28);
  if (!records || records % 4 || index >= 120)
    return DEFAULT_LAYOUT;
  const u32 tag = records + index * 0x124 + 0xe0;
  PadLayout layout;
  if (!g.U16(tag) || !g.Read(tag + 0x14, layout.data(), static_cast<u32>(layout.size())))
    return DEFAULT_LAYOUT;
  return CleanLayout(layout);
}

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
  if (files.empty() || costume == ALT_R || costume == ALT_Z || Common::Contains(files, costume))
    return costume;
  return files.front();
}

u8 CostumePlace(const Guest& g, u8 character, u8 costume)
{
  const std::vector<u8> files = CostumeFiles(g, character);
  const auto it = std::ranges::find(files, costume);
  return it == files.end() ? 0 : static_cast<u8>(it - files.begin());
}

u8 CostumeFile(const Guest& g, u8 character, u8 place)
{
  const std::vector<u8> files = CostumeFiles(g, character);
  return place < files.size() ? files[place] : place;
}

std::optional<u8> SlotCharacter(const Guest& g, u32 slot)
{
  if (slot >= NUM_SLOTS)
    return std::nullopt;
  const u8 character = g.U8(SLOTS + slot * SLOT_SIZE);
  return ValidCharacter(character) ? std::optional<u8>(character) : std::nullopt;
}

std::optional<u32> CharacterSlot(const Guest& g, u8 character)
{
  for (u32 slot = 0; slot < NUM_SLOTS; ++slot)
  {
    if (g.U8(SLOTS + slot * SLOT_SIZE) == character)
      return slot;
  }
  return std::nullopt;
}

SelectPanel ReadSelectPanel(const Guest& g, u32 port)
{
  // muSelCharTask and its players' areas (BrawlHeaders' muSelCharPlayerArea), and an area's hand.
  constexpr u32 SCENE_TASK = 0x400, TASK_AREAS = 0x44;
  constexpr u32 AREA_HAND = 0x1A8, AREA_KIND = 0x1B4, AREA_CHARACTER = 0x1B8, AREA_COSTUME = 0x1BC;
  constexpr u32 AREA_IN_HAND = 0x1F8, AREA_FLYING = 0x1F9;
  constexpr u32 HAND_TARGET = 0x80, HAND_X = 0x90, HAND_Y = 0x94, HAND_BUTTON = 0xAC;
  constexpr u32 HAND_PANEL = 0xB0;
  SelectPanel panel;
  const auto scene = CurrentScene(g, "scSelctCharacter");
  const auto task = scene ? g.Ptr(*scene + SCENE_TASK) : std::nullopt;
  const auto area = task && port < 4 ? g.Ptr(*task + TASK_AREAS + 4 * port) : std::nullopt;
  if (!area)
    return panel;
  panel.readable = true;
  panel.kind = g.U32(*area + AREA_KIND);
  panel.character = g.U32(*area + AREA_CHARACTER);
  panel.costume = g.U32(*area + AREA_COSTUME);
  panel.in_hand = g.U8(*area + AREA_IN_HAND) != 0;
  panel.flying = g.U8(*area + AREA_FLYING) != 0;
  panel.name_list = g.U32(*area + Orca::UX::Rules::CSS_AREA_NAME_LIST) != 0;
  if (const auto hand = g.Ptr(*area + AREA_HAND))
  {
    panel.hand = true;
    panel.hand_target = g.U32(*hand + HAND_TARGET);
    panel.hand_x = std::bit_cast<float>(g.U32(*hand + HAND_X));
    panel.hand_y = std::bit_cast<float>(g.U32(*hand + HAND_Y));
    panel.hand_button = g.U32(*hand + HAND_BUTTON);
    const u32 over = g.U32(*hand + HAND_PANEL);
    panel.hand_panel = over < 4 ? static_cast<int>(over) : -1;
  }
  return panel;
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

void ResetRoomSelection(const Guest& g, unsigned players)
{
  // Clear both the live select task and the backing GameGlobal objects. A select being
  // dismissed can copy the task back into GameGlobal, so repeat the latter at the main menu.
  if (const auto scene = CurrentScene(g, "scSelctCharacter"))
  {
    if (const auto task = g.Ptr(*scene + 0x400))
    {
      g.Set8(*task + 0x5c8, 0);
      g.Set8(*task + 0x5cb, 0);
      for (u32 port = 0; port < 4; ++port)
        if (const auto area = g.Ptr(*task + 0x44 + 4 * port))
          g.Set32(*area + 0x1c0, 0);
    }
  }
  const u32 select = Global(g, GG_SELECT_CHARS);
  const u32 match = Global(g, GG_MODE_MELEE);
  if (select)
    g.Set8(select + SELECT_TEAMS, 0);
  if (match)
    g.Set8(match + MATCH_INIT + INIT_TEAMS, 0);
  for (u32 port = 0; port < 4; ++port)
  {
    if (select)
    {
      const u32 player = select + SELECT_PLAYERS + port * PLAYER_SIZE;
      g.Set8(player + 0x0b, 0);
      g.Set8(player + 0x06, g.U8(player + 0x05));
      if (port >= players)
        g.Set8(player + 1, 3);
    }
    if (match)
    {
      const u32 player = match + MATCH_PLAYERS + port * PLAYER_SIZE;
      g.Set8(player + 0x0b, 0);
      if (port >= players)
      {
        g.Set8(player + 1, 3);
        // WriteMatchStart only assigns controller numbers to active ports.
        g.Set8(player + 0x07, 0);
      }
      g.Set8(player + 0x06, g.U8(player + 1) < 2 ?
                               CostumePlace(g, g.U8(player), g.U8(player + 5)) : 0);
    }
    // Same map as omc_bpp0_rules. In particular an unused player is 0xff, not P3 or P4.
    g.Set8(PAD_CONFIG + 0xb5 + port, port < players ? static_cast<u8>(port) : 0xff);
  }
}

void WriteSelectedPlayers(const Guest& g, const SelectedPlayers& players)
{
  if (const u32 select = Global(g, GG_SELECT_CHARS))
    g.Write(select + SELECT_PLAYERS, players.data(), sizeof(players));
}

// The same empty gmPlayerInitData for a new opponent and an unused match port.
static std::array<u8, PLAYER_SIZE> EmptyPlayer()
{
  std::array<u8, PLAYER_SIZE> player{};
  player[0] = 0x28;  // no fighter
  player[1] = 3;     // nobody
  player[0x18] = 0x78;
  player[0x1F] = 0x08;
  player[0x25] = 0x96;
  return player;
}

// gmPlayerInitData's kinds.
constexpr u8 RECORD_HUMAN = 0, RECORD_CPU = 1;

void SeatPlayers(const Guest& g, u8 ports)
{
  const u32 select = Global(g, GG_SELECT_CHARS);
  for (u8 port = 0; select && port < 4; ++port)
  {
    const u32 player = select + SELECT_PLAYERS + port * PLAYER_SIZE;
    if (!(ports >> port & 1) || g.U8(player + 1) != RECORD_CPU)
      continue;
    g.Set8(player + 1, RECORD_HUMAN);
    g.Set8(player + 7, port);
  }
}

void ClearCpuSeats(const Guest& g, u8 ports)
{
  if (!Global(g, GG_SELECT_CHARS))
    return;
  SeatPlayers(g, ports & 0b0001);
  auto players = ReadSelectedPlayers(g);
  const auto empty = EmptyPlayer();
  for (u8 port = 1; port < 4; ++port)
  {
    const auto player = players.begin() + port * PLAYER_SIZE;
    if (!(ports >> port & 1) || player[1] != RECORD_CPU)
      continue;
    std::copy(empty.begin(), empty.end(), player);
    g.Set32(ALT_COSTUMES + port * PLAYER_SIZE, 0);
  }
  WriteSelectedPlayers(g, players);
}

void ClearFriendSeats(const Guest& g)
{
  if (!Global(g, GG_SELECT_CHARS))
    return;
  auto players = ReadSelectedPlayers(g);
  const auto empty = EmptyPlayer();
  for (u8 port = 1; port < 4; ++port)
  {
    const auto player = players.begin() + port * PLAYER_SIZE;
    if (player[1] != RECORD_HUMAN)
      continue;
    std::copy(empty.begin(), empty.end(), player);
    g.Set32(ALT_COSTUMES + port * PLAYER_SIZE, 0);
  }
  WriteSelectedPlayers(g, players);
}

void SinglesCards::Prepare(const Guest& g, u8 own)
{
  // gmPlayerInitData carries the plate (five UTF-16 characters and a terminator) and the
  // selected tag index. Only keep text that belongs to the tag seen on our previous port.
  if (own > 1 || !Global(g, GG_SELECT_CHARS))
    return;
  constexpr u32 NAME = 0x0c, TAG = 0x18;
  std::array<u8, TAG - NAME> label{};
  auto players = ReadSelectedPlayers(g);
  if (m_port && m_tag < NONE)
  {
    const auto from = players.begin() + *m_port * PLAYER_SIZE;
    if (from[TAG] == m_tag && !from[TAG - 2] && !from[TAG - 1])
      std::copy_n(from + NAME, label.size(), label.begin());
    else if (from[TAG] < NONE)
      m_tag = NONE;  // The saved panel and the local hand disagree.
  }
  // A new Versus screen builds its cards from these records. Empty the remote
  // seat here, before a token can reserve a costume or leave a grid highlight.
  // On a port change never inherit the previous opponent's record as our own.
  const auto empty = EmptyPlayer();
  const auto local = players.begin() + own * PLAYER_SIZE;
  const auto remote = players.begin() + (1 - own) * PLAYER_SIZE;
  const u32 remote_alt = ALT_COSTUMES + (1 - own) * PLAYER_SIZE;
  if (m_port && *m_port != own)
  {
    // A CPU there was this player's own card too, its plate turned round.
    const bool taken = remote[1] == RECORD_HUMAN || remote[1] == RECORD_CPU;
    std::copy(empty.begin(), empty.end(), local);
    if (taken)
    {
      local[0] = remote[0];
      local[1] = RECORD_HUMAN;
      local[5] = remote[5];
      local[6] = remote[6];
      local[7] = own;
    }
    g.Set32(ALT_COSTUMES + own * PLAYER_SIZE, taken ? g.U32(remote_alt) : 0);
  }
  else if (local[1] == RECORD_CPU)
  {
    if (m_port || own == 0)
    {
      local[1] = RECORD_HUMAN;
      local[7] = own;
    }
    else
    {
      // Not seated yet, and P2: the CPU of a game against it. Its fighter isn't this player's.
      std::copy(empty.begin(), empty.end(), local);
      g.Set32(ALT_COSTUMES + own * PLAYER_SIZE, 0);
    }
  }
  std::copy(empty.begin(), empty.end(), remote);
  g.Set32(remote_alt, 0);
  std::copy(label.begin(), label.end(), local + NAME);
  local[TAG] = m_tag;
  WriteSelectedPlayers(g, players);
  m_port = own;
  m_joining = true;
}

void SinglesCards::Frame(const Guest& g)
{
  if (!m_port)
    return;
  const auto scene = CurrentScene(g, "scSelctCharacter");
  const auto task = scene ? g.Ptr(*scene + 0x400) : std::nullopt;
  if (!task)
    return;
  // muSelCharPlayerArea (NameTags.h). The simulated opponent never wears a local tag.
  constexpr u32 NO_TAG = 0xffffffff;
  for (u8 port = 0; port < 2; ++port)
  {
    const auto area = g.Ptr(*task + 0x44 + 4 * port);
    if (!area || g.U32(*area + 0x1b0) != port || g.U32(*area + 0x1b4) != 1)
      continue;
    const u32 at = *area + 0x1c8;
    if (port != *m_port)
    {
      if (g.U32(at) != NO_TAG)
        g.Set32(at, NO_TAG);
    }
    else if (std::exchange(m_joining, false))
    {
      g.Set32(at, m_tag < NONE ? m_tag : NO_TAG);
    }
    else
    {
      const u32 tag = g.U32(at);
      m_tag = tag < NONE ? static_cast<u8>(tag) : NONE;
    }
  }
}

std::optional<OwnMatchMenu> ReadOwnMatchMenu(const Guest& g, const omc_bpp0_setup& setup)
{
  OwnMatchMenu own;
  static_assert(sizeof(own.layouts) == sizeof(setup.pad_layout));
  if (!g.Read(PAD_CONFIG, own.layouts.data(), sizeof(own.layouts)) ||
      !g.Read(CODE_MENU + 8, &own.runback, 1) || !g.Read(CODE_MENU + 12, &own.skip, 1))
    return std::nullopt;

  VisitCodeMenu(g, setup, [&](u32 address, const std::string& name, u32) {
    own.lines.emplace(address, std::pair{name, g.U32(address + CODE_MENU_VALUE)});
  });
  return own;
}

void WriteOwnMatchMenu(const Guest& g, const OwnMatchMenu& own)
{
  // Copy the original live table verbatim, including the game's own Save flags.
  g.Write(PAD_CONFIG, own.layouts.data(), sizeof(own.layouts));
  for (const auto& [address, name] : CodeMenuLines(g))
  {
    const auto it = own.lines.find(address);
    if (it != own.lines.end() && it->second.first == name)
      g.Set32(address + CODE_MENU_VALUE, it->second.second);
  }
  g.Set8(CODE_MENU + 8, own.runback);
  g.Set8(CODE_MENU + 12, own.skip);
}

std::optional<OwnRules> ReadOwnRules(const Guest& g, bool capture_screen)
{
  const u32 rule = Global(g, GG_SET_RULE), record = Global(g, GG_RECORD);
  const u32 stage = Global(g, GG_SELECT_STAGE);
  static_assert(SPECIAL_ROWS + SPECIAL_ROWS_SIZE <= sizeof(OwnRules::rule));
  OwnRules own;
  if (!rule || !record || !stage || !g.Read(rule, own.rule.data(), static_cast<u32>(own.rule.size())))
    return std::nullopt;
  own.items = g.U8(record + RECORD_MENU);
  if (capture_screen)
    own.screen = g.U8(record + RECORD_MENU + RECORD_SCREEN) & SCREEN_BITS;
  own.hazards_off = g.U8(stage + SELECT_STAGE_HAZARDS);
  return own;
}

void WriteOwnRules(const Guest& g, const OwnRules& own)
{
  const u32 rule = Global(g, GG_SET_RULE), record = Global(g, GG_RECORD);
  const u32 stage = Global(g, GG_SELECT_STAGE);
  if (rule)
    g.Write(rule, own.rule.data(), static_cast<u32>(own.rule.size()));
  if (record)
  {
    g.Set8(record + RECORD_MENU, own.items);
    if (own.screen)
    {
      const u32 screen = record + RECORD_MENU + RECORD_SCREEN;
      g.Set8(screen, static_cast<u8>((g.U8(screen) & ~SCREEN_BITS) | *own.screen));
    }
  }
  if (stage)
    g.Set8(stage + SELECT_STAGE_HAZARDS, own.hazards_off);
}

bool WriteMatchSetup(const Guest& g, const omc_bpp0_setup& setup, CostumeTables* saved)
{
  const u32 select = Global(g, GG_SELECT_CHARS), rule = Global(g, GG_SET_RULE);
  const u32 stage = Global(g, GG_SELECT_STAGE), record = Global(g, GG_RECORD);
  if (!select || !rule || !stage || !record)
    return false;
  // Every player record starts from the empty one, so nothing of this machine's own character
  // select (a name tag and its controls, rumble) gets into the match.
  const bool teams = setup.init_block[INIT_TEAMS] != 0;
  if (teams)
  {
    auto tables = TeamTables(g, setup);
    if (!tables)
      return false;
    for (const auto& table : *tables)
      g.Write(table.address, table.agreed.data(), static_cast<u32>(table.agreed.size()));
    if (saved)
      *saved = std::move(*tables);
  }
  for (u32 i = 0; i < 4; ++i)
  {
    const omc_bpp0_port& port = setup.ports[i];
    auto p = EmptyPlayer();
    if (Plays(port))
    {
      p[0x00] = port.character;
      p[0x01] = port.state;
      p[0x05] = p[0x06] = teams ? TeamColour(setup, port) :
                                  CostumePlace(g, port.character, port.costume);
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
  return true;
}

void SetHostRulesForTest(const Guest& g, u8 stocks, u8 minutes, u8 items, bool hazards)
{
  const u32 r = Global(g, GG_SET_RULE), record = Global(g, GG_RECORD);
  const u32 stage = Global(g, GG_SELECT_STAGE);
  if (!r || !record)
    return;
  g.Set8(r + 0x02, 1);  // stock match
  g.Set8(r + 0x04, stocks);
  g.Set8(r + 0x08, minutes);
  g.Set8(record + RECORD_MENU, items);
  if (stage)
    g.Set8(stage + SELECT_STAGE_HAZARDS, hazards ? 0 : 1);
}

bool ReadHostRules(const Guest& g, std::array<u8, 0x10>* rule, u8* items, u8* hazards)
{
  const u32 r = Global(g, GG_SET_RULE), record = Global(g, GG_RECORD);
  const u32 stage = Global(g, GG_SELECT_STAGE);
  if (!r || !record || !g.Read(r, rule->data(), static_cast<u32>(rule->size())))
    return false;
  *items = g.U8(record + RECORD_MENU);
  const u8 off = stage ? g.U8(stage + SELECT_STAGE_HAZARDS) : 1;  // no stage select: as 1v1, off
  *hazards = off == 0 ? 0 : off == 1 ? static_cast<u8>(HAZARDS_OFF) : 0xFF;
  return true;
}

namespace
{
std::string Stocks(u32 n)
{
  return std::to_string(n) + (n == 1 ? " stock" : " stocks");
}
}  // namespace

std::vector<std::string> RulesLeft(std::array<u8, 0x10> rule, u8 items, u8 hazards)
{
  // What omc_bpp0_friends_rules left at 1v1's value, each set to 1v1's in turn until it takes the rest.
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
      hazards = static_cast<u8>(HAZARDS_OFF);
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

// What the game's own aspect setter (0x8001A108) leaves behind for 16:9, without its call that sets
// up the video output again: that only moves the picture's edges on a TV.
static void WriteWideCamera(const Guest& g)
{
  const auto manager = g.Ptr(CAMERA_MANAGER_PTR), mode = g.Ptr(RENDER_MODE_PTR);
  const u32 kind = mode ? g.U32(*mode + RENDER_KIND) : VI_KINDS;
  if (!manager || kind >= VI_KINDS)
    return;
  const u32 row = VI_WIDTHS + kind * VI_ROW + VI_WIDE;
  const u16 width = g.U16(row);
  const float scale = std::bit_cast<float>(g.U32(row + VI_SCALE));
  if (width == 0 || width > VI_FULL_WIDTH || !(scale > 0.5f && scale <= 1.0f))
    return;

  constexpr float SHAPE = 16.0f / 9.0f;
  const float before = std::bit_cast<float>(g.U32(*manager + CAMERA_SHAPE));
  g.Set8(*mode + RENDER_FLAGS, static_cast<u8>(g.U8(*mode + RENDER_FLAGS) | RENDER_WIDE));
  g.Set32(*mode + RENDER_SCALE, std::bit_cast<u32>(scale));
  g.Set16(*mode + RENDER_VI_WIDTH, width);
  g.Set16(*mode + RENDER_VI_X, static_cast<u16>((VI_FULL_WIDTH - width) / 2));
  g.Set32(*manager + CAMERA_SCALE, std::bit_cast<u32>(scale));
  g.Set32(*manager + CAMERA_SHAPE, std::bit_cast<u32>(SHAPE));
  for (u32 i = 0; i < CAMERAS; ++i)
    g.Set32(*manager + CAMERA_ASPECT + i * CAMERA_SIZE, std::bit_cast<u32>(SHAPE * scale));
  if (before != SHAPE)
    NOTICE_LOG_FMT(ROLLBACK, "omc: camera {:.3f} -> 16:9 for the match", before);
}

bool WritePadLayouts(const Guest& g, const omc_bpp0_setup& setup)
{
  // Also covers recordings, which do not go through the live proposal check.
  std::array<PadLayout, 4> layouts;
  for (size_t port = 0; port < layouts.size(); ++port)
    layouts[port] = CleanLayout(setup.pad_layout[port]);
  static_assert(sizeof(layouts) == sizeof(setup.pad_layout));
  return g.Write(PAD_CONFIG, layouts.data(), sizeof(layouts));
}

bool WriteMatchStart(const Guest& g, const omc_bpp0_setup& setup, bool start_memory,
                     omc_bpp0_seed_phase phase)
{
  const u32 match = Global(g, GG_MODE_MELEE);
  if (!match)
    return false;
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
      g.Set8(p + 0x06, setup.init_block[INIT_TEAMS] ? TeamColour(setup, port) :
                                                    CostumePlace(g, port.character, port.costume));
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
  // A screen KO places the fighter from the camera, so every machine plays with the same one: 16:9.
  // The setting alone isn't enough. The game reads it for its camera only at boot, and Options >
  // Screen changes the running camera at once.
  if (const u32 record = Global(g, GG_RECORD))
  {
    const u32 screen = record + RECORD_MENU + RECORD_SCREEN;
    g.Set8(screen, static_cast<u8>((g.U8(screen) & ~SCREEN_BITS) | SCREEN_WIDE));
  }
  WriteWideCamera(g);
  WritePadLayouts(g, setup);
  if (setup.init_block[INIT_TEAMS] || std::popcount(PlayedPorts(setup)) > 2)
    Orca::UX::TeamRules::WritePlayerPads(g, setup);
  return SeedMatch(g, setup, start_memory, phase);
}

bool SeedMatch(const Guest& g, const omc_bpp0_setup& setup, bool start_memory,
               omc_bpp0_seed_phase phase)
{
  return omc_bpp0_seed_to_ram(&setup, start_memory, phase, Guest::ReadFn, Guest::WriteFn,
                              const_cast<Guest*>(&g)) == 0;
}

static void PinVariant(const Guest& g, u8 agreed, bool file_load)
{
  const u32 match = Global(g, GG_MODE_MELEE);
  if (!match || g.U32(STEX) != STEX_MAGIC ||
      g.U16(STEX_STAGE) != g.U16(match + MATCH_INIT + INIT_STAGE_KIND))
  {
    return;
  }
  const u8 operation = g.U8(STEX_OPERATION);
  // Only where Project+ picks the substage at random.
  if ((g.U16(STEX_FLAGS) & (STEX_KEEP_SUBSTAGE | STEX_DUAL_LOAD)) || operation == 0 ||
      operation == 0xFF || agreed >= g.U8(STEX_RANGE))
  {
    return;
  }
  // A file loaded already has its substage: the one picked for it.
  const u8 picked = g.U8(STEX_PICKED);
  const u8 now = file_load || picked == 0xFF ? agreed : picked;
  g.Set8(STEX_PICKED, now);
  g.Set8(match + MATCH_INIT + INIT_VARIANT, now);
}

void PinSubstage(const Guest& g, const omc_bpp0_setup& setup, bool file_load)
{
  PinVariant(g, setup.init_block[INIT_VARIANT], file_load);
}

void PinNetworkSubstage(const Guest& g, u32 seed, bool file_load)
{
  if (const u8 range = g.U8(STEX_RANGE))
    PinVariant(g, static_cast<u8>((seed >> 8) % range), file_load);
}

namespace
{
std::string SceneName(const Guest& g, u32 which)
{
  const auto manager = g.Ptr(SCENE_MANAGER_PTR);
  const auto scene = manager ? g.Ptr(*manager + which) : std::nullopt;
  const auto name = scene ? g.Ptr(*scene) : std::nullopt;
  return name ? g.Str(*name, 32) : std::string();
}
}  // namespace

std::optional<u32> CurrentScene(const Guest& g, std::string_view name)
{
  if (SceneName(g, 4) != name)
    return std::nullopt;
  const auto manager = g.Ptr(SCENE_MANAGER_PTR);
  return manager ? g.Ptr(*manager + 4) : std::nullopt;
}

std::optional<u32> MakePlainVersusSelect(const Guest& g)
{
  // Orca's patch (RSBE01.patches) keeps the main menu's pick in sqVsMelee; CssTitle.cpp reads it.
  constexpr u32 MANAGER_SEQUENCE = 0x10, SEQUENCE_PICK = 0x18, CASUAL = 30, BO_CASUAL = 32;
  if (SceneName(g, 4) != "scSelctCharacter" || SceneName(g, MANAGER_SEQUENCE) != "sqVsMelee")
    return std::nullopt;
  const auto manager = g.Ptr(SCENE_MANAGER_PTR);
  const auto sequence = manager ? g.Ptr(*manager + MANAGER_SEQUENCE) : std::nullopt;
  if (!sequence)
    return std::nullopt;
  const u32 pick = g.U32(*sequence + SEQUENCE_PICK);
  if (pick != CASUAL && pick != BO_CASUAL)
    return std::nullopt;
  g.Set32(*sequence + SEQUENCE_PICK, 0);
  return pick;
}

bool FirstMenuFrame(const Guest& g, bool& reached)
{
  if (reached)
    return false;
  reached = CurrentScene(g, "muMenuMain") || CurrentScene(g, "scSelctCharacter") ||
            CurrentScene(g, "scSelStage") || InMatchScene(g);
  return reached;
}

bool InMatchScene(const Guest& g)
{
  return SceneName(g, 4) == "scMelee";
}

bool AroundResults(const Guest& g)
{
  const std::string scene = SceneName(g, 4);
  return scene == "scVsResult" || scene == "scMemoryChange";
}

std::string PendingScene(const Guest& g)
{
  return SceneName(g, 8);
}

bool MatchScenePending(const Guest& g)
{
  return PendingScene(g) == "scMelee";
}

u32 GameFrame(const Guest& g)
{
  return g.U32(GAME_FRAME + 4);
}

static std::optional<u32> MatchInfo(const Guest& g)
{
  const auto scene = CurrentScene(g, "scMelee");
  const auto info = scene ? g.Ptr(*scene + SCENE_OPERATOR_INFO) : std::nullopt;
  const auto name = info ? g.Ptr(*info) : std::nullopt;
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

bool FightHudVisible(const Guest& g)
{
  // Project+ 3.2.1's dnet.cmnu (OnlineRules::CodeMenuDefaults). A missing menu isn't HUD off.
  constexpr u32 ROOT = 0x804E07D8, HUD = 0x804E0ECC;
  return InFight(g) && (g.U32(CODE_MENU + 4) != ROOT || g.U32(HUD) != 0);
}

// After Brawl Online's core (GPL-2.0-or-later, commit 051ceb8d), as is SceneShowsGameSet.
bool SuddenDeathFollows(const Guest& g)
{
  constexpr u32 SCENE_RULE = 0x54, RULE_MODE = 0x44, RULE_RESULT = 0xCC;
  const auto scene = CurrentScene(g, "scMelee");
  const auto rule = scene ? g.Ptr(*scene + SCENE_RULE) : std::nullopt;
  const auto mode = rule ? g.Ptr(*rule + RULE_MODE) : std::nullopt;
  const auto result = rule ? g.Ptr(*rule + RULE_RESULT) : std::nullopt;
  if (!mode || !result)
    return false;
  const u32 kind = g.U8(*mode + 8) >> 2 & 0x3F;
  constexpr std::array<u32, 6> KINDS{0x00, 0x01, 0x0E, 0x17, 0x18, 0x1C};
  if (std::find(KINDS.begin(), KINDS.end(), kind) == KINDS.end() || g.U8(*mode + 0x14) != 0)
    return false;
  // Players in first place, or teams.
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
  constexpr u32 PAUSE_RULE = 0x80584084, HOLD_TO_PAUSE = 2, PAUSE_STATUS = 0x805A00D0;
  if (g.U32(PAUSE_RULE) != HOLD_TO_PAUSE)
    return false;
  const auto manager = g.Ptr(PAUSE_STATUS);
  const auto status = manager ? g.Ptr(*manager + 0x18) : std::nullopt;
  return !status || g.U32(*status + 0x3C) != 1;
}

void RequestQuit(const Guest& g)
{
  if (const auto info = MatchInfo(g))
    g.Set8(*info + INFO_FLAGS, g.U8(*info + INFO_FLAGS) | INFO_QUIT | INFO_STOP);
}

bool AtBarrier(const Guest& g)
{
  return GameFrame(g) == 1 && g.U32(GAME_FRAME + 0x14) > 1;
}

std::string SetupDifference(const Guest& g, const omc_bpp0_setup& setup)
{
  const auto here = std::make_unique<omc_bpp0_setup>();
  if (omc_bpp0_setup_from_ram(here.get(), Guest::ReadFn, const_cast<Guest*>(&g)) != 0)
    return "unreadable";
  std::string out;
  const auto compare = [&](std::string_view name, const void* a, const void* b, size_t size) {
    const auto* x = static_cast<const u8*>(a);
    const auto* y = static_cast<const u8*>(b);
    for (size_t i = 0; i < size; ++i)
    {
      if (x[i] != y[i])
        out += fmt::format("{}+{:#x} {:02x} (record {:02x}); ", name, i, x[i], y[i]);
    }
  };
  compare("init", here->init_block, setup.init_block, sizeof(setup.init_block));
  compare("players", here->ports, setup.ports, sizeof(setup.ports));
  if (setup.init_block[INIT_TEAMS])
  {
    const u32 players = Global(g, GG_MODE_MELEE) + MATCH_PLAYERS;
    for (u32 i = 0; i < 4; ++i)
    {
      const auto& port = setup.ports[i];
      if (!Plays(port))
        continue;
      const u8 colour = TeamColour(setup, port);
      const auto files = CostumeFiles(g, port.character);
      if (g.U8(players + i * PLAYER_SIZE + 6) != colour || colour >= files.size() ||
          files[colour] != port.costume)
        out += fmt::format("player {} colour; ", i);
    }
  }
  compare("handicap", here->handicap, setup.handicap, sizeof(setup.handicap));
  compare("pad layout", here->pad_layout, setup.pad_layout, sizeof(setup.pad_layout));
  compare("player pad", here->player_pad, setup.player_pad, sizeof(setup.player_pad));
  compare("set rule", here->set_rule, setup.set_rule, sizeof(setup.set_rule));
  compare("hazards", &here->hazards_off, &setup.hazards_off, 1);
  compare("items", here->item_switch, setup.item_switch, sizeof(setup.item_switch));
  std::map<std::string_view, std::deque<u32>> values;
  for (u32 i = 0; i < setup.n_code_menu; ++i)
    values[setup.code_menu[i].name].push_back(setup.code_menu[i].value);
  for (u32 i = 0; i < here->n_code_menu; ++i)
  {
    const auto& line = here->code_menu[i];
    auto& queue = values[line.name];
    if (queue.empty())
    {
      out += fmt::format("code menu \"{}\" not in the record; ", line.name);
      continue;
    }
    if (queue.front() != line.value)
      out += fmt::format("code menu \"{}\" {} (record {}); ", line.name, line.value, queue.front());
    queue.pop_front();
  }
  return out;
}

bool FeedsGpuEveryFrame(const omc_bpp0_setup& setup)
{
  const u32* const value = StartValue(setup, FEEDS_GPU);
  return value && *value != 0;
}

bool ReadSetup(const Guest& g, omc_bpp0_setup* setup, bool start_memory)
{
  const auto ctx = const_cast<Guest*>(&g);
  bool ok = omc_bpp0_setup_from_ram(setup, Guest::ReadFn, ctx) == 0 &&
            omc_bpp0_start_from_ram_ex(setup, start_memory, Guest::ReadFn, ctx) == 0;
  const auto add = [&](const std::string& name, u32 value) {
    ok &= omc_bpp0_add_value(setup->start, &setup->n_start, name.c_str(), value) == 0;
  };
  add("stage_buttons", g.U16(STAGE_BUTTONS));
  for (u32 i = 0; i < 4; ++i)
    add(fmt::format("alt_costume.{}", i), g.U32(ALT_COSTUMES + i * PLAYER_SIZE));
  const auto scheduler = g.Ptr(TASK_SCHEDULER_PTR);
  if (!scheduler)
    return false;
  const auto lists = ReadTaskLists(g, *scheduler);
  for (size_t list = 0; list < lists.size(); ++list)
  {
    std::map<std::string_view, u32> seen;
    for (size_t place = 0; place < lists[list].size(); ++place)
    {
      const std::string& name = lists[list][place].second;
      add(TaskKey(list, name, ++seen[name]), static_cast<u32>(place));
    }
  }
  return ok;
}

std::string WriteBarrier(const Guest& g, const omc_bpp0_setup& setup, std::string* skipped)
{
  std::string ignored, refused;
  WriteBarrier(g, setup, false, &refused, skipped ? skipped : &ignored);
  return refused;
}

bool WriteBarrier(const Guest& g, const omc_bpp0_setup& setup, bool start_memory,
                  std::string* refused, std::string* skipped)
{
  if (omc_bpp0_start_to_ram_ex(&setup, start_memory, Guest::ReadFn, Guest::WriteFn,
                               const_cast<Guest*>(&g)) != 0)
  {
    *refused += "start values; ";
    if (start_memory || omc_bpp0_start_memory(&setup) != 0)
      return false;
  }
  if (TaskOrder tasks = TaskOrderOf(setup); !tasks.empty())
    *refused += WriteTaskOrder(g, std::move(tasks), skipped);
  return true;
}

std::vector<u8> TeamSetup::CaptureBarrier(const Guest& g) const
{
  if (!m_peers.IsHost() || m_record.empty())
    return {};
  auto setup = std::make_unique<omc_bpp0_setup>();
  auto loaded = std::make_unique<omc_bpp0_setup>();
  if (omc_bpp0_setup_decode(setup.get(), m_record.data(), m_record.size()) != 0 ||
      !SetupDifference(g, *setup).empty() || !ReadSetup(g, loaded.get()))
    return {};

  // Keep the agreed code-menu defaults, including lines absent from this menu.
  // Never copy the host's mutable rules or pad configuration over the agreement.
  setup->n_start = loaded->n_start;
  std::copy_n(loaded->start, loaded->n_start, setup->start);
  if (omc_bpp0_add_value(setup->start, &setup->n_start, FEEDS_GPU, 1) != 0)
    return {};
  std::vector<u8> record(OMC_BPP0_MAX_SETUP);
  record.resize(omc_bpp0_setup_encode(setup.get(), record.data(), record.size()));
  if (!Orca::UX::TeamRules::CheckLoaded(m_record, record))
    return {};
  return record;
}

bool TeamSetup::ApplyBarrier(const Guest& g, std::span<const u8> complete,
                             const SetupDigest& digest) const
{
  return BarrierHash(complete) == digest && WriteLoaded(g, complete);
}

bool TeamSetup::WriteLoaded(const Guest& g, std::span<const u8> complete, bool* wrote) const
{
  auto setup = std::make_unique<omc_bpp0_setup>();
  if (omc_bpp0_setup_decode(setup.get(), complete.data(), complete.size()) != 0 ||
      !SetupDifference(g, *setup).empty())
    return false;
  // Check even the trailing lists omitted by the record before writing any RAM.
  auto order = TaskOrderOf(*setup);
  order.resize(TASK_LIST_COUNT);
  if (!CoversScheduler(g, order))
    return false;
  if (wrote)
    *wrote = true;
  return WriteBarrier(g, *setup).empty();
}

u32 QuitButtons(const Guest& g, u32 type)
{
  constexpr u32 QUIT_MASKS = 0x80408C28;
  return g.U32(QUIT_MASKS + 4 * (type < 4 ? type : 0));
}

bool HoldsQuit(const Guest& g, const Pads::value_type& pad)
{
  const u32 quit = QuitButtons(g, Common::swap32(pad.data() + 0x3C));
  return quit && (Common::swap32(pad.data()) & quit) == quit;
}

// Project+'s pause rule word and its four hold timers.
static void WritePauseWords(const Guest& g, u32 timer)
{
  constexpr u32 HOLD = 0x80584080;
  g.Set32(HOLD + 4, 0);
  for (u32 port = 0; port < 4; ++port)
    g.Set32(HOLD + 8 * port, timer);
}

void ClearNoPause(const Guest& g)
{
  WritePauseWords(g, 0);
}

void ApplyNoPause(const Guest& g, Pads& pads, u32 live_ports)
{
  // Project+'s pad hook must let raw Start through to the session. These are rollback
  // words, outside the agreed setup and bpp0 L1.
  constexpr u32 START = 0x1000;
  WritePauseWords(g, START_HOLD);

  // Brawl Online's clientPause checks each present controller before stripping Start.
  // Mark the quit only. The game must keep running until the session confirms it.
  for (u32 port = 0; port < 4; ++port)
  {
    const auto& pad = pads[port];
    if (!(live_ports & (1u << port)) || !(Common::swap32(pad.data()) & START) || !HoldsQuit(g, pad))
      continue;
    if (const auto info = MatchInfo(g))
    {
      const u8 flags = g.U8(*info + INFO_FLAGS);
      if (!(flags & (INFO_QUIT | INFO_STOP)))
        g.Set8(*info + INFO_FLAGS, flags | INFO_QUIT);
    }
    break;
  }

  // Six big-endian button words per slot (current through pressed2). Clear the copies
  // already in gfPadSystem too, including the system pads and their edge history.
  for (auto& pad : pads)
    for (u32 i = 0; i < 6; ++i)
      pad[4 * i + 2] &= static_cast<u8>(~(START >> 8));
  if (const auto ps = g.Ptr(PAD_SYSTEM_PTR))
  {
    for (u32 offset = 0x44; offset < 0x944; offset += PAD_STRIDE)
    {
      for (u32 i = 0; i < 6; ++i)
      {
        const u32 address = *ps + offset + 4 * i;
        const u32 buttons = g.U32(address);
        if (buttons & START)
          g.Set32(address, buttons & ~START);
      }
    }
  }
}

void WritePads(const Guest& g, const Pads& pads)
{
  // Each player's record goes into their GameCube pad, or their Wii Remote pad for a Wii
  // controller; the other of the two reads as unplugged.
  for (u32 port = 0; port < 4; ++port)
  {
    const auto& record = pads[port];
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

void StopPadQueue(const Guest& g)
{
  // With this bit the game fills its pads from a queue of the pad thread's samples, whose timing is
  // the machine's; without it, from the slots WritePads wrote.
  if (const auto pads = g.Ptr(PAD_SYSTEM_PTR))
    g.Set8(*pads + 0x34, static_cast<u8>(g.U8(*pads + 0x34) & ~0x08));
}
}  // namespace Omc
