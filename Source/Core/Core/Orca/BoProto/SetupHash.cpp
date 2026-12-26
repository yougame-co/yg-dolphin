// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BoProto/SetupHash.h"

#include <algorithm>
#include <array>
#include <string_view>

#include <xxhash.h>

#include "Core/Orca/BoProto/Types.h"

namespace Orca::BoProto
{
namespace
{
using namespace SetupRanges;
using Bytes = std::span<const std::uint8_t>;
using Key = std::vector<std::uint8_t>;

std::uint32_t BE(Bytes bytes, size_t offset = 0, size_t size = 4)
{
  std::uint32_t value = 0;
  for (auto b : bytes.subspan(offset, size))
    value = (value << 8) | b;
  return value;
}

Bytes Get(const SetupRead& read, SetupRange range, std::uint32_t base = 0)
{
  const std::uint64_t start = std::uint64_t{base} + range.address;
  const auto end = start + range.size;
  if (!((start >= 0x80000000 && end <= 0x81800000) || (start >= 0x90000000 && end <= 0x94000000)))
    return {};
  const auto bytes = read(static_cast<std::uint32_t>(start), range.size);
  return bytes.size() >= range.size ? bytes.first(range.size) : Bytes{};
}

std::uint32_t Pointer(const SetupRead& read, SetupRange range, std::uint32_t base = 0)
{
  const auto bytes = Get(read, range, base);
  const auto ptr = bytes.empty() ? 0 : BE(bytes);
  return ((ptr >= 0x80000000 && ptr < 0x81800000) || (ptr >= 0x90000000 && ptr < 0x94000000)) ?
             ptr :
             0;
}

void Append(Key& key, Bytes bytes)
{
  if (!bytes.empty())
    key.insert(key.end(), bytes.begin(), bytes.end());
}

void AppendPads(Key& key, Bytes pads)
{
  if (pads.empty())
    return;
  const auto mapping = pads.subspan(0xb5, 4);
  for (size_t i = 0; i < 4; ++i)
  {
    if (std::find(mapping.begin(), mapping.end(), 4 + i) == mapping.end())
    {
      Append(key, pads.subspan(i * 12, 12));
      continue;
    }
    const auto hash = XXH3_128bits(pads.data() + 0x30 + i * 0x21, 0x21);
    for (int shift = 56; shift >= 0; shift -= 8)
      key.push_back(static_cast<std::uint8_t>(hash.high64 >> shift));
    for (int shift = 56; shift >= 32; shift -= 8)
      key.push_back(static_cast<std::uint8_t>(hash.low64 >> shift));
  }
  Append(key, mapping);
}

// dnet.cmnu pages and lines are variable length, including on builds with extra characters.
void AppendMenu(Key& key, Bytes menu)
{
  if (menu.empty())
    return;
  const auto main = BE(menu, 4);
  const auto end = menu.size() - 0x20;
  if (main < MENU.address + 0x40 || main >= MENU.address + end || (main & 3))
    return;
  size_t next = main - MENU.address;
  if (BE(menu, next, 2) != 0)
    return;
  while (next < end)
  {
    if (BE(menu, next, 2) == 0)
      next += 0x14;
    if (next >= end)
      break;
    const auto line = menu.subspan(next);
    const auto size = BE(line, 0, 2);
    const auto type = line[2];
    if (size < 8 || (size & 3) || type > 8)
      break;
    next += size;
    const auto text = BE(line, 5, 2);
    if (type > 2 || size < 0x20 || size > 0x1000 || size > line.size() || text < 0x1c ||
        text >= size)
      continue;
    const auto options = BE(line, 0x18);
    if (type == 0 ? options < MENU.address || options >= MENU.address + MENU.size : text != 0x20)
      continue;
    const std::string_view label(reinterpret_cast<const char*>(line.data() + text), size - text);
    const auto stop = label.find('%');
    const auto name = label.substr(0, stop);
    if (stop == std::string_view::npos ||
        !((label[0] >= 'A' && label[0] <= 'Z') || (label[0] >= 'a' && label[0] <= 'z')) ||
        std::any_of(name.begin(), name.end(), [](unsigned char c) { return c < 32 || c > 126; }) ||
        name.find("Character Select") != std::string_view::npos)
      continue;

    // Only Character Select disappears. The other two retain their positions.
    if (name.starts_with("Volume Ratio:"))
      key.insert(key.end(), {0x42, 0x48, 0, 0});
    else
      Append(key, line.subspan(name.starts_with("Autoskip Results Screen:") ? 0x10 : 8, 4));
  }
}

void AppendSpecial(Key& key, const SetupRead& read, Bytes melee, Bytes rows)
{
  if (std::all_of(rows.begin(), rows.end(), [](auto b) { return b == 0; }))
    return;
  Append(key, rows);
  for (size_t i = 0; i < 4; ++i)
  {
    const auto player = melee.subspan(0x98 + i * 0x5c);
    key.push_back(player[0x1b] & 0xbf);
    key.push_back(player[0x1c]);
    Append(key, player.subspan(0x22, 4));
    Append(key, player.subspan(0x3c, 8));
    Append(key, player.subspan(0x48, 4));
  }
  Append(key, melee.subspan(0x50, 4));
  // GameplaySession reads the branch instruction via Guest::Ptr32, which accepts only
  // MEM1/MEM2 addresses. A PowerPC branch (opcode 18) cannot pass that check in 0.2.49.
  const auto hook = Pointer(read, SPECIAL_HOOK);
  if (rows[7] == 2 && (hook >> 26) == 18)
  {
    Append(key, Get(read, ALL_STAR));
    Append(key, Get(read, ALL_STAR_MORE));
  }
}
}  // namespace

std::uint32_t FindSession(const SetupRead& read)
{
  // PPOnline.rel module 20560. Section addresses are absolute after OSLink.
  auto module = Pointer(read, MODULES);
  for (int count = 0; module && count < 64; ++count)
  {
    const auto rel = Get(read, {module, 0x40});
    if (rel.empty())
      return 0;
    module = BE(rel, 4);
    if (BE(rel) != 20560)
      continue;
    const auto n = BE(rel, 0xc);
    if (n == 0 || n > 32)
      return 0;
    const auto sections = Get(read, {BE(rel, 0x10), n * 8});
    for (size_t i = 0; i < sections.size(); i += 8)
    {
      const auto addr = BE(sections, i);
      const auto size = BE(sections, i + 4);
      if ((addr & 1) || size < 0x434)
        continue;
      const auto data = Get(read, {addr, size});
      for (size_t pos = 0; pos + 0x24 <= data.size(); pos += 4)
      {
        const auto h = data.subspan(pos);
        if (BE(h) != 0x50504f4d)
          continue;
        const auto version = BE(h, 4, 2);
        constexpr std::array<unsigned, 4> local_sizes{0xf8, 0x180, 0x1a0, 0x1a4};
        if (version < 12 || version > 15)
          continue;
        const auto block = BE(h, 6, 2), mailbox = BE(h, 8, 2), session = BE(h, 12, 2);
        const auto session_size = BE(h, 14, 2), local = BE(h, 16, 2), local_size = BE(h, 18, 2);
        if (mailbox >= 0x24 && BE(h, 10, 2) == 0x410 && local == mailbox + 0x410 &&
            local_size == local_sizes[version - 12] && session >= 0x24 &&
            session_size == (version == 12 ? 0x420u : 0x640u) && session + session_size <= block &&
            local + local_size <= block && block <= h.size())
          return addr + static_cast<std::uint32_t>(pos) + session;
      }
    }
    return 0;
  }
  return 0;
}

std::vector<std::uint8_t> BuildSetupKey(const SetupRead& read, std::uint32_t session)
{
  const auto global = Pointer(read, GLOBAL);
  const auto melee = Get(read, MELEE, Pointer(read, MELEE_PTR, global));
  if (melee.empty())
    return {};
  Key key;
  Append(key, melee.subspan(8, 0x20));
  key[3] |= 2;
  for (size_t i = 0; i < 4; ++i)
  {
    const auto player = melee.subspan(0x98 + i * 0x5c);
    Append(key, player.first(2));
    Append(key, player.subspan(4, 2));
    if (melee[0x13])
      key.push_back(player[0xb]);
  }
  AppendPads(key, Get(read, PADS));
  const auto rule = Pointer(read, RULE_PTR, global);
  if (const auto r = Get(read, RULE, rule); !r.empty())
  {
    Append(key, r);
    key[key.size() - 4] = 0;
    if (r[5] == 2)
    {
      for (size_t i = 0; i < 4; ++i)
        Append(key, melee.subspan(0x98 + i * 0x5c + 0x26, 2));
    }
  }
  key.push_back(melee[0x29] & 0x20);
  Append(key, melee.subspan(0x30, 16));
  AppendMenu(key, Get(read, MENU));
  if (const auto flag = Get(read, RESTORE, session); !flag.empty() && flag[0])
  {
    for (unsigned i = 0; i < 4; ++i)
    {
      const auto player = session + 0xc + i * 0x80;
      Append(key, Get(read, STOCKS, player));
      Append(key, Get(read, DAMAGE, player));
    }
    Append(key, Get(read, FRAMES, session));
  }
  AppendSpecial(key, read, melee, Get(read, SPECIAL_ROWS, rule));
  return key;
}

std::uint64_t SetupHash(std::span<const std::uint8_t> key)
{
  if (key.empty())
    return 0;
  Key bytes(key.begin(), key.end());
  for (int shift = 24; shift >= 0; shift -= 8)
    bytes.push_back(static_cast<std::uint8_t>(START_GAME_FRAME >> shift));
  bytes.push_back(COUNTDOWN_INPUT_VERSION);
  return XXH3_64bits(bytes.data(), bytes.size());
}
}  // namespace Orca::BoProto
