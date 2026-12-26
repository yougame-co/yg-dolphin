// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/Archive.h"

#include <algorithm>
#include <cstring>
#include <thread>

#include <picojson.h>

#include "Common/HttpRequest.h"
#include "Common/Logging/Log.h"

#include "omc/archive.h"
#include "omc/brawl_pplus0.h"
#include "omc/hash.h"

namespace Omc::Archive
{
namespace
{
using namespace std::chrono_literals;

// The HELLO token starts with its version. Version 1: 0x01 ‖ seat declaration digest[32] ‖ share
// flag (0 or 1), 34 bytes. A later version takes a new tag and lays out its own fields after it.
constexpr u8 TOKEN_V1 = 0x01;
constexpr size_t TOKEN_V1_SIZE = 1 + 32 + 1;
// A ticket's not_after against the clock: the kit's ticket check has no allowance (omc_ticket_check is
// exact; the matchmaker's 120 s MaxSkew is for signed requests only), so 900 s: what Mesh.h's
// CLOCK_SKEW allows this PC's clock against a site's.
constexpr u64 TICKET_SKEW = 900;
constexpr size_t MAX_TICKET = 16 * 1024;
// The rooms seat path's declaration (rooms pool-host.ts, native rooms.cpp): its first element.
constexpr std::string_view SEAT_DECLARATION = "pool-seat-declaration-1";
constexpr size_t MAX_ISSUER = 64 * 1024;
constexpr size_t MAX_URL = 2048;
// The kit's transport: three tries, 300 ms then 1.2 s apart (OmcKitArchive.h).
constexpr std::array<std::chrono::milliseconds, 2> POST_RETRY{300ms, 1200ms};
// A vote pending on the other player's, or on the site's copy of the receipt (a 404 through all
// three tries), is published again, identical, this long after.
constexpr std::array<std::chrono::milliseconds, 2> PENDING_RETRY{5s, 20s};
// Start values. gfTaskScheduler's lists: 17 + 40 + 14 (BrawlMatch's TASK_LISTS).
constexpr u32 TASK_LISTS = 71;
// A 1v1 start lists about 200 tasks (the omc vectors: 186 on Battlefield, 216 on Smashville), and
// at most 4 of one name in a list.
constexpr size_t MAX_TASKS = 384;
constexpr u32 MAX_NTH = 32;
// A stage's own tasks (StagePart): this many names at most, each this long at most.
constexpr size_t MAX_STAGE_PARTS = 64;
constexpr size_t MAX_STAGE_PART = 32;

bool Space(char c)
{
  return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

// One JSON object and nothing after it.
std::optional<picojson::object> Object(std::string_view text)
{
  picojson::value v;
  std::string error;
  const char* const end = text.data() + text.size();
  const char* const at = picojson::parse(v, text.data(), end, &error);
  if (!error.empty() || !v.is<picojson::object>() || !std::all_of(at, end, Space))
    return {};
  return v.get<picojson::object>();
}

// A JSON string as JSON.stringify writes it: a quote and a backslash escaped, the five short escapes
// (b f n r t), any other control character as a backslash, u00 and two lowercase hex digits, and
// everything else (UTF-8 included) as it is.
void Quote(std::string* out, std::string_view text)
{
  static constexpr char HEX[] = "0123456789abcdef";
  *out += '"';
  for (const char ch : text)
  {
    const auto c = static_cast<unsigned char>(ch);
    switch (c)
    {
    case '"':
      *out += "\\\"";
      break;
    case '\\':
      *out += "\\\\";
      break;
    case '\b':
      *out += "\\b";
      break;
    case '\f':
      *out += "\\f";
      break;
    case '\n':
      *out += "\\n";
      break;
    case '\r':
      *out += "\\r";
      break;
    case '\t':
      *out += "\\t";
      break;
    default:
      if (c < 0x20)
      {
        *out += "\\u00";
        *out += HEX[c >> 4];
        *out += HEX[c & 15];
      }
      else
      {
        *out += ch;
      }
    }
  }
  *out += '"';
}

// Unpadded base64url, as a ticket's claims are written.
std::optional<std::string> Base64Url(std::string_view text)
{
  if (text.size() % 4 == 1)
    return {};
  std::string out;
  u32 bits = 0;
  int count = 0;
  for (const char c : text)
  {
    int v;
    if (c >= 'A' && c <= 'Z')
      v = c - 'A';
    else if (c >= 'a' && c <= 'z')
      v = c - 'a' + 26;
    else if (c >= '0' && c <= '9')
      v = c - '0' + 52;
    else if (c == '-')
      v = 62;
    else if (c == '_')
      v = 63;
    else
      return {};
    bits = bits << 6 | static_cast<u32>(v);
    count += 6;
    if (count >= 8)
    {
      count -= 8;
      out += static_cast<char>((bits >> count) & 0xff);
    }
  }
  return out;
}

int Digit(char c)
{
  if (c >= '0' && c <= '9')
    return c - '0';
  if (c >= 'a' && c <= 'f')
    return c - 'a' + 10;
  return -1;
}

// Exactly 2 * out.size() lowercase hex digits.
bool Unhex(std::string_view text, std::span<u8> out)
{
  if (text.size() != out.size() * 2)
    return false;
  for (size_t i = 0; i < out.size(); ++i)
  {
    const int hi = Digit(text[i * 2]), lo = Digit(text[i * 2 + 1]);
    if (hi < 0 || lo < 0)
      return false;
    out[i] = static_cast<u8>(hi * 16 + lo);
  }
  return true;
}

bool Alnum(char c)
{
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

bool Digits(std::string_view s, size_t most)
{
  return !s.empty() && s.size() <= most &&
         std::ranges::all_of(s, [](char c) { return c >= '0' && c <= '9'; });
}

// A number as std::to_string writes it (no leading zero), at most `most` digits.
std::optional<u32> Number(std::string_view s, size_t most)
{
  if (!Digits(s, most) || (s.size() > 1 && s.front() == '0'))
    return {};
  u32 n = 0;
  for (const char c : s)
    n = n * 10 + static_cast<u32>(c - '0');
  return n;
}

// The start values a build writes at the barrier besides its task order (omc's brawl_pplus0_ram.c,
// BrawlMatch's ReadSetup and the kit's BrawlPPlus profile).
constexpr std::array<std::string_view, 18> FIXED_START{
    "frame_delta",   "game_frame",    "persistent_frame", "serial",
    "app_frame",     "stage_buttons", "frame_end_present", "start_point.0",
    "start_point.1", "start_point.2", "start_point.3",    "rng.0",
    "rng.1",         "rng.2",         "alt_costume.0",    "alt_costume.1",
    "alt_costume.2", "alt_costume.3"};

// The game's own tasks at a 1v1 start, whatever the stage: every one both omc vectors list
// (brawl-pplus@0's fox-marth on Battlefield, zelda-sheik-fox on Smashville), and the Wi-Fi menu's
// in both spellings (BrawlMatch's MenuOnlyTask).
constexpr std::array<std::string_view, 41> GAME_TASKS{
    "AreaManager", "Camera", "Catch", "Collision", "EffectManager", "EffectScreen",
    "GroundCollision", "IfAnimTask", "IfTask", "Jostle", "OperatorGo", "PhysicsSystem", "Slow",
    "StLoaderInfo", "StLoaderPlayer", "StLoaderPokemonSe", "StLoaderStage", "StLoaderStageSe",
    "StOperatorAppearanceFighter", "StOperatorBgm", "StOperatorFighterRebirth",
    "StOperatorInfoMelee", "StOperatorNetworkNull", "StOperatorRule", "aiMgr", "ecMgr",
    "ftAudience", "ftManager", "gfScnRoot", "grPokeTrainer", "itManager", "muWifiIterface",
    "muWifiInterfaceTask", "soArchiveProcesser", "soCutInManager", "stAreaManager",
    "stOperatorController", "stOperatorDropItemMelee", "stOperatorFighterChange", "stShadow",
    "stTriggerManager"};

// A stage's own task, named as the game names them: its ground parts "gr", its stage "st" and its
// yakumono "yk", then a capital and letters and digits (grBattleFieldSky, grVilageUFO, stVillage,
// ykNormal). No table of every stage's is at hand, so the shape is checked, and their number.
bool StagePart(std::string_view task)
{
  return task.size() > 2 && task.size() <= MAX_STAGE_PART &&
         (task.starts_with("gr") || task.starts_with("st") || task.starts_with("yk")) &&
         task[2] >= 'A' && task[2] <= 'Z' && std::ranges::all_of(task, Alnum);
}

// "task_order.<list>.<task>", "#<nth>" after it from the second of a name in its list on, as
// BrawlMatch's ReadSetup writes them: the task. Empty for any other name.
std::optional<std::string_view> TaskOf(std::string_view name)
{
  constexpr std::string_view TASK = "task_order.";
  if (!name.starts_with(TASK))
    return {};
  name.remove_prefix(TASK.size());
  const size_t dot = name.find('.');
  const auto list = dot == name.npos ? std::nullopt : Number(name.substr(0, dot), 2);
  if (!list || *list >= TASK_LISTS)
    return {};
  name.remove_prefix(dot + 1);
  const size_t hash = name.find('#');
  if (hash != name.npos)
  {
    const auto nth = Number(name.substr(hash + 1), 2);
    if (!nth || *nth < 2 || *nth > MAX_NTH)
      return {};
  }
  return name.substr(0, hash);
}

// A name the setup record holds: its bytes up to the first NUL, the rest NUL.
std::optional<std::string_view> SetupName(const omc_bpp0_value& value)
{
  const size_t n = strnlen(value.name, sizeof value.name);
  if (n == sizeof value.name)
    return {};
  return std::string_view(value.name, n);
}

std::vector<std::string_view> Names(const omc_bpp0_value* values, u32 n)
{
  std::vector<std::string_view> out;
  for (u32 i = 0; i < n; ++i)
  {
    if (const auto name = SetupName(values[i]))
      out.push_back(*name);
    else
      return {};
  }
  std::ranges::sort(out);
  return out;
}

struct Context
{
  const Transport* transport;
  std::string base;
  // The last vote's answer: Publish fails a round that ends on a 404.
  int vote = 0;
};

// omc_archive::post with the kit's retry semantics (OmcKitArchive.h): a network error, a 5xx or a
// receipt not there yet (404) is tried again twice; a vote's 200 brings exactly 128 lowercase hex
// digits.
int Post(void* ctx, const char* suffix, const uint8_t* bytes, size_t len, uint8_t peer_sig[64])
{
  auto& c = *static_cast<Context*>(ctx);
  const bool vote = std::string_view(suffix) == "/votes";
  if (*suffix && !vote)
    return 0;
  int status = 0;
  for (size_t attempt = 0; attempt <= POST_RETRY.size(); ++attempt)
  {
    if (attempt)
      c.transport->wait(POST_RETRY[attempt - 1]);
    std::string reply;
    status = c.transport->post(c.base + suffix, {bytes, len}, &reply);
    if (vote)
      c.vote = status;
    if (vote && status == 200)
      return Unhex(reply, {peer_sig, 64}) ? 200 : 0;
    if (status && status != 404 && status < 500)
      return status;
  }
  // A vote still 404: the site doesn't have this match's receipt yet. The kit reports it PENDING,
  // so the vote goes again after PENDING_RETRY and fails only if the last round still gets 404
  // (Publish). A network error or a 5xx after the retries, or an upload's 404: 0, which the archive
  // reports as FAILED, as the kit's transport does.
  return vote && status == 404 ? 404 : 0;
}

int SafeSetupFn(void*, const uint8_t* setup, size_t len)
{
  return SafeSetup({setup, len}) ? 1 : 0;
}

Outcome From(int outcome)
{
  switch (outcome)
  {
  case OMC_ARCHIVED:
    return Outcome::Archived;
  case OMC_ARCHIVE_PENDING:
    return Outcome::Pending;
  case OMC_ARCHIVE_SKIPPED:
    return Outcome::Skipped;
  default:
    return Outcome::Failed;
  }
}

void Wipe(omc_key* key)
{
  volatile u8* p = reinterpret_cast<volatile u8*>(key);
  for (size_t i = 0; i < sizeof *key; ++i)
    p[i] = 0;
}
}  // namespace

std::string SeatDeclarationBytes(std::string_view game, std::string_view mode, u64 players,
                                 std::string_view compatibility)
{
  // JSON.stringify([SEAT_DECLARATION, g, m, k, l.compatibility]): compact, no trailing newline.
  std::string out = "[";
  Quote(&out, SEAT_DECLARATION);
  out += ',';
  Quote(&out, game);
  out += ',';
  Quote(&out, mode);
  out += ',' + std::to_string(players) + ',';
  Quote(&out, compatibility);
  return out + "]";
}

Declaration SeatDeclaration(std::string_view game, std::string_view mode, u64 players,
                            std::string_view compatibility)
{
  const std::string bytes = SeatDeclarationBytes(game, mode, players, compatibility);
  Declaration out;
  omc_sha256(bytes.data(), bytes.size(), out.digest.data());
  return out;
}

std::optional<Declaration> FromMpTicket(std::string_view answer)
{
  while (!answer.empty() && Space(answer.front()))
    answer.remove_prefix(1);
  while (!answer.empty() && Space(answer.back()))
    answer.remove_suffix(1);
  if (answer.empty() || answer.size() > MAX_TICKET)
    return {};
  // The answer object (its "ticket", or its result's), or the bare ticket: claims.signature.
  std::string ticket(answer);
  if (answer.front() == '{')
  {
    const auto fields = Object(answer);
    if (!fields)
      return {};
    const picojson::value* value = nullptr;
    if (const auto t = fields->find("ticket"); t != fields->end())
      value = &t->second;
    else if (const auto r = fields->find("result");
             r != fields->end() && r->second.is<picojson::object>() &&
             r->second.contains("ticket"))
      value = &r->second.get("ticket");
    if (!value || !value->is<std::string>())
      return {};
    ticket = value->get<std::string>();
  }
  const size_t dot = ticket.find('.');
  if (dot == 0 || dot == ticket.npos || dot + 1 == ticket.size() ||
      ticket.find('.', dot + 1) != ticket.npos)
    return {};
  const auto bytes = Base64Url(std::string_view(ticket).substr(0, dot));
  const auto claims = bytes ? Object(*bytes) : std::nullopt;
  if (!claims)
    return {};
  const auto field = [&](const char* name) -> const picojson::value& {
    static const picojson::value none;
    const auto it = claims->find(name);
    return it == claims->end() ? none : it->second;
  };
  const picojson::value& lobby = field("l");
  if (!field("g").is<std::string>() || !field("m").is<std::string>() || !field("k").is<double>() ||
      !lobby.is<picojson::object>() || !lobby.get("compatibility").is<std::string>())
    return {};
  // A player count, an integer as JSON.stringify writes one.
  const double k = field("k").get<double>();
  if (!(k >= 1 && k <= 9007199254740991.0) || k != static_cast<double>(static_cast<u64>(k)))
    return {};
  return SeatDeclaration(field("g").get<std::string>(), field("m").get<std::string>(),
                         static_cast<u64>(k), lobby.get("compatibility").get<std::string>());
}

std::vector<u8> Token(const Declaration& declaration)
{
  std::vector<u8> out{TOKEN_V1};
  out.insert(out.end(), declaration.digest.begin(), declaration.digest.end());
  out.push_back(declaration.share ? 1 : 0);
  return out;
}

std::optional<Declaration> FromToken(std::span<const u8> token)
{
  // Another tag is a version this build doesn't know: ignored, as if no declaration came.
  if (token.empty() || token[0] != TOKEN_V1)
    return {};
  if (token.size() != TOKEN_V1_SIZE || token.back() > 1)
    return {};
  Declaration out;
  std::copy_n(token.begin() + 1, out.digest.size(), out.digest.begin());
  out.share = token.back() == 1;
  return out;
}

bool SafeSetup(std::span<const u8> setup)
{
  if (setup.empty() || setup.size() > OMC_BPP0_MAX_SETUP)
    return false;
  const auto s = std::make_unique<omc_bpp0_setup>();
  if (omc_bpp0_setup_decode(s.get(), setup.data(), setup.size()) != 0)
    return false;
  // The canonical encoding only: nothing rides along in bytes a decoder skips.
  std::vector<u8> again(OMC_BPP0_MAX_SETUP);
  again.resize(omc_bpp0_setup_encode(s.get(), again.data(), again.size()));
  if (!std::ranges::equal(again, setup))
    return false;
  // The Code Menu's lines are exactly the profile's (1v1 refuses any other before the match).
  const auto rules = std::make_unique<omc_bpp0_setup>();
  omc_bpp0_rules(rules.get());
  const auto lines = Names(s->code_menu, s->n_code_menu);
  if (lines.size() != s->n_code_menu || lines != Names(rules->code_menu, rules->n_code_menu))
    return false;
  // The start values: the fixed ones, and a task order of the game's own tasks and the stage's
  // parts, MAX_TASKS of them at most. A name no build writes is text a host put there.
  size_t tasks = 0;
  std::vector<std::string_view> parts;
  for (u32 i = 0; i < s->n_start; ++i)
  {
    const auto name = SetupName(s->start[i]);
    if (!name)
      return false;
    if (*name == OMC_BPP0_START_MEMORY && s->start[i].value == 1)
      continue;
    if (std::ranges::find(FIXED_START, *name) != FIXED_START.end())
      continue;
    const auto task = TaskOf(*name);
    if (!task || ++tasks > MAX_TASKS)
      return false;
    if (std::ranges::find(GAME_TASKS, *task) != GAME_TASKS.end())
      continue;
    if (!StagePart(*task))
      return false;
    if (std::ranges::find(parts, *task) == parts.end())
    {
      if (parts.size() == MAX_STAGE_PARTS)
        return false;
      parts.push_back(*task);
    }
  }
  return true;
}

std::string IssuerUrl(std::string_view host)
{
  // A host name, maybe with a port: never a path, user, query or scheme of its own.
  const size_t colon = host.find(':');
  const std::string_view name = host.substr(0, colon);
  if (name.empty() || name.size() > 253 || name.front() == '.' || name.front() == '-' ||
      !std::ranges::all_of(name, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-';
      }))
    return {};
  if (colon != host.npos && !Digits(host.substr(colon + 1), 5))
    return {};
  return "https://" + std::string(host) + "/.well-known/omc/issuer.json";
}

std::optional<Issuer> ReadIssuer(std::string_view json)
{
  if (json.size() > MAX_ISSUER)
    return {};
  const auto fields = Object(json);
  if (!fields)
    return {};
  Issuer out;
  if (const auto replays = fields->find("replays");
      replays != fields->end() && replays->second.is<std::string>())
  {
    std::string url = replays->second.get<std::string>();
    while (!url.empty() && url.back() == '/')
      url.pop_back();
    const bool plain = std::ranges::all_of(url, [](char c) { return c > 0x20 && c < 0x7f; }) &&
                       url.find_first_of("?#") == url.npos;
    if (url.starts_with("https://") && url.size() > 8 && url.size() <= MAX_URL && plain)
      out.replays = std::move(url);
  }
  // Pools by agreement major (issuer document 1.0): the highest minor OMC0 shares with Orca.
  if (const auto pools = fields->find("pools");
      pools != fields->end() && pools->second.is<picojson::array>())
  {
    for (const auto& pool : pools->second.get<picojson::array>())
    {
      if (!pool.is<picojson::object>() || !pool.get("major").is<double>() ||
          pool.get("major").get<double>() != 0 || !pool.get("minor").is<double>())
        continue;
      const double newest = pool.get("minor").get<double>();
      const double oldest = pool.get("minMinor").is<double>() ? pool.get("minMinor").get<double>() : 0;
      const double minor = std::min<double>(newest, OMC0_MINOR);
      // Identities, so receipts, start at 0.1.
      if (minor >= 1 && minor >= oldest && minor == static_cast<u8>(minor))
        out.minor = std::max(out.minor, static_cast<u8>(minor));
    }
  }
  if (const auto keys = fields->find("keys");
      keys != fields->end() && keys->second.is<picojson::array>())
  {
    for (const auto& key : keys->second.get<picojson::array>())
    {
      IssuerKey k;
      if (key.is<picojson::object>() && key.get("id").is<std::string>() &&
          key.get("key").is<std::string>() && Unhex(key.get("id").get<std::string>(), k.id) &&
          Unhex(key.get("key").get<std::string>(), k.key))
        out.keys.push_back(k);
    }
  }
  // Withdrawn keys, by id: an entry is a key's id (16 hex digits) or the key itself (64), in either
  // case. Anything else is ignored.
  if (const auto withdrawn = fields->find("withdrawn");
      withdrawn != fields->end() && withdrawn->second.is<picojson::array>())
  {
    for (const auto& entry : withdrawn->second.get<picojson::array>())
    {
      if (!entry.is<std::string>())
        continue;
      std::string text = entry.get<std::string>();
      std::ranges::transform(text, text.begin(),
                             [](char c) { return c >= 'A' && c <= 'F' ? char(c - 'A' + 'a') : c; });
      std::array<u8, 8> id{};
      std::array<u8, 32> key{}, digest{};
      if (Unhex(text, id))
        out.withdrawn.push_back(id);
      else if (Unhex(text, key))
      {
        omc_sha256(key.data(), key.size(), digest.data());
        std::copy_n(digest.begin(), id.size(), id.begin());
        out.withdrawn.push_back(id);
      }
    }
  }
  return out;
}

Record Snapshot(const omc_record* record)
{
  if (!record)
    return {};
  u8* data = nullptr;
  size_t size = 0;
  Record copy;
  if (omc_record_save(record, &data, &size) == 0)
    copy.reset(omc_record_load(data, size));
  omc_free(data);
  return copy;
}

const char* Name(Outcome outcome)
{
  switch (outcome)
  {
  case Outcome::Archived:
    return "ARCHIVED";
  case Outcome::Skipped:
    return "SKIPPED";
  case Outcome::Pending:
    return "PENDING";
  case Outcome::Failed:
    return "FAILED";
  }
  return "FAILED";
}

Transport Http()
{
  Transport t;
  t.get = [](const std::string& url) -> std::optional<std::string> {
    Common::HttpRequest request(5s);
    const auto body = request.Get(url, {}, Common::HttpRequest::AllowedReturnCodes::All);
    if (!body || request.GetLastResponseCode() != 200 || body->size() > MAX_ISSUER)
      return {};
    return std::string(body->begin(), body->end());
  };
  t.post = [](const std::string& url, std::span<const u8> body, std::string* reply) {
    Common::HttpRequest request(5s);
    const Common::HttpRequest::Headers headers{{"Content-Type", "application/octet-stream"}};
    const auto answer =
        request.Post(url, body, headers, Common::HttpRequest::AllowedReturnCodes::All);
    if (!answer)
      return 0;
    if (reply && answer->size() <= 4096)
      reply->assign(answer->begin(), answer->end());
    return static_cast<int>(request.GetLastResponseCode());
  };
  t.wait = [](std::chrono::milliseconds d) { std::this_thread::sleep_for(d); };
  t.now = [] {
    const auto since = std::chrono::system_clock::now().time_since_epoch();
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::seconds>(since).count());
  };
  return t;
}

std::optional<Report> Check(const Match& m)
{
  omc_receipt receipt{};
  if (!m.verified)
    return Report{Outcome::Skipped, "the match has no verified result"};
  if (m.receipt.empty() || omc_receipt_read(&receipt, m.receipt.data(), m.receipt.size()) != 0)
    return Report{Outcome::Skipped, "no signed result"};
  if (receipt.kind != OMC_COMPLETE)
    return Report{Outcome::Skipped, "the result is not complete"};
  if (!m.public_queue)
    return Report{Outcome::Skipped, "not a public queue's match"};
  if (!m.mine || !m.theirs)
    return Report{Outcome::Skipped, m.mine ? "the other player sent no seat declaration" :
                                             "this copy's ticket carries no seat declaration"};
  // This copy always shares (the site applies its own listing's shareReplay); the other player's
  // token can still say no.
  if (!m.theirs->share)
    return Report{Outcome::Skipped, "the other player's mode keeps its replays private"};
  if (!receipt.ticket)
    return Report{Outcome::Skipped, "no matchmaker ticket names the issuer"};
  return {};
}

Report Publish(const Match& m, const Transport& t)
{
  if (auto skip = Check(m))
    return *skip;
  if (!m.record)
    return {Outcome::Failed, "no recording"};
  // A setup with a start value no build writes (SafeSetup): the archive refuses it as the kit's
  // projection would (FAILED there), so it is this match's to skip, before the issuer is asked.
  size_t setup_len = 0;
  if (const u8* setup = omc_record_setup(m.record.get(), &setup_len);
      setup && !SafeSetup({setup, setup_len}))
    return {Outcome::Skipped, "the setup holds a name no build writes"};
  omc_receipt receipt{};
  omc_ticket ticket{};
  omc_receipt_read(&receipt, m.receipt.data(), m.receipt.size());
  if (omc_ticket_read(&ticket, receipt.ticket, receipt.ticket_len) != 0)
    return {Outcome::Skipped, "the ticket can't be read"};
  // A ticket for another profile or mode than the match's (rooms signing "1v1" while its queue
  // validates "unranked", or the reverse): not this match's to archive. The match is unaffected.
  if (std::string_view(ticket.profile) != std::string_view(receipt.profile) ||
      std::string_view(ticket.mode) != std::string_view(receipt.mode))
    return {Outcome::Skipped, "the ticket's mode is not the match's"};
  // Past its not_after, with TICKET_SKEW for this machine's clock: no publish, and no request.
  if (const u64 now = t.now(); now > ticket.not_after && now - ticket.not_after > TICKET_SKEW)
    return {Outcome::Skipped, "the ticket expired"};
  const std::string url = IssuerUrl(ticket.matchmaker);
  if (url.empty())
    return {Outcome::Skipped, "the ticket's matchmaker is not a host"};
  const auto body = t.get(url);
  if (!body)
    return {Outcome::Failed, "the issuer's document is out of reach"};
  const auto issuer = ReadIssuer(*body);
  if (!issuer)
    return {Outcome::Failed, "the issuer's document doesn't read"};
  if (issuer->replays.empty())
    return {Outcome::Skipped, "the issuer lists no replays"};
  if (std::ranges::any_of(issuer->withdrawn,
                          [&](const auto& id) { return std::ranges::equal(id, ticket.key_id); }))
    return {Outcome::Skipped, "the ticket's key is withdrawn"};
  // The issuer named by the ticket signed it: its replays are this match's. Its date was checked
  // above, with the allowance, so not again here (0).
  const bool signed_here = std::ranges::any_of(issuer->keys, [&](const IssuerKey& k) {
    return std::ranges::equal(k.id, ticket.key_id) &&
           omc_ticket_check(receipt.ticket, receipt.ticket_len, k.key.data(), 0) == 0;
  });
  if (!signed_here)
    return {Outcome::Skipped, "the ticket is not the issuer's"};
  if (!issuer->minor)
    return {Outcome::Skipped, "the issuer has no OMC0 pool with identities"};

  Context ctx{&t, issuer->replays};
  omc_archive a{};
  a.size = sizeof a;
  std::memcpy(a.profile, receipt.profile, sizeof a.profile);
  std::memcpy(a.mode, receipt.mode, sizeof a.mode);
  a.minor = issuer->minor;
  a.public_audience = 1;
  a.share_replay[0] = a.share_replay[1] = 1;
  const Declaration& host = m.host ? *m.mine : *m.theirs;
  const Declaration& guest = m.host ? *m.theirs : *m.mine;
  std::ranges::copy(host.digest, a.declarations[0]);
  std::ranges::copy(guest.digest, a.declarations[1]);
  a.ctx = &ctx;
  a.safe_setup = SafeSetupFn;
  a.post = Post;
  for (size_t round = 0;; ++round)
  {
    const Outcome out = From(omc_archive_publish(&a, m.record.get(), m.receipt.data(),
                                                 m.receipt.size(), &m.session));
    if (out != Outcome::Pending || round == PENDING_RETRY.size())
    {
      switch (out)
      {
      case Outcome::Archived:
        return {out, "public replay published"};
      case Outcome::Pending:
        // Still no receipt at the site after every round (about 25 s): it never came.
        if (ctx.vote == 404)
          return {Outcome::Failed, "the replays service never had this match's receipt"};
        return {out, "the other player's vote hasn't come"};
      case Outcome::Skipped:
        return {out, "the archive refused this match's policy"};
      default:
        return {out, "the recording, setup or replays service refused it"};
      }
    }
    t.wait(PENDING_RETRY[round]);
  }
}

void Log(const Report& report)
{
  NOTICE_LOG_FMT(ROLLBACK, "omc: replay archive: {} ({})", Name(report.outcome), report.why);
}

void PublishLater(Match match)
{
  if (const auto skip = Check(match))
    return Log(*skip);
  std::thread([m = std::move(match)]() mutable {
    Log(Publish(m, Http()));
    Wipe(&m.session);
  }).detach();
}
}  // namespace Omc::Archive
