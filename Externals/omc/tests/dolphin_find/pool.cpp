// Real Find lifecycle with synthetic, independently signed member replies.
// SPDX-License-Identifier: MIT OR Apache-2.0
#include "OmcKitFind.h"
#include "OmcKitMenu.h"
#include "OmcKitPoolInternal.h"
#include "omc/identity.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <utility>

namespace
{
using namespace OmcKitPool;
using namespace OmcKitFind;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "Pool test failed at %d: %s\n", __LINE__, #x); std::abort(); } } while (0)

constexpr char TARGET[] = R"({"mode":"unranked","pool":"omc-0:pplus","own_mm":"brawlonline"})";

struct Mock final : Service
{
  int64_t now = 100000;
  std::string selected, entry_json, ballot, recovery, chosen;
  int pauses = 0, resumes = 0, leaves = 0, checks = 0, starts = 0, posts = 0;
  bool here = true, writable = true, ready = false;
  Entry seat;
  Inbox inbox;
  std::optional<Reservation> saved;
  std::map<std::string, Profile> profiles;
  std::vector<std::string> replies;
  omc_key key{};
  Signature signature{};

  Mock()
  {
    CHECK(omc_key_new(&key) == 0);
    for (const auto* hash : {"aa", "bb", "cc", "dd"})
    {
      auto& p = profiles[hash];
      p.declaration = hash;
      p.build = hash;
      p.pool = "same";
      p.since = now;
      p.ping_ms = 30;
    }
  }
  DualSearch Dual()
  {
    return {[&] { ++checks; return here; }, [&] { ++pauses; }, [&] { ++resumes; }, [&] { ++leaves; }};
  }
  int64_t Now() override { return now; }
  std::optional<Entry> Select(std::string_view target, const OmcKit::Admission&) override
  {
    selected = target;
    return Entry{"ignored", "local", "aa", "east", 1000};
  }
  std::optional<Profile> Describe(const Entry& e) override
  {
    return profiles[e.declaration];
  }
  std::array<uint8_t, 32> PublicKey(std::string_view) override
  {
    std::array<uint8_t, 32> bytes;
    std::copy_n(key.id, bytes.size(), bytes.begin());
    return bytes;
  }
  Signature Sign(std::string_view bytes) override
  {
    Signature sig;
    CHECK(omc_sign(&key, "", bytes.data(), bytes.size(), sig.data()) == 0);
    return sig;
  }
  void Post(std::string_view path, std::string_view member, std::string body, Signature sig) override
  {
    ++posts;
    CHECK(member == "local");
    const std::string bytes = "[\"pool-proof-1\",\"" + std::string(path) + "\",\"local\"," + body + "]";
    CHECK(omc_verify(key.id, "", bytes.data(), bytes.size(), sig.data()) == 0);
    if (path == "/entries")
      entry_json = body;
    else if (path == "/exit" || path == "/didnt-start")
    {
      CHECK(saved);
      CHECK(body == "{\"ID\":\"" + saved->offer.id + "\",\"Seat\":\"" + saved->seat.id + "\"}");
    }
    else
    {
      CHECK(path == "/votes");
      ballot = body;
      signature = sig;
      if (Yes())
        CHECK(saved && !saved->seat.id.empty());  // durable before POST
    }
  }
  bool Yes() const { return ballot.ends_with("\"Yes\":true}"); }
  bool No() const { return ballot.ends_with("\"Yes\":false}"); }
  Inbox Read(const Entry& e) override
  {
    seat = e;
    return std::exchange(inbox, {});
  }
  bool SignedExit() const override { return true; }
  void Recover(std::string_view id, int64_t until, Signature sig) override
  {
    recovery = id;
    CHECK(sig == Sign("[\"pool-proof-1\",\"/claims/" + recovery + "\",\"local\",{\"Until\":" +
                      std::to_string(until) + "}]"));
  }
  void Choose(const Offer& o, Signature sig) override
  {
    CHECK(sig != signature);
    chosen = o.id;
  }
  void Reply(const Offer&, std::string_view reason) override { replies.emplace_back(reason); }
  std::optional<Go> TakeGo(const Offer& o) override
  {
    CHECK(saved && saved->offer == o);
    if (!ready)
      return {};
    ++starts;
    return Go{{1, 2}, {}};
  }
  bool Load(std::optional<Reservation>& r) override { r = saved; return true; }
  bool Save(const std::optional<Reservation>& r) override
  {
    if (!writable)
      return false;
    saved = r;
    return true;
  }
  Offer Pair(std::string id = "claim")
  {
    // Equal member names route only. Neither own_mm nor member name
    // implies same build or makes the outside seat ineligible.
    return {id, "local", {seat, {"B", "local", "bb", "west", 1060, 1, seat.until}}, now + 5000};
  }
  Claim Commit()
  {
    CHECK(saved && Yes());
    Claim c{saved->offer, "committed", {}};
    c.votes[seat.id] = signature;
    auto peer = ballot.substr(0, ballot.rfind(",\"Seat\":")) + R"(,"Seat":"B","Yes":true})";
    c.votes["B"] = Sign(R"(["pool-proof-1","/votes","local",)" + peer + "]");
    return c;
  }
  void Start()
  {
    CHECK(Find(QUEUE, TARGET) && selected == TARGET);
    Poll();
    CHECK(Searching());
  }
};

void Judgement()
{
  Mock m;
  CHECK(Install(m, m.Dual()));
  m.Start();
  const auto alias = m.seat.id;
  CHECK(alias.size() == 32 && m.posts == 1 && m.seat.seq == 1 && m.seat.until == 130000);
  CHECK(m.entry_json == "{\"ID\":\"" + alias + R"(","Owner":"local","Declaration":"aa","Region":"east","Rating":1000,"Seq":1,"Until":130000,"Withdraw":false})");
  CHECK(m.entry_json.find("brawlonline") == std::string::npos);
  m.now += 9999;
  Poll();
  CHECK(m.posts == 1);
  ++m.now;
  Poll();
  Poll();
  CHECK(m.posts == 2 && m.seat.seq == 2 && m.seat.until == 140000);
  auto a = m.Pair();
  auto& me = m.profiles["aa"];
  auto& them = m.profiles["bb"];
  const auto reject = [&](Offer o) {
    m.ballot.clear();
    m.inbox.claim = Claim{o, "held", {}};
    Poll();
    CHECK(m.No() && !m.saved);
  };
  them.max_gap = 59;
  me.max_gap = 100;
  me.window = 200;
  reject(a);
  them.max_gap = 60;
  them.blocked = true;
  reject(a);
  them.blocked = false;
  me.max_ping_ms = 60;
  them.ping_ms.reset();
  reject(a);
  them.ping_ms = 61;
  reject(a);
  them.ping_ms = 60;
  them.require_region = true;
  reject(a);
  them.require_region = false;
  them.declaration = "wrong";
  reject(a);
  them.declaration = "bb";
  them.attributes["lat"] = {Attribute::Close, true, 2};
  them.values["lat"] = 5.0;
  reject(a);
  me.values["lat"] = 2.0;
  reject(a);
  me.values["lat"] = 3.0;
  auto invalid = a;
  invalid.roster[1] = m.seat;
  reject(invalid);

  // Three pairwise intersections, no stage common to the full lineup.
  auto four = a;
  four.roster.push_back({"C", "c", "cc", "east", 1050, 1, m.seat.until});
  four.roster.push_back({"D", "d", "dd", "east", 1060, 1, m.seat.until});
  for (auto& [name, profile] : m.profiles)
    profile.players = 4;
  them.attributes.clear();
  me.attributes["stage"] = {Attribute::Overlap};
  me.values["stage"] = Set{"a", "b"};
  them.values["stage"] = Set{"b", "c"};
  m.profiles["cc"].values["stage"] = Set{"a", "c"};
  m.profiles["dd"].values["stage"] = Set{"a", "b", "c"};
  reject(four);
  m.profiles["cc"].values["stage"] = Set{"b"};
  m.profiles["cc"].max_gap = 5;
  reject(four);
  m.profiles["cc"].max_gap.reset();
  m.writable = false;
  reject(four);
  m.writable = true;
  m.inbox.claim = Claim{four, "held", {}};
  Poll();
  CHECK(m.Yes() && m.saved && m.saved->offer == four);
  m.inbox.claim = Claim{four, "cancelled", {}};
  Poll();
  CHECK(Searching() && LastResult().result == OMC_PEER_LEFT && !m.saved);
  Cancel();
  CHECK(m.entry_json.ends_with("\"Withdraw\":true}"));
  m.Start();
  CHECK(m.seat.id != alias);
  const auto previous = m.seat.id;
  m.now += 31000;
  Poll();
  Poll();
  CHECK(m.seat.id != previous && m.seat.seq == 1);
  Cancel();
}

void Priority()
{
  Mock m;
  CHECK(Install(m, m.Dual()));
  m.Start();
  auto& me = m.profiles["aa"];
  me.prefer = {"rating", "build"};
  me.window = 50;
  me.widen = 20;
  m.profiles["bb"].build = me.build;
  auto local = m.Pair("own");
  auto other = local;
  other.id = "outside";
  other.roster[1] = {"C", "remote", "cc", "east", 1010, 1, m.seat.until};
  m.inbox.offers = {local, other};
  Poll();
  CHECK(m.chosen == "outside" && m.pauses == 1 && m.ballot.empty());
  m.now += 5000;
  Poll();
  CHECK(m.resumes == 1);
  me.since = m.now - 60000;  // gap 60 now in range, build breaks the tie
  local.until = other.until = m.now + 5000;
  m.inbox.offers = {other, local};
  m.inbox.claim = Claim{other, "held", {}};
  Poll();
  CHECK(m.No() && m.chosen == "own");
  m.inbox.claim = Claim{local, "held", {}};
  Poll();
  CHECK(m.Yes() && m.saved->offer.id == "own");
  m.inbox.claim = Claim{local, "declined", {}};
  Poll();
  CHECK(m.resumes == 2);
  m.inbox.claim = Claim{other, "held", {}};
  Poll();
  CHECK(m.Yes() && m.saved->offer.id == "outside");  // no delay for our build
  m.inbox.claim = Claim{other, "expired", {}};
  Poll();
  Cancel();
}

void Recovery()
{
  using Owner = OmcKitPool::detail::Owner;
  Mock m;
  Go go;
  {
    Owner before;
    CHECK(before.Install(m, m.Dual()));
    CHECK(before.Begin(TARGET, OmcKit::QueueAdmission()) == Owner::Start::Pool);
    before.Poll(go);
    m.inbox.claim = Claim{m.Pair(), "held", {}};
    before.Poll(go);
    CHECK(m.saved && m.Yes());
    const auto sig = m.signature;
    const std::string prefix = R"({"Offer":{"ID":"claim","Member":"local","Roster":[)";
    CHECK(m.ballot == prefix + m.entry_json +
          R"(,{"ID":"B","Owner":"local","Declaration":"bb","Region":"west","Rating":1060,"Seq":1,"Until":130000,"Withdraw":false}],"Until":105000},"Seat":")" +
          m.seat.id + R"(","Yes":true})");
    m.now += 501;
    m.inbox.claim = Claim{m.saved->offer, "held", {}};
    before.Poll(go);
    CHECK(sig == m.signature && m.recovery == "claim");
  }
  // Lost reply, restart and local expiry. Neither a new claim nor a
  // changed declaration, roster or proof can release this seat.
  m.now += 60000;
  m.recovery.clear();
  CHECK(Install(m, m.Dual()));
  Poll();
  CHECK(m.recovery == "claim" && !Find());
  auto commit = m.Commit();
  for (int i = 0; i < 4; ++i)
  {
    auto wrong = commit;
    if (i == 0) wrong.offer.id = "other";
    if (i == 1) wrong.offer.roster[1].declaration = "forged";
    if (i == 2) std::reverse(wrong.offer.roster.begin(), wrong.offer.roster.end());
    if (i == 3) wrong.votes["B"][0] ^= 1;
    m.inbox.claim = wrong;
    Poll();
    CHECK(State() == SearchState::Searching && m.saved && !Find());
  }
  m.inbox.claim = commit;
  Poll();
  CHECK(State() == SearchState::Matched && m.leaves == 1 && m.saved);
  m.ready = true;
  Poll();
  Poll();
  CHECK(m.starts == 1 && m.saved->handed_off && State() == SearchState::Linking);
  DidntStart();
  DidntStart();
  CHECK(!OmcKit::InMatch() && !m.saved && m.replies == std::vector<std::string>{"didnt-start"});
  CHECK(LastResult().reason == "didnt-start");
}

void Dual()
{
  Mock m;
  CHECK(Install(m, m.Dual()));
  OmcKitMenu::Search("unranked");
  CHECK(m.posts == 1 && Searching());  // publication on the Find tick
  Poll();
  m.here = false;
  m.inbox.claim = Claim{m.Pair(), "held", {}};
  Poll();
  CHECK(m.No() && m.checks == 1 && m.pauses == 1 && !m.saved && !Searching());
  CHECK(LastResult().reason == "busy");
  CHECK(m.replies.back() == "busy" && m.entry_json.ends_with("\"Withdraw\":true}"));
  m.here = true;
  m.Start();
  m.inbox.claim = Claim{m.Pair(), "held", {}};
  m.inbox.offers = {m.inbox.claim->offer, m.Pair("also-pending")};
  Busy();
  CHECK(m.No() && !Searching() && m.replies.size() == 3 && LastResult().reason == "busy");
  m.Start();
  m.inbox.claim = Claim{m.Pair(), "held", {}};
  Poll();
  CHECK(m.Yes());
  Busy();
  CHECK(!Find() && m.saved && m.saved->cancelled);
  m.inbox.claim = m.Commit();
  Poll();
  CHECK(!m.saved && !Searching() && !m.starts && m.replies.back() == "didnt-start");
  CHECK(m.leaves == 0);  // a late commit cannot cancel the other winner
  m.Start();
  m.inbox.claim = Claim{m.Pair(), "held", {}};
  Poll();
  m.inbox.claim = m.Commit();
  Poll();
  DidntStart();
  CHECK(!m.saved && !m.starts && m.replies.back() == "didnt-start");
  m.Start();
  m.inbox.claim = Claim{m.Pair(), "held", {}};
  Poll();
  Cancel();
  CHECK(!Find() && m.saved && m.saved->cancelled);
  m.inbox.claim = Claim{m.saved->offer, "cancelled", {}};
  Poll();
  CHECK(!m.saved && !Searching());
}
}  // namespace

int PoolTests()
{
  Judgement();
  Priority();
  Recovery();
  Dual();
  return 0;
}
