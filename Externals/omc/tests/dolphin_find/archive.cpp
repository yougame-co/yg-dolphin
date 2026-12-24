// A YouGame queue match publishes its shared replay with no fork lines. Real kit, real driver.
// SPDX-License-Identifier: MIT OR Apache-2.0
#include "OmcKit.h"
#include "OmcKitEvents.h"
#include "OmcKitFind.h"
#include "OmcProfile.h"
#include "Core/System.h"
#include "check.h"
#include "omc/archive.h"
#include "omc/brawl_pplus0.h"
#include "omc/hash.h"
#include "omc/identity.h"
#include "../../src/evidence.h"
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>

using namespace OmcKit;

// Drive both sides on one thread. The other seat plays but never uploads.
#undef omc_drv_new
extern "C" omc_drv* omc_drv_new(const omc_drv_config*, const omc_drv_host*, const char**);
static omc_drv* made;
static omc_drv_host host;
static omc_drv_config config;
static uint64_t now;
static std::string journal;
static decltype(host.note) kit_note;
extern "C" void manual_poll(omc_drv*) {}
extern "C" omc_drv* mock_new(const omc_drv_config* c, const omc_drv_host* h, const char** why)
{
  config = *c;
  config.pacing = 1;
  host = *h;
  journal.clear();
  kit_note = host.note;
  host.note = [](void* ctx, const char* what, const char* text) {
    if (!std::strcmp(what, "journal"))
      journal = text;
    kit_note(ctx, what, text);
  };
  host.session_clock_us = [](void*) { return now; };
  host.run = [](void*, uint32_t, const uint8_t*, int) {};
  return made = omc_drv_new(&config, &host, why);
}

#ifdef OMC_TEST_GUEST
#include "OmcKitPool.h"
#include "yougame_online.h"
#else
namespace OmcKitFind
{
static int receipts;
static std::string received;
bool Available() { return true; }
bool AppPad(int, GCPadStatus*) { return false; }
bool Searching() { return false; }
void Receipt(void*, const uint8_t* bytes, size_t len)
{
  ++receipts;
  received.assign(reinterpret_cast<const char*>(bytes), len);
}
}

#endif

static const char* profile = "toy@0";
static std::vector<uint8_t> setup{1};

struct Game final : Profile
{
  std::string GuestName(std::string&) const override { return "Example#123"; }
  const char* PauseRule() const override { return "1"; }
  const char* Name() const override { return profile; }
  bool Plays(const std::string&, const Guest&) const override { return true; }
  void Configure(omc_drv_config* c) override
  {
    static const uint8_t fp[32] = {42};
    c->pad_bytes = 4;
#ifdef OMC_TEST_ORCA
    c->pad_bytes = OMC_BPP0_PAD_BYTES;
    c->mode = OMC_BPP0_1V1;
    c->first_frame = OMC_BPP0_START_FRAME;
#endif
    c->fingerprint = fp;
  }
  std::vector<HookSpec> Hooks() const override { return {}; }
  uint32_t BoundaryAddress() const override { return 0x80017504; }
  bool Loaded(const Guest&) const override { return true; }
  void OnHook(int, const Guest&, Cpu&) override {}
  At Boundary(const Guest&) override { return At::Outside; }
  uint32_t NextFrame(const Guest&) const override { return 0; }
  void SetInputs(const Guest&, uint32_t, const uint8_t*, bool) override {}
  bool LocalPads(const Guest&, uint8_t*, size_t) override { return false; }
  void Saved(uint32_t) override {}
  void Restored(uint32_t) override {}
  size_t Picks(uint8_t* out, size_t) override { out[0] = 1; return 1; }
  size_t Setup(const uint8_t*, size_t, const uint8_t*, size_t, uint8_t* out, size_t cap) override
  {
    CHECK(cap >= setup.size());
    std::memcpy(out, setup.data(), setup.size());
    return setup.size();
  }
  int Load(const uint8_t*, size_t) override { return 0; }
  int Barrier(uint8_t*, size_t, size_t*) override { return 1; }
  int Start(const uint8_t*, size_t) override { return 0; }
  uint64_t Hash() override { return 0; }
  int Over(uint32_t frame, omc_result* result) override
  {
    result->n_ports = 2;
    result->ports[1].port = 1;
    result->ports[0].placement = 1;
    result->ports[1].placement = 2;
    return frame >= config.first_frame + OMC_BPP0_EVERY;
  }
  void Ended(const char*) override {}
  std::vector<std::string> SelfTest(const Guest&, const char*) override { return {}; }
};

namespace OmcKit
{
const ProfileEntry omc_kit_profiles[] = {{"toy", []() -> Profile* { return new Game; }}};
const int omc_kit_profile_count = 1;
}

static int Safe(void*, const uint8_t*, size_t) { return 1; }
static int votes;
static std::string vote, file;
static int Handoff(void*, const uint8_t* v, size_t n, const uint8_t* f, size_t bytes)
{
  vote.assign(reinterpret_cast<const char*>(v), n);
  file.assign(reinterpret_cast<const char*>(f), bytes);
  ++votes;
  return 1;
}
static int ForkPost(void*, const char*, const uint8_t*, size_t, uint8_t*) { return 0; }
static const detail::ArchiveTransport transport{Safe, Handoff};

static std::deque<std::string> inbox[2];
static omc_link Link(int side)
{
  static int seats[] = {0, 1};
  return {&seats[side],
          [](void* ctx, const void* bytes, size_t len) {
            inbox[!*static_cast<int*>(ctx)].emplace_back(static_cast<const char*>(bytes), len);
          },
          [](void* ctx, uint8_t* bytes, uint32_t) -> size_t {
            auto& q = inbox[*static_cast<int*>(ctx)];
            if (q.empty())
              return 0;
            const auto n = q.front().size();
            std::memcpy(bytes, q.front().data(), n);
            q.pop_front();
            return n;
          }, nullptr};
}
// Native passes the same opaque go.signedTicket to both drivers, with a different
// delegated identity for each seat. Exercise the full 1024-byte launch limit.
static std::string placement;
static std::string Hex(const void* bytes, size_t len)
{
  constexpr char digits[] = "0123456789abcdef";
  std::string out;
  for (size_t i = 0; i < len; ++i)
  {
    const auto b = static_cast<const uint8_t*>(bytes)[i];
    out += digits[b >> 4];
    out += digits[b & 15];
  }
  return out;
}
static std::string Ticket(const char* mode, int side, const omc_identity* id = nullptr)
{
  std::string text = "OMC_SECRET=" + std::string(32, '0') + "\nOMC_MACHINE=" + std::to_string(side) +
                     "\nOMC_MODE=" + mode + "\nOMC_TICKET_ID=room-1\n";
  if (placement.empty())
    return text;
  omc_key player, session;
  omc_seat seat{};
  if (id)
  {
    seat = id->seats[0];
    session = id->session;
  }
  else
  {
    CHECK(!omc_key_new(&player) && !omc_key_new(&session));
    CHECK(!omc_seat_sign(&seat, &player, profile, session.id, 0, std::time(nullptr) + 3600));
  }
  uint8_t expiry[8];
  for (int i = 0; i < 8; ++i)
    expiry[i] = static_cast<uint8_t>(seat.not_after >> (56 - i * 8));
  return text + "OMC_IDENTITY=" + Hex(session.secret, 32) + Hex(seat.player, 32) +
         Hex(expiry, 8) + Hex(seat.delegation, 64) + "\nOMC_SIGNED_TICKET=" +
         Hex(placement.data(), placement.size()) + "\n";
}

// One match handed to the kit like Find hands it. Returns what the session will publish
// with, or nullptr when it publishes nothing.
static const omc_archive* Match(const char* mode, bool queue, const Options& options = {.build = "toy"},
                                MatchSource source = MatchSource::Direct, int side = 0,
                                const omc_identity* id = nullptr)
{
  made = nullptr;
  CHECK(Attach(options));
  PatchHooks(Core::System::GetInstance());
  CHECK(made);
  inbox[0].clear();
  inbox[1].clear();
  const auto link = Link(side);
  const auto ticket = Ticket(mode, side, id);
  if (queue)
    detail::ArmQueueArchive(&transport);
  CHECK(Matched(ticket.data(), ticket.size(), &link, nullptr, {}, queue ? MatchSource::Queue : source));
  const omc_evidence* e = omc_session_evidence(omc_drv_session(made));
  CHECK(e);
  return e->publisher ? &e->archive : nullptr;
}

static void CheckJournal(bool queued, bool test = false)
{
  std::ifstream stream(journal);
  CHECK(stream);
  const std::string text(std::istreambuf_iterator<char>{stream}, {});
  CHECK(text.find("HELLO: accepted") != text.npos);
  CHECK(text.find(test ? "checkpoints: 1 compared, 1 equal" : "checkpoints: 2 compared, 2 equal") != text.npos);
  if (test)
  {
    CHECK(text.find("omc: test end: result not reported (test)") != text.npos);
    CHECK(text.find("omc: pacing:") != text.npos && text.find("omc: suggest:") != text.npos);
    const auto dir = std::filesystem::path(journal).parent_path();
    std::ifstream in(dir / "match.receipt", std::ios::binary);
    const std::string bytes(std::istreambuf_iterator<char>{in}, {});
    omc_receipt receipt{};
    CHECK(!omc_receipt_read(&receipt, bytes.data(), bytes.size()) && receipt.kind == OMC_COMPLETE);
    CHECK(receipt.result.final_frame == config.first_frame + 17);
    CHECK(std::filesystem::file_size(dir / "match.omr") > 0);
    CHECK(text.find("signed_result=complete receipt_saved=1 record_saved=1") != text.npos);
  }
  {
    // Kept in this player's own file only. The peer's driver never wrote it.
    const auto omr = (std::filesystem::path(journal).parent_path() / "match.omr").string();
    omc_record* record = omc_record_load_file(omr.c_str());
    CHECK(record && omc_record_get(record, "no_pause") && !std::strcmp(omc_record_get(record, "no_pause"), "1"));
    omc_record_free(record);
    CHECK(file.find("no_pause") == file.npos);
  }
  CHECK(text.find("end reason=result") != text.npos);
  CHECK(text.find(queued ? "replay archive: PENDING (queued)" : "replay archive: SKIPPED") != text.npos);
}

#ifdef OMC_TEST_ORCA
#include "orca/mixed.inc"
#else
enum class End { Complete, Drop, OneSided };
static void Finish(const char* mode, End end = End::Complete, bool test = false,
                   int side = 0, bool share = true, const char* peer_name = nullptr)
{
  host.receipt = nullptr;
  host.archive = nullptr;
  host.note = nullptr;
  if (end != End::Complete)
    host.over = [](void*, uint32_t, omc_result*) { return 0; };
  auto* peer = omc_drv_new(&config, &host, nullptr);
  const auto link = Link(!side);
  auto ticket = Ticket(mode, !side);
  if (peer_name)
    ticket += std::string("OMC_PLAYER_NAME=") + peer_name + "\n";
  CHECK(peer && !omc_drv_link(peer, &link) && !omc_drv_ticket(peer, ticket.data(), ticket.size()));
  const uint8_t pad[4]{};
  bool checked_hello = false;
  bool silent = false;
  for (int i = 0; i < 600; ++i)
  {
    now += 16683;
    omc_drv_frame(made, pad);
    if (end != End::Complete)
    {
      // Let the peers sign a checkpoint. Drop the return link before the
      // finish, or just as the local result goes out without a reply.
      omc_drv_status st{};
      omc_drv_get_status(made, &st);
      if (st.over)
      {
        CHECK(silent && !std::strcmp(st.over, "left:timeout"));
        break;
      }
      if (st.stats.checks_equal && st.stats.frame >= (end == End::Drop ? 10 : OMC_BPP0_EVERY + 1))
        silent = true;
      if (silent)
        continue;
    }
    omc_drv_frame(peer, pad);
#ifdef OMC_TEST_GUEST
    if (State() == DriverState::Playing)
      OmcKitFind::Poll();  // default order takes the generation after HELLO
#endif
    if (!checked_hello)
    {
      omc_peer_info offers[2]{};
      CHECK(omc_drv_session(made) && omc_drv_session(peer));
      if (omc_peer(omc_drv_session(made), &offers[0]) || omc_peer(omc_drv_session(peer), &offers[1]))
        continue;
      CHECK(!offers[0].token_len); // legacy peer, identical queue digests still work
      CHECK(offers[1].token_len == (std::strcmp(mode, "queue") ? 0 : 34));
      if (offers[1].token_len)
        CHECK(offers[1].token[33] == int(share));
      if (peer_name)
      {
        // The two names each HUD reads, in local and remote order.
        CHECK(!std::strcmp(omc_session_local_name(omc_drv_session(made)), "Example#123"));
        CHECK(!std::strcmp(offers[0].name, peer_name));
        CHECK(!std::strcmp(omc_session_local_name(omc_drv_session(peer)), peer_name));
        CHECK(!std::strcmp(offers[1].name, "Example#123"));
      }
      for (const auto& offer : offers)
      {
        omc_identity identity{};
        CHECK(!omc_identity_read(&identity, offer.identity, offer.identity_len));
        CHECK(identity.ticket_len == placement.size());
        CHECK(placement.empty() || !std::memcmp(identity.ticket, placement.data(), placement.size()));
      }
      checked_hello = true;
    }
  }
  CHECK(checked_hello);
  if (end != End::Complete)
  {
    const auto loss = detail::MatchEnd();
    CHECK(loss.phase == DriverState::Playing && loss.outcome.reason == "timeout");
    CHECK(loss.ResumeQueue() == (end == End::Drop));
    QueueAdmission();  // release immediately, as Find does before the replacement
  }
  if (test)
  {
    CHECK(!detail::MatchEnd().ResumeQueue() && !detail::MatchEnd().from_queue);
    CHECK(!omc_drv_session(made) && !omc_drv_session(peer));
  }
  omc_drv_free(peer);
  Detach();  // drain the kit's evidence writer before inspecting receipts
  if (end == End::Complete)
    CheckJournal(!test && share && !std::strcmp(mode, "queue"), test);
}

static void Complete(const void* bytes, size_t len)
{
  omc_receipt receipt{};
  CHECK(!omc_receipt_read(&receipt, bytes, len) && receipt.kind == OMC_COMPLETE);
  CHECK(receipt.signed_by == 3 && receipt.ticket_len == placement.size());
  if (!placement.empty())
  {
    CHECK(!std::memcmp(receipt.ticket, placement.data(), placement.size()));
    // Change only field 4. Its SHA-256 must still match signed match-part field 13.
    std::string altered(static_cast<const char*>(bytes), len);
    altered[static_cast<const char*>(receipt.ticket) - static_cast<const char*>(bytes)] ^= 1;
    CHECK(omc_receipt_read(&receipt, altered.data(), altered.size()) != 0);
  }
}

#ifdef OMC_TEST_GUEST
// A fake matchmaking service hands real delegated tickets and linked drivers
// to Find. No live account, credential store, HTTP or game server.
static int side, requests;
static bool ready, refuse, account;
const yg_match_api* yg_online_match()
{
  static const yg_match_api api{
      [](yg_match_event* event, omc_link* link) -> int {
        if (std::exchange(refuse, false))
        {
          *event = {};
          status_json = account ? R"({"queued":false,"code":"notHere","retry_after":2})" :
                                  R"({"queued":false,"code":"busy"})";
          return YG_MATCH_FAILED;
        }
        if (!std::exchange(ready, false))
          return 0;
        *link = Link(side);
        // Older Native ignores player_name. The kit still supplies the HUD name.
        const auto ticket = Ticket("queue", side) +
            (account ? "OMC_PLAYER_NAME=Example#123\n" : "OMC_PLAYER_NAME=Player\n");
        CHECK(ticket.size() <= sizeof event->ticket);
        std::memcpy(event->ticket, ticket.data(), ticket.size());
        event->ticket_len = ticket.size();
        return YG_MATCH_READY;
      },
      [](const char* mode, const char* options) {
        CHECK(!std::strcmp(mode, "queue") && std::strstr(options, "toy@0"));
        if (account)
          CHECK(!std::strstr(options, "guest") && !std::strstr(options, "player_name"));
        else
          CHECK(std::strstr(options, "\"guest\":true") &&
                std::strstr(options, "\"player_name\":\"Example#123\""));
        ++requests;
      }};
  return &api;
}

int main(int argc, char** argv)
{
  CHECK(argc == 3);
  const std::string path = argv[1];
  const bool account_peer = std::string(argv[2]) == "account";
  side = account_peer ? 1 : 0;
  const bool disconnected = path == "lost-app" || path == "native-host";
  const bool lose_app = disconnected || path == "sign-out" || path == "new-search";
  const bool share = path != "fallback" && !disconnected;
  account = path == "notHere" || lose_app;
  app_hello = account ? R"({"app":true,"signedIn":true,"netBroker":{"mode":"yougame"}})" :
              path == "tray" ? R"({"app":true,"signedIn":false})" :
              path == "fallback" ? R"({"app":true,"signedIn":true})" :
                                   R"({"app":false,"signedIn":false,"netBroker":{"mode":"yougame"}})";
  OmcKitFind::WatchBuild build;
  build.data_dir = std::filesystem::current_path();
  build.safe_setup = [](const char*, const char*, const uint8_t*, size_t n) { return n == 1; };
  CHECK(OmcKitFind::EnableWatch(build, [] {}));
  placement = "offline test placement";
  CHECK(Attach({.build = "toy"}));
  PatchHooks(Core::System::GetInstance());
  CHECK(made);
  int takes = 0;
  uint64_t generation = 1;
  auto search = [&] {
    OmcKitPool::Search(generation, [](uint64_t) { return true; }, [&](uint64_t) { return ++takes == 1; });
  };
  search();
  CHECK(requests == (path == "fallback" ? 0 : 1));
  MockClock::time += std::chrono::seconds(5);
  search();
  CHECK(requests == 1 && !takes);
  if (account || path == "busy" || path == "timeout")
  {
    refuse = account || path == "busy";
    if (!refuse)
      MockClock::time += std::chrono::seconds(60);
    OmcKitFind::Poll();
    search();
    CHECK(requests == 1 && !takes && !OmcKitFind::Searching());
    MockClock::time += std::chrono::seconds(account ? 2 : 7);
    if (lose_app)
    {
      // A disconnect may leave no hello or a new one from Native's own
      // signed-out host. Neither confirms the original app signed out.
      app_hello = path == "native-host" ? R"({"app":false,"signedIn":false,"netBroker":{"mode":"yougame"}})" :
                  path == "sign-out" ? R"({"app":true,"signedIn":true})" : nullptr;
      account = false;
    }
    search();
    CHECK(requests == 2 && !takes && OmcKitFind::Searching());
    if (path == "sign-out" || path == "new-search")
    {
      // A private guest can become an ordinary guest only after a
      // confirmed sign-out or a new game wait.
      refuse = true;
      OmcKitFind::Poll();
      if (path == "sign-out")
        app_hello = R"({"app":true,"signedIn":false})";
      else
      {
        ++generation;
        search();  // start this generation's bounded wait for a fresh hello
        CHECK(requests == 2 && !takes);
      }
      MockClock::time += std::chrono::seconds(7);
      search();
      CHECK(requests == 3 && !takes && OmcKitFind::Searching());
    }
    status_json = R"({"queued":true})";
    OmcKitFind::Poll();
#if OMC_KIT_POOL_FIRST
    CHECK(takes == 1);
#else
    CHECK(takes == 0);
#endif
  }
  ready = true;
  OmcKitFind::Poll();
  CHECK(omc_drv_session(made));
  const auto* e = omc_session_evidence(omc_drv_session(made));
  CHECK(e && e->publisher && e->archive.share_replay[side] == int(share));
  CHECK(e->archive.share_replay[!side] == 1);
  Finish("queue", End::Complete, false, side, share, account_peer ? "Account B" : "Example#456");
  CHECK(takes == 1);
  CHECK(mock_receipts == 1 && archive_vote.empty() == !share);
  Complete(mock_receipt.data(), mock_receipt.size());
  return 0;
}
#else
int main(int argc, char** argv)
{
  // A queue match with no fork archive: the kit builds the policy and hands the vote
  // and file to the library's uploader.
  for (int i = 0; i < 1024; ++i)
    placement += static_cast<char>(i);
  if (argc == 2 && !std::strcmp(argv[1], "--test-end"))
  {
    // A signed app ticket and both reporting paths. Even a custom fork
    // callback must never see the locally saved diagnostic receipt.
    int posts = 0;
    CHECK(Match("queue", true));
    Finish("queue", End::Complete, true);
    CHECK(Match("queue", true, {.build = "toy", .receipt_ctx = &posts,
                                 .receipt = [](void* ctx, const uint8_t*, size_t) {
                                   ++*static_cast<int*>(ctx);
                                 }}));
    Finish("queue", End::Complete, true);
    CHECK(!posts && !OmcKitFind::receipts && !votes);
    return 0;
  }
  const omc_archive* a = Match("queue", true);
  CHECK(a && a->size == sizeof *a && !std::strcmp(a->profile, "toy@0") && !std::strcmp(a->mode, "queue"));
  CHECK(a->minor == 4 && a->public_audience == 1 && a->share_replay[0] == 1 && a->share_replay[1] == 1);
  uint8_t declaration[32];
  const std::string doc = R"(["omc-kit-queue-declaration-1","toy@0","queue"])";
  omc_sha256(doc.data(), doc.size(), declaration);
  CHECK(!std::memcmp(a->declarations[0], declaration, 32) && !std::memcmp(a->declarations[1], declaration, 32));
  CHECK(a->handoff == transport.handoff && a->safe_setup == transport.safe_setup && !a->post);
  const auto* scope = static_cast<const detail::ArchiveScope*>(a->ctx);
  CHECK(scope && scope->profile == "toy@0" && scope->mode == "queue");
  Finish("queue");
  CHECK(OmcKitFind::receipts == 1 && votes == 1 && file.find("build=shared") != file.npos);
  Complete(OmcKitFind::received.data(), OmcKitFind::received.size());
  for (auto end : {End::Drop, End::OneSided})
  {
    const int before = OmcKitFind::receipts;
    CHECK(Match("queue", true));
    Finish("queue", end);
    // Keep the unfinished checkpoint receipt. No result or replay for a void.
    omc_receipt receipt{};
    CHECK(OmcKitFind::receipts == before + 1 && votes == 1);
    CHECK(!omc_receipt_read(&receipt, OmcKitFind::received.data(), OmcKitFind::received.size()));
    CHECK(receipt.kind == (end == End::Drop ? OMC_UNFINISHED : OMC_ONE_SIDED));
  }
  placement.clear();  // subsequent games still play and sign without a ticket

  // A room gets the result even without a public replay transport.
  CHECK(!Match("room", false, {.build = "toy"}, MatchSource::Private));
  Finish("room");
  CHECK(OmcKitFind::receipts == 4 && votes == 1);

  int fork_receipts = 0;
  CHECK(Match("queue", true, {.build = "toy", .receipt_ctx = &fork_receipts,
                             .receipt = [](void* ctx, const uint8_t* bytes, size_t len) {
                               Complete(bytes, len);
                               ++*static_cast<int*>(ctx);
                             }}));
  Finish("queue");
  CHECK(fork_receipts == 1 && OmcKitFind::receipts == 4 && votes == 2);

  // Friends, rooms and invites never publish, armed or not (the driver's rule).
  for (const char* mode : {"friend", "room", "invite", "private"})
  {
    CHECK(!Match(mode, true));
    Detach();
  }

  // Not admitted through YouGame's queue (a fork's own Find calling Matched): nothing.
  CHECK(!Match("queue", false));
  CHECK(!omc_session_evidence(omc_drv_session(made))->upload);
  Detach();
  // Arming lasts one Matched only.
  CHECK(!Match("queue", false));
  Detach();

  // A fork-set archive still wins, unchanged.
  omc_archive mine{};
  mine.size = sizeof mine;
  std::strcpy(mine.profile, "fork@1");
  std::strcpy(mine.mode, "1v1");
  mine.minor = 2;
  mine.public_audience = 1;
  mine.share_replay[0] = 1;
  mine.declarations[0][0] = 7;
  mine.declarations[1][0] = 8;
  mine.safe_setup = Safe;
  mine.post = ForkPost;
  a = Match("queue", true, {.build = "toy", .archive = &mine});
  CHECK(a && !std::memcmp(a, &mine, sizeof mine));
  Detach();

  // A fork archive in the older layout (no handoff field) still publishes through post.
  mine.size = OMC_ARCHIVE_SIZE_V1;
  a = Match("queue", true, {.build = "toy", .archive = &mine});
  CHECK(a && a->size == OMC_ARCHIVE_SIZE_V1 && a->post == ForkPost && !a->handoff);
  Detach();
  std::puts("queue archive: ok");
  return 0;
}
#endif
#endif
