// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BoProto/Control.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>
#include <random>
#include <utility>

#include <picojson.h>

#include "Core/Orca/BoProto/SetupHash.h"

namespace Orca::BoProto
{
namespace
{
using namespace std::chrono_literals;
using Time = std::chrono::microseconds;
using Kind = ControlEvent::Kind;
using Json = picojson::value;
using Object = picojson::object;
using Array = picojson::array;
using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
constexpr u16 HOLD_MASK = 0x3f7f, LIVE_MASK = 0x0f7f;
constexpr u16 NONE = 0xffff, PENDING = 0xfffe;

Json Number(double value)
{
  return Json(value);
}

template <typename Range>
Json Numbers(const Range& values)
{
  Array a;
  for (auto v : values)
    a.push_back(Number(v));
  return Json(a);
}

bool Parse(std::string_view text, Json& out)
{
  if (text.size() > 16384)
    return false;
  // Bound recursion before handing a peer's input to picojson.
  bool quoted = false, escaped = false;
  int depth = 0;
  for (char c : text)
  {
    if (escaped)
      escaped = false;
    else if (quoted && c == '\\')
      escaped = true;
    else if (c == '"')
      quoted = !quoted;
    else if (!quoted && (c == '[' || c == '{') && ++depth > 8)
      return false;
    else if (!quoted && (c == ']' || c == '}') && --depth < 0)
      return false;
  }
  std::string error;
  const auto end = picojson::parse(out, text.begin(), text.end(), &error);
  return error.empty() && out.is<Object>() && end == text.end();
}

std::optional<u32> UInt(const Json& v, u32 max = UINT32_MAX)
{
  if (!v.is<double>())
    return {};
  const auto n = v.get<double>();
  if (!(n >= 0 && n <= max && n == std::floor(n)))
    return {};
  return static_cast<u32>(n);
}

bool Flag(const Json& v)
{
  return v.is<bool>() && v.get<bool>();
}

std::string_view Text(const Json& v)
{
  return v.is<std::string>() ? std::string_view(v.get<std::string>()) : std::string_view{};
}

template <typename T, size_t N>
bool Words(const Json& v, std::array<T, N>& result)
{
  if (!v.is<Array>() || v.get<Array>().size() != N)
    return false;
  for (size_t i = 0; i < N; ++i)
  {
    auto n = UInt(v.get<Array>()[i], std::numeric_limits<T>::max());
    if (!n)
      return false;
    result[i] = static_cast<T>(*n);
  }
  return true;
}

std::string Hex(std::span<const u8> data)
{
  constexpr char digits[] = "0123456789abcdef";
  std::string s;
  s.reserve(data.size() * 2);
  for (auto b : data)
  {
    s += digits[b >> 4];
    s += digits[b & 15];
  }
  return s;
}

std::string HashText(std::uint64_t hash)
{
  std::array<u8, 8> bytes{};
  for (size_t i = 0; i < bytes.size(); ++i)
    bytes[i] = static_cast<u8>(hash >> (56 - i * 8));
  return Hex(bytes);
}

bool Decode(const Json& v, std::span<u8> out)
{
  auto s = Text(v);
  if (s.size() != out.size() * 2)
    return false;
  for (auto& b : out)
  {
    const auto r = std::from_chars(s.data(), s.data() + 2, b, 16);
    if (r.ec != std::errc{} || r.ptr != s.data() + 2)
      return false;
    s.remove_prefix(2);
  }
  return true;
}

std::string Reason(std::string_view text)
{
  std::string s(text.substr(0, 160));
  for (char& c : s)
    if (c < 32 || c > 126)
      c = '?';
  return s;
}

bool ValidStage(unsigned s)
{
  return (s >= 1 && s <= 0x25) || (s >= 0x29 && s <= 0x33) || s == 0x37 || (s >= 0x40 && s <= 0x7f);
}

bool ValidKind(unsigned k)
{
  return k <= 0x11 || (k >= 0x13 && k <= 0x2b) || k == 0x32 || k == 0x33 || k == 0x35;
}

bool Sanitize(Selection& s)
{
  if (!ValidKind(s.kind) || (s.costume & 0x20) || (s.costume & 0xc0) == 0xc0)
    return false;
  if (s.team > 2)
    s.team = 0xff;
  if (s.stage < PENDING && !ValidStage(s.stage))
  {
    s.stage = NONE;
    s.asl = 0;
  }
  s.asl &= (s.asl & 0x80) || !s.asl_high ? 0xff : 0x1fff;
  s.pv[0] &= 1;
  s.pv[1] = 0;
  if (s.pv[0x39] > 99)
    s.pv[0x39] = 0;
  if (s.pv[0x3a] > 13)
    s.pv[0x3a] = 0;
  s.pv[0x3b] &= 1;
  auto& extra = s.px;
  if ((extra[0] << 8 | extra[1]) > 999)
    extra[0] = extra[1] = 0;
  std::fill(extra.begin() + 3, extra.begin() + 8, 0);
  u8 count = 0;
  for (; count < 50 && count < extra[2]; ++count)
  {
    const auto* e = extra.data() + 8 + count * 4;
    if (!ValidKind(e[0]) || e[1] > 99 || e[2] > 31 || e[3] == 255)
      break;
  }
  extra[2] = count;
  std::fill(extra.begin() + 8 + count * 4, extra.end(), 0);
  return true;
}

std::string Extra(const Selection& s)
{
  if (std::all_of(s.px.begin(), s.px.end(), [](u8 b) { return b == 0; }))
    return {};
  return Hex(std::span(s.px).first(std::max(0x48, 8 + 4 * s.px[2])));
}

bool ReadPlayer(Selection& s, const Json& kind, const Json& costume, const Json& pv, const Json& px)
{
  s.kind = static_cast<u8>(UInt(kind, 255).value_or(255));
  s.costume = static_cast<u8>(UInt(costume, 255).value_or(255));
  if (!Decode(pv, s.pv))
    s.pv = {};
  const auto n = Text(px).size() / 2;
  if (n >= 0x48 && n <= s.px.size() && n % 4 == 0 && !Decode(px, std::span(s.px).first(n)))
    s.px = {};
  return Sanitize(s);
}

u16 Asl(const Json& v)
{
  const auto low = UInt(v.get("asl"), 255).value_or(0);
  const auto high = UInt(v.get("aslh"), 255).value_or(0);
  return static_cast<u16>(low | ((low & 0x80) ? 0 : (high & 31) << 8));
}

std::optional<Selection> ReadLock(const Json& v, u32 game)
{
  if (!v.is<Object>() || UInt(v.get("game")) != game || !Flag(v.get("ready")))
    return {};
  Selection s;
  s.stage = static_cast<u16>(UInt(v.get("stage"), NONE).value_or(NONE));
  s.asl = Asl(v);
  s.asl_high = UInt(v.get("aslh"), 255).has_value();
  s.team = static_cast<u8>(UInt(v.get("team"), 255).value_or(255));
  if (!ReadPlayer(s, v.get("kind"), v.get("costume"), v.get("pv"), v.get("px")))
    return {};
  return s;
}

Json WriteLock(const Selection& s, u32 game)
{
  Object o{{"game", Number(game)},         {"kind", Number(s.kind)}, {"css", Number(s.css)},
           {"costume", Number(s.costume)}, {"team", Number(s.team)}, {"stage", Number(s.stage)},
           {"asl", Number(s.asl & 255)},   {"pv", Json(Hex(s.pv))},  {"ready", Json(s.ready)}};
  if (s.asl_high)
    o["aslh"] = Number(s.asl >> 8);
  if (auto px = Extra(s); !px.empty())
    o["px"] = Json(px);
  return Json(o);
}

Json WriteSetup(const MatchSetup& setup)
{
  Object o{{"game", Number(setup.game)},
           {"stage", Number(setup.stage)},
           {"asl", Number(setup.asl & 255)}};
  if (setup.asl >> 8)
    o["aslh"] = Number(setup.asl >> 8);
  Array players;
  Object extra;
  for (size_t i = 0; i < 4; ++i)
  {
    if (!setup.players[i])
      continue;
    const auto& s = *setup.players[i];
    Array row{Number(s.kind), Number(s.costume), Json(Hex(s.pv))};
    if (!setup.players[0] || !setup.players[1])
    {
      row.push_back(Number(s.team));
      row.push_back(Number(i));
    }
    players.emplace_back(row);
    if (auto px = Extra(s); !px.empty())
      extra[std::to_string(i)] = Json(px);
  }
  o["players"] = Json(players);
  if (!extra.empty())
    o["px"] = Json(extra);
  return Json(o);
}

std::optional<MatchSetup> ReadSetup(const Json& v, u32 game, unsigned ports)
{
  if (!v.is<Object>() || UInt(v.get("game")) != game || !v.get("players").is<Array>())
    return {};
  const auto& rows = v.get("players").get<Array>();
  const auto stage = UInt(v.get("stage"), 255).value_or(0);
  if (rows.size() != 2 || !ValidStage(stage) || Flag(v.get("teams")))
    return {};
  MatchSetup setup{game, static_cast<u16>(stage), Asl(v)};
  for (unsigned i = 0; i < rows.size(); ++i)
  {
    if (!rows[i].is<Array>())
      return {};
    const auto& row = rows[i].get<Array>();
    if (row.size() != 3 && row.size() != 5)
      return {};
    const auto port = row.size() == 3 ? i : UInt(row[4], 3).value_or(4);
    if (!(ports & (1u << port)) || setup.players[port])
      return {};
    Selection s;
    if (row.size() == 5)
      s.team = static_cast<u8>(UInt(row[3], 255).value_or(255));
    const auto& px = v.get("px");
    if (!ReadPlayer(s, row[0], row[1], row[2],
                    px.is<Object>() ? px.get(std::to_string(port)) : Json{}))
      return {};
    setup.players[port] = s;
  }
  return setup;
}

Json WriteSync(const SyncBlock& sync)
{
  Object o{{"game_frame", Json(Hex(sync.game_frame))},
           {"app", Number(sync.app)},
           {"rng", Numbers(sync.rng)},
           {"serial", Number(sync.serial)}};
  if (sync.start_pos)
    o["start_pos"] = Numbers(*sync.start_pos);
  return Json(o);
}

bool ReadSync(const Json& v, SyncBlock& sync)
{
  if (!v.is<Object>() || !Decode(v.get("game_frame"), sync.game_frame) ||
      !Words(v.get("rng"), sync.rng))
    return false;
  const auto app = UInt(v.get("app")), serial = UInt(v.get("serial"));
  if (!app || !serial)
    return false;
  sync.app = *app;
  sync.serial = *serial;
  return !v.contains("start_pos") || Words(v.get("start_pos"), sync.start_pos.emplace());
}

bool ReadTasks(const Json& v, TaskOrder& tasks)
{
  if (!v.is<Array>() || v.get<Array>().size() > 128)
    return false;
  for (const auto& row : v.get<Array>())
  {
    if (!row.is<Array>() || row.get<Array>().size() > 4096)
      return false;
    auto& list = tasks.emplace_back();
    for (const auto& name : row.get<Array>())
      list.emplace_back(name.is<std::string>() && Text(name).size() <= 64 ? Text(name) : "?");
  }
  return true;
}

using Samples = std::vector<u16>;
Json Runs(const Samples& samples)
{
  Array out;
  for (size_t i = 0; i < samples.size();)
  {
    size_t end = i + 1;
    while (end < samples.size() && samples[i] == samples[end])
      ++end;
    out.push_back(Number(samples[i]));
    out.push_back(Number(end - i));
    i = end;
  }
  return Json(out);
}

bool Expand(const Json& v, size_t max, Samples& result)
{
  if (!v.is<Array>())
    return false;
  const auto& a = v.get<Array>();
  if (a.size() % 2 || a.size() > 2 * max)
    return false;
  for (size_t i = 0; i < a.size(); i += 2)
  {
    auto value = UInt(a[i], 65535), count = UInt(a[i + 1], START_GAME_FRAME);
    if (!value || !count || !*count || result.size() + *count > max)
      return false;
    result.insert(result.end(), *count, *value & LIVE_MASK);
  }
  return true;
}
}  // namespace

std::vector<u8> SyncBlock::Bytes() const
{
  std::vector<u8> result(game_frame.begin(), game_frame.end());
  auto append = [&](u32 word) {
    for (int shift = 24; shift >= 0; shift -= 8)
      result.push_back(static_cast<u8>(word >> shift));
  };
  append(app);
  for (auto word : rng)
    append(word);
  append(serial);
  if (start_pos)
    for (auto word : *start_pos)
      append(word);
  return result;
}

SyncBlock SyncBlock::MergeInto(const SyncBlock& local) const
{
  auto result = *this;
  result.game_frame = local.game_frame;
  for (size_t i : {4, 12, 20})
  {
    // Skip non-finite delta. All the other frame fields stay local.
    if (i == 12 && (game_frame[i] & 0x7f) == 0x7f && (game_frame[i + 1] & 0x80))
      continue;
    std::copy_n(game_frame.begin() + i, 4, result.game_frame.begin() + i);
  }
  if (!local.start_pos || !start_pos ||
      !std::is_permutation(start_pos->begin(), start_pos->end(), local.start_pos->begin()))
    result.start_pos = local.start_pos;
  return result;
}

struct Control::State
{
  enum class Phase
  {
    Lobby,
    Barrier,
    Countdown,
    Start,
    Running,
    Closed
  };
  Phase phase = Phase::Lobby;
  ControlOptions options;
  int local = -1, peer = -1;
  unsigned ports = 0;
  bool host = false;
  std::string name;
  Json selections{Object{}};
  PeerStatus remote;
  bool seeded = false;
  GameStart game;
  MatchSetup setup;
  std::vector<u16> pool;
  Selection lock;
  u32 lock_game = 0;
  std::optional<Selection> other_lock;
  std::optional<std::array<int, 4>> cursor;
  int winner = 255;
  bool behind = false;
  double slow = 0, rtt = 0;
  std::optional<InitBlock> init;
  u32 init_match = 0;
  std::optional<Time> init_wait;
  std::vector<std::string> messages;
  std::vector<ControlEvent> events;
  Time now{}, last_state{}, last_tick{}, entered{};
  std::optional<Time> first_tick, heard;
  std::string last_text;
  int repeats = 0;
  bool dirty = true;

  struct Barrier
  {
    std::vector<u8> key;
    SyncBlock sync;
    TaskOrder tasks;
    bool applied = false, at_start = false, go = false, synced = false;
    bool peer_applied = false, peer_start = false, peer_go = false;
    std::string peer_hash;
    u16 hold = 0;
    std::optional<u16> peer_hold;
    bool after = false, live = false, have_holds = false, notified = false;
    unsigned sync_ports = 0, until = 0, ahead = 0;
    Buttons holds{};
    Time proceed{};
    Samples own, other;
    std::array<Samples, 4> agreed;
    std::optional<Time> cd_sent, waiting;
    size_t sent_own = 0, sent_agreed = 0;
  } barrier;
  std::optional<GameEnd> ending;

  void Event(Kind kind, GameEnd end = {}, std::string reason = {})
  {
    events.push_back({kind, game, end, std::move(reason)});
  }

  void Enter(Phase next)
  {
    phase = next;
    entered = now;
    dirty = true;
  }

  void Seed(u32 seed)
  {
    seeded = true;
    game.session_seed = seed;
    game.input_delay = options.input_delay;
    std::seed_seq seq{seed, game.match_index, 0x50502b31u};
    seq.generate(game.rng_words.begin(), game.rng_words.end());
    game.rng_words[0] &= 0x7fffffff;
    game.rng_words[1] &= 0x7fffffff;
  }

  void End(GameEnd result, bool close)
  {
    if (phase == Phase::Running)
      Event(Kind::GameEnd, result);
    if (close)
    {
      Enter(Phase::Closed);
      return;
    }
    winner = result.winner_slot < 0 ? 255 : result.winner_slot;
    ending.reset();
    barrier = {};
    other_lock.reset();
    behind = false;
    slow = 0;
    Enter(Phase::Lobby);
    // Stock keeps the previous setup/hash/init and lock on the wire until replaced.
    ++game.match_index;
    game.sync_block.clear();
    Seed(game.session_seed);
    Event(Kind::NextGame);
  }

  void Decide()
  {
    const auto next = game.match_index + 1;
    if (!host || phase != Phase::Lobby || setup.game == next || !lock.ready || lock_game != next ||
        !other_lock)
      return;
    MatchSetup chosen;
    chosen.game = next;
    chosen.players[local] = lock;
    chosen.players[peer] = other_lock;
    bool pending = false;
    for (int i = 0; i < 4; ++i)
    {
      if (!chosen.players[i] || (!*options.anyone_picks && i == winner))
        continue;
      const auto& s = *chosen.players[i];
      if (s.stage < PENDING)
      {
        chosen.stage = s.stage;
        if (options.alternate_stages)
          chosen.asl = s.asl & (lock.asl_high && other_lock->asl_high ? 0x1fff : 0xff);
        break;
      }
      pending |= s.stage == PENDING || *options.anyone_picks;
    }
    if (chosen.stage == NONE)
    {
      if (pending)
        return;
      if (pool.empty())
        pool = options.stages;
      auto candidates = pool;
      std::erase(candidates, setup.stage);
      if (candidates.empty())
        candidates = pool;
      std::mt19937 random(game.session_seed ^ (next * 0x9e3779b9u));
      chosen.stage =
          candidates[std::uniform_int_distribution<size_t>(0, candidates.size() - 1)(random)];
    }
    std::erase(pool, chosen.stage);
    for (auto& player : chosen.players)
      if (player)
        player->team = 255;  // free-for-all, including a two-seat private room
    setup = chosen;
    Event(Kind::SetupDecided);
    dirty = true;
  }

  std::string StateText() const
  {
    const auto& b = barrier;
    const bool at_s = phase != Phase::Lobby;
    Object o{{"t", Json("st")},
             {"v", Number(1)},
             {"gb", Number(1)},
             {"sp", Number(1)},
             {"sg", Number(options.suggestions ? 1 : 0)},
             {"host", Json(host)},
             {"slot", Number(local)},
             {"name", Json(name)},
             {"game", Json(options.game)},
             {"sel", selections},
             {"match", Number(game.match_index)},
             {"at_s", Json(at_s)},
             {"applied", Json(b.applied)},
             {"at_start", Json(b.at_start)},
             {"go", Json(b.go)},
             {"setup", Json(HashText(game.setup_hash))},
             {"lock", WriteLock(lock, lock_game)},
             {"winner", Number(winner)},
             {"behind", Json(behind)}};
    if (host)
    {
      o["seed"] = Number(game.session_seed);
      if (setup.game)
        o["match_setup"] = WriteSetup(setup);
      if (init)
      {
        o["init"] = Json(Hex(*init));
        o["init_match"] = Number(init_match);
      }
    }
    if (slow > 0)
      o["slow"] = Number(std::round(slow * 10) / 10);
    if (cursor && !at_s)
      o["sc"] = Numbers(*cursor);
    if (at_s)
    {
      o["hold"] = Number(b.hold);
      o["hold_after"] = Json(true);
      o["cdl"] = Number(1);
    }
    if (phase == Phase::Barrier)
    {
      o["setup_key"] = Json(Hex(b.key));
      o["setup_start"] = Number(START_GAME_FRAME);
      o["setup_cv"] = Number(COUNTDOWN_INPUT_VERSION);
      if (host)
      {
        o["sync"] = WriteSync(b.sync);
        o["ports"] = Number(ports);
        Array tasks;
        for (const auto& row : b.tasks)
        {
          Array list;
          for (const auto& task : row)
            list.emplace_back(task);
          tasks.emplace_back(list);
        }
        o["tasks"] = Json(tasks);
        if (b.have_holds)
        {
          o["holds"] = Numbers(b.holds);
          if (b.until)
            o["holds_until"] = Number(b.until);
          if (b.ahead)
            o["cd_ahead"] = Number(b.ahead);
        }
      }
    }
    return Json(o).serialize();
  }

  void SendState(bool tick = false)
  {
    if (dirty)
    {
      dirty = false;
      auto text = StateText();
      if (text.size() > 16384)
      {
        Event(Kind::SetupMismatch, {}, "control state too large");
        Enter(Phase::Closed);
        return;
      }
      if (text != last_text)
      {
        last_text = std::move(text);
        repeats = 2;
        last_state = now;
        messages.push_back(last_text);
        return;
      }
    }
    if (!tick || (phase == Phase::Running && !repeats && now - last_state < 500ms))
      return;
    if (repeats)
      --repeats;
    last_state = now;
    messages.push_back(last_text);
  }

  void CheckBarrier()
  {
    auto& b = barrier;
    if (phase != Phase::Barrier || b.peer_hash.empty())
      return;
    if ((b.peer_hash != "0000000000000000" && b.peer_hash != HashText(game.setup_hash)) ||
        (!host && b.have_holds && b.sync_ports != ports))
    {
      Event(Kind::SetupMismatch, {}, "match setup differs");
      Enter(Phase::Closed);
      return;
    }
    if (host && !b.have_holds && b.peer_hold)
    {
      b.holds[local] = b.hold;
      b.holds[peer] = *b.peer_hold & HOLD_MASK;
      b.have_holds = true;
      b.until = b.after ? 140 : 0;
      if (b.live && b.after)
      {
        const double frames = (rtt > 0 ? rtt : 150) * 60 / 1001;
        b.ahead = std::clamp(static_cast<unsigned>(std::ceil(frames)) + 2, 3u, 30u);
      }
      dirty = true;
      SendState();
    }
    if (!b.have_holds)
      return;
    if (!host && !b.notified)
    {
      b.notified = true;
      game.sync_block = b.sync.Bytes();
      Event(Kind::SyncReady);
    }
    if (b.applied && b.peer_applied && (host || now >= b.proceed))
    {
      Enter(Phase::Countdown);
      Event(Kind::BarrierPassed);
    }
  }

  Time HalfRtt() const { return Time(static_cast<long long>(rtt * 500)); }

  void CheckStart()
  {
    auto& b = barrier;
    if (phase != Phase::Start || !b.synced)
      return;
    if (host && b.peer_start && !b.go)
    {
      b.go = true;
      dirty = true;
      SendState();
      b.proceed = now + HalfRtt();
    }
    if (host ? b.go && now >= b.proceed : b.peer_go)
    {
      Enter(Phase::Running);
      Event(Kind::GameStart);
    }
  }

  void Agree()
  {
    auto& b = barrier;
    if (!host)
      return;
    const auto count = std::min(b.own.size(), b.other.size());
    for (size_t i = b.agreed[0].size(); i < count; ++i)
    {
      Buttons row{};
      row[local] = b.own[i];
      row[peer] = b.other[i];
      for (size_t p = 0; p < 4; ++p)
        b.agreed[p].push_back(row[p]);
    }
  }

  bool ReceiveCountdown(const Json& v)
  {
    auto& b = barrier;
    if (!b.ahead || UInt(v.get("m")) != game.match_index || UInt(v.get("f")) != b.ahead + 3)
      return false;
    const auto max = START_GAME_FRAME - b.ahead - 3;
    Samples other;
    if (!Expand(v.get("o"), max, other))
      return false;
    if (other.size() > b.other.size())
      b.other = std::move(other);
    if (!host)
    {
      const auto& a = v.get("a");
      if (!a.is<Array>() || a.get<Array>().size() != 4)
        return false;
      std::array<Samples, 4> rows;
      for (size_t i = 0; i < 4; ++i)
        if (!Expand(a.get<Array>()[i], max, rows[i]) || rows[i].size() != rows[0].size())
          return false;
      if (rows[0].size() > b.agreed[0].size())
        b.agreed = std::move(rows);
    }
    return true;
  }

  void SendCountdown()
  {
    auto& b = barrier;
    if (!b.ahead || (phase != Phase::Countdown && phase != Phase::Start))
      return;
    Agree();
    if (b.own.empty() || (b.cd_sent && now - *b.cd_sent < 10ms && b.sent_own == b.own.size() &&
                          b.sent_agreed == b.agreed[0].size()))
      return;
    Object o{{"t", Json("cd")},
             {"v", Number(1)},
             {"m", Number(game.match_index)},
             {"f", Number(b.ahead + 3)},
             {"o", Runs(b.own)}};
    if (host)
    {
      Array rows;
      for (const auto& port : b.agreed)
        rows.push_back(Runs(port));
      o["a"] = Json(rows);
    }
    messages.push_back(Json(o).serialize());
    b.cd_sent = now;
    b.sent_own = b.own.size();
    b.sent_agreed = b.agreed[0].size();
  }
};

Control::Control(const MatchFound& match, ControlOptions options) : m(std::make_unique<State>())
{
  m->options = std::move(options);
  m->options.input_delay = std::clamp(m->options.input_delay, 0, 9);
  m->local = match.local_slot;
  m->host = match.is_host;
  m->lock.ready = false;
  for (const auto& seat : match.peers)
  {
    if (seat.slot < 0 || seat.slot >= 4)
      continue;
    m->ports |= 1u << seat.slot;
    if (seat.slot == m->local)
      m->name = seat.display_name;
    else
      m->peer = seat.slot;
  }
  if ((match.mode != 1 && match.mode != 2 && match.mode != 3) || match.peers.size() != 2 ||
      m->local < 0 || m->local >= 4 || !(m->ports & (1u << m->local)) || m->peer < 0 ||
      !Parse(m->options.selections, m->selections))
  {
    m->Event(Kind::SetupMismatch, {}, "invalid or unsupported session");
    m->Enter(State::Phase::Closed);
    return;
  }
  if (!m->options.anyone_picks)
    m->options.anyone_picks = match.mode == 2;
  std::erase_if(m->options.stages, [](u16 s) { return !ValidStage(s); });
  if (m->options.stages.empty())
    m->options.stages = {1, 2, 3, 4, 5, 6, 9, 12, 13, 28, 31, 33, 35, 45, 46};
  if (m->host)
    m->Seed(m->options.host_seed ? *m->options.host_seed : std::random_device{}());
}

Control::~Control() = default;

bool Control::Receive(int port, std::string_view json)
{
  using Phase = State::Phase;
  Json v;
  if (m->phase == Phase::Closed || port != m->peer || !Parse(json, v))
    return false;
  const auto t = Text(v.get("t"));
  if (t == "desync")
  {
    if (m->phase != Phase::Running || UInt(v.get("m")) != m->game.match_index)
      return false;
    const auto frame = UInt(v.get("f"), 999999999);
    GameEnd end{frame ? static_cast<int>(*frame) : -1, -1, true};
    m->Event(Kind::Desync, end);
    m->End(end, false);
    return true;
  }
  if (t == "cd")
  {
    if (!m->ReceiveCountdown(v))
      return false;
    m->heard = m->now;
    return true;
  }
  if (UInt(v.get("slot"), 3) != static_cast<unsigned>(port))
    return false;
  if (t == "leave")
  {
    GameEnd end{-1, -1, false, true};
    m->Event(Kind::PeerLeft, end, Reason(Text(v.get("why"))));
    m->End(end, true);
    return true;
  }
  if (t != "st" || UInt(v.get("match")) != m->game.match_index || !v.get("host").is<bool>() ||
      Flag(v.get("host")) == m->host)
    return false;
  m->heard = m->now;
  m->remote = {UInt(v.get("gb")).value_or(0) >= 1, UInt(v.get("sp")).value_or(0) >= 1,
               UInt(v.get("sg")).value_or(0) >= 1, Flag(v.get("behind"))};
  if (v.get("slow").is<double>())
  {
    const auto slow = v.get("slow").get<double>();
    if (slow > 0 && slow < 60)
      m->remote.slow = slow;
  }
  const auto next = m->game.match_index + 1;
  if (m->phase == Phase::Lobby)
  {
    m->other_lock = ReadLock(v.get("lock"), next);
    if (!m->host)
    {
      if (const auto seed = UInt(v.get("seed")); !m->seeded && seed)
        m->Seed(*seed);
      if (m->seeded && m->setup.game != next)
      {
        if (auto setup = ReadSetup(v.get("match_setup"), next, m->ports))
        {
          m->setup = *setup;
          m->Event(Kind::SetupDecided);
        }
      }
      InitBlock init;
      if (UInt(v.get("init_match")) == m->game.match_index && Decode(v.get("init"), init))
      {
        m->init = init;
        m->init_match = m->game.match_index;
      }
    }
  }
  // Earlier UDP copies must never undo a completed step or replace an accepted sync block.
  if (!Flag(v.get("at_s")))
    return true;
  auto& b = m->barrier;
  std::array<u8, 8> hash;
  if (!Decode(v.get("setup"), hash))
    return false;
  b.peer_hash = Hex(hash);
  b.peer_applied |= Flag(v.get("applied"));
  b.peer_start |= Flag(v.get("at_start"));
  b.peer_go |= !m->host && b.peer_start && Flag(v.get("go"));
  if (m->host)
  {
    if (auto hold = UInt(v.get("hold"), 65535))
    {
      b.peer_hold = static_cast<u16>(*hold);
      b.after = Flag(v.get("hold_after"));
      b.live = UInt(v.get("cdl")).value_or(0) >= 1;
    }
  }
  else if (!b.have_holds)
  {
    SyncBlock sync;
    TaskOrder tasks;
    Buttons holds;
    auto ports = UInt(v.get("ports"), 15);
    if (ports && ReadSync(v.get("sync"), sync) && ReadTasks(v.get("tasks"), tasks) &&
        Words(v.get("holds"), holds))
    {
      b.sync_ports = *ports;
      b.sync = sync;
      b.tasks = std::move(tasks);
      for (size_t i = 0; i < 4; ++i)
        b.holds[i] = holds[i] & HOLD_MASK;
      b.have_holds = true;
      b.until = std::min(180u, UInt(v.get("holds_until"), 65535).value_or(0));
      if (b.until)
        b.ahead = std::min(30u, UInt(v.get("cd_ahead"), 65535).value_or(0));
    }
  }
  return true;
}

void Control::Tick(Time now)
{
  using Phase = State::Phase;
  if (m->phase == Phase::Closed || now < m->now)
    return;
  if (!m->first_tick)
  {
    m->first_tick = now;
    m->entered = now;
    m->last_tick = now;
    if (m->heard)
      m->heard = now;
  }
  m->now = now;
  const bool tick = now - m->last_tick >= 50ms;
  if (tick)
    m->last_tick = now;
  auto& b = m->barrier;
  if (m->phase != Phase::Running)
  {
    const auto silence = std::chrono::milliseconds(
        ((m->options.input_delay + PREDICTION_WINDOW + 422) * 16683LL + 999) / 1000);
    if ((m->heard ? now - *m->heard > silence : now - *m->first_tick > 20s) ||
        (m->init_wait && now - *m->init_wait > 60s) ||
        ((m->phase == Phase::Barrier || m->phase == Phase::Start) && now - m->entered > 60s) ||
        (b.waiting && now - *b.waiting > 10s))
    {
      m->Event(Kind::Timeout);
      Leave("session timed out");
      return;
    }
  }
  m->Decide();
  m->CheckBarrier();
  m->CheckStart();
  if (m->phase != Phase::Closed)
  {
    m->SendState(tick && m->last_state != now);
    m->SendCountdown();
  }
}

std::vector<std::string> Control::TakeMessages()
{
  return std::exchange(m->messages, {});
}
std::vector<ControlEvent> Control::TakeEvents()
{
  return std::exchange(m->events, {});
}
bool Control::SuggestionsEnabled() const
{
  return m->options.suggestions && m->phase != State::Phase::Closed;
}
const PeerStatus& Control::Remote() const
{
  return m->remote;
}
const MatchSetup& Control::Setup() const
{
  return m->setup;
}
const GameStart& Control::CurrentGame() const
{
  return m->game;
}
const SyncBlock& Control::Sync() const
{
  return m->barrier.sync;
}
const TaskOrder& Control::Tasks() const
{
  return m->barrier.tasks;
}
Buttons Control::Holds() const
{
  return m->barrier.holds;
}
unsigned Control::HoldsUntil() const
{
  return m->barrier.until;
}

bool Control::LockIn(int port, Selection selection)
{
  if (port != m->local || m->phase != State::Phase::Lobby || !Sanitize(selection))
    return false;
  if (selection.css == 255)
    selection.css = selection.kind;
  m->lock = selection;
  m->lock_game = m->game.match_index + 1;
  m->dirty = true;
  return true;
}

void Control::SetCursor(std::optional<std::array<int, 4>> cursor)
{
  if (cursor != m->cursor)
  {
    m->cursor = cursor;
    m->dirty = true;
  }
}

void Control::SetPerformance(bool behind, double slow_fps)
{
  const double slow = slow_fps > 0 && slow_fps < 60 ? slow_fps : 0;
  m->dirty |= behind != m->behind || slow != m->slow;
  m->behind = behind;
  m->slow = slow;
}

void Control::SetRtt(double ms)
{
  m->rtt = ms > 0 ? std::min(ms, 5000.0) : 0;
}

std::optional<InitBlock> Control::Init(InitBlock local)
{
  if (m->phase != State::Phase::Lobby || m->setup.game != m->game.match_index + 1)
    return {};
  if (m->host)
  {
    m->init = local;
    m->init_match = m->game.match_index;
    m->dirty = true;
    return local;
  }
  if (!m->init || m->init_match != m->game.match_index)
  {
    if (!m->init_wait)
      m->init_wait = m->now;
    return {};
  }
  m->init_wait.reset();
  constexpr size_t variant = 0x14;
  auto candidate = local;
  candidate[variant] = (*m->init)[variant];
  return candidate == *m->init && candidate[variant] <= 15 ? candidate : local;
}

bool Control::SetupReady(std::span<const u8> key, u16 hold, u8 ports, SyncBlock sync,
                         TaskOrder tasks)
{
  if (m->phase != State::Phase::Lobby || key.empty() || !m->seeded || !m->init ||
      m->init_match != m->game.match_index || m->setup.game != m->game.match_index + 1)
    return false;
  if (ports != m->ports)
  {
    m->Event(Kind::SetupMismatch, {}, "wrong human ports");
    m->Enter(State::Phase::Closed);
    return false;
  }
  auto& b = m->barrier;
  m->game.setup_hash = SetupHash(key);
  b.key.assign(key.begin(), key.end());
  b.hold = hold & HOLD_MASK;
  if (m->host)
  {
    b.applied = true;
    b.sync = sync;
    b.tasks = std::move(tasks);
    m->game.sync_block = sync.Bytes();
  }
  m->Enter(State::Phase::Barrier);
  m->SendState();
  return m->phase == State::Phase::Barrier;
}

void Control::SyncApplied()
{
  auto& b = m->barrier;
  if (m->phase == State::Phase::Barrier && b.notified && !b.applied)
  {
    b.applied = true;
    b.proceed = m->now + m->HalfRtt();
    m->dirty = true;
    m->SendState();
  }
}

std::optional<Buttons> Control::Countdown(unsigned fc, u16 buttons)
{
  if (m->phase != State::Phase::Countdown || fc >= START_GAME_FRAME - 1)
    return {};
  auto& b = m->barrier;
  auto result = b.holds;
  if (!b.ahead)
    return result;
  const unsigned frame = fc + 1, from = b.ahead + 3;
  const unsigned last = std::min(frame + b.ahead, START_GAME_FRAME - 1u);
  if (last >= from && b.own.size() < last - from + 1)
    b.own.resize(last - from + 1, buttons & LIVE_MASK);
  m->Agree();
  if (frame >= from)
  {
    if (frame - from >= b.agreed[0].size())
    {
      if (!b.waiting)
        b.waiting = m->now;
      return {};
    }
    b.waiting.reset();
    for (size_t p = 0; p < 4; ++p)
      result[p] |= b.agreed[p][frame - from];
  }
  return result;
}

Buttons Control::LastCountdown() const
{
  Buttons result{};
  const auto& b = m->barrier;
  if (b.ahead && b.agreed[0].size() == START_GAME_FRAME - b.ahead - 3)
    for (size_t port = 0; port < 4; ++port)
      result[port] = b.agreed[port].back();
  return result;
}

void Control::AtStart(bool transport_synced)
{
  auto& b = m->barrier;
  if (m->phase == State::Phase::Countdown)
  {
    if (b.ahead && b.agreed[0].size() < START_GAME_FRAME - b.ahead - 3)
      return;
    m->Enter(State::Phase::Start);
    b.at_start = true;
    b.waiting.reset();
    m->SendState();
  }
  if (m->phase == State::Phase::Start)
    b.synced |= transport_synced;
}

void Control::GameSet(int frame, int winner_slot)
{
  if (m->phase == State::Phase::Running && !m->ending && frame >= 0 &&
      frame <= INT32_MAX - END_TAIL_FRAMES)
    m->ending = GameEnd{frame + END_TAIL_FRAMES, winner_slot};
}

void Control::Quit(int frame)
{
  GameSet(frame, -1);
}

void Control::Advance(int frame)
{
  if (m->ending && frame >= m->ending->end_frame && m->phase == State::Phase::Running)
    m->End(*m->ending, false);
}

void Control::Leave(std::string_view reason)
{
  if (m->phase == State::Phase::Closed)
    return;
  Object o{{"t", Json("leave")}, {"v", Number(1)}, {"slot", Number(m->local)}};
  if (!reason.empty())
    o["why"] = Json(Reason(reason));
  m->messages.insert(m->messages.end(), 3, Json(o).serialize());
  m->End({}, true);
}

void Control::Desync(int frame, const DesyncParts* parts)
{
  if (m->phase != State::Phase::Running)
    return;
  const auto index = m->game.match_index;
  const auto short_text = "{\"t\":\"desync\",\"v\":1,\"m\":" + std::to_string(index) +
                          ",\"f\":" + std::to_string(frame) + "}";
  m->messages.insert(m->messages.end(), 3, short_text);
  Object p;
  Array history;
  if (parts)
  {
    p["r"] = Numbers(parts->rng);
    p["fc"] = Number(parts->fighters_crc);
    Array fighters;
    for (const auto& row : parts->fighters)
      fighters.push_back(Numbers(row));
    p["fs"] = Json(fighters);
    for (const auto& record : parts->history)
    {
      if (frame < 0 || record.frame > static_cast<u32>(frame) ||
          static_cast<u32>(frame) - record.frame > 3 || history.size() == 4)
        continue;
      Array calls;
      for (size_t i = 0; i < std::min<size_t>({record.count, record.calls.size(), 16}); ++i)
        calls.push_back(Numbers(record.calls[i]));
      history.emplace_back(
          Array{Number(record.frame), Number(record.count), Json(record.first_run), Json(calls)});
    }
  }
  p["rc"] = Json(history);
  Object o{{"t", Json("desync")},
           {"v", Number(1)},
           {"m", Number(index)},
           {"f", Number(frame)},
           {"p", Json(p)}};
  m->messages.insert(m->messages.end(), 2, Json(o).serialize());
  GameEnd end{frame, -1, true};
  m->Event(Kind::Desync, end);
  m->End(end, false);
}
}  // namespace Orca::BoProto
