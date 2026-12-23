// The real Find, native pool table and stdio relay, with synthetic members.
// SPDX-License-Identifier: MIT OR Apache-2.0
#include "OmcKitFind.h"
#include "OmcKitPoolInternal.h"
#include "OmcKitPoolYouGame.h"
#include "omc/identity.h"
#include "omc/ticket.h"
#include <yougame_online.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <sstream>
#include <thread>
#include <utility>

extern bool pool_meeting;

namespace
{
using namespace OmcKitPool;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "pool fixture line %d\n", __LINE__); std::abort(); } } while (0)
std::vector<Mail> messages;
std::string command;
int64_t offset;
int connected, handed, done;
bool refused;
std::optional<YouGame> host_member;

omc_key TestKey(int n)
{
  omc_key key;
  PublicBytes seed;
  seed.fill(uint8_t(n));
  omc_key_load(&key, seed.data());
  return key;
}

PublicBytes Public(int n)
{
  PublicBytes p;
  std::copy_n(TestKey(n).id, 32, p.begin());
  return p;
}

void Line(const std::string& text)
{
  std::printf("pool %s\n", text.c_str());
  std::fflush(stdout);
}

void Input(const char* line, size_t len)
{
  std::istringstream stream(std::string(line, len));
  std::string prefix, op;
  stream >> prefix >> op;
  if (op == "mail")
  {
    int kind;
    std::string seat, value, json;
    CHECK(stream >> kind >> seat >> value >> json);
    messages.push_back({Mail::Kind(kind), detail::ParseOffer(json.c_str()), seat, value == "-" ? "" : value});
  }
  else if (op == "refresh")
    offset += 10001;
  else if (op == "meeting")
    pool_meeting = true;
  else
    command = op;
}
}  // namespace

namespace OmcKitPool
{
std::optional<YouGame> HostMember()
{
  return host_member;
}
}  // namespace OmcKitPool

void PoolMatched(const void* bytes, size_t len, const omc_link* link)
{
  const std::string text(static_cast<const char*>(bytes), len);
  omc_launch_ticket ticket{};
  CHECK(!omc_launch_ticket_read(bytes, len, "toy@0", &ticket));
  CHECK(ticket.has_identity && ticket.has_fingerprint && ticket.ticket_id_len == 16);
  CHECK(text.find("OMC_SIGNED_TICKET=") != text.npos && link && link->done);
  omc_launch_ticket_clear(&ticket);
  CHECK(++handed == 1);
  link->done(link->ctx);
  Line("go");
}

int PoolTest(const char* side, const char* journal)
{
  using namespace std::chrono;
  const int n = side[0] == 'a' ? 1 : 2;
  const auto key = TestKey(n);
  YouGame cfg;
  cfg.journal = journal;
  cfg.game = "relay-test";
  cfg.service = side;
  cfg.mode = "unranked";
  cfg.pool = "toy";
  cfg.region = "east";
  cfg.declaration = std::string(64, side[0]);
  cfg.issuer = Public(3);
  cfg.sign = [&](std::string_view data) {
    Signature sig;
    CHECK(!omc_sign(&key, "", data.data(), data.size(), sig.data()));
    return sig;
  };
  cfg.key = [](std::string_view name) -> std::optional<PublicBytes> {
    if (name == "relay-test:a") return Public(1);
    if (name == "relay-test:b") return Public(2);
    return {};
  };
  bool group = true;
  cfg.describe = [&](const Entry& entry) {
    Profile p;
    p.players = group ? 4 : 2;
    p.pool = "toy";
    p.declaration = entry.declaration;
    p.prefer = {"region", "rating"};
    return p;
  };
  cfg.now = [] { return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count() + offset; };
  bool provisioning = false;
  cfg.owner_post = [&](std::string_view url, std::string_view body) {
    CHECK(url.ends_with("/relay-test/pool-member") && body.find(cfg.declaration) != body.npos);
    provisioning = true;
    Line("register");
    return true;
  };
  cfg.owner_result = [&]() -> std::optional<std::pair<int, std::string>> {
    CHECK(provisioning);
    return std::pair{200, "{\"member\":\"relay-test:" + cfg.service + "\",\"declaration\":\"" +
        cfg.declaration + "\",\"url\":\"https://rooms-staging.yougame.co/pool\"}"};
  };
  cfg.receive = [](const Entry&) { return std::exchange(messages, {}); };
  cfg.send = [](const Mail& mail) {
    Line("mail " + std::to_string(mail.kind) + " " + mail.seat + " " +
         (mail.value.empty() ? "-" : mail.value) + " " + detail::Wire(mail.offer));
  };
  cfg.error = [](std::string_view why) {
    if (why == "needs_omc1")
    {
      refused = true;
      Line("needs_omc1");
    }
    else
      Line("error");
  };
  cfg.connect = [](const Offer& offer, const std::vector<uint8_t>& bytes) {
    CHECK(offer.roster.size() == 2 && !bytes.empty() && ++connected == 1);
    Connection c{};
    c.secret.fill(42);
    c.link.send = [](void*, const void*, size_t) {};
    c.link.read = [](void*, uint8_t*, uint32_t) -> size_t { return 0; };
    c.link.done = [](void*) { CHECK(++done == 1); };
    return c;
  };

  OmcKitFind::SetEmbedLine(Input);
  CHECK(!InstallYouGame());  // no app hello yet
  bool installed = false, finishing = false;
  unsigned claims = 0;
  const auto deadline = steady_clock::now() + seconds(20);
  while (steady_clock::now() < deadline)
  {
    OmcKitFind::Poll();
    if (!installed && yg_ready())
    {
      CHECK(!InstallYouGame());  // forwarding relay alone, including v0.1.12
      host_member = cfg;
      CHECK(InstallYouGame(DualSearch{}));
      host_member.reset();
      installed = true;
      if (!OmcKitFind::Searching())
      {
        CHECK(!OmcKitFind::Find(OmcKitFind::QUEUE, R"({"mode":"unranked","pool":"toy"})"));
        CHECK(refused && !provisioning);
        refused = false;
        group = false;
        if (n == 1)
          CHECK(OmcKitFind::Find());  // the unmodified P+ menu action
        else
        {
          Search(7, [](uint64_t g) { return g == 7; }, [&](uint64_t g) {
            CHECK(g == 7 && claims == 0);
            ++claims;
            return true;
          });
          CHECK(OmcKitFind::Searching());
        }
      }
      else
      {
        group = false;
        Line("recovered");
      }
    }
    const auto op = std::exchange(command, {});
    if (op == "four")
      messages.push_back({Mail::Proposal, {"four", "relay-test:b", std::vector<Entry>(4), 1}, "", ""});
    if (op == "busy")
      Busy();
    if (op == "cancel")
      OmcKitFind::Cancel();
    if (op == "leave")
      OmcKit::Leave();
    if (op == "failed")
      DidntStart();
    if (op == "finish")
      finishing = true;
    // The relay can deliver the final response a poll later than the control line.
    if (finishing && (!handed || std::filesystem::file_size(journal) == 4))
    {
      CHECK(connected == done && (handed || refused || !OmcKitFind::Searching()));
      OmcKitFind::ShutdownClient();
      return 0;
    }
    std::this_thread::sleep_for(milliseconds(2));
  }
  return 1;
}
