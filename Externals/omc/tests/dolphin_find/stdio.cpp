// The real kit and stdio client, with a booted Dolphin driver stand-in.
// SPDX-License-Identifier: MIT OR Apache-2.0
#include "OmcKit.h"
#include "OmcKitFind.h"
#include "OmcKitPool.h"
#include "OmcKitEvents.h"
#include "InputCommon/GCPadStatus.h"
#include "Core/Core.h"
#include <yougame_online.h>

#include <chrono>
#include <cstring>
#include <optional>
#include <string_view>
#include <thread>

#ifdef QT_WIDGETS_LIB
#include <QApplication>
#include <QTimer>
#include <QWidget>
#include "OmcKitQt.h"
#endif

static bool watching, playing;
#if YG_MATCH_GUEST_ROOM
static bool private_test;
static omc_link held_room;
#endif
static int leaves;
#if OMC_KIT_YG_POOL
int PoolTest(const char* side, const char* journal);
void PoolMatched(const void*, size_t, const omc_link*);
bool pool_meeting = false;
#endif

namespace OmcKit
{
bool Watching() { return watching; }
WatchProgress WatchStatus() { return {}; }
bool Attached() { return false; }
void Detach() {}
void Leave() { ++leaves; playing = false; }
namespace detail
{
Launch SelectReplay(std::string_view, std::optional<std::string_view>) { return Launch::Error; }
}
std::string detail::GuestName(std::string&) { return "Example#123"; }
Admission QueueAdmission() { return {"toy@0", std::string(64, 'a'), "toy-1"}; }
bool HasDriver() { return true; }
bool InMatch() { return playing; }
DriverState State()
{
#if OMC_KIT_YG_POOL
  if (playing && pool_meeting)
    return DriverState::Meeting;
#endif
  return playing ? DriverState::Playing : DriverState::Idle;
}
std::string StatusLine() { return {}; }
std::string Build() { return "toy"; }
std::string DataDir() { return {}; }
bool JoinCode(const std::string&, std::string*) { return false; }
void detail::ArmQueueArchive(const ArchiveTransport*) {}
#if OMC_KIT_V4
void detail::GroupTransportLost() { Leave(); }
bool MatchedV4(const omc_config_v4&, const omc_callbacks_v4&, const Admission*, MatchSource)
{
  return false;
}
#endif
bool Matched(const void* bytes, size_t len, const omc_link* link, const Admission*, const std::string&,
             [[maybe_unused]] MatchSource source)
{
#if YG_MATCH_GUEST_ROOM
  if (private_test)
  {
    const std::string_view ticket(static_cast<const char*>(bytes), len);
    if (source != MatchSource::Private || ticket.find("OMC_MODE=private\n") == ticket.npos ||
        ticket.find("OMC_PLAYER_NAME=Example#123\n") == ticket.npos || !link || !link->done)
      return false;
    held_room = *link;
    playing = true;
    return true;
  }
#endif
#if OMC_KIT_YG_POOL
  PoolMatched(bytes, len, link);
  playing = true;
  return true;
#else
  return false;
#endif
}
}  // namespace OmcKit

int main(int argc, char** argv)
{
#if OMC_KIT_YG_POOL
  if (argc == 3)
    return PoolTest(argv[1], argv[2]);
#endif
  using namespace std::chrono_literals;
  static std::string commands;
  OmcKitFind::SetEmbedLine([](const char* line, size_t n) { commands.append(line, n) += '\n'; });
  const std::string_view mode = argc == 2 ? argv[1] : "";
#if YG_MATCH_GUEST_ROOM
  // Automatic mode probes the app before selecting the in-process host.
  // Supply the signed-out hello locally so this test never attaches to a
  // real tray on the build machine. No requests may go to the fake app.
  if (mode == "--guest-room")
  {
    const auto* host = yg_online_host();
    if (!host || !host->relay(host->ctx, 1, [](void*, const char*, size_t) { return -1; }, nullptr))
      return 1;
    constexpr auto hello = R"(yg {"ok":true,"re":1,"result":{"app":true,"signedIn":false,"netBroker":{}}})";
    host->heard(host->ctx, hello, std::strlen(hello));
  }
#endif
#if YG_MATCH_GUEST_ROOM
  if (mode == "--guest-room")
  {
    private_test = true;
    // First match, rematch by code, then leave and rejoin. The fourth
    // attempt sees a host who has closed the room. Never enter the queue.
    for (int round = 0; round < 4; ++round)
    {
      if (!OmcKitFind::Join("ABC-123"))
        return 1;
      // Right after a match the library asks again for about five seconds, as the host can be out for a moment.
      const auto until = std::chrono::steady_clock::now() + (round == 3 ? 9s : 3s);
      bool sent = false;
      while (OmcKitFind::Searching() && std::chrono::steady_clock::now() < until)
      {
        OmcKitFind::Poll();
        if (round == 1 && !sent)
        {
          char status[2048]{}, phase[32]{}, identity[32]{};
          if (yg_online_match()->status(status, sizeof status) > 0 &&
              yg_json_string(status, "phase", phase, sizeof phase) > 0 &&
              yg_json_string(status, "identity", identity, sizeof identity) > 0 &&
              std::string_view(phase) == "room" && std::string_view(identity) == "guest")
          {
            // The first driver's writer finishes during a new Find.
            constexpr uint8_t receipt[] = "previous-result";
            OmcKitFind::Receipt(nullptr, receipt, sizeof receipt - 1);
            sent = true;
          }
        }
        std::this_thread::sleep_for(5ms);
      }
      if (round == 3)
      {
        const bool gone = !playing && !OmcKitFind::Searching() &&
            OmcKitFind::LastResult().text == "Couldn't join a room with that code. Check it with your friend. "
                                              "Their game must be open, and the room 1v1 with no password.";
        OmcKitFind::ShutdownClient();
        return gone ? 0 : 1;
      }
      if (!playing || !held_room.done || (round == 1 && !sent))
        return 1;
      held_room.done(held_room.ctx);
      held_room = {};
      playing = false;
      OmcKitFind::Poll();
    }
    return 1;
  }
#endif
#if YG_MATCH_GUEST_ROOM
  if (mode == "--room-account")
  {
    // One guest request is refused, then the library's own browser sign-in starts. It fails here.
    int asked = 0;
    OmcKitFind::SetNotice([](void* ctx, const char* line, bool) {
      if (std::string_view(line) == "Sign in to YouGame in your browser...")
        ++*static_cast<int*>(ctx);
    }, &asked);
    if (!OmcKitFind::Join("ABC-123"))
      return 1;
    const auto until = std::chrono::steady_clock::now() + 12s;
    while (OmcKitFind::Searching() && std::chrono::steady_clock::now() < until)
    {
      OmcKitFind::Poll();
      std::this_thread::sleep_for(5ms);
    }
    const auto text = OmcKitFind::LastResult().text;
    const bool ended = !OmcKitFind::Searching();
    std::fprintf(stderr, "sign-ins %d, ended %d: %s\n", asked, ended, text.c_str());
    OmcKitFind::ShutdownClient();
    return asked == 1 && ended && !text.empty() && !text.starts_with("Couldn't join") ? 0 : 1;
  }
  if (mode == "--room-store")
  {
    // Another copy of the game holds the sign-in store. The join says so in one plain line and never
    // takes a guest seat. The next try, with the store free, gets the match.
    private_test = true;
    const auto join = [] {
      if (!OmcKitFind::Join("ABC-123"))
        return false;
      const auto until = std::chrono::steady_clock::now() + 10s;
      while (OmcKitFind::Searching() && !playing && std::chrono::steady_clock::now() < until)
      {
        OmcKitFind::Poll();
        std::this_thread::sleep_for(5ms);
      }
      return true;
    };
    const auto start = std::chrono::steady_clock::now();
    const bool tried = join();
    const auto waited = std::chrono::steady_clock::now() - start;
    const auto text = OmcKitFind::LastResult().text;
    const bool busy = tried && !playing && !OmcKitFind::Searching() && waited > 7s;
#ifdef _WIN32
    _putenv_s("OMC_TEST_GUEST_STORE", "0");
#else
    setenv("OMC_TEST_GUEST_STORE", "0", 1);
#endif
    const bool matched = join() && playing;
    std::fprintf(stderr, "busy %d: %s; then matched %d\n", busy, text.c_str(), matched);
    if (held_room.done)
      held_room.done(held_room.ctx);
    held_room = {};
    OmcKitFind::ShutdownClient();
    return busy && text == "YouGame is busy. Try again in a moment." && matched ? 0 : 1;
  }
  if (mode == "--room-hello")
  {
    // The app's refreshed hello names a friend's room while a typed guest join waits.
    OmcKitFind::WatchBuild build;
    build.data_dir = std::filesystem::current_path();
    if (!OmcKitFind::EnableWatch(build, [] {}))
      return 1;
    Core::state = Core::State::Running;
    bool typed = false, guest = false;
    const auto until = std::chrono::steady_clock::now() + 8s;
    while (std::chrono::steady_clock::now() < until)
    {
      OmcKitFind::Poll();
      if (!typed && yg_ready())
        typed = OmcKitFind::Join("ABC-123");
      char status[2048]{}, identity[32]{};
      const bool known = yg_online_match()->status(status, sizeof status) > 0 &&
                         yg_json_string(status, "identity", identity, sizeof identity) > 0;
      if (typed && !guest && known && std::string_view(identity) == "guest")
      {
        guest = true;
        std::puts("guest");
        std::fflush(stdout);
      }
      else if (guest && !known)
        break;  // the app's room took over, with the ordinary request
      if (typed && !OmcKitFind::Searching())
        return 1;
      std::this_thread::sleep_for(5ms);
    }
    const bool taken = guest && OmcKitFind::Searching() && std::chrono::steady_clock::now() < until;
    OmcKitFind::Cancel();
    OmcKitFind::ShutdownClient();
    return taken ? 0 : 1;
  }
#endif
  if (mode == "--no-slug")
  {
    int notices = 0;
    OmcKitFind::SetNotice([](void* ctx, const char* line, bool) {
      if (std::string_view(line).ends_with("Searching this game's own players."))
        ++*static_cast<int*>(ctx);
    }, &notices);
    int takes = 0;
    const auto until = std::chrono::steady_clock::now() + 6s;
    while (!notices && std::chrono::steady_clock::now() < until)
    {
      OmcKitPool::Search(9, [](uint64_t) { return true; }, [&](uint64_t) { ++takes; return false; });
      OmcKitFind::Poll();
      std::this_thread::sleep_for(5ms);
    }
    OmcKitFind::ShutdownClient();
    return notices == 1 && !takes ? 0 : 1;
  }
  if (mode == "--guest-busy")
  {
    // The first guest POST gets a real Native 503 response. Keep ticking
    // the game's wait until a new POST opens a socket and pairs.
    int notices = 0, takes = 0;
    OmcKitFind::SetNotice([](void* ctx, const char* line, bool) {
      if (std::string_view(line) == "Still looking for players. Retrying YouGame...")
        ++*static_cast<int*>(ctx);
    }, &notices);
    const auto start = std::chrono::steady_clock::now();
    bool paired = false;
    while (std::chrono::steady_clock::now() - start < 12s)
    {
      OmcKitPool::Search(9, [](uint64_t) { return true; }, [&](uint64_t) { return ++takes == 1; },
          R"({"mode":"unranked","pool":"omc-0:toy","own_mm":"example","ask_sign_in":false})");
      OmcKitFind::Poll();
      if (takes && !notices)
        break;
      char status[2048]{}, phase[32]{};
      if (yg_online_match()->status(status, sizeof status) > 0 &&
          yg_json_string(status, "phase", phase, sizeof phase) > 0 && std::string_view(phase) == "room")
      {
        paired = std::chrono::steady_clock::now() - start >= 3750ms;
        if (!paired)
          break;
      }
      // On older Native, status can reach room between Poll and our read.
      // Allow next() to deliver that placement to the kit before checking the take.
#if OMC_KIT_POOL_FIRST
      if (paired && takes)
        break;
#else
      if (paired)
        break;
#endif
      std::this_thread::sleep_for(5ms);
    }
    OmcKitFind::Cancel();
    OmcKitFind::ShutdownClient();
#if OMC_KIT_POOL_FIRST
    return paired && notices == 1 && takes == 1 ? 0 : 1;
#else
    return paired && notices == 1 && !takes ? 0 : 1;
#endif
  }
  if (mode == "--guest-accept")
  {
    // No compiled slug. The offline platform supplies the manifest.
    int takes = 0, retries = 0;
    OmcKitFind::SetNotice([](void* ctx, const char* line, bool) {
      if (std::string_view(line).find("Searching again") != std::string_view::npos)
        ++*static_cast<int*>(ctx);
    }, &retries);
    OmcKitPool::Search(9, [](uint64_t) { return true; }, [&](uint64_t) { return ++takes == 1; },
        R"({"mode":"unranked","pool":"omc-0:toy","own_mm":"example","ask_sign_in":false})");
    const auto until = std::chrono::steady_clock::now() + 10s;
    bool accepted = false, requeued = false;
    while (OmcKitFind::Searching() && std::chrono::steady_clock::now() < until)
    {
      OmcKitFind::Poll();
      char status[2048]{};
      char phase[32]{};
      if (yg_online_match()->status(status, sizeof status) > 0 &&
          yg_json_string(status, "phase", phase, sizeof phase) > 0)
      {
        accepted |= std::string_view(phase) == "room";
        if (accepted && std::string_view(phase) == "proposed")
        {
          requeued = true;
          break;
        }
      }
      std::this_thread::sleep_for(5ms);
    }
    OmcKitFind::Cancel();
    OmcKitFind::ShutdownClient();
    if (!requeued || retries != 1)
      return 1;
#if OMC_KIT_POOL_FIRST
    return accepted && takes == 1 ? 0 : 1;
#else
    return accepted && !takes ? 0 : 1;
#endif
  }
  if (mode == "--no-client")
  {
    OmcKitFind::Poll();
    return yg_transport_kind() == YG_TRANSPORT_NONE ? 0 : 1;
  }
  if (mode == "--tray" || mode == "--no-tray")
  {
    OmcKitFind::WatchBuild build;
    build.data_dir = std::filesystem::current_path();
    if (!OmcKitFind::EnableWatch(build, [] {}))
      return 1;
    const auto start = std::chrono::steady_clock::now();
    GCPadStatus pad{};
    OmcKitFind::AppPad(0, &pad);  // The SI thread can be first.
    OmcKitFind::Poll();
    if (yg_transport_kind() != YG_TRANSPORT_LOCAL || std::chrono::steady_clock::now() - start > 1s)
      return 1;
    while (!yg_ready() && std::chrono::steady_clock::now() - start < 3s)
    {
      OmcKitFind::Poll();
      std::this_thread::sleep_for(2ms);
    }
    if (mode == "--tray")
    {
      int signed_in = 0;
      while (std::chrono::steady_clock::now() - start < 3s)
      {
        OmcKitFind::Poll();
        if (yg_json_bool(yg_hello_json(), "signedIn", &signed_in) && signed_in)
          break;
        std::this_thread::sleep_for(2ms);
      }
      if (!signed_in)
        return 1;
    }
    int app = -1;
    const bool ok = yg_connected() && yg_json_bool(yg_hello_json(), "app", &app) &&
                    app == (mode == "--tray") && !OmcKitFind::QuitRequested() &&
                    !OmcKitFind::Searching() && OmcKitFind::AppPad(0, &pad) == bool(app) &&
                    (!app || (pad.isConnected && pad.stickX > 200));
    OmcKitFind::ShutdownClient();
    return ok ? 0 : 1;
  }
  const bool offline = mode == "offline" || mode == "no-broker";
  const bool refusal = mode == "signed-out";
  const bool retry = mode == "notHere";
  bool saw_wait = false;
  int refused = 0;
  if (refusal)
    OmcKitFind::SetNotice([](void* ctx, const char* text, bool important) {
      if (important && std::string_view(text) ==
          "Sign in to YouGame for cross-play. Searching this game's own players.")
        ++*static_cast<int*>(ctx);
    }, &refused);
  watching = mode == "watch";
  playing = mode == "match";
  const bool find = !watching && !playing;
  int claims = 0;
  bool started = false;
  if (mode == "shared")
  {
    // A cold hello must not consume the generation before the relay is known.
    OmcKitPool::Search(7, [](uint64_t) { return true; }, [](uint64_t) { return false; });
    if (OmcKitFind::Searching())
      return 1;
  }
  if (mode == "omc1")
  {
    // Request a named mesh before hello. The SDK refuses it without a pin.
    if (!OmcKitFind::EnableOmc1() ||
        !OmcKitFind::Find("room", R"({"room":"abcdef","mode":"2v2","modes":[{"id":"2v2",)"
                                  R"("players":4,"pool":"omc-1:toy","seatsPerComputer":1}]})"))
      return 1;
    started = true;
  }
  auto sent = std::chrono::steady_clock::now();
  const auto until = std::chrono::steady_clock::now() + 36s;
  auto step = [&] {
    if (retry && started && !OmcKitFind::Searching())
    {
      // Inspect the actual account relay status after FAILED, before the next find clears it.
      char status[2048]{}, code[64]{};
      double wait = 0;
      if (yg_online_match()->status(status, sizeof status) <= 0 ||
          yg_json_string(status, "code", code, sizeof code) <= 0 || std::string_view(code) != "notHere" ||
          !yg_json_number(status, "retry_after", &wait) || wait != 2 || claims)
        return false;
      saw_wait = true;
    }
    if (find && (!started || retry) && yg_ready())
    {
      if (yg_transport_kind() != YG_TRANSPORT_STDIO)
        return false;
      if (mode == "shared" || mode == "no-broker" || refusal || retry)
      {
        OmcKitPool::Search(7, [](uint64_t g) { return g == 7; },
            [&](uint64_t g) { return g == 7 && ++claims == 1; },
            R"({"mode":"unranked","pool":"omc-0:toy","own_mm":"example","ask_sign_in":false})");
        if (claims || ((!retry || !started) && OmcKitFind::Searching() == offline))
          return false;
      }
      else if (!OmcKitFind::Find())
        return false;
      started = true;
      sent = std::chrono::steady_clock::now();
    }
    if (refusal)
      return !refused && !claims;
    return !offline || !started || std::chrono::steady_clock::now() - sent < 1s;
  };
#ifdef QT_WIDGETS_LIB
  QApplication app(argc, argv);
  QWidget window;
  auto* timer = OmcKitQt::detail::PollTimer(&window);
  QObject::connect(timer, &QTimer::timeout, &window, [&] {
    if (Core::stops)
    {
      // Simulate asynchronous core teardown. The real timer must have
      // left the driver before Stop, and exit only after Uninitialized.
      if (leaves != 1 || Core::stops != 1)
        QCoreApplication::exit(1);
      Core::state = Core::State::Uninitialized;
    }
    else if (!step() || std::chrono::steady_clock::now() >= until)
      QCoreApplication::exit((offline || refusal) && started ? 0 : 1);
  });
  if (app.exec() || (!offline && !refusal && (Core::stops != 1 || timer->isActive())))
    return 1;
#else
  while (std::chrono::steady_clock::now() < until)
  {
    OmcKitFind::Poll();
    if (OmcKitFind::QuitRequested() || !step())
      break;
    std::this_thread::sleep_for(10ms);
  }
#endif
  const auto* expected = offline || refusal || !find || mode == "omc1" ? "embed rect 1 2 375 240\n" :
                                            "embed rect 1 2 375 240\nembed hide\nembed show\n";
  OmcKitFind::Poll();  // no duplicate leave or restarted search
  const bool ok = started == find && commands == expected && !playing && (!retry || saw_wait) &&
                  (refusal ? !leaves && refused == 1 && !claims && !OmcKitFind::Searching() :
                   offline ? !leaves : OmcKitFind::QuitRequested() && leaves == 1 &&
                   !OmcKitFind::Searching() && !OmcKitFind::Find());
  OmcKitFind::Cancel();
  OmcKitFind::ShutdownClient();
  return ok ? 0 : 1;
}
