// Real Native Match, Host and Rooms against an offline queue. Only a guest
// ACCEPT carrying the same proof as the POST is allowed to reach "room".
// SPDX-License-Identifier: MIT OR Apache-2.0
#define makePlatform makeRelayPlatform
#include "relay_platform.cpp"
#undef makePlatform
#include "json_write.hpp"
#include "omc_sign.hpp"
#include "yougame.h"
#include <online/yougame_online.h>
#include <cstdlib>
#if YG_SIGNED_IN_AUTO_HELLO
#ifdef _WIN32
#include <windows.h>
#include "ring.hpp"
#else
#include "broker-posix.hpp"
#include <filesystem>
#endif
#endif

namespace
{
using namespace ygonline;
using Value = json::Value;
constexpr auto proposal = "00112233445566778899aabbccddeeff";
// A reserved address and inert values. Never start an actual network helper.
constexpr auto turn = R"({"kind":"turn","urls":["turn:relay.invalid"],"username":"fixture","credential":"fixture"})";
struct Queue : Ws
{
  WsHandlers on;
  Value identity;
  int* releases = nullptr;
  bool send(const std::string& text) override
  {
    const auto frame = json::parseLoose(text);
    if (frame && frame->str("type") == "didnt-start" && releases)
      ++*releases;
    if (!frame || frame->str("type") != "accept")
      return true;
    const auto* proof = frame->get("identity");
    if (proof && frame->str("proposal") == proposal && proof->str("profile") == "toy@0" &&
        proof->str("fingerprint") == omcBase64(std::string(32, char(0xaa))) &&
        proof->str("session") == identity.str("session") && proof->get("seats") &&
        dump(*proof->get("seats")) == dump(*identity.get("seats")))
      on.message(Object().str("type", "go").str("room", "abcdef").str("proposal", proposal)
                     .num("slot", 0).raw("connect", std::string("[") + turn + "]").text());
    return true;
  }
  void close(int code, const std::string& why) override { on.close(code, why, false); }
};

struct GuestSite : Offline
{
  Loop& loop;
  Value identity;
  int posts = 0, releases = 0;
  bool busy = std::getenv("OMC_TEST_GUEST_BUSY") != nullptr;
  explicit GuestSite(Loop& l) : loop(l) {}
  std::string nativeConfig() override { return R"({"slug":"game","staging":true})"; }
#if YG_SIGNED_IN_AUTO_HELLO
  // The SDK version with guest TURN opens the real MatchChannel first.
  // A private local ring lets its real directOpen reach our offline helper.
  std::function<void(std::string)> reply;
  bool saw_turn = false;
#ifdef _WIN32
  HANDLE mapping{}, wake{}, wait{};
  ~GuestSite() override
  {
    for (HANDLE h : {mapping, wake, wait})
      if (h)
        CloseHandle(h);
  }
#else
  yglink::PosixLease ring;
#endif
  bool startLinks(Handles* game, Handles* engine, std::function<void(std::string)> line) override
  {
    reply = std::move(line);
#ifdef _WIN32
    mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                 yglink::section::SIZE, nullptr);
    wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    wait = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!mapping || !wake || !wait)
      return false;
    auto* view = static_cast<uint8_t*>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, 0));
    if (!view)
      return false;
    yglink::section::init(view);
    UnmapViewOfFile(view);
    *game = {uintptr_t(mapping), uintptr_t(wake), uintptr_t(wait)};
#else
    auto path = (std::filesystem::current_path() / "guest-test-XXXXXX").string();
    if (!mkdtemp(path.data()))
      return false;
    const bool made = ring.create(path);
    rmdir(path.c_str());
    if (!made)
      return false;
    *game = {uint64_t(ring.game[0]), uint64_t(ring.game[1]), uint64_t(ring.game[2])};
#endif
    *engine = *game;  // fake helper only acknowledges attach
    return true;
  }
  void links(const std::string& text) override
  {
    auto command = json::parseLoose(text);
    if (!command)
      return;
    const auto id = command->integer("id", 1, INT32_MAX);
    if (!id)
      return;
    if (command->str("op") == "offer")
    {
      const auto* ice = command->get("ice");
      saw_turn = ice && ice->array.size() == 1 && ice->array[0].get("urls") &&
                 dump(*ice->array[0].get("urls")) == R"(["turn:relay.invalid"])" &&
                 ice->array[0].str("username") == "fixture" &&
                 ice->array[0].str("credential") == "fixture";
    }
    // Fail the direct link after inspecting the ICE offer.
    reply(Object().num("re", *id).flag("ok", command->str("op") == "attach").text());
  }
#endif
  void http(HttpRequest r, std::function<void(HttpReply)> done) override
  {
    if (r.url != "https://staging.yougame.co/api/omc/queue" || !r.bearer.empty() ||
        r.body.find("player_name") != r.body.npos)
      return done({});
    const auto body = json::parseLoose(r.body);
#if YG_MATCH_GUEST_NAME
    if (!body || body->str("name") != "Example#123")
#else
    if (!body || body->get("name") || r.body.find("Example#123") != r.body.npos)
#endif
      return done({});
    if (busy)
    {
      busy = false;
      HttpReply refusal;
      refusal.status = 503;
      refusal.body = R"({"code":"busy"})";
      return done(std::move(refusal));
    }
    // The second accepted POST must follow a single failed direct connection.
    if (++posts > 2 || (posts == 2 && releases != 1))
      return done({});
#if YG_SIGNED_IN_AUTO_HELLO
    if (posts == 2 && !saw_turn)
      return done({});
#endif
    if (body->str("game") != "game" || !body->get("pool") ||
        body->get("pool")->str("name") != "omc-0:toy" ||
        body->get("pool")->str("engine_release") != "toy-1" ||
        !body->get("identities") || body->get("identities")->array.size() != 1)
      return done({});
#if OMC_KIT_POOL_FIRST
    if (body->get("own_mm"))
#else
    if (body->str("own_mm") != "example")
#endif
      return done({});
    identity = body->get("identities")->array.front();
    const auto* seats = identity.get("seats");
    if (omcDecodeBase64(identity.str("session").value_or("")).size() != 32 ||
        !seats || seats->array.size() != 1 ||
        omcDecodeBase64(seats->array[0].str("player").value_or("")).size() != 32 ||
        omcDecodeBase64(seats->array[0].str("delegation").value_or("")).size() != 64)
      return done({});
    const auto claims = R"({"p":"g-test","g":"game","s":"session","n":"Guest","u":null,)"
                        R"("m":"unranked","q":"casual","k":2,"exp":4102444800,)"
                        R"("ok":{"q":"pool","s":"session","k":2}})";
    HttpReply reply;
    reply.status = 200;
    reply.body = Object().str("socket", "wss://rooms-staging.yougame.co/match?ticket=" +
                              omcBase64(claims, true) + ".fixture&accept=1")
                     .str("queue", "casual").str("mode", "unranked")
                     .raw("player", R"({"id":"g-test","name":"Guest"})").text();
    done(std::move(reply));
  }
  std::unique_ptr<Ws> connectWith(const std::string&, size_t, WsHandlers on,
                                  const Headers& headers) override
  {
    if (headers.empty())
      return nullptr;
    auto q = std::make_unique<Queue>();
    q->identity = identity;
    q->releases = &releases;
    q->on = on;
    on.open();
    // Hold the second proposal at "proposed" so the test sees a fresh socket.
    const auto id = posts == 1 ? proposal : "112233445566778899aabbccddeeff00";
    loop.after(100, [on, id] {
      on.message(Object().str("type", "proposal").str("id", id).str("mode", "unranked").text());
    });
    return q;
  }
  std::unique_ptr<Ws> connect(const std::string&, size_t, WsHandlers on) override
  {
    auto room = std::make_unique<Queue>();
    room->on = on;
    on.open();
    // The busy test ends at placement. Hold that state until the kit
    // observes it, even if the test thread misses a short-lived room.
    if (std::getenv("OMC_TEST_GUEST_BUSY"))
      return room;
    // No packet relay advertised. Opening a direct link fails on our side
    // and the opponent reports the same, after acknowledging the host.
    loop.after(150, [on] {
      on.message(R"({"t":"welcome","me":"g-test","room":{"code":"abcdef","round":1},)"
                 R"("players":[{"id":"g-test","seat":0},{"id":"other","seat":1}]})");
      on.message(R"({"t":"msg","from":"other","d":{"k":"got"}})");
      on.message(R"({"t":"msg","from":"other","d":{"k":"link","v":"no"}})");
    });
    return room;
  }
};
}

std::unique_ptr<ygonline::Platform> makePlatform(ygonline::Loop& loop,
                                               std::function<void(const std::string&)> log)
{
  if (std::getenv("OMC_TEST_GUEST_ACCEPT"))
    return std::make_unique<GuestSite>(loop);
  return makeRelayPlatform(loop, std::move(log));
}
