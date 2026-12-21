// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/RegionFile.h"

#include <algorithm>
#include <charconv>
#include <map>
#include <set>
#include <vector>

#include <fmt/format.h>
#include <xxh3.h>

#include "Common/Crypto/SHA1.h"
#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Common/Swap.h"
#include "Core/HW/Memmap.h"
#include "Core/Orca/Engine/Module.h"
#include "Core/Orca/Engine/Schema.h"
#include "Core/Orca/Engine/StrictJson.h"
#include "Core/Orca/Profile.h"
#include "Core/System.h"

namespace Rollback::RegionFile
{
namespace
{
using Json = picojson::value;
using Array = picojson::array;
using Object = picojson::object;

constexpr char SCHEMA[] = {
#include "rollback-regions.schema.json.inc"
};

std::nullopt_t Fail(std::string* error, std::string reason)
{
  if (error)
    *error = std::move(reason);
  return std::nullopt;
}

// Only access fields after SchemaMismatch has checked their types and bounds.
u32 Number(const Json& obj, const char* key)
{
  return static_cast<u32>(obj.get(key).get<double>());
}

std::optional<u32> Hex(const Json& v)
{
  const auto& s = v.get<std::string>();
  if (!s.starts_with("0x") || s.size() > 10)
    return std::nullopt;
  u32 value;
  const auto end = s.data() + s.size();
  const auto result = std::from_chars(s.data() + 2, end, value, 16);
  if (result.ec != std::errc{} || result.ptr != end)
    return std::nullopt;
  return value;
}

struct Run
{
  u32 start;
  u32 end;
  std::string label;
};
using Runs = std::vector<Run>;

// Keep the first label when overlapping or touching spans coalesce.
void Merge(Runs& runs)
{
  std::stable_sort(runs.begin(), runs.end(),
                   [](const Run& a, const Run& b) { return a.start < b.start; });
  size_t count = 0;
  for (auto& run : runs)
  {
    if (count && run.start <= runs[count - 1].end)
    {
      runs[count - 1].end = std::max(runs[count - 1].end, run.end);
    }
    else
    {
      if (&run != &runs[count])
        runs[count] = std::move(run);
      ++count;
    }
  }
  runs.resize(count);
}

Runs Subtract(Runs& runs, Runs& holes)
{
  Merge(runs);
  Merge(holes);
  Runs result;
  auto hole = holes.begin();
  for (const Run& run : runs)
  {
    u32 start = run.start;
    while (hole != holes.end() && hole->start < run.end)
    {
      if (start < hole->start)
        result.push_back({start, hole->start, run.label});
      start = std::max(start, hole->end);
      if (start >= run.end)
        break;  // The same hole may cover the next run.
      ++hole;
    }
    if (start < run.end)
      result.push_back({start, run.end, run.label});
  }
  return result;
}

class Resolver
{
public:
  Resolver(const Reader& read, u32 mem1, u32 mem2) : m_read(read), m_mem1(mem1), m_mem2(mem2) {}

  std::optional<Json> Parse(std::string_view json, std::string* error);

  std::optional<Resolved> ResolveFile(std::string_view json, std::string* error, std::string* dump,
                                      const Orca::Profile* profile = nullptr,
                                      std::string_view id = {},
                                      std::vector<std::string>* labels = nullptr);

private:
  // Use wide intermediates for every guest address calculation, including strides and sizes.
  bool Valid(u64 address, u64 size = 1) const
  {
    return size && ((address >= Memory::MEM1_BASE_ADDR &&
                     address + size <= u64{Memory::MEM1_BASE_ADDR} + m_mem1) ||
                    (address >= Memory::MEM2_BASE_ADDR &&
                     address + size <= u64{Memory::MEM2_BASE_ADDR} + m_mem2));
  }

  std::optional<u32> Word(u64 address) const
  {
    u32 value;
    if (!Valid(address, sizeof(value)) || !m_read(static_cast<u32>(address), &value, sizeof(value)))
      return std::nullopt;
    return Common::swap32(value);
  }

  bool Add(Runs& runs, u64 address, u64 size, std::string label = {}) const
  {
    if (!Valid(address, size) || runs.size() >= 65536)
      return false;
    runs.push_back({static_cast<u32>(address), static_cast<u32>(address + size), std::move(label)});
    return true;
  }

  bool ValidRange(const Json& range) const
  {
    const auto& fields = range.get<Array>();
    return Valid(Hex(fields[0]).value_or(0), Hex(fields[1]).value_or(0));
  }

  bool Range(const Json& range, Runs& runs) const
  {
    const auto& fields = range.get<Array>();
    return Add(runs, *Hex(fields[0]), *Hex(fields[1]),
               fields.size() == 3 ? fields[2].get<std::string>() : "");
  }

  bool CheckEntry(const std::string& kind, const Json& data) const;
  bool Table(const Json& t);
  bool Modules(const Json& m);
  bool Pointer(const Json& p);

  const Reader& m_read;
  const u32 m_mem1;
  const u32 m_mem2;
  std::optional<Orca::Audio::Nw4rTable> m_nw4r;
  Runs m_set;
  Runs m_holes;
};

// The schema's shared subset cannot express tagged unions, distinct names or the bounds
// of a field within a record. Check these before reading any guest memory.
bool Resolver::CheckEntry(const std::string& kind, const Json& data) const
{
  if (kind == "range")
    return ValidRange(data);
  if (kind == "pointer")
  {
    const int shapes = data.contains("size") + data.contains("array") + data.contains("sizeFromU32");
    return shapes == 1 && Valid(Hex(data.get("base")).value_or(0), 4) &&
           (data.contains("size") || (!data.contains("offset") && !data.contains("repeat")));
  }
  const u64 at = Hex(data.get("at")).value_or(0);
  const u64 stride = Number(data, "stride");
  if (std::max(Number(data, "startAt"), Number(data, "sizeAt")) + 4 > stride)
    return false;
  if (kind == "modules")
    return Valid(at, 4);

  const u32 count = Number(data, "count");
  if (Number(data, "first") >= count || !Valid(at, count * stride) ||
      Number(data, "nameAt") + 4 > stride)
    return false;
  std::set<std::string> names;
  for (const char* key : {"names", "removeNames"})
  {
    for (const auto& item : data.get(key).get<Array>())
    {
      const auto& name = item.get<std::string>();
      if (name.size() >= Number(data, "nameBytes") || !names.insert(name).second ||
          !std::ranges::all_of(name, [](char c) { return c >= 0x20 && c < 0x7f; }))
        return false;
    }
  }
  return !names.empty();
}

bool Resolver::Table(const Json& t)
{
  const u64 at = *Hex(t.get("at"));
  const u32 count = Number(t, "count"), first = Number(t, "first");
  const u64 stride = Number(t, "stride");
  const u32 limit = Number(t, "nameBytes");
  std::map<std::string, Runs*> wanted;
  for (const auto& name : t.get("names").get<Array>())
    wanted.emplace(name.get<std::string>(), &m_set);
  for (const auto& name : t.get("removeNames").get<Array>())
    wanted.emplace(name.get<std::string>(), &m_holes);

  size_t found = 0;
  for (u32 i = first; i < count; ++i)
  {
    const u64 entry = at + stride * i;
    const auto name_ptr = Word(entry + Number(t, "nameAt"));
    const auto start = Word(entry + Number(t, "startAt"));
    const auto size = Word(entry + Number(t, "sizeAt"));
    if (!name_ptr || !start || !size)
      return false;
    if (!*name_ptr || !*start || !*size)
      continue;  // Unallocated slot.
    std::string name;
    for (u32 j = 0; j < limit; ++j)
    {
      const u64 address = u64{*name_ptr} + j;
      u8 c;
      if (!Valid(address) || !m_read(static_cast<u32>(address), &c, 1))
        return false;
      if (!c)
        break;
      if (c < 0x20 || c >= 0x7f)
        return false;
      name += static_cast<char>(c);
    }
    const auto it = wanted.find(name);
    if (it == wanted.end())
      continue;
    if (!it->second || !Add(*it->second, *start, *size, name))
      return false;
    it->second = nullptr;  // A second record with the same name is ambiguous.
    ++found;
  }
  return found && (found == wanted.size() || t.get("match").get<std::string>() == "present");
}

bool Resolver::Modules(const Json& m)
{
  const u64 stride = Number(m, "stride");
  const u32 mask = Number(m, "codeMask");
  std::set<u32> seen;
  auto head = Word(Hex(m.get("at")).value_or(0));
  const size_t before = m_set.size();
  while (head && *head)
  {
    const u64 mod = *head;
    if (!Valid(mod) || !seen.insert(*head).second || seen.size() > Number(m, "maxModules"))
      return false;
    const auto id = Word(mod + Number(m, "idAt"));
    const auto count = Word(mod + Number(m, "countAt"));
    const auto sections = Word(mod + Number(m, "sectionsAt"));
    const u64 bss_at = mod + Number(m, "bssAt");
    u8 bss;
    if (!id || !count || *count > Number(m, "maxSections") || !sections ||
        !Valid(*sections, stride * *count) || !Valid(bss_at) ||
        !m_read(static_cast<u32>(bss_at), &bss, 1))
      return false;
    for (u32 i = 0; i < *count; ++i)
    {
      const u64 entry = *sections + stride * i;
      const auto start = Word(entry + Number(m, "startAt"));
      const auto size = Word(entry + Number(m, "sizeAt"));
      if (!start || !size)
        return false;
      if (*size && !(*start & mask) &&
          !Add(m_set, *start, *size, fmt::format("rel{}.{}", *id, i == bss ? "bss" : "data")))
        return false;
    }
    head = Word(mod + Number(m, "nextAt"));
  }
  return head && m_set.size() > before;
}

bool Resolver::Pointer(const Json& p)
{
  auto base = Word(Hex(p.get("base")).value_or(0));
  for (const auto& step : p.get("path").get<Array>())
  {
    if (!base || !Valid(*base))
      return false;
    base = Word(u64{*base} + static_cast<u32>(step.get<double>()));
  }
  if (!base || !Valid(*base))
    return false;
  const u64 address = *base;
  const std::string label = p.contains("label") ? p.get("label").get<std::string>() : "pointer";
  if (p.contains("sizeFromU32"))
  {
    const auto& scale = p.get("sizeFromU32");
    const auto n = Word(address + Number(scale, "at"));
    return n && *n && *n <= Number(scale, "maxCount") &&
           Add(m_set, address, u64{*n} * Number(scale, "times") + Number(scale, "plus"), label);
  }
  if (p.contains("array"))
  {
    const auto& a = p.get("array");
    const size_t before = m_set.size();
    for (u32 i = 0; i < Number(a, "count"); ++i)
    {
      const u64 entry = address + u64{i} * Number(a, "stride");
      const auto start = Word(entry + Number(a, "baseAt"));
      const auto size = Word(entry + Number(a, "sizeAt"));
      if (!start || !size)
        return false;
      if (!*start || !*size)
        continue;
      if (*size > Number(a, "maxSize") || !Add(m_set, *start, *size, fmt::format("{} {}", label, i)))
        return false;
    }
    return m_set.size() > before;
  }
  const u32 offset = p.contains("offset") ? Number(p, "offset") : 0;
  const u32 count = p.contains("repeat") ? Number(p.get("repeat"), "count") : 1;
  const u64 stride = p.contains("repeat") ? Number(p.get("repeat"), "stride") : 0;
  for (u32 i = 0; i < count; ++i)
  {
    if (!Add(m_set, address + offset + stride * i, Number(p, "size"), label))
      return false;
  }
  return true;
}

std::optional<Json> Resolver::Parse(std::string_view json, std::string* error)
{
  using namespace Orca::Engine;
  const auto schema = ReadStrictJson({SCHEMA, sizeof(SCHEMA)}, 1 << 20, 16, error);
  if (!schema)
    return std::nullopt;
  if (const auto issue = SchemaProblem(*schema))
    return Fail(error, "region schema: " + *issue);
  const auto& limits = schema->get("x-orca-limits");
  auto doc = ReadStrictJson(json, Number(limits, "maxBytes"), Number(limits, "maxDepth"), error);
  if (!doc)
    return std::nullopt;
  if (const auto issue = SchemaMismatch(*schema, *doc))
    return Fail(error, *issue);

  const auto& boundary = doc->get("boundary");
  const auto address = Hex(boundary.get("address"));
  if (!address || (*address & 3) || !Valid(*address, 4) || !Hex(boundary.get("word")))
    return Fail(error, "invalid boundary address or instruction");
  if (doc->contains("audio"))
  {
    const auto& nw4r = doc->get("audio").get("nw4r");
    using Table = Orca::Audio::Nw4rTable;
    auto& table = m_nw4r.emplace();
    std::set<u32> used{*address};
    for (size_t i = 0; i < Table::Count; ++i)
    {
      const auto& site = nw4r.get(Table::KEYS[i]);
      const auto at = Hex(site.get("address"));
      const auto word = Hex(site.get("word"));
      if (!at || (*at & 3) || !Valid(*at, 4) || !used.insert(*at).second || !word ||
          (i < Table::Attach && (*word & 0xfc000003) != 0x48000001))
        return Fail(error, fmt::format("/audio/nw4r/{}: invalid hook site", Table::KEYS[i]));
      table.sites[i] = {*at, *word};
    }
  }
  for (const char* key : {"remove", "exclude"})
  {
    for (const auto& entry : doc->get(key).get<Array>())
    {
      if (!ValidRange(entry))
        return Fail(error, fmt::format("invalid {} range", key));
    }
  }
  size_t index = 0;
  for (const auto& entry : doc->get("include").get<Array>())
  {
    const auto& fields = entry.get<Object>();
    if (fields.size() != 1)
      return Fail(error, fmt::format("/include/{}: expected one resolver kind", index));
    const auto& [kind, data] = *fields.begin();
    if (!CheckEntry(kind, data))
      return Fail(error, fmt::format("/include/{}/{}: invalid layout or address", index, kind));
    ++index;
  }
  return doc;
}

std::optional<Resolved> Resolver::ResolveFile(std::string_view json, std::string* error,
                                              std::string* dump, const Orca::Profile* profile,
                                              std::string_view id, std::vector<std::string>* labels)
{
  const auto doc = Parse(json, error);
  if (!doc)
    return std::nullopt;
  const auto& game = doc->get("game");
  const auto address = Hex(doc->get("boundary").get("address"));
  const auto word = Hex(doc->get("boundary").get("word"));
  if (profile && (doc->get("id").get<std::string>() != id ||
                  game.get("disc").get<std::string>() !=
                      (profile->IsLauncher() ? profile->disc : profile->game_id) ||
                  Number(game, "revision") != profile->revision || profile->frame_hook != address ||
                  profile->frame_hook_word != word))
    return Fail(error, "region id, game or boundary differs from the active profile");
  if (!m_read || Word(*address) != word)
    return Fail(error, "missing or mismatched boundary instruction");

  Runs excludes;
  for (const auto& entry : doc->get("exclude").get<Array>())
    Range(entry, excludes);
  for (const auto& entry : doc->get("remove").get<Array>())
    Range(entry, m_holes);
  size_t index = 0;
  for (const auto& entry : doc->get("include").get<Array>())
  {
    const auto& [kind, data] = *entry.get<Object>().begin();
    if ((kind == "range" && !Range(data, m_set)) || (kind == "table" && !Table(data)) ||
        (kind == "modules" && !Modules(data)) || (kind == "pointer" && !Pointer(data)))
      return Fail(error, fmt::format("/include/{}/{}: missing or invalid guest structure",
                                     index, kind));
    ++index;
  }

  const Runs runs = Subtract(m_set, m_holes);
  if (runs.empty())
    return Fail(error, "empty region set after removals");

  if (dump)
  {
    dump->clear();
    for (const auto& run : runs)
      *dump += fmt::format("run {:08x} {:x} {}\n", run.start, run.end - run.start, run.label);
    // Reference dumps list excludes in declaration order, before normalization for the ring.
    for (const auto& run : excludes)
      *dump += fmt::format("exclude {:08x} {:x}\n", run.start, run.end - run.start);
    // Preserve a reference dump's comment only for the exact same labeled resolution.
    // This checksum identifies a layout for diagnostics. It never selects or changes any run.
    const auto& ref = doc->get("reference");
    if (ref.is<Object>() && ref.get("header").get<std::string>().starts_with("# ") &&
        ref.get("sha1").get<std::string>() ==
            Common::SHA1::DigestToString(Common::SHA1::CalculateDigest(*dump)))
      dump->insert(0, ref.get("header").get<std::string>() + "\n");
    else
      dump->insert(0, fmt::format("# {} at start-barrier: run <addr> <len> <label>; "
                                  "exclude <addr> <len>\n",
                                  doc->get("id").get<std::string>()));
  }

  Merge(excludes);
  // TODO: Verify that the resolved set covers every mandatory L1 address after removals
  // and exclusions. Reject profiles that would leave any of those bytes out of rollback.
  Resolved result;
  result.nw4r = m_nw4r;
  if (labels)
    labels->clear();
  for (const auto& run : runs)
  {
    result.set.emplace_back(run.start, run.end - run.start);
    if (labels)
      labels->push_back(run.label);
  }
  for (const auto& run : excludes)
    result.exclude.emplace_back(run.start, run.end - run.start);
  return result;
}
}  // namespace

std::optional<std::string> Validate(std::string_view json)
{
  std::string error;
  if (!Resolver({}, Memory::MEM1_SIZE_RETAIL, Memory::MEM2_SIZE_RETAIL).Parse(json, &error))
    return error;
  return std::nullopt;
}

std::optional<Resolved> Resolve(const Reader& read, std::string_view json, std::string* error,
                                std::string* dump)
{
  return Resolver(read, Memory::MEM1_SIZE_RETAIL, Memory::MEM2_SIZE_RETAIL)
      .ResolveFile(json, error, dump);
}

std::optional<Resolved> ResolveActive(Core::System& system, std::string* error, std::string* dump,
                                      std::vector<std::string>* labels)
{
  auto* module = Orca::Engine::ActiveModule();
  const auto* profile = Orca::ActiveProfile();
  if (!module || !profile)
    return Fail(error, "no active module or profile");
  return ResolveProfile(system, *profile, module->Describe().rollback_regions, error, dump, labels);
}

std::optional<Resolved> ResolveProfile(Core::System& system, const Orca::Profile& profile,
                                       std::string_view id, std::string* error, std::string* dump,
                                       std::vector<std::string>* labels)
{
  constexpr std::string_view alphabet = "abcdefghijklmnopqrstuvwxyz0123456789-";
  if (id.empty() || id.size() > 64 || id.front() == '-' ||
      id.find_first_not_of(alphabet) != std::string_view::npos)
    return Fail(error, "no valid rollback region id");
  const auto path = fmt::format("{}Orca/Rollback/{}.json", File::GetSysDirectory(), id);
  File::IOFile file(path, "rb");
  const auto length = file.GetSizeOnDisk();
  if (!length || *length > (1 << 20))
    return Fail(error, "missing or oversized region file " + path);
  std::string json(static_cast<size_t>(*length), '\0');
  if (!file.ReadBytes(json.data(), json.size()))
    return Fail(error, "cannot read region file " + path);

  auto& memory = system.GetMemory();
  if (!memory.GetRAM())
    return Fail(error, "guest RAM is unavailable");
  const Reader read = [&](u32 address, void* out, u32 size) {
    memory.CopyFromEmu(out, address, size);  // Resolver bounds checks before every read.
    return true;
  };
  const u32 mem2 = memory.GetEXRAM() ? memory.GetExRamSizeReal() : 0;
  auto result = Resolver(read, memory.GetRamSizeReal(), mem2)
                    .ResolveFile(json, error, dump, &profile, id, labels);
  if (result)
  {
    u64 bytes = 0;
    std::vector<u32> words;
    for (const auto& [address, size] : result->set)
    {
      bytes += size;
      words.insert(words.end(), {address, size});
    }
    NOTICE_LOG_FMT(ROLLBACK, "Regions {}: {} runs, {} bytes, {} excludes, set XXH3 {:016x}", id,
                   result->set.size(), bytes, result->exclude.size(),
                   XXH3_64bits(words.data(), words.size() * sizeof(u32)));
  }
  return result;
}
}  // namespace Rollback::RegionFile
