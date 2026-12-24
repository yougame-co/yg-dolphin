// One signed group, N independent drivers. Synthetic RAM-free frames after the
// real Brawl profile's lock-in and SETUP. No sockets, account or game files.
// SPDX-License-Identifier: GPL-2.0-or-later
#include "mesh_api.h"
#include "../../kits/dolphin/profiles/BrawlPPlus.cpp"
#include "../../kits/dolphin/profiles/BrawlOnline.h"
#include "OmcKitEvents.h"
#include "check.h"
#include "fields.h"
#include "omc/hash.h"
#include "omc/udp.h"
#include "yougame_online.h"
#include "Core/ConfigManager.h"
#include "Core/System.h"
#include "InputCommon/GCPadStatus.h"
#include <map>

namespace OmcKit
{
static Profile* attached;
const ProfileEntry omc_kit_profiles[] = {{"BrawlPPlus", []() -> Profile* {
  return attached = new BrawlOnline();
}}};
const int omc_kit_profile_count = 1;
}

static const omc_config_v4* ready;
static int handoffs, released, notices, searches, retries;
static bool failed;
static std::string pinned_name;
static std::array<u8, 32> pinned_key;

const yg_match_api* yg_online_match()
{
  static const yg_match_api api{
      [](yg_match_event* event, omc_link*) -> int {
        if (std::exchange(failed, false))
          return YG_MATCH_FAILED;
        if (!ready)
          return 0;
        std::strcpy(event->phase, "matched");
        return YG_MATCH_STATUS;
      },
      [](const char* mode, const char* options) {
        CHECK(std::strstr(options, "\"mode\":\"2v2\""));
        if (!std::strcmp(mode, "queue"))
          ++searches;
        else
          CHECK(!std::strcmp(mode, "room"));
      },
      [](const char* issuer, const unsigned char* key, unsigned char minor) {
        CHECK(issuer && key && minor == OMC_WIRE_MINOR_V4);
        pinned_name = issuer;
        std::copy_n(key, pinned_key.size(), pinned_key.begin());
        return 1;
      },
      [](void* config, void* callbacks, unsigned char* minor) {
        auto& c = *static_cast<omc_config_v4*>(config);
        auto& io = *static_cast<omc_callbacks_v4*>(callbacks);
        CHECK(c.struct_size == sizeof c && c.roster.struct_size == sizeof c.roster &&
              io.struct_size == sizeof io && ready);
        *minor = 0;
        c = *std::exchange(ready, nullptr);
        CHECK(!c.input_bytes && !c.frame_us);
        io.read = [](void*, uint8_t*, uint8_t*, void*, size_t) { return size_t{0}; };
        io.send = [](void*, uint8_t, const void*, size_t) {};
        io.done = [](void*) { ++released; };
        ++handoffs;
        return 1;
      }};
  return &api;
}

namespace
{
using namespace OmcKit;
using Bytes = std::vector<uint8_t>;
constexpr u32 FIRST = OMC_BPP0_START_FRAME, LAST = FIRST + 120;
constexpr u64 NOW = 1800000000;

struct ProfileFixture : BrawlPPlus
{
  void Select(u8 index)
  {
    picked_.ready = true;
    picked_.character = 1 + index;
    picked_.costume = index;
    picked_.stage = index == 0 ? 1 : 2;
  }
};

struct Peer : Kit
{
  GroupStatus group;
  Peer* peers = nullptr;
  ProfileFixture profile;
  omc_identity id{};
  bool orca = false;
  OrcaGuest guest{};
  omc_drv_v4* driver = nullptr;
  std::deque<std::pair<u8, Bytes>> packets;
  Bytes setup, barrier, receipt;
  std::vector<u64> hashes;
  omc_bpp0_group_l1 state{};
  // OMC1 section 3: this peer's own HELLO fragments by control sequence (flags, bytes), and
  // the picks it saw each peer propose.
  std::map<u32, std::pair<u8, Bytes>> hello_parts;
  std::map<u8, Bytes> proposals;
  u64 go_l1 = 0;
  int go = 0, started = 0, terminal = 0, done = 0, notices = 0;
  bool offline = false;
  std::string mode;
  bool InMatch() const override { return !terminal; }
  bool Host() const override { return group.local == 0; }
  bool WaitFor(const std::function<bool()>& ready) override { return ready(); }
  StartState PollStart() override { CHECK(false); return StartState::Ended; }
  void Note(const char*, const std::string&) override {}
  int64_t Ticks() const override { return 0; }
  void SkipOnSchedule(int64_t) override {}
  void FlushGpu() override {}
  void Leave(const std::string&) override { CHECK(false); }
  PadState HostPad(int) const override { return {}; }
  u8 LocalPorts() const override { return group.roster.port_mask[group.local]; }
  void KeepRegisters() override {}
  void PutBackRegisters() override {}
  Stats DriverStats() const override { return {}; }
  void OverridePad(int, const PadState*) override {}
  bool SendPick(const u8*, size_t) override { return false; }
  size_t TheirPick(u8*, size_t, bool*) const override { return 0; }
  GroupStatus Group() const override { return group; }
  std::string Mode() const override { return mode; }
  std::string Offered() const override { return mode; }
  std::string TheirName() const override { return {}; }
  void Show(const std::string&) override {}

  u64 Hash() const
  {
    const auto local = omc_bpp0_group_hash(&state);
    if (state.count == 2)
      CHECK(local == omc_bpp0_l1_hash(&state.base));
    return local;
  }

  void Run(u32 frame, const u8* pads, size_t len)
  {
    CHECK(go == 1 && started == 1 && frame == FIRST + hashes.size());
    CHECK(len == state.count * OMC_BPP0_PAD_BYTES);
    state.base.game_frame = frame;
    state.base.timer = LAST - frame;
    for (int i = 0; i < state.count; ++i)
    {
      auto& f = i < 2 ? state.base.fighter[i] : state.extra[i - 2];
      f.found = 1;
      f.stocks = 4 - i;
      f.x = f.x * 33 + pads[OMC_BPP0_PAD_BYTES * i];
      f.y = frame + i;
    }
    hashes.push_back(Hash());
  }

  void Hold(u8* out, size_t cap, size_t* n)
  {
    if (!Host())
      return;
    auto s = std::make_unique<omc_bpp0_setup>();
    CHECK(!omc_bpp0_setup_decode(s.get(), setup.data(), setup.size()));
    auto add = [&](const char* name, u32 value) {
      CHECK(!omc_bpp0_add_value(s->start, &s->n_start, name, value));
    };
    add("frame_delta", 0x3f800000);
    add("game_frame", 1);
    add(FEEDS_GPU, 1);
    for (auto name : {"app_frame", "persistent_frame", "serial", "rng.0", "rng.1", "rng.2",
                      "start_point.0", "start_point.1", "start_point.2", "start_point.3",
                      "stage_buttons", "alt_costume.0", "alt_costume.1", "alt_costume.2",
                      "alt_costume.3", "task_order.0.game"})
      add(name, 0);
    CHECK(GroupStart(*s));
    *n = omc_bpp0_setup_encode(s.get(), out, cap);
    CHECK(*n);
    barrier.assign(out, out + *n);
    s->set_rule[9] ^= 1;
    const auto bad = omc_bpp0_setup_encode(s.get(), out, cap);
    CHECK(bad && CheckGroupSetup(nullptr, &group.roster, nullptr, 0, out, bad, setup.data(), setup.size()));
    std::copy(barrier.begin(), barrier.end(), out);
  }

  void Open(omc_config_v4 c)
  {
    profile.kit = this;
    profile.Select(group.local);
    state.count = group.roster.n_ports;
    omc_callbacks_v4 io{};
    io.struct_size = sizeof io;
    io.ctx = this;
    io.send = [](void* ctx, u8 to, const void* data, size_t n) {
      auto& p = *static_cast<Peer*>(ctx);
      auto* b = static_cast<const u8*>(data);
      CHECK(to != p.group.local && to < p.state.count);
      // "OMC1", minor, type, flags, phase, ticket, seq, ack, from, to; control seq; data; MAC.
      if (n > 30 + 8 && !std::memcmp(b, "OMC1", 4) && b[5] == 1 && b[24] == p.group.local)
        p.hello_parts.try_emplace(get32(b + 26), b[6], Bytes(b + 30, b + n - 8));
      if (!p.offline && !p.peers[to].offline)
        p.peers[to].packets.emplace_back(p.group.local, Bytes(b, b+n));
    };
    io.read = [](void* ctx, u8* from, u8* path, void* out, size_t cap) -> size_t {
      auto& p = *static_cast<Peer*>(ctx);
      if (p.offline || p.packets.empty())
        return 0;
      auto [sender, b] = std::move(p.packets.front());
      p.packets.pop_front();
      *from = sender;
      *path = (sender + p.group.local) % 2 ? OMC_PATH_RELAY : OMC_PATH_DIRECT;
      CHECK(b.size() <= cap);
      std::memcpy(out, b.data(), b.size());
      return b.size();
    };
    io.done = [](void* ctx) { ++static_cast<Peer*>(ctx)->done; };
    CHECK(profile.ConfigureGroup(c, io));
    omc_drv_host_v4 h{};
    h.struct_size = sizeof h;
    h.ctx = this;
    h.picks = [](void* ctx, u8* out, size_t cap, size_t* n) {
      auto& p = *static_cast<Peer*>(ctx);
      *n = p.profile.Picks(out, cap);
      CHECK(*n == PICKS_BYTES && out[3] == p.group.local);
      omc_pick_v4 fake{static_cast<u8>((p.group.local + 1) % p.state.count), out, *n};
      CHECK(CheckGroupPick(nullptr, &p.group.roster, &fake, 1));
      return 1;
    };
    h.setup = [](void* ctx, const omc_roster_v4* r, const omc_pick_v4* picks, size_t n,
                 u8* out, size_t cap) {
      return static_cast<Peer*>(ctx)->profile.SetupGroup(*r, picks, n, out, cap);
    };
    h.load = [](void* ctx, const u8* data, size_t n) {
      auto& p = *static_cast<Peer*>(ctx);
      p.setup.assign(data, data+n);
      return p.profile.Load(data, n);
    };
    h.barrier = [](void* ctx, u8* out, size_t cap, size_t* n) {
      static_cast<Peer*>(ctx)->Hold(out, cap, n);
      return 1;
    };
    h.start = [](void* ctx, const u8* data, size_t n) {
      static_cast<Peer*>(ctx)->barrier.assign(data, data+n);
      return 0;
    };
    h.hash = [](void* ctx) { return static_cast<Peer*>(ctx)->Hash(); };
    h.run = [](void* ctx, u32 f, const u8* data, size_t n, int) { static_cast<Peer*>(ctx)->Run(f, data, n); };
    h.over = [](void* ctx, u32 frame, omc_result_v4* out) {
      if (frame != LAST)
        return 0;
      auto& p = *static_cast<Peer*>(ctx);
      auto s = std::make_unique<omc_bpp0_setup>();
      CHECK(!omc_bpp0_setup_decode(s.get(), p.setup.data(), p.setup.size()));
      omc_result r{};
      r.n_ports = p.state.count;
      for (u8 i = 0; i < r.n_ports; ++i)
        r.ports[i].port = i, r.ports[i].stocks = 4 - i;
      omc_bpp0_place_teams(&r, s.get(), 0);
      out->n_ports = r.n_ports;
      for (u8 i = 0; i < r.n_ports; ++i)
        out->ports[i] = {p.group.roster.ports[i], r.ports[i].placement, r.ports[i].stocks, 0};
      return 1;
    };
    h.event = [](void* ctx, const omc_event_v4* e) {
      auto& p = *static_cast<Peer*>(ctx);
      CHECK(e->type != OMC_REJECTED && e->type != OMC_DESYNC);
      if (e->type == OMC_GO_V4)
        ++p.go, p.go_l1 = p.Hash();
      if (e->type == OMC_PROPOSAL)
        p.proposals[e->peer_id].assign(e->data, e->data + e->len);
      if (e->type == OMC_START)
        ++p.started;
      if (e->type == OMC_RESULT || e->type == OMC_VOID_ALL_V4)
      {
        CHECK(!p.terminal);
        p.terminal = e->type;
        if (e->type == OMC_VOID_ALL_V4 && !p.orca)
        {
          detail::DriverNote("over", e->text, false, {}, p.profile.menu_setup);
          const auto end = detail::MatchEnd();
          CHECK(end.outcome.reason == "void_all" && end.outcome.text.find("won’t count") != std::string::npos);
          ++p.notices;
        }
      }
    };
    h.receipt = [](void* ctx, const void* data, size_t n) {
      auto& p = *static_cast<Peer*>(ctx);
      CHECK(p.receipt.empty() && n);
      const auto* b = static_cast<const u8*>(data);
      p.receipt.assign(b, b+n);
    };
#ifdef OMC_TEST_ORCA
    if (orca)
    {
      guest = OrcaMesh(c, io, h, state.base, state.extra,
                       [](void* ctx) { ++static_cast<Peer*>(ctx)->notices; });
      return;
    }
#endif
    // The very same signed commit must fail under a different public key.
    auto wrong = c;
    wrong.issuer[0] ^= 1;
    CHECK(!omc_drv_new_v4(&wrong, &io, &h));
    driver = omc_drv_new_v4(&c, &io, &h);
    CHECK(driver);
  }
};

// What each side put on the wire and agreed on, printed before the checks so a failure keeps it.
std::string Hex(const u8* p, size_t n)
{
  std::string out;
  char b[3];
  for (size_t i = 0; i < n; ++i)
    std::snprintf(b, sizeof b, "%02x", p[i]), out += b;
  return out;
}

std::string Sha(const Bytes& b)
{
  u8 d[32];
  omc_sha256(b.data(), b.size(), d);
  return Hex(d, 8);
}

std::string Text(const u8* p, size_t n)
{
  return std::string(reinterpret_cast<const char*>(p), n);
}

// This peer's HELLO body, from control sequence 0 through the fragment flagged last.
Bytes Hello(const Peer& p)
{
  Bytes out;
  u32 next = 0;
  for (const auto& [seq, part] : p.hello_parts)
  {
    if (seq != next++)
      return {};
    out.insert(out.end(), part.second.begin(), part.second.end());
    if (part.first & 2)
      return out;
  }
  return {};
}

std::map<int, Bytes> Fields(const Bytes& body)
{
  std::map<int, Bytes> out;
  const u8* b = body.data();
  size_t n = body.size();
  const u8* v;
  u32 len;
  while (int k = next_field(&b, &n, &v, &len))
    out[k].assign(v, v + len);
  return out;
}

std::string Show(int key, const Bytes& v)
{
  const auto* p = v.data();
  const auto n = v.size();
  switch (key)
  {
  case 1: case 7: case 8: case 11:
    return std::to_string(number(p, static_cast<u32>(n)));
  case 2: case 4: case 5: case 10: case 13:
    return "\"" + Text(p, n) + "\" (" + Hex(p, n) + ")";
  case 3:
    return n < 32 ? Hex(p, n) : "fp " + Hex(p, 32) + " mode \"" + Text(p + 32, n - 32) + "\"";
  case 12:
    return n < 2 ? Hex(p, n) : std::to_string(get16(p)) + " bytes \"" + Text(p + 2, n - 2) + "\"";
  case 17:
    return n != 12 ? Hex(p, n) : "first " + std::to_string(get32(p)) + " frame_us " +
                                    std::to_string(get32(p + 4)) + " every " + std::to_string(get32(p + 8));
  case 16:
    return std::to_string(n) + " bytes (session key, nonce, seat delegation)";
  default:
    return Hex(p, std::min<size_t>(n, 32)) + (n > 32 ? "..." : "");
  }
}

void Report(std::span<Peer> all, const char* order, int drop)
{
  const auto kind = [](const Peer& p) { return p.orca ? "Orca" : "kit"; };
  std::string lineup;
  for (const auto& p : all)
    lineup += std::string(lineup.empty() ? "" : ",") + kind(p);
  std::printf("xplay: === run %s lineup %s (P1 = peer 0 = host: %s) drop %d\n", order ? order : "-",
              lineup.c_str(), kind(all[0]), drop);
  for (const auto& p : all)
    std::printf("xplay: peer %u %-4s go %d start %d terminal %s notices %d done %d frames %zu "
                "setup %zu/%s barrier %zu/%s go_l1 %016llx receipt %zu/%s\n",
                p.group.local, kind(p), p.go, p.started,
                p.terminal == OMC_RESULT ? "result" : p.terminal == OMC_VOID_ALL_V4 ? "void_all" : "none",
                p.notices, p.done, p.hashes.size(), p.setup.size(), Sha(p.setup).c_str(),
                p.barrier.size(), Sha(p.barrier).c_str(), static_cast<unsigned long long>(p.go_l1),
                p.receipt.size(), p.receipt.empty() ? "-" : Sha(p.receipt).c_str());
  if (drop >= 0)
    return;
  const auto& host = all[0];
  auto setup = std::make_unique<omc_bpp0_setup>();
  if (!omc_bpp0_setup_decode(setup.get(), host.setup.data(), host.setup.size()))
  {
    std::printf("xplay: setup seed %08x stage %02x%02x teams_mode %u team_attack(set_rule[9]) %u n_start %u\n",
                setup->session_seed, setup->init_block[0x12], setup->init_block[0x13],
                setup->init_block[INIT_TEAMS], setup->set_rule[9], setup->n_start);
    for (u8 i = 0; i < all.size(); ++i)
      std::printf("xplay: setup port %u char %u costume %u team %u\n", i, setup->ports[i].character,
                  setup->ports[i].costume, setup->ports[i].team);
  }
  auto barrier = std::make_unique<omc_bpp0_setup>();
  if (!omc_bpp0_setup_decode(barrier.get(), host.barrier.data(), host.barrier.size()))
  {
    std::string start;
    for (u32 i = 0; i < barrier->n_start; ++i)
    {
      char v[16];
      std::snprintf(v, sizeof v, "%x", barrier->start[i].value);
      start += std::string(i ? ", " : "") + barrier->start[i].name + "=" + v;
    }
    std::printf("xplay: barrier start values (%u, wire order): %s\n", barrier->n_start, start.c_str());
  }
  for (u8 j = 0; j < all.size(); ++j)
  {
    std::string views;
    for (const auto& p : all)
      if (const auto it = p.proposals.find(j); it != p.proposals.end())
        views += " " + std::to_string(p.group.local) + ":" + Hex(it->second.data(), it->second.size());
    std::printf("xplay: picks of port %u as each peer received them:%s\n", j, views.c_str());
  }
  std::string checks;
  for (u32 f = FIRST; f <= LAST; f += OMC_BPP0_EVERY)
  {
    const auto i = f - FIRST;
    bool same = true;
    for (const auto& p : all)
      same &= i < p.hashes.size() && p.hashes[i] == host.hashes[i];
    char line[48];
    std::snprintf(line, sizeof line, " %u:%016llx%s", f,
                  static_cast<unsigned long long>(i < host.hashes.size() ? host.hashes[i] : 0), same ? "" : "(DIFFERS)");
    checks += line;
  }
  std::printf("xplay: checkpoints (host value; all peers equal unless marked):%s\n", checks.c_str());
  std::map<int, std::vector<Bytes>> hello;
  for (const auto& p : all)
    for (auto& [k, v] : Fields(Hello(p)))
      hello[k].resize(all.size()), hello[k][p.group.local] = v;
  for (const auto& [k, values] : hello)
  {
    const bool same = std::ranges::all_of(values, [&](const Bytes& v) { return v == values[0]; });
    if (same)
    {
      std::printf("xplay: hello f%-2d same on all 4: %s\n", k, Show(k, values[0]).c_str());
      continue;
    }
    for (const auto& p : all)
      std::printf("xplay: hello f%-2d peer %u %-4s: %s\n", k, p.group.local, kind(p),
                  Show(k, values[p.group.local]).c_str());
  }
  std::printf("xplay: hello field 19 present on any peer: %s\n", hello.contains(19) ? "yes" : "no");
}

void Handoff(const omc_config_v4& c)
{
  if (!handoffs)
  {
    SConfig::GetInstance().game_id = "RSBE01";
    auto& system = Core::System::GetInstance();
    system.ram.resize(0x600000);
    Options options;
    options.engine_release = c.engine_release;
    CHECK(Attach(options));
    PatchHooks(system);
    CHECK(HasDriver());
    CHECK(!OmcKitFind::EnableOmc1());
    for (const auto* bad : {R"({"game":{"siteUrl":"https://yougame.co"}})",
                            R"({"siteUrl":"http://yougame.co"})",
                            R"({"siteUrl":"https://staging.yougame.co.example"})"})
    {
      app_hello = bad;
      CHECK(!OmcKitFind::EnableOmc1() && pinned_name.empty());
    }
    // Compare the SDK's raw key against each site's published SHA-256 key ID.
    u8 digest[32];
    app_hello = R"({"siteUrl":"https://staging.yougame.co","issuer":"other","key":"fake"})";
    CHECK(OmcKitFind::EnableOmc1() && pinned_name == "staging.yougame.co");
    omc_sha256(pinned_key.data(), pinned_key.size(), digest);
    CHECK(Hex(digest, 8) == "4b92603c6e9e9800");
    app_hello = R"({"siteUrl":"https://yougame.co","game":{"siteUrl":"https://staging.yougame.co"}})";
    CHECK(OmcKitFind::EnableOmc1() && pinned_name == "yougame.co");
    omc_sha256(pinned_key.data(), pinned_key.size(), digest);
    CHECK(Hex(digest, 8) == "359d8cf617cf4a40");
    CHECK(OmcKitFind::EnableOmc1("pool.example", c.issuer));
    CHECK(pinned_name == "pool.example" && std::equal(pinned_key.begin(), pinned_key.end(), c.issuer));
    app_hello = nullptr;
    OmcKitFind::SetNotice([](void*, const char* text, bool) {
      if (std::strstr(text, "won’t count"))
        ++notices;
      if (!std::strcmp(text, "The match ended with no result. Searching again..."))
        ++retries;
    }, nullptr);
  }
  ready = &c;
  CHECK(OmcKitFind::JoinRoom("abcdef", "2v2"));
  OmcKitFind::Poll();
  CHECK(InMatch() && State() == DriverState::Meeting && RosterStatus().local == c.local_peer);
  CHECK(!attached->GameOwnsSetup());
  // BO's old PPOM lock must not capture a four-player admission. Feed four
  // actual VS panel structures, then inspect SI overrides and the signed teams.
  const auto& g = *attached->guest;
  g.Set32(0x80017508, 0x4BFFFCAC);
  g.Set32(0x805A0060, 0x80001000);
  g.Set32(0x80001004, 0x80002000);
  g.Set32(0x80002000, 0x80003000);
  constexpr char scene[] = "scSelctCharacter";
  CHECK(g.Write(0x80003000, scene, sizeof scene));
  g.Set32(0x80002400, 0x80009000);
  for (u8 i = 0; i < 4; ++i)
  {
    const u32 area = 0x8000A000 + i * 0x1000;
    g.Set32(0x80009044 + 4*i, area);
    g.Set32(area + 0x1b4, i == c.local_peer);
    g.Set32(area + 0x1c0, 9);
  }
  Gprb::Session::local = {.ready = true, .char_kind = 7, .stage_pick = 1, .game = 1};
  u8 pending[64];
  CHECK(!attached->Picks(pending, sizeof pending));
  GCPadStatus physical{};
  physical.isConnected = true;
  physical.button = 0x400;
  physical.stickX = 37;
  OmcKit::Pad(0, &physical);
  attached->Boundary(g);
  CHECK(g.U8(0x800095c8) == 1 && g.U8(0x800095cb) == 1);
  for (u8 i = 0; i < 4; ++i)
  {
    CHECK(g.U32(0x8000A1C0 + i * 0x1000) == c.roster.ports[i].team_id);
    GCPadStatus sample = i == 0 ? physical : GCPadStatus{};
    const bool driven = OmcKit::Pad(i, &sample);
    CHECK(driven == (i != 0 || c.local_peer != 0));
    if (i == c.local_peer)
      CHECK(sample.button == 0x400 && sample.stickX == 37);
    else
      CHECK(sample.button != 0x400);
  }
  CHECK(RosterStatus().roster.port_mask[c.local_peer] == (1u << c.local_peer));
  failed = true;
  OmcKitFind::Poll();
  CHECK(!InMatch() && OmcKitFind::LastResult().reason == "void_all");
  FrameBoundary();
  OmcKitFind::Poll();
  QueueAdmission();
  CHECK(attached->GameOwnsSetup() && handoffs == released && notices + retries == handoffs);
  if (handoffs == 1)
  {
    // Both actions yield void_all. Only failure of the queue relay resumes Find.
    for (bool local : {false, true})
    {
      ready = &c;
      CHECK(OmcKitFind::Find(OmcKitFind::QUEUE, R"({"mode":"2v2"})"));
      OmcKitFind::Poll();
      CHECK(InMatch());
      const int sent = searches;
      if (local)
        Leave();
      else
        failed = true;
      OmcKitFind::Poll();
      FrameBoundary();
      OmcKitFind::Poll();
      CHECK(!InMatch() && OmcKitFind::Searching() == !local);
      CHECK(searches == sent + !local && retries == 1);
      OmcKitFind::Cancel();
      QueueAdmission();
      CHECK(handoffs == released);
    }
  }
}

// order: one letter per peer from P1 (the host), O for Orca and K for the kit. Without it the
// last `orcas` peers are Orca's, so the kit hosts.
void Play(u8 count, int orcas, int drop, const char* order = nullptr,
          std::array<u8, 4> teams = {0, 0, 1, 1})
{
  auto peers = std::make_unique<Peer[]>(count);
  omc_config_v4 c{};
  c.struct_size = sizeof c;
  auto& r = c.roster;
  r.struct_size = sizeof r;
  r.n_peers = r.n_ports = count;
  r.policy = {OMC_DROP_VOID_ALL, OMC_QUEUE_UNRANKED, 1, 0};
  c.profile = OMC_BPP0_PROFILE;
  c.mode = count == 4 ? "2v2" : count == 3 ? "ffa" : "1v1";
  c.build = "fixture";
  c.engine_release = "test-1";
  c.unix_time = NOW;
  c.delay = 1;
  omc_key issuer{};
  CHECK(!omc_key_new(&issuer));
  std::copy_n(issuer.id, 32, c.issuer);
  omc_sha256("fixture", 7, c.fingerprint);
  omc_sha256("offer", 5, c.commit_digest);
  body t{};
  field(&t, 1, "pool.example", 12);
  field(&t, 2, issuer.id, 8);
  field(&t, 3, c.commit_digest, 16);
  Bytes game(c.fingerprint, c.fingerprint + 32);
  game.insert(game.end(), c.profile, c.profile + std::strlen(c.profile) + 1);
  game.insert(game.end(), c.mode, c.mode + std::strlen(c.mode));
  field(&t, 4, game.data(), game.size());
  Bytes roster{count, count};
  for (u8 i = 0; i < count; ++i)
    roster.push_back(r.port_mask[i] = 1u << i);
  for (u8 i = 0; i < count; ++i)
  {
    const auto team = static_cast<u8>(count == 4 ? teams[i] : OMC_TEAM_NONE);
    r.ports[i] = {i, i, 0, team};
    roster.insert(roster.end(), {i, i, 0, team});
    omc_key player{};
    auto& id = peers[i].id;
    CHECK(!omc_key_new(&player) && !omc_identity_new(&id, nullptr));
    CHECK(!omc_seat_sign(&id.seats[0], &player, c.profile, id.session.id, 0, NOW + 3600));
    id.n_seats = 1;
    u8 seat[35]{i, 0, team};
    std::copy_n(player.id, 32, seat+3);
    field(&t, 5, seat, sizeof seat);
  }
  field_u(&t, 6, NOW + 3600, 8);
  field(&t, 7, roster.data(), roster.size());
  field(&t, 8, &r.policy, 4);
  field(&t, 9, c.commit_digest, 32);
  u8 sig[64];
  CHECK(!t.bad && !omc_sign(&issuer, "omc1 ticket", t.p, t.n, sig));
  field(&t, 15, sig, sizeof sig);
  c.ticket = t.p;
  c.ticket_len = t.n;
  CHECK(GroupMode(r, c.mode));
  if (count == 4)
  {
    auto bad = r;
    bad.ports[0].team_id ^= 1;  // 3 vs 1
    CHECK(!GroupMode(bad, "2v2"));
    bad.ports[0].team_id = 2;  // third team, even with two blue ports
    CHECK(!GroupMode(bad, "2v2"));
    bad = r;
    std::swap(bad.ports[2].peer_id, bad.ports[3].peer_id);
    CHECK(!GroupMode(bad, "2v2"));
  }
  for (u8 i = 0; i < count; ++i)
  {
    auto& p = peers[i];
    p.peers = peers.get();
    p.group.roster = r;
    p.group.local = i;
    p.mode = c.mode;
#ifdef OMC_TEST_ORCA
    p.orca = order ? order[i] == 'O' : i >= count - orcas;
#else
    CHECK(!orcas && !order);
#endif
    c.local_peer = i;
    c.me = &p.id;
    omc_pair_v4 pairs[3]{};
    c.pairs = pairs;
    c.n_pairs = 0;
    for (u8 j = 0; j < count; ++j)
      if (i != j)
      {
        auto& pair = pairs[c.n_pairs++];
        pair.peer_id = j;
        std::memset(pair.pair_secret, 16 * std::min(i, j) + std::max(i, j), 32);
      }
    if (count == 4 && !orcas && drop == -1)
      Handoff(c);
    p.Open(c);
  }
  std::free(t.p);
  const std::span all{peers.get(), count};
  for (int tick = 0; tick < 1500; ++tick)
  {
    if (drop >= 0 && peers[drop].hashes.size() == 32)
      peers[drop].offline = true;  // complete cut, including LEAVEs
    for (auto& p : all)
    {
      u8 pad[OMC_BPP0_PAD_BYTES]{static_cast<u8>(1 + 4 * tick + p.group.local)};
      if (p.orca)
        p.guest.frame(p.guest.ctx, 16683ull * tick, pad, sizeof pad);
      else
        omc_drv_frame_v4(p.driver, 16683ull * tick, pad, sizeof pad);
    }
    if (std::ranges::all_of(all, [](const auto& p) { return p.terminal; }))
      break;
  }
  if (count == 4)
    Report(all, order, drop);
  auto setup = std::make_unique<omc_bpp0_setup>();
  CHECK(!omc_bpp0_setup_decode(setup.get(), peers[0].setup.data(), peers[0].setup.size()));
  CHECK(setup->set_rule[9] == 1 && setup->init_block[INIT_TEAMS] == (count == 4));
  for (u8 i = 0; i < count; ++i)
  {
    auto& p = peers[i];
    CHECK(setup->ports[i].team == r.ports[i].team_id && setup->ports[i].character == i+1);
    CHECK(p.go == 1 && p.started == 1 && p.setup == peers[0].setup && p.barrier == peers[0].barrier);
    if (drop < 0)
    {
      CHECK(p.terminal == OMC_RESULT && !p.notices);
      CHECK(p.hashes.size() == LAST - FIRST + 1 && p.hashes == peers[0].hashes);
      CHECK(!p.receipt.empty() && p.receipt == peers[0].receipt);
      omc_receipt_v4 verified{};
      verified.struct_size = sizeof verified;
      CHECK(!omc_receipt_read_v4(&verified, p.receipt.data(), p.receipt.size(), issuer.id));
      CHECK(verified.roster.n_peers == count && verified.result.final_l1 == p.hashes.back());
      for (u8 j = 0; j < count; ++j)
      {
        CHECK(verified.signers[j].peer_id == j);
        CHECK(!std::memcmp(verified.signers[j].session_key, peers[j].id.session.id, 32));
        CHECK(verified.result.ports[j].owner.team_id == r.ports[j].team_id);
        // With stocks 4,3,2,1 team 0 wins both AABB and ABAB.
        CHECK(verified.result.ports[j].placement == 1 + (count == 4 ? teams[j] : j));
      }
    }
    else
    {
      CHECK(p.terminal == OMC_VOID_ALL_V4 && p.notices == 1 && p.receipt.empty());
    }
    if (p.orca)
      p.guest.close(p.guest.ctx);
    else
      omc_drv_free_v4(p.driver);
    CHECK(p.done == 1);
  }
  if (count == 4 && drop < 0)
  {
    // The kit's own checks on the host's records, whichever build made them: the agreed
    // SETUP from the picks every peer saw, and the BARRIER against that SETUP. Tampered
    // copies must fail, so a pass above is not an unchecked one.
    std::vector<omc_pick_v4> picks;
    for (u8 j = 0; j < count; ++j)
    {
      const auto& seen = peers[(j + 1) % count].proposals.at(j);
      picks.push_back({j, seen.data(), seen.size()});
    }
    const auto& host = peers[0];
    CHECK(!CheckGroupSetup(nullptr, &r, picks.data(), count, host.setup.data(), host.setup.size(),
                           nullptr, 0));
    CHECK(!CheckGroupSetup(nullptr, &r, nullptr, 0, host.barrier.data(), host.barrier.size(),
                           host.setup.data(), host.setup.size()));
    Bytes bad;
    const auto tamper = [&](const Bytes& from, auto change) {
      auto t = std::make_unique<omc_bpp0_setup>();
      CHECK(!omc_bpp0_setup_decode(t.get(), from.data(), from.size()));
      change(*t);
      bad.assign(OMC_BPP0_MAX_SETUP, 0);
      bad.resize(omc_bpp0_setup_encode(t.get(), bad.data(), bad.size()));
      CHECK(!bad.empty() && bad != from);
    };
    tamper(host.setup, [](omc_bpp0_setup& t) { std::swap(t.ports[1].team, t.ports[2].team); });
    CHECK(CheckGroupSetup(nullptr, &r, picks.data(), count, bad.data(), bad.size(), nullptr, 0));
    tamper(host.barrier, [](omc_bpp0_setup& t) { t.set_rule[9] ^= 1; });
    CHECK(CheckGroupSetup(nullptr, &r, nullptr, 0, bad.data(), bad.size(), host.setup.data(),
                          host.setup.size()));
    tamper(host.barrier, [](omc_bpp0_setup& t) {
      for (u32 i = 0; i < t.n_start; ++i)
        if (!std::strcmp(t.start[i].name, "stage_buttons"))
          t.start[i].value = 1;
    });
    CHECK(CheckGroupSetup(nullptr, &r, nullptr, 0, bad.data(), bad.size(), host.setup.data(),
                          host.setup.size()));
    std::printf("xplay: kit checks on the %s host's records: setup and barrier accepted; tampered "
                "setup (teams), barrier (team attack) and barrier (stage_buttons) refused\n",
                host.orca ? "Orca" : "kit");
  }
  std::printf("xplay: PASS %s drop %d\n", order ? order : "-", drop);
}
}

int main(int argc, char** argv)
{
  // test_mesh <orcas> [order]: order is four letters from P1, e.g. OOKK for an Orca host.
  CHECK(argc == 2 || argc == 3);
  const int orcas = std::atoi(argv[1]);
  const char* order = argc == 3 ? argv[2] : nullptr;
  CHECK(!order || (std::strlen(order) == 4 && std::strspn(order, "OK") == 4 &&
                   std::count(order, order + 4, 'O') == orcas));
  if (!orcas)
  {
    Play(2, 0, -1);
    Play(3, 0, -1);
  }
  for (int drop = -1; drop < 4; ++drop)
    Play(4, orcas, drop, order);
  Play(4, orcas, -1, order, {0, 1, 0, 1});
  if (!orcas)
    Detach();
}
