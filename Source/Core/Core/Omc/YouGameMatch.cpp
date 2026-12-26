// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/YouGameMatch.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <deque>
#include <filesystem>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <mbedtls/base64.h>
#include <mbedtls/platform_util.h>
#include <picojson.h>

#include "Common/FileUtil.h"
#include "Common/HttpRequest.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Common/Logging/LogManager.h"
#include "Common/ScopeGuard.h"
#include "Common/StringUtil.h"
#include "Common/Thread.h"
#include "Common/Version.h"
#include "Core/Core.h"
#include "Core/Host.h"
#include "Core/Omc/CardFingerprint.h"
#include "Core/Omc/KitCaps.h"
#include "Core/Omc/Match.h"
#include "Core/Omc/MatchSet.h"
#include "Core/Omc/MeshMatch.h"
#include "Core/Omc/OMC0/udp.h"
#include "Core/Omc/PeerWait.h"
#include "Core/Omc/QueueRules.h"
#include "Core/Omc/Records.h"
#include "Core/Omc/RoomCodes.h"
#include "Core/Omc/RoomSwitch.h"
#include "Core/Omc/Signing.h"
#include "Core/Omc/TeamRoom.h"
#include "Core/Orca/BootAudit.h"
#include "Core/Orca/Bridge.h"
#include "Core/Orca/Bundle.h"
#include "Core/Orca/FrameLog.h"
#include "Core/Orca/SafeJson.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/Session/YouGameRoom.h"
#include "Core/Orca/Status.h"
#include "Core/Orca/UX/ControllerSource.h"
#include "Core/Rollback/ReplayStream.h"
#include "omc/brawl_pplus0.h"
#include "omc/hash.h"
#include "omc/room_relay.h"

namespace Omc::YouGame
{
static std::pair<std::string, std::string> Listing();

namespace
{
// Hooks for Orca's implementation only. The SDK owns relay negotiation and request routing.
bool EmbeddedStdio();
bool s_injected_host = false;
bool TakePadLine(std::string_view line);
}  // namespace
}  // namespace Omc::YouGame

// The implementations live in this translation unit only.
#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#define YOUGAME_IMPLEMENTATION
#include <orca_yougame.h>
#define YGNET_IMPLEMENTATION
#include <yougame_net.h>
#include <online/yougame_online.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace Omc::YouGame
{
namespace
{
using Clock = std::chrono::steady_clock;
using StartFail = QueueRules::StartFail;

// "1.2.3.4:5 host, [::1]:6 relay" -> "host, relay": the kinds alone, for logs that may leave the
// computer. Anything else passes as it is ("none", "not given").
std::string Kinds(std::string_view endpoints)
{
  if (endpoints.find(':') == std::string_view::npos)
    return std::string(endpoints);
  std::string out;
  for (const std::string& item : SplitString(std::string(endpoints), ','))
  {
    const size_t space = item.rfind(' ');
    if (space != std::string::npos)
      out += (out.empty() ? "" : ", ") + item.substr(space + 1);
  }
  return out.empty() ? "none" : out;
}
using namespace std::chrono_literals;

// Who can meet in the queue: only copies that send the same text. It stands for what makes two copies
// able to play each other, not for the program, so different projects' builds share one pool.
constexpr const char* DEFAULT_POOL = "omc-0:pplus";
constexpr const char* UPDATE_GAME = "Update your game to play this mode.";

constexpr auto TICK = 10ms;
constexpr auto PING = 5s;
// A room whose attempt's void or receipt is still on the CPU stays open this long at most. The
// CPU sees a void_all once per emulated frame, so this outlasts a stalled frame or two. Shutdown
// doesn't wait for it (`drained`, a farewell FlushLeave), and Connect closes it for a new room.
constexpr auto REPORT_WAIT = 2s;
std::atomic<Clock::rep> s_report_wait{std::chrono::duration_cast<Clock::duration>(REPORT_WAIT).count()};
// The last mesh or room switch failure check, for tests (LastRoomFailureForTests).
std::mutex s_failure_mutex;
std::string s_last_failure;
// A search's socket, and the one held after go (QueueRules).
constexpr auto QUEUE_PING = std::chrono::milliseconds(QueueRules::PING_MS);
constexpr auto GO_GRACE = std::chrono::milliseconds(QueueRules::GO_GRACE_MS);
constexpr auto REDIAL = std::chrono::milliseconds(QueueRules::REDIAL_MS);
// After didnt-start the matchmaker closes the search; a fresh one starts by then at the latest.
constexpr auto DIDNT_START_CLOSE = 5s;
constexpr auto HELLO = 5s;
constexpr int HELLO_TRIES = 6;
// How long a search asked for at the start waits for the app's hello.
constexpr auto HELLO_WAIT = 15s;
// A ticket older than this is asked again before it opens the match's room.
constexpr auto TICKET_FRESH = 180s;
// A search whose connection dropped after this long carries on with a new one.
constexpr auto SEARCH_KEPT = 10s;
// An opponent the queue found who never arrives.
constexpr auto OPPONENT = 60s;
constexpr auto OFFER_RETRY = 5s;
constexpr auto COMMIT_WAIT = 60s;
// A hosted room's attempt that failed under it (a peer's void_all, a peer gone, a link closed,
// the CPU's void) is provisional for this long: the seat stays for rooms' lobby at a newer
// revision, which settles it, and leaves at the end without one (AttemptFailed). A guest's
// deliberate leave voids the mesh before rooms has even broadcast that leave and its lobby.
constexpr auto ROOM_SETTLE = 10s;
// From the second attempt in a row that ended void, this seat waits this long before its next
// offer (CountAttempt): no tight offer, commit and void loop, and never a room stalled for good
// when this seat is its only one to offer (w5x4k: the host stopped offering after two).
constexpr auto VOID_BACKOFF = 30s;
// At this many of its attempts in a row that ended void, a hosted room's seat leaves the room and
// says why (CountAttempt, Update): a group whose attempts always fail the same way (a seat always
// refused, the same files always drifting apart) would otherwise go through select and load
// again after every VOID_BACKOFF for good, nobody told why.
constexpr int ROOM_VOID_LIMIT = 3;
// A hosted seat votes only with this long left on its delegation: the commit can take COMMIT_WAIT,
// and libomc checks the delegation again at HELLO and SETUP. With less, the seat is asked for again
// before the vote; otherwise a vote with seconds left fails at HELLO and voids the match for all.
constexpr u64 VOTE_SEAT_LEFT = std::chrono::seconds(COMMIT_WAIT).count() + 60;
// A Find a match pairing connects within a second of "a match is ready"; one that hasn't by then
// never will (link-up itself took 6-14 s at worst, before that).
constexpr auto CONNECT_BY = 45s;
// The library said the given match's link closed with peer_left (the other copy's Cancel, quit or
// crash) after it was handed to the game: the game ends that match now (TakePeerLeft) instead of
// waiting out its own silence limit (7 s).
std::atomic<bool> s_peer_left{false};
// What SayMatch last told the app.
std::atomic<bool> s_said_match{false};
// The room ended the given match's room for good (the host closed the lobby or left, or removed this
// player): its close code, once, for the game to end that match now with the room's own words.
std::atomic<int> s_room_final{0};
// Test counters distinguish generation rejection from an obsolete request id in a handler.
std::atomic<int> s_leave_calls{0}, s_quit_calls{0}, s_discarded_room_calls{0}, s_set_calls{0};
std::atomic<int> s_failed_start_calls{0};
// A room close no seat comes back from mid-match (rooms room-rules.ts; RoomResilience FinalRoomClose).
const char* RoomFinalWords(int code)
{
  switch (code)
  {
  case 4001:
    return "You were removed from the room";
  case 4012:
    return "The host ended the room";
  case 4013:
    return "The lobby was closed";
  default:
    return nullptr;
  }
}
// A room frame's `t` for a failure line. The room sets it, unbounded and possibly with newlines:
// only the frame types this client reads are named, so a frame can't forge or flood the log.
std::string_view FrameName(std::string_view type)
{
  for (const std::string_view known :
       {"welcome", "lobby", "msg", "omc1-offer", "start", "omc1-commit"})
  {
    if (type == known)
      return known;
  }
  return type.empty() ? "frame" : "unknown frame";
}
// The app gives up on a link by itself before this.
constexpr auto LINK_WAIT = 22s;
// Before the match, a link not up by now is given up (12-11: 50 pool links came up in 0.2-5.0 s, p99
// 4.75 s). A Find a match pair without the room relay searches again at once; one with it takes the
// relay. The library's own 10 s, and the relay-only retry's 10 s more, made it ~22 s.
constexpr auto CONNECT_WAIT = 8s;
// A link outlives its room's connection by this long.
constexpr auto REJOIN = 20s;
constexpr auto REJOIN_WAIT = 1500ms;
constexpr auto FAILED_START_WAIT = 2s;
// Between two questions whether the friend is there yet: YouGame takes 20 tickets a minute.
constexpr auto FRIEND_WAIT = 4s;
// A search asks an app that isn't ready this often in all, FRIEND_WAIT apart.
constexpr int NOT_READY_TRIES = 3;
// Back in the lobby's room this long, the room outlived the match.
constexpr auto RETURN_SETTLES = 5s;
// How long a match by join code waits for its seat. Without one it signs as a guest.
constexpr auto SEAT_WAIT = 4s;
// The 1v1 queue's socket waits this long at most for the ticket session's seat, so its accept can
// prove the seat (rooms then signs the match's omc ticket). Without the seat it searches all the
// same; its accepts just carry no proof, and the match's replay isn't archived.
constexpr auto SEAT_PROOF_WAIT = 3s;
// An omc ticket's bytes are a few hundred.
constexpr size_t MAX_SIGNED_TICKET = 4096;
// A seat with less than this left is asked for again.
constexpr u64 SEAT_LEFT = 3600;

// The messages between the two copies, through the room: {"k": kind, "v": text}.
constexpr const char* WANT = "want";      // player 1 is here and has no join code yet
constexpr const char* CODE = "code";      // player 0's join code
constexpr const char* GOT = "got";        // player 1 has it
constexpr const char* FAILED = "failed";  // player 0 could not make a code
constexpr const char* LINK = "link";      // whether this copy has a working link
constexpr const char* YES = "yes";
constexpr const char* NO = "no";
// "relay" (this copy can carry a match through the room in {"t":"omc"} frames when the direct link
// fails) is the room relay's own message now: libomc's omc_rr_peer sends it, omc_rr_frame reads it.

picojson::object Parse(std::string_view json)
{
  picojson::value value;
  if (!Orca::Json::ParseJson(std::string(json), &value, Orca::Json::NumberPolicy::Finite) ||
      !value.is<picojson::object>())
  {
    return {};
  }
  return value.get<picojson::object>();
}

// A room frame can carry pair secrets even when it fails admission. Keep one
// parsed tree through validation, and scrub it on every exit, including parse errors.
void WipeStrings(picojson::value& value)
{
  if (value.is<std::string>())
  {
    auto& text = value.get<std::string>();
    mbedtls_platform_zeroize(text.data(), text.size());
  }
  else if (value.is<picojson::array>())
  {
    for (auto& item : value.get<picojson::array>())
      WipeStrings(item);
  }
  else if (value.is<picojson::object>())
  {
    for (auto& [key, item] : value.get<picojson::object>())
      WipeStrings(item);
  }
}

class RoomFrame
{
public:
  explicit RoomFrame(std::string_view text)
  {
    auto safe = Orca::Json::SanitizeJson(text, Orca::Json::NumberPolicy::Finite);
    if (!safe)
      return;
    const Common::ScopeGuard wipe([&] { mbedtls_platform_zeroize(safe->data(), safe->size()); });
    auto error = picojson::parse(m_value, *safe);
    if (!error.empty() || !m_value.is<picojson::object>())
    {
      mbedtls_platform_zeroize(error.data(), error.size());
      WipeStrings(m_value);
      m_value = picojson::value(picojson::object{});
    }
  }
  ~RoomFrame() { WipeStrings(m_value); }
  const picojson::value& Value() const { return m_value; }

private:
  picojson::value m_value{picojson::object{}};
};

template <typename T>
T Get(const picojson::object& object, const char* key)
{
  const auto it = object.find(key);
  return it != object.end() && it->second.is<T>() ? it->second.get<T>() : T{};
}

std::string Text(const picojson::object& object, const char* key)
{
  return Get<std::string>(object, key);
}

picojson::value Value(const char* text)
{
  return picojson::value(std::string(text));
}

std::string Write(picojson::object object)
{
  return picojson::value(std::move(object)).serialize();
}

std::optional<s64> RoomRevision(const picojson::object& frame)
{
  const auto it = frame.find("revision");
  if (it == frame.end() || !it->second.is<double>())
    return {};
  const double revision = it->second.get<double>();
  if (!(revision >= 0 && revision <= 9007199254740991.0) || static_cast<s64>(revision) != revision)
    return {};
  return static_cast<s64>(revision);
}

// One room revision. The accepted bytes (not a reserialization) bind T.
struct RoomOffer
{
  // `why`: the check a refused offer failed, for FailMesh's line.
  static std::optional<RoomOffer> Read(const picojson::object& frame, const MeshPool& pool,
                                       const picojson::object& request, const omc_identity& me,
                                       const DoublesRoster* live, std::string_view compatibility,
                                       u64 now, std::string* why);
  std::optional<DoublesRoster> doubles;
  std::string match, vote;
  s64 revision;
  std::string claim, encoded, bytes, commit_digest;
  std::vector<std::string> ids;
};

std::optional<RoomOffer> RoomOffer::Read(const picojson::object& frame, const MeshPool& pool,
                                          const picojson::object& request, const omc_identity& me,
                                          const DoublesRoster* live, std::string_view compatibility,
                                          u64 now, std::string* why)
{
  const auto refuse = [why](std::string_view check) -> std::optional<RoomOffer> {
    if (why)
      *why = check;
    return std::nullopt;
  };
  const auto revision = RoomRevision(frame);
  if (pool.launch.empty() || !revision)
    return refuse("offer: no launch or revision");
  RoomOffer out{};
  out.revision = *revision;
  out.claim = Text(frame, "claim");
  out.encoded = Text(frame, "offer");
  if (out.claim.empty() || out.encoded.empty() || out.encoded.size() > (live ? MAX_ENCODED_OFFER : 65536) ||
      out.encoded.size() % 4 || out.encoded.find_first_of(" \t\r\n") != std::string::npos)
    return refuse("offer: no claim, or offer encoding or size");
  out.bytes.resize(out.encoded.size());
  size_t len = 0;
  if (mbedtls_base64_decode(reinterpret_cast<u8*>(out.bytes.data()), out.bytes.size(), &len,
                            reinterpret_cast<const u8*>(out.encoded.data()), out.encoded.size()))
    return refuse("offer: not base64");
  // One padded base64 length can represent up to three decoded sizes.
  if (live && len > MAX_ROOM_OFFER)
    return refuse("offer: decoded offer too large");
  out.bytes.resize(len);
  picojson::value fields;
  if (!Orca::Json::ParseWholeJson(out.bytes, &fields).empty() || !fields.is<picojson::object>())
    return refuse("offer: not one JSON object");
  if ((!live && !pool.MatchesOffer(fields)) || fields.get("revision") != frame.at("revision") ||
      Text(fields.get<picojson::object>(), "claim") != out.claim ||
      !fields.get("ids").is<picojson::array>())
    return refuse("offer: rules, revision, claim or ids differ from the frame");
  for (const auto& id : fields.get("ids").get<picojson::array>())
  {
    auto name = id.is<std::string>() ? id.get<std::string>() : "";
    if (name.empty() || std::ranges::find(out.ids, name) != out.ids.end())
      return refuse("offer: empty or repeated id");
    out.ids.push_back(std::move(name));
  }
  if (out.ids.size() < 2 || out.ids.size() > pool.k)
    return refuse("offer: id count");
  using Json = picojson::value;
  Json identity;
  if (live)
  {
    if (out.bytes.empty() || out.bytes.front() != '{' || out.bytes.back() != '}' ||
        Base64({reinterpret_cast<const u8*>(out.bytes.data()), len}) != out.encoded)
      return refuse("offer: bytes are not canonical base64 of one object");
    if (!pool.MatchesLaunch(request, me))
      return refuse("offer: this seat's ticket doesn't match the launch");
    std::string check;
    if (!live->Matches(fields, pool, request, compatibility, now, &check))
      return refuse(check);
    out.doubles = *live;
    out.match = Text(fields.get<picojson::object>(), "matchId");
    identity = DoublesIdentity(me, out.claim, Text(request, "omc_fingerprint"), now, &check,
                               pool.mode, pool.local_players);
    if (!identity.is<picojson::object>())
      return refuse(check);
  }
  else
  {
    // Standalone multi-seat rooms have a separate broker protocol.
    picojson::object keys;
    for (auto key : {"omc_session", "omc_player", "omc_fingerprint"})
      keys[key] = request.at(key);
    identity = Json(keys);
  }
  Digest commit{};
  omc_sha256(out.bytes.data(), out.bytes.size(), commit.data());
  out.commit_digest = ::Common::BytesToHexString(commit);
  out.vote = Write({{"t", Json("ready")}, {"revision", Json(double(out.revision))},
                    {"claim", Json(out.claim)}, {"offer", Json(out.encoded)}, {"identity", identity}});
  return out;
}

static_assert(OMC_PACKET == 1200, "YouGameLinkCalls::read's buffer is an omc_link's");

// A relayed match's packets and bytes each way so far, and its seconds, in the words of libomc's
// totals line at omc_rr_end (and of Orca's in-tree relay before it), for the lines Orca says.
std::string RelayTotals(const omc_rr_stats& stats)
{
  const double seconds = static_cast<double>(stats.us) / 1e6;
  const double s = std::max(seconds, 0.001);
  return fmt::format("{} packets {} bytes out, {} packets {} bytes in, {} dropped, over {:.1f} s "
                     "({:.0f}/{:.0f} packets/s, {:.0f}/{:.0f} bytes/s out/in)",
                     stats.sent, stats.sent_bytes, stats.got, stats.got_bytes, stats.dropped,
                     seconds, static_cast<double>(stats.sent) / s,
                     static_cast<double>(stats.got) / s, static_cast<double>(stats.sent_bytes) / s,
                     static_cast<double>(stats.got_bytes) / s);
}

// This copy's gameplay fingerprint (its P+ card), as 64 lower-case hex: the site finds the seat's
// replay-equivalence group by it. Worked out once on its own thread, started as the Finder starts
// (WarmFingerprint), so the first ticket normally finds it ready.
const std::shared_future<std::string>& FingerprintFuture()
{
  static const std::shared_future<std::string> s_hex =
      std::async(std::launch::async, [] {
        const auto print = Omc::CardFingerprint(File::GetUserPath(F_WIISDCARDIMAGE_IDX));
        return print ? Common::BytesToHexString(*print) : std::string();
      }).share();
  return s_hex;
}

void WarmFingerprint()
{
  FingerprintFuture();
}

// SetNewerVersionForTests's.
static std::function<int(const std::string& url, std::string* body)> s_by_file_for_tests;

// The running program's SHA-256 as 64 lower-case hex. Empty when it can't be read.
std::string ProgramHash()
{
  File::IOFile file(File::GetExePath(), "rb");
  if (!file)
    return {};
  omc_sha256_ctx hash;
  omc_sha256_init(&hash);
  std::vector<u8> part(1 << 20);
  std::size_t got = 0;
  do
  {
    file.ReadArray(part.data(), part.size(), &got);
    omc_sha256_update(&hash, part.data(), got);
  } while (got == part.size());
  if (file.GetSize() != file.Tell())
    return {};
  std::array<u8, 32> digest;
  omc_sha256_final(&hash, digest.data());
  return ::Common::BytesToHexString(digest);
}

// Asks YouGame whether a newer version replaced this program: public, without the player's sign-in,
// as the online library asks for its own searches. The search never waits for it. Only a clear yes
// counts: no answer says nothing.
std::shared_future<bool> AskNewerVersion(std::string site, std::string slug)
{
  auto answer = std::make_shared<std::promise<bool>>();
  auto newer = answer->get_future().share();
  std::thread([answer = std::move(answer), get = s_by_file_for_tests, site = std::move(site),
               slug = std::move(slug)] {
    ::Common::SetCurrentThreadName("YouGame version");
    bool yes = false;
    if (const auto hash = ProgramHash(); !hash.empty())
    {
      const auto url = fmt::format("{}/api/native/builds/by-file?slug={}&sha256={}", site, slug, hash);
      std::string body;
      int status = 0;
      if (get)
        status = get(url, &body);
      else
      {
        ::Common::HttpRequest request(5s);
        if (const auto got = request.Get(url, {}, ::Common::HttpRequest::AllowedReturnCodes::All))
          body.assign(got->begin(), got->end());
        status = request.GetLastResponseCode();
      }
      const auto fields = Parse(body);
      const auto current = fields.find("current");
      yes = status == 410 || (status == 200 && current != fields.end() &&
                              current->second == picojson::value(false));
      INFO_LOG_FMT(ROLLBACK, "omc: YouGame: newer version asked: HTTP {}, {}", status,
                   yes ? "yes" : "no");
    }
    answer->set_value(yes);
  }).detach();
  return newer;
}

// SetCardFingerprintForTests's, or empty.
std::string& TestCardFingerprint()
{
  static std::string s_hex;
  return s_hex;
}

// A delayed card read in the simulated app. Set before starting the finder.
static std::shared_future<std::string> s_card_read_for_tests;

const std::shared_future<std::string>& CardRead()
{
  return s_card_read_for_tests.valid() ? s_card_read_for_tests : FingerprintFuture();
}

bool CardReady()
{
  return !TestCardFingerprint().empty() || CardRead().wait_for(0s) == std::future_status::ready;
}

// Empty when the card isn't read within 5 s.
std::string FingerprintHex()
{
  if (!TestCardFingerprint().empty())
    return TestCardFingerprint();
  const auto& hex = CardRead();
  return hex.wait_for(std::chrono::seconds(5)) == std::future_status::ready ? hex.get() : "";
}

// A go's signedTicket: the omc ticket rooms signed for its proposal, in standard base64 (base64url
// read as well). Empty when there is none or it isn't one.
std::vector<u8> SignedTicket(const picojson::object& frame)
{
  const auto field = frame.find("signedTicket");
  if (field == frame.end() || !field->second.is<std::string>())
    return {};
  std::string text = field->second.get<std::string>();
  if (text.empty() || text.size() > MAX_SIGNED_TICKET * 4 / 3 + 4)
    return {};
  for (char& c : text)
    c = c == '-' ? '+' : c == '_' ? '/' : c;
  while (text.size() % 4)
    text += '=';
  std::vector<u8> out(text.size() / 4 * 3);
  size_t len = 0;
  omc_ticket ticket{};
  if (mbedtls_base64_decode(out.data(), out.size(), &len,
                            reinterpret_cast<const u8*>(text.data()), text.size()) != 0 ||
      len == 0 || len > MAX_SIGNED_TICKET || omc_ticket_read(&ticket, out.data(), len) != 0)
  {
    WARN_LOG_FMT(ROLLBACK, "omc: YouGame: the go's signedTicket isn't an omc ticket; not carried");
    return {};
  }
  out.resize(len);
  return out;
}

// The go's replay-equivalence group (rooms: {group, tags}) as libomc takes it: the tags, sorted and
// comma-joined. Empty when there is none or it isn't 1 to 24 fingerprints.
std::string EquivOf(const picojson::object& frame)
{
  const auto equiv = frame.find("equiv");
  if (equiv == frame.end() || !equiv->second.is<picojson::object>())
    return {};
  const auto& group = equiv->second.get<picojson::object>();
  const auto tags = group.find("tags");
  if (tags == group.end() || !tags->second.is<picojson::array>())
    return {};
  std::vector<std::string> list;
  for (const picojson::value& tag : tags->second.get<picojson::array>())
  {
    if (!tag.is<std::string>())
      return {};
    const std::string& hex = tag.get<std::string>();
    if (hex.size() != 64 || hex.find_first_not_of("0123456789abcdef") != std::string::npos)
      return {};
    list.push_back(hex);
  }
  if (list.empty() || list.size() > 24)
    return {};
  std::sort(list.begin(), list.end());
  std::string out;
  for (const std::string& hex : list)
    out += (out.empty() ? "" : ",") + hex;
  return out;
}

// `session`: the key this player's seat is asked for and the match's receipt is signed with, so the
// site links the finished match to this ticket's pairing. Null: none could be made.
picojson::object TicketRequest(const omc_key* session, const std::string& pool, bool hosted,
                               OnlineMode mode)
{
  const OnlineModeInfo& info = Info(mode);
  picojson::object lobby;
  lobby["version"] = picojson::value(1.0);
  lobby["minPlayers"] = picojson::value(double(info.players));
  lobby["maxLocalPlayers"] = picojson::value(mode == OnlineMode::LocalTeams ? 2. : 1.);
  lobby["compatibility"] = picojson::value(pool);
  picojson::object request;
  request["players"] = picojson::value(double(info.players));
  request["mode"] = picojson::value(std::string(info.ticket_mode));
  request["ranked"] = picojson::value(false);
  if (hosted)
    request["ask_sign_in"] = picojson::value(false);
  request["lobby"] = picojson::value(std::move(lobby));
  if (const std::string print = FingerprintHex(); !print.empty())
  {
    request["omc_fingerprint"] = picojson::value(print);
    NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: ticket sends fingerprint {}", print);
  }
  else
  {
    NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: ticket sends no fingerprint (the card isn't read yet)");
  }
  if (session)
  {
    const std::string hex = Common::BytesToHexString(session->id);
    request["omc_session"] = picojson::value(hex);
    NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: ticket sends omc_session {}...", hex.substr(0, 8));
  }
  else
  {
    WARN_LOG_FMT(ROLLBACK, "omc: YouGame: ticket sends no omc_session (no session key)");
  }
  return request;
}

// What to tell the player. YouGame's own words when it gave some.
std::string Words(std::string_view code, std::string error)
{
  if (OutOfDate(code))
    return OutOfDateLine();
  // The panel shows these as they come, above the code box.
  if (code.starts_with("cup_"))
    error = QueueRules::PlainLine(error);
  if (error.empty())
  {
    if (code == "cup_unknown")
      return "That match code isn't right. Check it and try again.";
    if (code == "cup_early")
      return "This match isn't open yet.";
    if (code == "cup_over")
      return "This match is over.";
    if (code == "cup_taken")
      return "Someone else is using this code. Ask the organizer for a new one.";
    if (code == "cup_account")
      return "Sign in with the account you entered the tournament with.";
    if (code == "cup_wait")
      return "Too many tries. Try again in a minute.";
  }
  if (code == "notAvailable" || code == "noAnswer")
    return "Open the YouGame app, then try again.";
  if (code == "search_replaced" || code == "replaced")
    return "You're searching from another window.";
  if (code == "unreachable")
    return "Couldn't reach YouGame. Check your connection.";
  return error.empty() ? "Couldn't go online. Try again." : std::move(error);
}

u64 Unix()
{
  return static_cast<u64>(std::time(nullptr));
}

// The library's question for the player's signature on one session key, and YouGame's word on whose key
// it is.
std::string SeatRequest(const omc_key& session, bool hosted)
{
  picojson::object request;
  if (hosted)
    request["ask_sign_in"] = picojson::value(false);
  request["profile"] = Value(OMC_BPP0_PROFILE);
  request["session"] = picojson::value(Common::BytesToHexString(session.id));
  return Write(std::move(request));
}

// A test guest may record without becoming an account seat or receiving a voucher.
bool RecordingSeat(std::string_view answer)
{
  const auto seat = Parse(answer);
  return Get<bool>(seat, "accountSeat") || Get<bool>(seat, "testReplaySeat");
}

// 2v2 in a room made or joined by its code.
constexpr bool FourInARoom(OnlineMode mode)
{
  return TeamRoom::Private(mode);
}

// What a search with a typed code adds: the friend's code, a new room, or the room to join. YouGame
// makes both a private room for two; four say so themselves.
constexpr const char* LINK_FIELD = "omc_link";
constexpr const char* FIND_PAIR_FIELD = "omc_find_pair";

struct TicketCapabilities
{
  bool link = false;
  bool find_pair = false;

  static TicketCapabilities Read(const picojson::object& hello)
  {
    return {Get<double>(hello, LINK_FIELD) == 1., Get<double>(hello, FIND_PAIR_FIELD) == 1.};
  }
};

// Older apps reject unknown fields. Decorate only the outgoing copy so a new hello
// controls even a renewal of a ticket prepared before reconnecting.
std::string WriteTicket(picojson::object request, OnlineMode mode, TicketCapabilities caps)
{
  if (mode == OnlineMode::Teams && caps.link)
    request[LINK_FIELD] = picojson::value(1.);
  if (mode == OnlineMode::PrivateTeams && caps.find_pair &&
      (request.contains("create_room") || request.contains("room")))
    request[FIND_PAIR_FIELD] = picojson::value(1.);
  return Write(std::move(request));
}

void AddMeeting(picojson::object& request, const OnlineSearch& search)
{
  const ModeCode kind = Info(search.mode).code;
  if (FourInARoom(search.mode))
    request["queue"] = Value("private");
  if (search.mode == OnlineMode::Cup)
  {
    request["queue"] = Value("casual");
    request["cup"] = picojson::value(RoomCodes::CupCode(search.code));
  }
  else if (kind == ModeCode::Friend)
    request["direct"] = picojson::value(search.code);
  else if (kind == ModeCode::Room && search.code.empty())
    request["create_room"] = picojson::value(true);
  else if (kind == ModeCode::Room)
    request["room"] = picojson::value(search.code);
}

// YouGame doesn't play this mode: refused, or answered with a ticket for something else.
constexpr const char* NotHere(OnlineMode mode)
{
  switch (mode)
  {
  case OnlineMode::Unranked:
    return "This search is unavailable.";
  case OnlineMode::Cup:
    return "Tournament matches aren't available right now.";
  case OnlineMode::Ranked:
    return "Ranked isn't available right now";
  case OnlineMode::Direct:
    return "Direct matches aren't available here yet.";
  case OnlineMode::Room:
    return "Rooms aren't available here yet.";
  case OnlineMode::LocalTeams:
  case OnlineMode::RoomTeams:
  case OnlineMode::PrivateTeams:
    return "Team rooms aren't available here yet.";
  case OnlineMode::RoomFreeForAll:
    return "Free-for-all rooms aren't available here yet.";
  case OnlineMode::Teams:
    break;
  }
  return "Not ready yet";  // the menu's own words
}

// Never put an unknown private ticket refusal or a server diagnostic on the menu.
std::string_view MeetingWords(const OnlineSearch& search, std::string_view code)
{
  const auto kind = Info(search.mode).code;
  if (kind == ModeCode::None || code == "unreachable" || code == "noAnswer" ||
      code == "notAvailable" || code == "search_replaced" || code == "replaced")
    return {};
  const auto result = RoomCodes::FromError(code);
  if (kind == ModeCode::Room)
  {
    if (result == RoomCodes::Result::SignIn)
      return "Sign in to YouGame to play in a room.";
    if (result == RoomCodes::Result::InvalidFriend)
      return "No open room with this code.";
  }
  if (result != RoomCodes::Result::Unavailable && result != RoomCodes::Result::Waiting)
    return RoomCodes::Words(result);
  if (kind == ModeCode::Room && !search.code.empty() && code != "search_unavailable" &&
      code != "unsupported_mode" && code != "invalid_mode")
    return "No open room with this code.";
  return NotHere(search.mode);
}

// Whether the ticket is for the meeting asked for. YouGame repeats what it understood; one that
// doesn't know the field ignores it and answers with a ticket for the open queue.
bool Meets(ModeCode kind, const picojson::object& request, const picojson::object& ticket)
{
  // Another mode's queue, or an old site that doesn't say which.
  const std::string mode = Text(ticket, "mode");
  if (request.contains("cup"))
  {
    const auto cup = Get<picojson::object>(ticket, "cup");
    const double best = Get<double>(cup, "bestOf");
    return mode == "cup" && !Text(request, "cup").empty() && Text(ticket, "room").empty() &&
           !Text(cup, "match").empty() && (best == 3 || best == 5);
  }
  if (kind == ModeCode::None)
  {
    // A set's queue says so once more: a site without sets could take the mode's name for its own.
    return mode == Text(request, "mode") && (mode != "bo3" || Get<bool>(ticket, "bo3"));
  }
  if (Text(ticket, "room").empty() || (!mode.empty() && mode != Text(request, "mode")))
    return false;
  if (Text(request, "mode") == "ffa" && (mode != "ffa" || Text(ticket, "room_code").empty()))
    return false;
  if (request.contains("direct"))
    return Get<bool>(ticket, "direct_code") && !mode.empty();  // "direct" is about the link, not this
  if (request.contains("create_room"))
    return Get<bool>(ticket, "create_room") && !Text(ticket, "room_code").empty();
  // Joined by the short code, or back into the same room by the long one.
  const std::string room = Text(request, "room");
  return !room.empty() && Text(ticket, room.size() == 4 ? "room_code" : "room") == room;
}

bool SetId(std::string_view id)
{
  return id.size() == 32 && id.find_first_not_of("0123456789abcdef") == id.npos;
}

// Since when, if at all.
class Age
{
public:
  void Start() { m_since = Clock::now(); }
  void Stop() { m_since.reset(); }
  void AdvanceForTests(Clock::duration elapsed)
  {
    if (m_since)
      *m_since -= elapsed;
  }
  bool Running() const { return m_since.has_value(); }
  bool Past(Clock::duration time) const { return !m_since || Clock::now() - *m_since > time; }
  u64 Ms() const
  {
    using std::chrono::duration_cast;
    using std::chrono::milliseconds;
    return m_since ? static_cast<u64>(duration_cast<milliseconds>(Clock::now() - *m_since).count()) :
                     0;
  }

private:
  std::optional<Clock::time_point> m_since;
};

// What crosses threads. Never destroyed: the thread runs until the process ends.
struct Shared
{
  std::mutex mutex;
  std::condition_variable wake;
  std::vector<std::function<void()>> calls;
  std::vector<News> news;
  // Leaves asked for, and done: between the two, news is about a match nobody waits for.
  int left = 0, left_done = 0;
  std::atomic<bool> started = false;
  // Once play began, match-off clears the pairing without a second cancellation.
  std::atomic<bool> played = false;
  std::atomic<bool> can_sign_out = false;
  // The app started this copy.
  bool by_app = false;
  std::string mesh_test_fingerprint;
  bool hosted = false;  // The finder relays through the app on Orca's stdio bridge.
  HostedRoom room;  // Finder thread only after Start.
  std::weak_ptr<Orca::BootAudit::Audit> audit;  // Captured at Start, under mutex.
  // The seat for a match YouGame didn't find, while an answer is on its way, and until when a match
  // waits for it.
  std::condition_variable seat_wake;
  std::shared_ptr<const omc_identity> seat;
  bool seat_asked = false;
  Clock::time_point seat_deadline;
  // The standalone host or the hosted stdio relay. Set before the thread starts.
  const yg_host* online = nullptr;
  // Under mutex: the player's name as YouGame's hello gives it, or empty.
  std::string player_name;
  // Under mutex: the pool of each ticket mode the app's last hello allows (ReadPools), and who
  // signs the four-player ones' grants.
  std::map<std::string, std::string> app_pools;
  u32 menu_modes = 1u << static_cast<u32>(OnlineMode::Unranked);
  std::string cup_code;
  picojson::value app_issuer;
  bool app_issuer_ok = false;
  // Under mutex: RoomCode, RoomHostName, TakeSetResult and TakeSetNote.
  std::string room_code;
  u64 room_until = 0;
  std::string room_host_name;
  FriendWatchPermission watch;  // its own mutex
  std::deque<std::string> set_results;
  RankedSetNote set_note;
  Age waiting_for_void;
  std::string lost_set;

  ::Common::EventHook on_stop;
  std::atomic<bool> saved = false;
  // Set by the departing CPU before the frontend's Uninitialized callback.
  Clock::time_point leave_deadline = Clock::time_point::max();
  bool drained = false;  // finder thread only
  std::promise<void> stopped;
  std::future<void> finished = stopped.get_future();

  // Under mutex. Track the seat actually handed out, never a later successful
  // preparation for the next match after this one timed out.
  std::weak_ptr<const omc_identity> recording_seat;
  bool prepared_recordable = false;
  bool can_record_match = false;

  // Searching(): the searches asked for (FindMatch, Requeue; under mutex, with their calls), how
  // many of them the finder has reported on since, and whether that report was a search or a
  // pairing.
  u64 finds_asked = 0;
  std::atomic<u64> finds_reported = 0;
  std::atomic<bool> searching = false;
};
Shared& Common()
{
  static Shared* const shared = new Shared;
  return *shared;
}

// An already-running finder can retry, accept an invite or open a socket after its initial
// admission. Never read the active profile on that thread or gate reports and transport pumps.
bool CanStartOnline()
{
  std::lock_guard lock(Common().mutex);
  const auto audit = Common().audit.lock();
  return !audit || audit->OnlineAllowed();
}

// The SDK's worker normally reads stdin and writes stdout itself. Embed already owns both.
// Use its validated lines and serialized writer with the SDK's own relay dispatch and FIFO.
bool EmbeddedStdio()
{
  if (!Common().hosted)
    return false;

  if (yg__g.relay_host && Orca::Bridge::OpenOnline([](std::string& line) {
        if (PeerWait::On())
          PeerWait::NoteRelay("stdio_read", line, true);
        yg__relay_line(const_cast<yg_host*>(yg__g.relay_host), line.data(), line.size());
      }))
  {
    yg_host output{};
    output.write = [](void*, const char* line, size_t len) -> int {
      return Orca::Bridge::WriteOnline({line, len});
    };
    yg__host_serve(&output, 0);
    Orca::Bridge::CloseOnline();
  }
  yg__io_dead();
  yg__post(YG__EV_CLOSED, 0, 0, nullptr, nullptr);
  return true;
}

// A committed attempt without a CPU owner has no panel or session.
void VoidPending(const Admission& admission)
{
  LiveResults pending(admission.Lineup(), admission.Room(), admission.Revision(),
                      YouGame::SendResult, SayVoid);
  omc_event_v4 lost{};
  lost.struct_size = sizeof(lost);
  lost.type = OMC_VOID_ALL_V4;
  pending.Event(lost);
}

void Drop(const News& news)
{
  if (news.mesh)
  {
    VoidPending(*news.mesh->admission);
    Reported(news.mesh->reported);
  }
  if (news.link.ctx)
    news.link.done(news.link.ctx);
}

void Tell(News news)
{
  {
    std::lock_guard lock(Common().mutex);
    if (Common().left == Common().left_done)
    {
      Common().news.push_back(std::move(news));
      return;
    }
  }
  Drop(news);  // SayVoid may post to the finder and take the mutex again.
}

void Post(std::function<void()> call);

// All on the one thread.
class Finder
{
public:
  void Run()
  {
    ::Common::SetCurrentThreadName("YouGame");
    WarmFingerprint();
    const std::string version = ::Common::GetScmDescStr();
    yg_config config{};
    config.game_version = version.c_str();
    config.engine = "dolphin";
    config.host = Common().online;
    if (!Common().by_app)
    {
      config.game_slug = YOUGAME_GAME_SLUG;
      config.staging = YOUGAME_STAGING;
    }
    config.user = this;
    config.log = [](void*, int level, const char* message) {
      if (level == YG_LOG_WARN)
        WARN_LOG_FMT(ROLLBACK, "omc: {}", message);
      else
        INFO_LOG_FMT(ROLLBACK, "omc: {}", message);
    };
    config.on_quit = [](void*) {
      // Let the CPU thread send LEAVE before match-off. Keep servicing the links until then.
      Host_Message(HostMessageID::WMUserStop);
    };
    config.on_line = [](void* user, const char* line, size_t len) {
      static_cast<Finder*>(user)->HandleLine({line, len});
    };
    config.on_ready = [](void* user) {
      // A local connection can only accept a write after hello. Repeat on every reconnect.
      if (yg_transport_kind() == YG_TRANSPORT_LOCAL)
        SendCaps();
      static_cast<Finder*>(user)->HandleHello(yg_hello_json());
    };
    config.on_player = [](void* user) {
      static_cast<Finder*>(user)->HandleHello(yg_hello_json());
    };
    config.on_push = [](void* user, const char* type, const char* json) {
      static_cast<Finder*>(user)->HandlePush(type, json);
    };
    if (yg_init(&config) != 0)
    {
      WARN_LOG_FMT(ROLLBACK, "omc: YouGame's part did not start");
      return;
    }
    // "pads": the app's controllers come as yg-pads lines (HandleLine); "controls": mapped through the
    // player's profile in the app first. "match": the game says when a match starts and ends
    // (SayMatch), so the page stops saying "Match live" at the select screens ([reference]).
    // The embedded bridge advertises its own caps before the SDK can write hello.
    if (!Common().hosted && yg_transport_kind() == YG_TRANSPORT_STDIO)
      SendCaps();
    if (!CreateRelay())
      return;
    CreateNet();

    while (true)
    {
      std::vector<std::function<void()>> calls;
      u64 finds = 0;
      {
        std::unique_lock lock(Common().mutex);
        Common().wake.wait_for(lock, TICK, [] { return !Common().calls.empty(); });
        calls.swap(Common().calls);
        finds = Common().finds_asked;
      }
      for (const auto& call : calls)
        call();
      yg_update();
      RoomCodes::PollOwnCode();
      if (Common().drained)
      {
        EndParting(true);
        Common().can_sign_out = false;
        yg_shutdown();
        Common().stopped.set_value();
        return;
      }
      Update(yg_connected() != 0);
      EndParting(false);
      // The singles pump ran in calls above and Update pumped any mesh relays.
      if (auto done = m_flush_leave.lock();
          done && SendsDrained() && (!m_flush_farewell || FarewellsAnswered()))
      {
        m_flush_leave.reset();
        done->set_value();
      }
      if (Common().hosted)
        ReportSearch();
      // After this tick's calls: the searches they asked for are reported on now (Searching).
      Common().searching = CurrentSearch() != Search::Idle;
      Common().finds_reported = finds;
    }
  }

  // libyg's reading thread, the moment a line from the app arrives: no
  // queue, tick or wait between the pipe and the cache that Omc::ReadLocalPad reads on the CPU
  // thread. True: the line is taken here and never reaches HandleLine.
  bool TakeLineNow(std::string_view line)
  {
    if (line.starts_with("yg-pads "))
    {
      HandlePads(line);
      return true;
    }
    // The player's controls profile. The yg-pads lines are already mapped by it; only its pick of the
    // pad in seat 1 is read here.
    if (!line.starts_with("yg-controls "))
      return false;
    m_pad_order.ReadControls(line);
    return true;
  }

  // The player's pick. Every later search of it (after hello, a match that never started, one the
  // other player quit) keeps the mode; a room the app names goes back to the default.
  void SearchIn(OnlineSearch search, bool redirected = false)
  {
    if (SetReportOutstanding())
      return;
    m_room_redirected = redirected;
    if (!ModeReady(search.mode))
    {
      WARN_LOG_FMT(ROLLBACK, "omc: YouGame: {} is off: {}", Info(search.mode).name,
                   ModeOn(search.mode) ? "the app has no pool for it" : "not in this build");
      m_search = std::move(search);
      return Fail("Not ready yet");
    }
    if (search.mode != OnlineMode::Unranked)
      NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: searching in {}", Info(search.mode).name);
    m_search = std::move(search);
    TeamRoom::Begin(m_search);  // the page shows the room from the press, before hello too
    m_private_room.clear();
    m_friend_wait_said = false;
    FindMatch();
  }

  // `wait`: a search asked for before the app answers hello (the game starts searching the moment
  // it starts) waits for that answer instead of telling the player to open the app.
  void FindMatch(bool wait = true)
  {
    if (!CanStartOnline())
      return;
    if (Common().hosted && !yg__g.relay_host)
      return Fail("Online play is unavailable. Check the game installation.");
    // The broker is known only after hello has answered.
    if (wait && (Common().hosted || yg_connected()) && ygnet_status(m_net) == 0)
    {
      if (!std::exchange(m_find_after_hello, true))
      {
        NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: the search waits for the app's hello");
        m_find_wait.Start();
        // The player sees the search from the press, not a silent wait.
        if (!m_quiet_status)
          Tell({News::Kind::Status, "Looking for an opponent..."});
      }
      return;
    }
    m_find_after_hello = false;
    TeamRoom::Begin(m_search);
    if (!Begin("Looking for an opponent..."))
      return;
    StartSearchTicket();
  }

  void StartSearchTicket()
  {
    // A Find requested before hello must respect the snapshot that just arrived.
    // An app invite is independent of permission to type a room code.
    if (m_friend_room.empty() && !ModeReady(m_search.mode))
      return Fail(NotHere(m_search.mode));
    if (!PrepareTicket())
      return;
    if (!m_friend_room.empty())
      return StartRoomTicket();
    if (m_search.mode == OnlineMode::Cup && RoomCodes::CupCode(m_search.code).empty())
      return Fail(std::string(RoomCodes::CUP_INCOMPLETE));
    AddMeeting(m_ticket_request, m_search);
    if (m_search.mode != OnlineMode::Unranked)
    {
      // These tickets name the player (omc_player): the seat comes first.
      if (!m_ticket_session)
        return Fail(Words({}, {}));
      m_ticket_after_seat = true;
      AskSeat();
      if (!m_seat_ask)
        Fail(Words("notAvailable", {}));
      return;
    }
    Ask("mpTicket", m_ticket_request);
  }

  void LeaveFailedStart(const std::string& id)
  {
    if (m_search.mode != OnlineMode::Ranked || m_phase != Phase::Matched ||
        id.empty() || id != Text(Parse(m_set), "id") || !m_set_frame.empty() ||
        m_start_leave.Running())
      return;
    m_start_leave.Start();
    PushSet();  // If already reconnecting, welcome retries only an unsent leave.
    if (!m_set_ticket.empty())  // Their leave may have won the race.
    {
      std::lock_guard lock(Common().mutex);
      Common().waiting_for_void = m_start_leave;
    }
  }

  void SendSet(std::string frame)
  {
    if (m_start_leave.Running())
      return;
    // With the organizer an unfinished match has nothing left to say.
    if (m_set_decided && Text(Parse(frame), "t") != "set-report")
      return;
    m_set_frame = std::move(frame);
    m_set_sent = false;
    // Nobody opened the room again after the organizer's word. This report does.
    if (m_set_decided && m_conn == 0 && !m_set_ticket.empty() && m_phase == Phase::Matched)
      Rejoin();
    PushSet();
  }

  // Only the destination hello, ticket and welcome use the staged declaration. Cancelling
  // at any point drops it without changing the room used by the next idle search.
  const Omc::HostedRoom& RoomConfig() const
  {
    return m_switch && m_switch_joining ? m_switch->room : Common().room;
  }

  std::optional<MeshPool> DeclaredMesh() const
  {
    return MeshPool::Read(picojson::value(m_declared), SearchPool());
  }

  // The pool of the mode searched in. UNRANKED and every room: this run's own.
  std::string SearchPool() const
  {
    if (m_search.mode == OnlineMode::Cup)
      return "omc-0:pplus-cup";
    if (!Info(m_search.mode).protocol.empty())
    {
      std::lock_guard lock(Common().mutex);
      const auto& pools = Common().app_pools;
      if (const auto it = pools.find(std::string(Info(m_search.mode).ticket_mode)); it != pools.end())
        return it->second;
    }
    return PoolFor(m_search.mode, RoomConfig().pool);
  }

  // The desktop can provide just the verified 4x1 launch and a generic broker
  // hello. That suffices to enter the lobby, never to authorize an offer.
  std::optional<MeshPool> LaunchRoom() const
  {
    using Json = picojson::value;
    const auto& launch = RoomConfig().declaration;
    const auto slug = EnvVar("YOUGAME_GAME");
    if (slug.empty() || Common::GetScmRevGitStr().empty() || m_friend_room.empty())
      return {};
    MeshPool pool{};
    pool.pool = RoomConfig().pool;
    pool.mode = launch.mode;
    pool.release = launch.release;
    pool.k = pool.min = 4;
    pool.local_players = pool.max_local = 1;
    const picojson::object lobby{{"version", Json(1.)}, {"minPlayers", Json(double(pool.min))},
                                 {"maxLocalPlayers", Json(double(pool.max_local))},
                                 {"compatibility", Json(pool.pool)}};
    const picojson::object build{{"version", Json(pool.release)},
                                 {"commit", Json(Common::GetScmRevGitStr())}};
    pool.launch = {{"slug", Json(slug)}, {"queue", Value("private")},
                   {"room", Json(m_friend_room)}, {"mode", Json(pool.mode)},
                   {"players", Json(double(pool.k))}, {"local_players", Json(double(pool.local_players))},
                   {"lobby", Json(lobby)}, {"orca_build", Json(build)}};
    // The page adds orca_branch to the ticket. Do not infer it from a local git branch.
    return pool;
  }

  std::string_view ContentMismatch(const picojson::object& fields) const
  {
    const auto profile = fields.contains("omcProfile") ? "omcProfile" : "profile";
    if (fields.contains(profile) && Text(fields, profile) != OMC_BPP0_PROFILE)
      return "profile differs";
    if (fields.contains("slug") && Text(fields, "slug") != EnvVar("YOUGAME_GAME"))
      return "game differs";
    if (fields.contains("omc_fingerprint") &&
        Text(fields, "omc_fingerprint") != m_switch->fingerprint)
      return "fingerprint differs";
    return {};
  }

  bool PrepareTicket()
  {
    ForgetMatchTicket();
    // The menu's 2V2 names no room, and has no page's declaration to agree with. A room's comes with
    // its ticket (BindTeamRoom).
    const bool menu_teams = Info(m_search.mode).players == 4;
    if (!menu_teams && RoomConfig().path == LivePath::HostedMesh &&
        (m_friend_room.empty() || m_friend_room != RoomConfig().code))
    {
      Fail("Hosted 2v2 requires the page-reserved ORCA_ROOM.");
      return false;
    }
    // Only the open Unranked queue supports old clients without a card.
    // A page invite uses that same mode name, but the room still needs the card.
    const bool needs_card = m_search.mode != OnlineMode::Unranked || !m_friend_room.empty();
    const bool mesh_test =
        !Common().mesh_test_fingerprint.empty() && SearchPool().starts_with("omc-1:");
    if (needs_card && !mesh_test && !CardReady())
    {
      m_wait_for_card = true;  // Keep pumping the finder, including Cancel.
      return false;
    }
    m_ticket_request = TicketRequest(NewSession(), SearchPool(), Common().hosted, m_search.mode);
    if (needs_card && !mesh_test && !m_ticket_request.contains("omc_fingerprint"))
    {
      Fail("Couldn't check your game files. Try again.");
      return false;
    }
    if (m_switch)
    {
      // Both protocols use the loaded bpp0 card. The pool names are opaque. Check the actual
      // card used for play against the ticket and any profile declared by the destination.
      if (Text(m_ticket_request, "omc_fingerprint") != m_switch->fingerprint)
      {
        FailSwitch("unsupported", "loaded card fingerprint differs");
        return false;
      }
      if (const auto why = ContentMismatch(m_declared); !why.empty())
      {
        FailSwitch("unsupported", fmt::format("declaration {}", why));
        return false;
      }
    }
    if (SearchPool().starts_with("omc-1:"))
    {
      // Freeze the broker's declaration and trust anchor for the entire search.
      if (menu_teams)
      {
        const std::string pool = SearchPool();
        std::lock_guard lock(Common().mutex);
        m_pool = MeshPool::Queue(Common().app_issuer, pool, Info(m_search.mode).ticket_mode);
        if (m_pool && m_search.mode == OnlineMode::LocalTeams)
          m_pool->max_local = m_pool->local_players = 2;
      }
      else
      {
        m_pool = m_launch_only ? LaunchRoom() : DeclaredMesh();
      }
      if (m_pool && !menu_teams && RoomConfig().path == LivePath::HostedMesh)
      {
        // MeshMatch passes these frozen rules to TeamSetup::Admit. Require the
        // broker to agree with the launcher's independent declaration first.
        const auto& launch = RoomConfig().declaration;
        if ((!m_launch_only && !m_pool->ValidHostedLaunch()) ||
            m_pool->launch.empty() || Text(m_pool->launch, "slug") != EnvVar("YOUGAME_GAME") ||
            launch.mode != "2v2" || launch.k != 4 ||
            launch.minimum != 4 || launch.max_local != 1 || launch.seats != 1 ||
            launch.mode != m_pool->mode || launch.release != m_pool->release ||
            launch.k != m_pool->k || launch.minimum != m_pool->min ||
            launch.max_local != m_pool->max_local || launch.seats != m_pool->local_players)
        {
          Fail("The room settings don't match this launch.");
          return false;
        }
      }
      const auto& test_card = Common().mesh_test_fingerprint;
      if (!test_card.empty())
        m_ticket_request["omc_fingerprint"] = picojson::value(test_card);
      if (!kMeshRuntime || !m_pool || !m_ticket_session ||
          !m_ticket_request.contains("omc_fingerprint") ||
          m_pool->launch.empty() != m_friend_room.empty())
      {
        WARN_LOG_FMT(ROLLBACK, "omc: YouGame: OMC1 pool unavailable: {}",
                     !kMeshRuntime  ? "no mesh runtime" :
                     !m_pool        ? "no declaration from the app" :
                     !m_ticket_session ? "no session key" :
                     !m_ticket_request.contains("omc_fingerprint") ? "no card fingerprint" :
                                      "launch and room disagree");
        Fail("This multiplayer pool is unavailable.");
        return false;
      }
      if (!m_friend_room.empty())
      {
        const auto build = Get<picojson::object>(m_pool->launch, "orca_build");
        if (!VoidLines("admission", 0, m_friend_room, 0))
        {
          FailMesh("launch: the room code can't carry a void report");
          return false;
        }
        // The build's identity is its commit. A release the launch declares is this build's
        // version. HELLO never compares either (MeshPool::HelloRelease): this check and the
        // offer's (MeshPool::MatchesOffer) keep two different Orcas apart.
        if (Text(m_pool->launch, "room") != m_friend_room ||
            (!m_pool->release.empty() && m_pool->release != Orca::Mod::EngineVersion()) ||
            Text(build, "commit") != Common::GetScmRevGitStr())
        {
          FailMesh("launch: room, release or commit is not this build's");
          return false;
        }
      }
      m_pool->Request(m_ticket_request);
    }
    return true;
  }

  void SetJoinCode(const std::string& code)
  {
    if (m_pool || m_phase != Phase::Room || m_player != 0)
      return;
    if (code.empty())
    {
      SendToPeer(FAILED);
      Fail("The match couldn't start.");
      return;
    }
    m_code = code;
    if (!m_peer.empty())
      SendToPeer(CODE, m_code);
  }

  void SendResult(const std::string& receipt)
  {
    // The relay's totals at the match's end: the room (and EndRelay's line) can outlive the log.
    // Said here, omc_rr_end's own line is dropped (m_relay_totals_said): one line a match, early.
    // The relay itself ends with the room (EndRoom → EndRelay), before any next match.
    omc_rr_stats stats;
    if (m_rr && omc_rr_stats_get(m_rr, &stats) == 0)
    {
      NOTICE_LOG_FMT(ROLLBACK, "omc: match carrier room-relay: {}", RelayTotals(stats));
      m_relay_totals_said = true;
    }
    picojson::object request;
    request["receipt"] = picojson::value(receipt);
    if (Common().hosted)
      request["ended"] = picojson::value(true);
    const auto id = yg_call(
        "matchReceipt", Write(std::move(request)).c_str(), 0,
        [](void* user, const yg_result* result) {
          static_cast<Finder*>(user)->m_receipts.erase(result->id);
          NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: signed result {}",
                         result->ok ? "sent" : result->code);
        },
        this);
    if (id)
      m_receipts.insert(id);
  }

  // ---- a seat for a match YouGame didn't find ----

  void PrepareSeat()
  {
    m_seat_wanted = true;
    // A seat with hours left serves the next match too.
    if (m_prepared && m_prepared->seats[0].not_after > Unix() + SEAT_LEFT)
      return SeatSettled();
    if (m_prepared_ask != 0)
      return;
    if (omc_key_new(&m_prepared_session) != 0)
      return SeatSettled();
    m_prepared_ask = RoomCall("playerSeat", SeatRequest(m_prepared_session, Common().hosted),
                              &Finder::HandlePrepared);
    if (m_prepared_ask == 0)
    {
      mbedtls_platform_zeroize(&m_prepared_session, sizeof(m_prepared_session));
      SeatSettled();
    }
  }

  void HandlePrepared(const yg_result* result)
  {
    if (result->id != m_prepared_ask)
      return;
    m_prepared_ask = 0;
    m_prepared =
        result->ok ? Signing::FromPlayerSeat(result->result_json, m_prepared_session) : nullptr;
    mbedtls_platform_zeroize(&m_prepared_session, sizeof(m_prepared_session));
    m_prepared_recordable = !Common().by_app && m_prepared && RecordingSeat(result->result_json);
    if (!m_prepared)
      WARN_LOG_FMT(ROLLBACK, "omc: YouGame: no seat for a match by join code ({})", result->code);
    SeatSettled();
  }

  void SeatSettled()
  {
    std::lock_guard lock(Common().mutex);
    Common().seat = m_prepared;
    Common().prepared_recordable = m_prepared && m_prepared_recordable;
    Common().seat_asked = false;
    Common().seat_wake.notify_all();
  }

  // Signed in or out: the seat was someone else's.
  void ForgetSeat()
  {
    m_prepared = nullptr;
    m_prepared_ask = 0;
    m_prepared_recordable = false;
    {
      std::lock_guard lock(Common().mutex);
      Common().seat = nullptr;
      Common().prepared_recordable = false;
      Common().recording_seat.reset();
      Common().can_record_match = false;
    }
    if (m_seat_wanted)
      PrepareSeat();
  }

  void SignOut()
  {
    if (Common().hosted)
      return;
    Leave("signing out");
    yg_call("signOut", nullptr, 0, nullptr, nullptr);
  }

  // `why` is logged when there was a search or a room to leave.
  // Try again in the friend's room a match failed to start in.
  void RetryRoom(const std::string& room)
  {
    NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: trying the friend's room again");
    Leave("trying the room again");
    JoinRoom(room);
  }

  // WaitInRoom: the lobby's room again, quietly (no Status: the game's lobby panel stays).
  void WaitInRoom(const std::string& room)
  {
    if (room.empty() || m_phase != Phase::Idle)
      return;
    NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: back in the lobby's room, waiting for the next friend");
    m_quiet_status = m_return_next = true;
    JoinRoom(room);
    m_quiet_status = m_return_next = false;
  }

  void Leave(std::string_view why)
  {
    if (m_phase != Phase::Idle || m_link)
      NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: leaving ({})", why);
    // A search still waiting for hello goes too: a leave, or a new search or join, replaces it.
    m_find_after_hello = false;
    // The lobby's next join, held while the game still showed the match's end: taken up once the
    // game is done with that match; any other leave (the player's choice, a new search) drops it.
    ++m_leave_generation;
    if (std::string again = std::exchange(m_lobby_join, {}); !again.empty() && why == MATCH_OVER)
    {
      Post([this, generation = m_leave_generation, again = std::move(again)] {
        if (generation == m_leave_generation)
          JoinRoom(again);
      });
    }
    EndRoom(why);
    CloseHeld();
    m_requeueing = false;
    m_search_drop.Stop();
    m_redial.Stop();
    m_expired_wait.Stop();
    m_direct_retry = false;
    m_renewed_search = false;
    m_phase = Phase::Idle;
    m_wait_for_card = false;
    m_version_notice = false;
    m_ask_id = 0;
    m_seat_ask = 0;
    m_seat = nullptr;
    m_ticket_after_seat = false;
    m_seat_before_ticket = false;
    m_friend_wait.Stop();
    m_signing_in = false;
    m_pool.reset();
    m_ticket_request.clear();
    m_pair_id.clear();
    m_ticket.clear();
    {
      std::lock_guard lock(Common().mutex);
      Common().room_code.clear();
      Common().room_until = 0;
      Common().room_host_name.clear();
    }
    m_ticket_session = false;
    m_partner.Clear();
    mbedtls_platform_zeroize(&m_seat_session, sizeof(m_seat_session));
    m_signed_claims.clear();
    ForgetMatchTicket();
  }

  // A matched direct connect from Find a match that never started: back into the same queue. The
  // matchmaker may have put this search back already (the other side's didnt-start), or this side
  // told it didnt-start and searches again once it closes the socket: then there is nothing to do.
  void Requeue()
  {
    if (!CanStartOnline())
      return;
    if (m_phase == Phase::Queue || m_phase == Phase::Asking)
      return;
    if (m_phase == Phase::Idle || m_ticket_request.empty())
      return FindMatch();
    EndRoom("searching again");
    CloseHeld();
    SearchAgain("the match never started");
  }

  void SwitchRoom(const std::shared_ptr<RoomSwitch>& request)
  {
    // Cancellation and the next switch may both be posted before this tick's Update.
    if (m_switch)
      UpdateSwitch();  // Its terminal failure still needs finder cleanup.
    m_switch = request;
    ParkErrand();  // The switch waits for every old connection to close.
    m_switch_deadline = request->deadline;
    m_switch_joining = false;
    ++m_generation;
    m_seat_wanted = false;
    ForgetSeat();
    mbedtls_platform_zeroize(&m_prepared_session, sizeof(m_prepared_session));
    SeatSettled();
    m_declared.clear();
    m_launch_only = false;
    m_hello_retry = 0;
    m_hello_tries = 0;
    m_links = false;
    m_equiv.clear();
    s_peer_left = false;
    s_room_final = 0;
  }

  void AdvanceRoomTimeForTests(Clock::duration elapsed)
  {
    if (m_switch)
      m_switch_deadline -= elapsed;
    m_room_age.AdvanceForTests(elapsed);
    if (!m_private_room.empty())
      m_ping.AdvanceForTests(elapsed);
    m_ticket_age.AdvanceForTests(elapsed);
    m_expired_wait.AdvanceForTests(elapsed);
    m_dropped.AdvanceForTests(elapsed);
    m_rejoin.AdvanceForTests(elapsed);
    m_set_age.AdvanceForTests(elapsed);
    m_start_leave.AdvanceForTests(elapsed);
    for (auto& errand : m_errands)
    {
      errand.age.AdvanceForTests(elapsed);
      errand.rejoin.AdvanceForTests(elapsed);
    }
    m_attempt_age.AdvanceForTests(elapsed);
    m_requested.AdvanceForTests(elapsed);
    m_settle.AdvanceForTests(elapsed);
    m_void_backoff.AdvanceForTests(elapsed);
  }

  // `farewell`: the app quits once this is done (YouGame::FlushLeave). Any report the CPU made is
  // marked by now (Reported, FIFO before this), so a leave still parked will never have one: it
  // goes now, after the reports, instead of dying with the process at REPORT_WAIT.
  void FlushLeave(const std::shared_ptr<std::promise<void>>& done, bool farewell)
  {
    m_flush_leave = done;
    m_flush_farewell = farewell;
    if (farewell)
      EndParting(true);
  }

  // The CPU reported the attempt it was handed: a receipt or a void. One already ended here
  // (RoomVoided, AttemptFailed) has no handoff any more and was counted then.
  void AttemptReported(const std::shared_ptr<std::atomic<bool>>& attempt, bool counted)
  {
    if (!m_pool || !m_handoff || m_handoff->reported != attempt)
      return;
    CountAttempt(counted);
    // A void the CPU met first (a peer left or voided, a desync, a timeout), before this finder
    // saw any of it: in a hosted room rooms settles it with its lobby, within ROOM_SETTLE.
    if (!counted && HostedRoom())
      Settle("the game voided the match");
  }

  // Leave and close a held room once its attempt's report is queued, or at its deadline.
  // `force`: now, as before a new room, shutdown or a lost app.
  void EndParting(bool force)
  {
    if (!m_parting ||
        (!force && !*m_parting->reported && Clock::now() < m_parting->deadline))
      return;
    const Parting parting = *std::exchange(m_parting, std::nullopt);
    if (!*parting.reported)
      WARN_LOG_FMT(ROLLBACK, "omc: YouGame: the room closes before this match's report");
    ygnet_send(m_net, parting.conn, parting.farewell);
    CloseSocket(parting.conn);
  }

  // The match's session connected: it is a match now, and never didnt-start.
  void Connected()
  {
    m_match_connected = true;
    CloseHeld();
  }

private:
  // SDK request ids distinguish retries inside a room. The generation also fences work already
  // posted by the previous room. A late directOpen still owns a link which must be closed.
  using Answer = void (Finder::*)(const yg_result*);
  long long RoomCall(const char* type, const std::string& body, Answer answer)
  {
    const auto id = yg_call(type, body.c_str(), 0, [](void* user, const yg_result* result) {
      auto* self = static_cast<Finder*>(user);
      auto call = self->m_calls.extract(result->id);
      if (call.empty())
        return;
      const auto [generation, callback] = call.mapped();
      if (generation == self->m_generation &&
          (!self->m_switch || self->m_switch->outcome == RoomSwitch::Outcome::Pending))
        return (self->*callback)(result);
      s_discarded_room_calls.fetch_add(1, std::memory_order_relaxed);
      if (result->ok && std::string_view(result->type) == "directOpen")
      {
        const double link = Get<double>(Parse(result->result_json), "link");
        if (link > 0 && link <= 65535 && static_cast<u16>(link) == link)
          self->CloseLink(static_cast<u16>(link), "old room");
      }
    }, this);
    if (id)
      m_calls.emplace(id, std::pair{m_generation, answer});
    return id;
  }

  std::shared_ptr<RoomSwitch> DiscardSwitch()
  {
    auto request = std::exchange(m_switch, {});
    ++m_generation;
    m_hello_retry = 0;
    Leave("room switch failed");
    m_declared.clear();
    m_launch_only = false;
    return request;
  }

  // Only local checks and numeric diagnostics belong here, never app errors or frame contents.
  void FailSwitch(std::string_view reason, std::string_view check)
  {
    WARN_LOG_FMT(ROLLBACK, "omc: room switch failed: {} ({})", reason, check);
    {
      std::lock_guard lock(s_failure_mutex);
      s_last_failure = check;
    }
    const auto request = DiscardSwitch();
    Orca::Online::FinishRoomSwitch(*request, reason);
  }

  std::string_view SwitchWait() const
  {
    if (!m_switch->ready)
      return "CPU not ready";
    if (!m_switch_joining)
      return "old room still draining";
    if (m_hello_retry)
      return "waiting for hello";
    if (m_seat_ask)
      return "waiting for seat";
    if (m_ask_id)
      return "waiting for ticket";
    return "waiting for welcome";
  }

  void UpdateSwitch()
  {
    if (m_switch->outcome == RoomSwitch::Outcome::Failed || Clock::now() >= m_switch_deadline)
    {
      // A silent broker can strand an open, a close event or a send acknowledgement. Only
      // reset the idle SDK here (outside dispatch), after a full drain deadline. Its next
      // hello uses fresh process-wide request ids. Never reopen on this failed switch.
      const bool stalled = !m_switch_joining && Clock::now() >= m_switch_deadline &&
                           (!m_conn_rooms.empty() || !FarewellsAnswered());
      if (m_switch->outcome == RoomSwitch::Outcome::Failed)
        DiscardSwitch();  // Online already reported the cancellation or platform timeout.
      else
        FailSwitch("timeout", stalled ? "old connections did not close" : SwitchWait());
      if (stalled)
        CreateNet();
      return;
    }
    if (m_switch_joining || !m_switch->ready)
      return;
    if (!m_switch->failure.empty())
      return FailSwitch(m_switch->failure, m_switch->failure_check);
    // netClose's answer acknowledges the command. Only the close event frees the SDK slot.
    // Also drain the previous receipt/void, cancellation and empty roster before the new hello.
    if (!m_conn_rooms.empty() || !m_receipts.empty() || !SendsDrained() || !FarewellsAnswered())
      return;
    // The desktop reuses the same directAttach handles for the process. EndRoom closed its
    // links. Keep the channel mapped or those handles would already be closed on reattach.
    m_switch_joining = true;
    m_hello_age.Start();
    m_hello_retry = ygnet_hello(m_net);
    if (m_hello_retry <= 0)
      FailSwitch("refused", fmt::format("could not send hello, status {}", m_hello_retry));
  }

  // Only the destination socket can get here. A ticket or a connection isn't a seat.
  bool ConfirmSwitch(const picojson::object& fields)
  {
    if (!m_switch)
      return true;
    const auto reject = [&](std::string_view reason, std::string_view check) {
      FailSwitch(reason, check);
      return false;
    };
    if (Clock::now() >= m_switch_deadline)
      return reject("timeout", "welcome after deadline");
    if (m_phase != Phase::Room)
      return reject("refused", "welcome outside room phase");
    const auto room = Get<picojson::object>(fields, "room");
    if (const auto why = ContentMismatch(room); !why.empty())
      return reject("unsupported", fmt::format("welcome {}", why));
    if (Text(room, "code") != m_switch->room.code)
      return reject("refused", "welcome room differs");
    const auto size = Get<double>(room, "size");
    const auto wanted = m_switch->room.declaration.k;
    if (room.contains("size") && size != wanted)
      return reject("refused", fmt::format("size {}, wanted {}", size, wanted));

    const auto players = Get<picojson::array>(fields, "players");
    const auto seated = [&](const std::string& id) {
      return !id.empty() && std::ranges::any_of(players, [&](const picojson::value& player) {
        return player.is<picojson::object>() && Text(player.get<picojson::object>(), "id") == id;
      });
    };
    if (!seated(Text(fields, "me")))
      return reject("refused", "me not in players");
    if (!seated(Text(fields, "host")))
      return reject("refused", "host not in players");
    if (!Orca::Online::FinishRoomSwitch(*m_switch, {}))
    {
      DiscardSwitch();  // A cancellation or platform timeout won the race with this welcome.
      return false;
    }
    {
      std::lock_guard lock(Common().mutex);
      Common().room = m_switch->room;
    }
    m_switch.reset();
    return true;
  }

  bool SendsDrained() const
  {
    if (m_terminal_report || m_parting || (m_mesh && !m_mesh->SendsDrained()) ||
        (m_channel && !m_channel->SendsDrained()))
      return false;
    // A netSend stays pending until the app answers, including while queued in the SDK writer.
    if (m_net)
    {
      for (int i = 0; i < m_net->nwait; ++i)
        if (m_net->wait[i].kind == YGNET__SEND && m_net->wait[i].conn != 0 &&
            (m_net->wait[i].conn == m_conn || IsErrand(m_net->wait[i].conn)))
          return false;
    }
    return true;
  }

  // Before the app quits: the app answered every netSend and netClose, on any connection (the
  // room's leave and close-1000 once Disconnect cleared m_conn, a held search's close), and no
  // close still waits for its connection's netOpen answer. An app that answered took them before
  // it saw the process end, so rooms hear the leave and a 1000 close, never a bare 1006.
  bool FarewellsAnswered() const
  {
    if (!m_net)
      return true;
    for (int i = 0; i < m_net->nwait; ++i)
    {
      if (m_net->wait[i].kind == YGNET__SEND || m_net->wait[i].kind == YGNET__CLOSE)
        return false;
    }
    return std::ranges::none_of(m_net->conn,
                                [](const auto& c) { return c.handle && c.want_close; });
  }

  // Out of the match's room and link; the search itself (its ticket request, its held socket) stays.
  void EndRoom(std::string_view why)
  {
    // Every exit after a verified go converges here, even a synchronous room-open
    // refusal, a failed ticket renewal or a cancel before the CPU has a match. An attempt this
    // seat already reported (a hosted room kept after its match) has nothing left to void.
    if (CommittedLive() && (!m_handoff || why != MATCH_OVER))
      VoidMesh(why);
    KeepSetReport();
    Common().watch.Left(why == MATCH_OVER);
    // A search left on purpose: its place isn't kept for a socket coming back. Both wires read `t`.
    const char* const farewell =
        m_phase != Phase::Queue ? "{\"t\":\"leave\"}" : "{\"t\":\"cancel\"}";
    // The CPU owns this attempt's void or receipt, and the app sends it on this room: also for an
    // attempt this seat already ended while it stayed in the room (m_unreported).
    // Leave and close only after it is queued, or at REPORT_WAIT (EndParting).
    std::shared_ptr<std::atomic<bool>> reported;
    const auto& owed = m_handoff ? m_handoff->reported : m_unreported;
    if (m_conn != 0 && owed && !*owed)
      reported = owed;
    else if (m_conn != 0 && why != SET_LINK_LOST && !m_start_leave_sent)
      ygnet_send(m_net, m_conn, farewell);
    EndMesh(why);
    CloseLink(why);
    EndRelay();
    if (reported)
    {
      EndParting(true);
      const auto wait = Clock::duration(s_report_wait.load(std::memory_order_relaxed));
      m_parting = Parting{std::exchange(m_conn, 0), farewell, std::move(reported),
                          Clock::now() + wait};
    }
    Disconnect();
    m_friend_room.clear();
    m_queue_room.clear();
    m_me.clear();
    m_peer.clear();
    m_player = -1;
    m_code.clear();
    m_my_link.clear();
    m_peer_link.clear();
    m_link_close.clear();
    m_room_ending = false;
    m_peer_gone = false;
    m_ready = false;
    m_match_connected = false;
    m_set.clear();
    m_cup.clear();
    m_set_retry = REJOIN_WAIT;
    ForgetSetTicket();
    m_room_label.clear();
    m_set_frame.clear();
    m_set_sent = m_set_decided = false;
    m_start_leave.Stop();
    m_start_leave_sent = false;
    m_dropped.Stop();
    m_rejoin.Stop();
    EndVoidStreak();
    m_unreported.reset();
    m_settle.Stop();
    m_settle_why.clear();
  }

  void CloseHeld()
  {
    m_proposal.clear();
    const int held = std::exchange(m_held, 0);
    if (held != 0)
      CloseSocket(held);
  }

  // Why the connection closed, for the player: the server's own message, else what became of the
  // room. A search has no room yet.
  std::string ClosedWords(int code, const char* reason) const
  {
    if (!m_conn_error.empty())
      return m_conn_error;
    const char* const line = m_phase == Phase::Queue ? nullptr : QueueRules::RoomClosedLine(code);
    return line ? std::string(line) : Words(reason ? reason : "", {});
  }

  // A queue match that never started, ended here before the game had it: searches again, with the
  // reason on the panel. A friend's room goes back to the menu.
  void FailMatch(std::string message, StartFail why = StartFail::Other)
  {
    const char* const reason = why == StartFail::RoomClosed ? "room_closed" : nullptr;
    if (m_queue_room.empty())
      return Fail(std::move(message), reason);
    NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: {}", message);
    TellMatchFailed(message, reason);
    // This side's link settled NO before the library's direct close, or the other copy is dead (it
    // never came to the room, or the room closed first): didnt-start goes from here.
    if (why == StartFail::Other && m_my_link == NO)
      why = StartFail::LinkFailed;
    if (m_held != 0 &&
        QueueRules::DidntStartFor(why, m_proposal, m_go_age.Ms(), m_match_connected))
    {
      if (TellDidntStart(QueueRules::PathName(why), SearchingLine()))
        return;
    }
    else if (!m_proposal.empty())
    {
      NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: no didnt-start (link {}, held {}, {} ms after go)",
                     m_my_link.empty() ? "none" : m_my_link, m_held != 0 ? 1 : 0, m_go_age.Ms());
    }
    EndRoom("the match never started");
    CloseHeld();
    Tell({News::Kind::Status, SearchingLine()});
    SearchAgain("the match never started");
  }

  // Why the direct link between the two copies didn't form, in matchFailed's words, or null when it
  // did (or wasn't asked yet): link_no (this side has none), peer_no (the other side said it has
  // none), peer_silent (this side answered, the other never did). The same answer decides the
  // panel's words ("Couldn't connect..." rather than "Your opponent left") and, in .36m, the relay.
  const char* NoLinkReason() const
  {
    if (m_my_link == NO)
      return "link_no";
    if (m_peer_link == NO)
      return "peer_no";
    if (!m_my_link.empty() && m_peer_link.empty())
      return "peer_silent";
    return nullptr;
  }
  static constexpr const char* CONNECT_FAILED = "Couldn't connect to your opponent.";

  // Tells the app a match didn't start, and why (yg_call "matchFailed"), so a game's page can say
  // so in its own words. Fire and forget. Reasons: link_no (this side has no direct link),
  // peer_no (the other side has none, or its copy couldn't start), peer_silent (it never said),
  // room_closed, signin, other.
  void TellMatchFailed(std::string_view text, const char* reason)
  {
    if (Common().hosted)
      return;  // The overlay sees the cancellation. matchFailed is outside the online gate.
    if (!reason)
      reason = NoLinkReason();
    if (!reason)
      reason = "other";
    // Under 200 bytes, not cutting a UTF-8 character.
    std::size_t len = std::min<std::size_t>(text.size(), 199);
    while (len > 0 && len < text.size() && (static_cast<unsigned char>(text[len]) & 0xC0) == 0x80)
      --len;
    picojson::object request;
    request["room"] = picojson::value(m_queue_room.empty() ? m_friend_room : m_queue_room);
    request["queued"] = picojson::value(!m_queue_room.empty());
    request["reason"] = Value(reason);
    request["text"] = picojson::value(std::string(text.substr(0, len)));
    if (!m_link_close.empty())
      request["link"] = picojson::value(m_link_close);
    NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: matchFailed {}{}{}", reason,
                   m_link_close.empty() ? "" : ", link ", m_link_close);
    yg_call("matchFailed", Write(std::move(request)).c_str(), 0, nullptr, nullptr);
  }

  // The library's link for the match never came up, or went quiet, before the match connected: tell
  // the matchmaker didnt-start on the socket held since go. It puts the other player back in the
  // queue with their waiting time and closes this socket; this side then searches afresh.
  void LinkFailed(std::string_view code)
  {
    if (m_held == 0 || m_queue_room.empty() ||
        !QueueRules::MaySendDidntStart(m_proposal, m_go_age.Ms(), m_match_connected))
    {
      return;
    }
    TellDidntStart(fmt::format("the direct link closed ({})", code), SearchingLine());
  }

  // A search that goes back to searching by itself, before its match started, shows nothing new: the
  // panel keeps its searching line, as Brawl Online's does (the project, 12-11). Why is in the log and
  // in matchFailed.
  std::string SearchingLine() const
  {
    return m_status.empty() ? std::string("Looking for an opponent...") : m_status;
  }

  // Sends didnt-start on the held socket, then waits for the matchmaker to close it and searches
  // afresh. `path` says which path sent it.
  bool TellDidntStart(std::string_view path, std::string status)
  {
    const std::string text = QueueRules::DidntStart(m_proposal);
    if (ygnet_send(m_net, m_held, text.c_str()) != 0)
    {
      WARN_LOG_FMT(ROLLBACK, "omc: YouGame: didnt-start not sent ({})", path);
      return false;
    }
    NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: didnt-start sent by {}, {} ms after go", path,
                   m_go_age.Ms());
    EndRoom("didnt-start sent");
    m_phase = Phase::Asking;
    m_requeueing = true;
    m_requeue_age.Start();
    Tell({News::Kind::Status, std::move(status)});
    return true;
  }

  // The socket held since go. The matchmaker says only that the match is off: the other side's link
  // failed, and this search is back in the queue on this same socket, its waiting time kept.
  void HandleHeld(const picojson::object& frame)
  {
    const std::string kind(QueueRules::Kind(Text(frame, "t"), Text(frame, "type")));
    if (kind != "cancelled" || Text(frame, "reason") != "didnt-start")
      return;
    NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: the other player's match didn't start: searching on");
    const bool told = std::exchange(m_requeueing, false);
    const int held = std::exchange(m_held, 0);
    m_proposal.clear();
    EndRoom("the other player's match didn't start");
    m_conn = held;
    m_phase = Phase::Queue;
    m_ping.Start();
    AskSeat();
    if (!told)
      Tell({News::Kind::Status, SearchingLine()});
  }

  // The search's socket dropped: the same ticket opens it again, so it keeps its waiting time and
  // hears a go it missed. A fresh search only once that has failed for REDIAL.
  void Redial()
  {
    if (!m_search_drop.Running())
      m_search_drop.Start();
    if (m_search_drop.Past(REDIAL))
    {
      m_search_drop.Stop();
      return SearchAgain("the search's connection didn't come back");
    }
    m_redial.Start();
  }

  enum class Phase
  {
    Idle,
    Asking,   // waiting for a ticket
    Queue,    // waiting for an opponent
    Room,     // in the match's room, waiting for the opponent or the join code
    Matched,  // both copies have the code; the room stays, so YouGame knows who plays whom
  };

  // Publish transitions from the actual finder, including automatic returns to the queue.
  // The match signal takes over once play starts. A friend join ends any public search.
  enum class Search
  {
    Idle,
    Searching,
    Matched,
  };
  Search m_reported = Search::Idle;

  Search CurrentSearch() const
  {
    // The empty Direct room and its replacement are one uninterrupted wait.
    if (WaitingForDirect())
      return Search::Searching;
    if (!m_queue_room.empty())
      return Search::Matched;
    if (m_find_after_hello ||
        (m_friend_room.empty() && (m_phase == Phase::Asking || m_phase == Phase::Queue)))
      return Search::Searching;
    return Search::Idle;
  }

  void ReportSearch()
  {
    const Search next = CurrentSearch();
    if (next == m_reported)
      return;
    const Search previous = std::exchange(m_reported, next);
    if (next == Search::Searching)
      Orca::Status::Event("searching");
    else if (next == Search::Matched)
      Orca::Status::Event("matched");
    else if (previous == Search::Searching || !Common().played)
      Orca::Status::Menu("cancel");
    Common().played = false;
  }

  void EndNoteWait()
  {
    if (!m_set.empty())
    {
      std::lock_guard lock(Common().mutex);
      Common().set_note.result_us = 0;
      Common().waiting_for_void.Stop();
    }
  }

  void CreateNet()
  {
    EndNoteWait();
    m_hello_retry = 0;
    m_declared.clear();
    m_launch_only = false;
    m_parting.reset();  // Its connection ends with the app's.
    ygnet_destroy(m_net);
    m_conn = 0;
    omc_rr_socket(m_rr, 0);
    m_conn_rooms.clear();
    m_closing.clear();
    for (auto& errand : m_errands)
      errand.conn = 0;

    ygnet_config config{};
    config.user = this;
    config.write = [](void* user, const char* line, size_t len) {
      // ygnet_open writes synchronously. This SDK's generic open options omit the
      // matchmaker's proposal opt-in, so add it only to a queue netOpen.
      if (!static_cast<Finder*>(user)->m_accept_open)
        return yg_write_line(line, len);
      auto request = Parse(std::string_view(line, len).substr(3));
      if (Text(request, "type") != "netOpen")
        return -1;
      request["accept"] = picojson::value(true);
      const std::string open = "yg " + Write(std::move(request));
      return yg_write_line(open.data(), open.size());
    };
    config.next_id = [](void*) { return yg_next_id(); };
    config.on_open = [](void* user, int conn) {
      auto* const self = static_cast<Finder*>(user);
      // Every one, to see whether a room is opened twice.
      const auto opened = self->m_conn_rooms.find(conn);
      NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: net open conn {} {}{}", conn,
                     opened != self->m_conn_rooms.end() ? opened->second : "?",
                     conn == self->m_conn ? "" : " (not the current one)");
      if (self->IsErrand(conn))
        self->m_errands.front().ping.Start();
      if (conn != self->m_conn)
        return;
      self->m_ping.Start();
      self->m_dropped.Stop();
      if (self->m_phase == Phase::Queue)
        self->m_search_drop.Stop();
    };
    config.on_message = [](void* user, int conn, const char* data, size_t len) {
      auto* const self = static_cast<Finder*>(user);
      // Test only (ORCA_TEST_FRAMELOG): a relayed packet's relay_recv line, timed as ygnet hands
      // it over.
      if (Orca::FrameLog::On() && conn != 0 && conn == self->m_conn)
        Orca::FrameLog::NoteRelay(false, {data, len});
      if (PeerWait::On() && conn != 0 && conn == self->m_conn &&
          Orca::FrameLog::IsRelayFrame({data, len}))
        PeerWait::NoteRelay("relay_recv", {data, len}, false);
      // The room relay sees every room frame first. Its own (a relayed packet, the other copy's
      // "relay") stop here, unparsed: a relayed match sends dozens a second.
      int relay = OMC_RR_HOST;
      if (conn != 0 && conn == self->m_conn && self->m_pool &&
          (self->m_phase == Phase::Room || self->m_phase == Phase::Matched))
      {
        self->MeshFrame({data, len});
        return;
      }
      if (conn != 0 && conn == self->m_conn)
      {
        relay = omc_rr_frame(self->m_rr, data, len);
        if (relay == OMC_RR_TAKEN && std::string_view(data, len).find(R"("k":"relay")") ==
                                         std::string_view::npos)
        {
          return;
        }
      }
      const RoomFrame message({data, len});
      const auto& frame = message.Value().get<picojson::object>();
      // Who sent what kind, on which connection; never the value.
      if (Text(frame, "t") == "msg")
      {
        const auto d = Get<picojson::object>(frame, "d");
        const std::string k = d.contains("k") ? Text(d, "k") : Text(d, "kind");
        NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: msg from {} k={} (conn {})", Text(frame, "from"), k,
                       conn);
      }
      if (relay == OMC_RR_TAKEN)
      {
        if (!self->m_peer.empty() && Text(frame, "from") == self->m_peer)
          NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: peer said relay");
        return;
      }
      if (relay == OMC_RR_PEER_LEFT)
        self->RelayPeerLeft();
      if (conn == self->m_conn)
        self->HandleFrame(message.Value(), {data, len});
      else if (conn != 0 && conn == self->m_held)
        self->HandleHeld(frame);
      else if (self->IsErrand(conn))
        self->ErrandFrame(message.Value());
    };
    config.on_error = [](void* user, int conn, const char* code, const char* message) {
      auto* const self = static_cast<Finder*>(user);
      if (conn == self->m_conn)
      {
        if (self->m_phase == Phase::Queue && self->m_search.mode == OnlineMode::Teams &&
            code && std::string_view(code) == "unsupported_version")
        {
          self->m_refused = code;
          return self->Fail(UPDATE_GAME);
        }
        if (self->m_phase == Phase::Queue && code && OutOfDate(code))
        {
          self->m_refused = code;
          return self->Fail(OutOfDateLine());
        }
        self->m_conn_error = Words(code, message);
        if (self->m_phase == Phase::Matched && !self->m_set_ticket.empty())
          self->m_set_refused = QueueRules::SetRoomRefused(code, message);
      }
      else if (self->IsErrand(conn))
        self->m_errands.front().refused = QueueRules::SetRoomRefused(code, message);
    };
    config.on_close = [](void* user, int conn, int code, const char* reason) {
      auto* const self = static_cast<Finder*>(user);
      self->m_conn_rooms.erase(conn);
      self->m_closing.erase(conn);
      if (self->m_parting && conn == self->m_parting->conn)
        self->m_parting.reset();
      if (conn != 0 && conn == self->m_held)
      {
        self->m_held = 0;
        self->m_proposal.clear();
        // The matchmaker heard didnt-start and closed this search: a fresh one.
        if (std::exchange(self->m_requeueing, false))
          self->SearchAgain("didnt-start was heard");
        return;
      }
      if (self->IsErrand(conn))
        return self->ErrandClosed(code);
      if (conn != self->m_conn)
        return;
      self->EndNoteWait();
      self->m_conn = 0;
      self->m_set_sent = false;
      self->m_requested.Stop();
      omc_rr_socket(self->m_rr, 0);
      if (std::exchange(self->m_direct_retry, false) && code == 4409 &&
          self->WaitingForDirect())
      {
        self->EndRoom("direct retry");
        self->m_phase = Phase::Asking;
        self->m_expired_wait.Start();
        return;
      }
      if (self->m_switch && !self->m_pool)
        return self->FailSwitch("refused", fmt::format("socket closed, code {}", code));
      if (self->m_pool && self->m_phase != Phase::Queue)
      {
        if (self->CanRejoinPrivateRoom() && !RoomFinalWords(code))
          return self->Rejoin();
        return self->FailMesh(fmt::format("room: the socket closed ({})", code));
      }
      // A room socket alone cannot end a set. The direct game and a stored report
      // outlive any number of room reconnects, up to SET_WAIT_MS or the server's refusal.
      if (self->m_phase == Phase::Matched && !self->m_set.empty())
      {
        if (self->m_start_leave_sent)
          return;  // This socket already left. Never rejoin to repeat the leave.
        if (!self->m_set_ticket.empty())
        {
          if (code == 1006 && self->m_set_refused)
            return self->LoseSetRoom();
          // With the organizer the room is needed again only for a report still owed.
          if (!self->m_set_decided || !self->m_set_frame.empty())
            self->Rejoin();
        }
        return;
      }
      // The room ended for good (lobby closed, host gone, removed): the game ends a match it has now
      // with the room's words, rather than rejoining a room that won't take it back.
      if (self->m_phase == Phase::Matched && RoomFinalWords(code) &&
          (self->m_given.lock() || omc_rr_relaying(self->m_rr)))
      {
        NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: the room closed for good ({})", code);
        s_room_final.store(code, std::memory_order_relaxed);
        self->Leave(fmt::format("the room closed for good ({})", code));
      }
      // The match itself runs without the room, but a link outlives it only for a while.
      else if (self->m_phase == Phase::Matched && (self->m_link || omc_rr_relaying(self->m_rr)))
        self->Rejoin();
      else if (self->m_phase == Phase::Matched)
        self->Leave("the room closed during the match, with no link");
      // The search carries on with the same ticket, unless the first connection hardly lasted.
      else if (self->m_phase == Phase::Queue && code == 1006 &&
               (self->m_search_drop.Running() || self->m_ticket_age.Past(SEARCH_KEPT)))
        self->Redial();
      // The match's room is gone before the match started.
      else if (self->m_phase == Phase::Room)
        self->FailMatch(self->ClosedWords(code, reason), StartFail::RoomClosed);
      else
        self->Fail(self->ClosedWords(code, reason), "room_closed");
    };
    m_net = ygnet_create(&config);
  }

  bool WaitingForDirect() const
  {
    return m_search.mode == OnlineMode::Direct && !m_search.code.empty() &&
           m_phase == Phase::Room && m_player < 0 && m_peer.empty() && !m_ready &&
           !m_match_connected && !m_private_room.empty() && m_friend_room == m_private_room;
  }

  void SearchAgain(std::string_view why)
  {
    if (!CanStartOnline())
      return;
    NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: searching again ({})", why);
    ForgetMatchTicket();
    m_search_drop.Stop();
    m_redial.Stop();
    m_phase = Phase::Asking;
    Ask("mpTicket", m_ticket_request);
  }

  static void SendCaps()
  {
    constexpr std::string_view caps = KitCaps::Finder;
    yg_write_line(caps.data(), caps.size());
  }

  std::optional<std::string> HostedJoin()
  {
    if (RoomConfig().path == LivePath::DirectMesh)
      return {};
    const bool mesh = RoomConfig().path == LivePath::HostedMesh;
    // Leave the invite cancellable while the broker and the gameplay card warm up.
    if (mesh && (ygnet_status(m_net) != 1 ||
                 FingerprintFuture().wait_for(0s) != std::future_status::ready))
      return {};
    return Orca::Online::TakePoolJoinRequest(mesh);
  }

  void HandleHello(std::string_view json)
  {
    if (m_switch)
      return;  // Only the reply naming this switch's hello may seed its broker.
    ygnet_hello_result(m_net, json.data(), json.size());
    m_hello_age.Start();
    const picojson::object hello = Parse(json);
    ReadLinks(hello);
    // The player came in through a friend's invite: that join wins over a search asked for first.
    const auto join = Common().hosted ? HostedJoin() : std::optional{Text(hello, "room")};
    const bool find = std::exchange(m_find_after_hello, false) && (!join || join->empty());
    if (join)
      JoinRoom(*join);
    if (find)
    {
      NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: hello answered after {} ms: the search starts",
                     m_find_wait.Ms());
      FindMatch(false);
    }
  }

  void PinDeclaration()
  {
    auto declared = DeclaredMesh();
    if (!declared || !declared->ValidHostedLaunch())
      return;
    // A hello may even precede playerSeat or the ticket reply. Compare all
    // independently known launch fields now. The seat and ticket callbacks
    // also check the frozen request when they arrive.
    auto launch = m_pool->launch;
    const auto& branch = declared->launch.at("orca_branch");
    launch["orca_branch"] = branch;
    if (launch != declared->launch)
      return;
    const auto ticket = Parse(m_ticket);
    if (ticket.contains("orca_branch") && ticket.at("orca_branch") != branch)
      return FailMesh("declaration: the ticket names another branch");
    m_ticket_request["orca_branch"] = branch;
    if (m_seat && !declared->MatchesLaunch(m_ticket_request, *m_seat))
      return FailMesh("declaration: this seat's ticket doesn't match the declared launch");
    m_pool = std::move(declared);
    if (!m_welcome.empty())
    {
      if (std::string why; !ObserveDoubles(picojson::value(m_welcome), &why))
        return FailMesh(why);
      CheckReady(m_welcome, true);
    }
    if (auto pending = std::exchange(m_pending_offer, {}))
    {
      if (CommitLate())
        return FailMesh("offer: no commit within 60 s of the early offer");
      PrivateFrame(picojson::value(std::move(*pending)));
    }
  }

  void ReadLinks(const picojson::object& hello)
  {
    m_ticket_caps = TicketCapabilities::Read(hello);
    const auto broker = Get<picojson::object>(hello, "netBroker");
    // Cache hello for future searches. Only the first matching declaration
    // can complete a generic launch already in progress.
    m_declared.clear();
    m_launch_only = false;
    if (ygnet_status(m_net) == 1 && Get<double>(broker, "version") == 1 &&
        RoomConfig().pool.starts_with("omc-1:"))
    {
      m_declared = Get<picojson::object>(hello, "omc1");
      m_launch_only = RoomConfig().path == LivePath::HostedMesh && !hello.contains("omc1");
      if (m_pool && m_pool->authority.issuer.empty() && hello.contains("omc1"))
        PinDeclaration();
    }
    const auto direct = broker.find("direct");
    // The app's own advertisement, hosted or not. An app advertises direct only where its helper
    // grants directAttach/Open/Close and pushes the "direct" events: for a hosted copy, through the
    // embedded gate on Orca's stdio bridge, which older apps never offer, so their hosted copies
    // take the OMC room relay as before. An app that advertised it and still refuses the attach
    // costs one call: the link settles NO and the match takes the relay.
    m_links = direct != broker.end() && direct->second.is<picojson::object>();
    if (Common().hosted)
      NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: hosted direct links {}", m_links ? "on" : "off");
    const auto app = hello.find("app");
    m_without_app = !Common().hosted && app != hello.end() && app->second == picojson::value(false);
    m_signed_in = Get<bool>(hello, "signedIn");
    ReadPools(hello);
    RoomCodes::ResetOwnCode();  // maybe another player now
    ReadName(hello);
  }

  // The modes the app lets a ticket through for, each with its pool: "omcPools":
  // [{"id": the ticket's mode, "pool", "players"}]. An older app has none, and takes UNRANKED only.
  void ReadPools(const picojson::object& hello)
  {
    std::map<std::string, std::string> pools;
    for (const auto& entry : Get<picojson::array>(hello, "omcPools"))
    {
      if (!entry.is<picojson::object>())
        continue;
      const auto& fields = entry.get<picojson::object>();
      const std::string id = Text(fields, "id"), pool = Text(fields, "pool");
      if (id == "cup" && (Get<double>(hello, "omcCup") != 1. || pool != "omc-0:pplus-cup" ||
                          Get<double>(fields, "players") != 2.))
        continue;
      if (!id.empty() && ValidPool(pool))
        pools.emplace(id, pool);
    }
    // Older cards have no list. An explicit empty or malformed list enables nothing.
    u32 menu_modes = 0;
    if (!hello.contains("omcMenuModes"))
      menu_modes = 1u << static_cast<u32>(OnlineMode::Unranked);
    for (const auto& item : Get<picojson::array>(hello, "omcMenuModes"))
    {
      if (!item.is<std::string>() || item.get<std::string>().empty())
        continue;
      for (const auto& row : ONLINE_MODES)
        if (item.get<std::string>() == MenuEntry(row.mode))
          menu_modes |= 1u << static_cast<u32>(row.mode);
    }
    // {issuerName, keyId, issuer}, looked up by the app itself.
    const auto issuer = Get<picojson::object>(hello, "omcIssuer");
    std::lock_guard lock(Common().mutex);
    // Only the first eligible hello carries a prefill. Do not lose it on reconnect.
    if (pools.contains("cup") && hello.contains("omcCupCode"))
      Common().cup_code = RoomCodes::CupCode(Text(hello, "omcCupCode"));
    Common().menu_modes = menu_modes;
    Common().app_pools = std::move(pools);
    Common().app_issuer = issuer.empty() ? picojson::value() : picojson::value(issuer);
    Common().app_issuer_ok =
        MeshPool::Queue(Common().app_issuer, PoolFor(OnlineMode::Teams, "omc-0:pplus")).has_value();
  }

  // A copy the app started has its name in $OMC_PLAYER_NAME. One started on its own has only the
  // hello's, from the app when it is running, else from this copy's own sign-in.
  void ReadName(const picojson::object& hello)
  {
    std::string name = Text(Get<picojson::object>(hello, "player"), "name");
    std::lock_guard lock(Common().mutex);
    Common().player_name = std::move(name);
  }

  void HandlePush(std::string_view type, const char* json)
  {
    // What the library says about a link: {"event": "close", "link": N, "code": "unreachable"}.
    if (type == "direct")
    {
      const picojson::object push = Parse(json ? json : "");
      const double link = Get<double>(push, "link");
      const std::string event = Text(push, "event");
      if (m_pool)
      {
        if (event == "close" && m_mesh)
        {
          for (uint8_t i = 0; i < OMC_MAX_PEERS; ++i)
          {
            auto& edge = m_edges[i];
            if (edge.link && edge.link->Id() == link)
            {
              m_mesh->Closed(i);
              edge.link.reset();
            }
          }
        }
        return;
      }
      NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: direct event {}, link {}, code {}", event, link,
                     Text(push, "code"));
      // Where the link went, or didn't: the remote endpoints tried and the local ones (ip:port
      // kind). Addresses go to the Dolphin log file only, never the console the app keeps, nor
      // receipts, results logs or telemetry; everywhere else gets the kinds alone.
      if (event == "up" || event == "close")
      {
        const auto said = [&](const char* key) {
          const std::string text = Text(push, key);
          return text.empty() ? std::string("not given") : text;
        };
        const std::string why = event == "up" ? said("path") : said("code");
        NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: link {} {} ({}): remote {}; local {}", link, event,
                       why, Kinds(said("endpoints")), Kinds(said("own")));
        if (auto* logs = Common::Log::LogManager::GetInstance())
        {
          logs->LogToFile(Common::Log::LogLevel::LNOTICE, Common::Log::LogType::ROLLBACK,
                          fmt::format("omc: YouGame: link {} {} ({}) endpoints: remote {}; local {}",
                                      link, event, why, said("endpoints"), said("own"))
                              .c_str());
        }
      }
      const auto given = m_given.lock();
      const bool ours = QueueRules::OurLink(
          link, m_link ? std::optional<u16>(m_link->Id()) : std::nullopt,
          given ? std::optional<u16>(given->Id()) : std::nullopt);
      const std::string code = Text(push, "code");
      // This side's link ending before it settled gets one relay-only retry first (CheckLink): no
      // didnt-start or giving up yet. The other copy's link ends with it ("peer_left" by the app's
      // bye), and a copy that really left is told by the room, or its retry finds no peer.
      const bool will_retry = event == "close" && m_link && link == m_link->Id() &&
                              m_phase == Phase::Room && m_my_link.empty() && !m_link_retried &&
                              code != "room_closed";
      if (will_retry)
        NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: link {} ended before it settled ({}): retrying", link,
                       code);
      // How this match's link last closed: the room relay's `why` (peer_silent, else no_direct), and
      // matchFailed's reason.
      if (ours && event == "close")
        m_link_close = code;
      // A pair that can relay settles a failed link through the room relay instead (StartMatch).
      if (ours && !will_retry && !omc_rr_can_relay(m_rr) &&
          QueueRules::LinkFailed(Text(push, "event"), code))
      {
        LinkFailed(code);
      }
      // The link closed (the other side's Cancel, its game closing) after "a match is ready" but
      // before the match connected: this side hears it now and searches again, rather than
      // waiting out CONNECT_BY. Our own close leaves Matched first, so it never lands here; nor
      // does a didnt-start LinkFailed just sent (it leaves Matched too).
      // In the room, before "a match is ready", only the other side's leaving does this here; a
      // link that never came up or went quiet is LinkFailed's (didnt-start).
      // A pair that can relay hears a peer that really left from the room's players instead: the
      // other copy's link also ends this way when it switches to the relay.
      const bool starting =
          m_phase == Phase::Matched ||
          (m_phase == Phase::Room && code == "peer_left" && !omc_rr_can_relay(m_rr));
      if (ours && event == "close" && starting && !will_retry && !m_queue_room.empty() &&
          !m_match_connected)
      {
        // Before "a match is ready", a peer_left after a link said no (or never said) is the other
        // copy giving up on a link that didn't form, not the player leaving.
        GiveUpStart(fmt::format("link closed before connect ({})", code),
                    code != "peer_left" ? "Couldn't start the match with your opponent." :
                    m_phase == Phase::Room && NoLinkReason() ?
                                          CONNECT_FAILED :
                                          "Your opponent left before the match started.");
      }
      // The other side left a match the game already has (connected, or a friend's room, which
      // never requeues): the game ends it now.
      else if (ours && event == "close" && code == "peer_left" && given &&
               m_phase == Phase::Matched && (m_match_connected || m_queue_room.empty()))
      {
        NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: the other player's link closed (peer_left)");
        PeerGone();
      }
      // The match's link closed with room_closed: a room ended for one of the two copies. When it
      // is this side's (rooms said roomClosed or ended, or our connection is gone), the lobby ended
      // for good, which a guest can hear here before (or instead of) its own connection's close
      // code: the game ends the match now with the lobby's words, as the connection's 4013 does.
      // When our room is open and said nothing, it was the other copy's room connection: its
      // Stop game, quit or crash (its app closes its room and its bye says room_closed). That is
      // the other player leaving, as peer_left is ([reference]: the host read "The lobby was closed"
      // with its lobby still open). A dropped room's link waits out its grace, longer than the
      // match's own silence limit, so a match still running hears only a deliberate close.
      else if (ours && event == "close" && code == "room_closed" && given &&
               m_phase == Phase::Matched)
      {
        if (QueueRules::LinkRoomClosedIsLobby(m_room_ending, m_conn != 0))
        {
          NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: the match's link closed with its room ({})",
                         m_room_ending ? "the room said it ended" : "our room connection is gone");
          s_room_final.store(4013, std::memory_order_relaxed);
          Leave("the room closed for good (link room_closed)");
        }
        else
        {
          NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: the other player's link closed with their room "
                                   "(room_closed; ours is open): they left");
          PeerGone();
        }
      }
    }
    if ((type == "signedIn" || type == "signedOut") && m_signed_in != (type == "signedIn"))
      ForgetSeat();
    if (type == "signedIn" || type == "signedOut")
      m_signed_in = type == "signedIn";
    // After a sign-in the library asks hello again and then says netReady: the new player's name is in
    // it. Until then, and signed out, nobody's.
    if (type == "signedIn" || type == "signedOut")
      ReadName({});
    else if (type == "netReady" && !m_switch)
    {
      const std::string_view hello = yg_hello_json();
      ygnet_hello_result(m_net, hello.data(), hello.size());
      ReadLinks(Parse(hello));
    }
    // Online play may be there now: ask about it again.
    if (type == "signedIn" || type == "netReady")
      m_hello_tries = 0;
    // The player accepted a friend's invite while the game runs.
    if (type == "join" && !Common().hosted)
      JoinRoom(Text(Parse(json), "room"));
    // The sign-in page is done with.
    else if (type == "signedIn" || type == "signInFailed" || type == "signInExpired")
      HandleSignIn(type == "signedIn");
  }

  // Without the app: on YouGame's page in the player's browser. The search carries on afterwards.
  void SignIn()
  {
    m_signing_in = true;
    Tell({News::Kind::Status, "Sign in to YouGame in your browser..."});
    Ask("signIn", {});
  }

  void HandleSignIn(bool signed_in)
  {
    if (!std::exchange(m_signing_in, false))
      return;
    if (!signed_in)
      return Fail("Couldn't sign in. Try again.", "signin");
    Tell({News::Kind::Status, m_status});
    Ask("mpTicket", m_ticket_request);
  }

  void HandleLine(std::string_view line)
  {
    // ygnet_dispatch may change the line in place.
    std::string copy(line);
    const Common::ScopeGuard wipe([&] { mbedtls_platform_zeroize(copy.data(), copy.size()); });
    ygnet_dispatch(m_net, copy.data(), copy.size());
    if (m_hello_retry > 0)
    {
      line.remove_prefix(std::min(line.find('{'), line.size()));
      const RoomFrame message(line);
      const auto& reply = message.Value().get<picojson::object>();
      if (Get<double>(reply, "re") == m_hello_retry)
      {
        m_hello_retry = 0;
        ReadLinks(Get<picojson::object>(reply, "result"));
        if (m_switch)
        {
          if (m_switch->outcome != RoomSwitch::Outcome::Pending)
            return;  // UpdateSwitch drains this cancelled request outside dispatch.
          if (!Get<bool>(reply, "ok"))
            return FailSwitch("refused", "hello refused");
          if (ygnet_status(m_net) != 1)
            return FailSwitch("refused", fmt::format("broker status {}", ygnet_status(m_net)));
          // Use the same playerSeat and mpTicket requests as a launch invite. No page push.
          m_quiet_status = true;
          JoinRoom(RoomConfig().code);
          m_quiet_status = false;
          return;
        }
        if (m_pool && !m_welcome.empty() && m_pool->authority.issuer.empty())
          FailMesh("declaration: the refreshed hello has no OMC1 authority");
      }
    }
  }

  // The app's controllers, into Orca's controller cache: Omc::ReadLocalPad and the menus read them
  // before the adapter and Dolphin's own mapping. libyg's reading thread (TakeLineNow).
  void HandlePads(std::string_view line)
  {
    std::optional<Orca::UX::Snapshot> pads = Orca::UX::ParsePadsLine(line);
    if (!m_pads_said.exchange(true, std::memory_order_relaxed))
    {
      NOTICE_LOG_FMT(ROLLBACK, "omc: the app's controllers: {}",
                     pads ? fmt::format("{} on its first line", pads->pads.size()) :
                            std::string("a line that doesn't read"));
    }
    if (pads)
    {
      m_pads.store(true, std::memory_order_relaxed);
      m_pad_order.Arrange(&*pads);
    }
    Orca::UX::AcceptAppPads(std::move(pads));
  }

  void Update(bool connected)
  {
    if (m_connected && !connected)
    {
      // Its controllers went with it: back to the adapter and Dolphin's own mapping.
      if (m_pads.exchange(false, std::memory_order_relaxed))
      {
        Orca::UX::Snapshot none;
        none.session = "yg-pads";
        none.held = true;
        Orca::UX::AcceptAppPads(std::move(none));
      }
      // The app closed: its connections are gone. A new one says hello again.
      CreateNet();
      m_links = false;
      m_without_app = false;
      ReadName({});
      m_link = nullptr;
      m_channel = nullptr;
      if (m_handoff && !*m_handoff->reported)
        FailMesh("YouGame closed during the match");  // The CPU needs terminal news.
      else if (m_phase == Phase::Matched && !m_handoff)
        Leave("YouGame closed during the match");
      else if (m_phase != Phase::Idle)
        Fail("YouGame closed.");  // Also a room kept after its reported match: no void.
    }
    if (!connected)
      m_hello_tries = 0;
    m_connected = connected;
    for (auto& [handle, last_try] : m_closing)
    {
      // A refused netClose restores UP/OPENING. An accepted one stays CLOSING through
      // its acknowledgement, until on_close actually releases the handle.
      const auto* socket = ygnet__by_handle(m_net, handle);
      if (socket && socket->state != YGNET__CLOSING && last_try.Past(250ms))
        CloseSocket(handle);
    }
    PumpErrand();
    if (m_switch)
      UpdateSwitch();
    if (const auto action = TeamRoom::TakeAction())
    {
      if (action->leave)
        return Leave("left the private room");
      // A vote held so long that the seat runs out: a fresh seat first, then this offer again.
      if (action->vote && m_attempt && !m_admission && m_seat &&
          Signing::FirstExpiry(*m_seat) < Unix() + VOTE_SEAT_LEFT)
      {
        m_signed_claims.erase(m_attempt->claim);  // never sent
        m_pending_offer = {{"t", Value("omc1-offer")},
                           {"revision", picojson::value(double(m_attempt->revision))},
                           {"claim", picojson::value(m_attempt->claim)},
                           {"offer", picojson::value(m_attempt->encoded)}};
        m_attempt.reset();
        m_attempt_age.Start();
        RefreshSeat();
      }
      // Without its socket the room offers again once this seat is back, and the vote goes then.
      else if (m_conn && SendRelayFrame(action->frame))
        return FailMesh("room: could not send the command");
      else if (!m_conn && !action->vote)
        TeamRoom::Refused("busy");
    }
    // The overlay and app invites share the same cancellable join slot.
    if (Common().hosted && ygnet_status(m_net) == 1)
    {
      if (const auto join = HostedJoin())
        JoinRoom(*join);
    }
    // No hello in time (or the app went): now the search tells the player to open the app.
    if (m_find_after_hello && ((!connected && !Common().hosted) || m_find_wait.Past(HELLO_WAIT)))
    {
      NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: no hello after {} ms: the search gives up",
                     m_find_wait.Ms());
      FindMatch(false);
    }
    CheckNewerVersion();
    if (m_wait_for_card && CardReady())
    {
      m_wait_for_card = false;
      StartSearchTicket();
    }
    // The Unranked seat didn't come in time: search now, accepting without proof.
    if (m_connect_after_seat && m_seat_proof_wait.Running() &&
        m_seat_proof_wait.Past(SEAT_PROOF_WAIT))
    {
      NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: no seat after {} ms: searching without the accept's "
                     "proof", m_seat_proof_wait.Ms());
      m_connect_after_seat = false;
      m_seat_proof_wait.Stop();
      if (m_phase == Phase::Queue)
        Connect({});
    }
    Common().can_sign_out = connected && m_without_app && m_signed_in;

    // The app can answer hello before it knows this copy, so online play is asked about again.
    if (!m_switch && connected && ygnet_status(m_net) == YGNET_ENOBROKER && m_hello_tries < HELLO_TRIES &&
        m_hello_age.Past(HELLO))
    {
      ++m_hello_tries;
      m_hello_age.Start();
      m_hello_retry = ygnet_hello(m_net);
    }
    // A search pings every QUEUE_PING the whole time, a proposal pending included; a room every PING.
    const bool searching = m_phase == Phase::Queue;
    if (m_conn != 0 && m_ping.Running() && m_ping.Past(searching ? QUEUE_PING : PING))
    {
      m_ping.Start();
      ygnet_send(m_net, m_conn,
                 searching ? QueueRules::Ping(m_ticket_age.Ms()).c_str() : "{\"t\":\"ping\",\"at\":0}");
    }
    if (m_held != 0 && m_held_ping.Past(QUEUE_PING))
    {
      m_held_ping.Start();
      ygnet_send(m_net, m_held, QueueRules::Ping(m_go_age.Ms()).c_str());
    }
    // The matchmaker closes a held socket itself once its grace is over.
    if (m_held != 0 && m_go_age.Past(GO_GRACE + 10s))
      CloseHeld();
    if (m_requeueing && m_requeue_age.Past(DIDNT_START_CLOSE))
    {
      m_requeueing = false;
      CloseHeld();
      SearchAgain("didnt-start had no answer");
    }
    if (m_expired_wait.Running() && m_expired_wait.Past(REJOIN_WAIT))
    {
      m_expired_wait.Stop();
      if (m_phase == Phase::Asking && !m_ask_id)
      {
        if (m_search.mode == OnlineMode::Direct)
        {
          // TakePrivateRoom rewrote the old request to its long room ID. Start
          // from the typed code again, including a new session and seat proof.
          m_quiet_status = true;
          SearchIn(m_search);
          m_quiet_status = false;
        }
        else
          SearchAgain("search expired");
      }
    }
    // A stalled game must not keep the room open. App quit never waits on this timer.
    if (m_start_leave.Running() && m_start_leave.Past(FAILED_START_WAIT))
      return Leave("failed start timed out");
    if (!m_set_ticket.empty() && m_set_age.Ms() >= QueueRules::SET_WAIT_MS)
      LoseSetRoom();
    if (m_redial.Running() && m_redial.Past(REJOIN_WAIT))
    {
      m_redial.Stop();
      if (m_phase == Phase::Queue && m_conn == 0)
        Connect({});
    }
    if (m_rejoin.Running() && m_rejoin.Past(m_set.empty() ? REJOIN_WAIT : m_set_retry))
    {
      m_rejoin.Stop();
      if ((m_phase == Phase::Matched || CanRejoinPrivateRoom()) && m_conn == 0 && m_ask_id == 0)
      {
        // A new search ticket has no seat in this set. After the final answer there is
        // nothing to reopen, even if the socket closes before the CPU leaves.
        if (Info(m_search.mode).wins_needed <= 1)
          Ask("mpTicket", m_ticket_request);
        else if (!m_set_ticket.empty())
        {
          m_set_retry = std::min(m_set_retry * 2, 10000ms);
          Connect(m_queue_room);
        }
      }
    }
    if (m_friend_wait.Running() && m_friend_wait.Past(FRIEND_WAIT))
    {
      m_friend_wait.Stop();
      if (m_phase == Phase::Asking && m_ask_id == 0)
        Ask("mpTicket", m_ticket_request);
    }
    if (m_pool)
    {
      if (VoidLimitReached())
        return LeaveAfterVoids();
      // A failed attempt rooms never settled: no seat waits on it forever.
      if (m_settle.Running() && m_settle.Past(ROOM_SETTLE))
      {
        return FailMesh(fmt::format("{} (no lobby from the room within {} s)", m_settle_why,
                                    std::chrono::seconds(ROOM_SETTLE).count()));
      }
      // The wait after voids in a row is over: a full idle lobby gets this seat's offer now.
      if (m_void_backoff.Running() && m_void_backoff.Past(VOID_BACKOFF))
      {
        m_void_backoff.Stop();
        RequestOffer();
      }
      if (m_mesh)
        CheckMesh();
      else if (m_requested.Running() && m_requested.Past(OFFER_RETRY))
        RequestOffer();
      else if (m_phase == Phase::Room &&
               (m_friend_room.empty() ? m_room_age.Past(OPPONENT) :
                                        (m_attempt_age.Running() && CommitLate())))
        FailMesh(m_friend_room.empty() ? "queue: no opponents in time" :
                                         "offer: no commit within 60 s of the offer");
      return;
    }
    CheckLink();
    if (m_phase == Phase::Matched && !m_queue_room.empty() && !m_match_connected &&
        m_matched_age.Past(CONNECT_BY))
      GiveUpStart("start timeout", "Couldn't start the match with your opponent.");
    if (m_phase == Phase::Room && !m_ready && !m_queue_room.empty() && m_room_age.Past(OPPONENT))
      FailMatch("Your opponent didn't arrive. Try again.", StartFail::NoOpponent);
  }

  // Without the app nothing else tells a player who isn't signed in that this copy is old.
  void CheckNewerVersion()
  {
    if (m_newer_said || m_phase == Phase::Idle || m_phase == Phase::Matched)
      return;
    if (!m_newer_asked.valid())
    {
      if (m_without_app && (!s_injected_host || s_by_file_for_tests))
      {
        const auto [site, slug] = Listing();
        m_newer_asked = AskNewerVersion(site, slug);
      }
      return;
    }
    if (m_newer_asked.wait_for(0s) != std::future_status::ready || !m_newer_asked.get())
      return;
    m_newer_said = true;
    Tell({News::Kind::NewVersion, OutOfDateLine()});
  }

  // `room`: a friend's room this search joins, named from the start so a search that fails before
  // its ticket (no app, no broker) still says which room failed.
  bool Begin(const char* status, const std::string& room = {})
  {
    Leave("a new search");
    m_returning = std::exchange(m_return_next, false);
    m_returned.Stop();
    m_equiv.clear();
    m_friend_room = room;
    m_not_ready = 0;
    if (!yg_connected() || ygnet_status(m_net) == 0)
    {
      Fail(Common().hosted ? "Online play didn't start. Try again." :
                             "Open the YouGame app, then try again.");
      return false;
    }
    // No broker for this copy (YGNET_ENOBROKER): still ask for the ticket, so the player hears when the copy is out
    // of date instead of a dead end.
    // A ticket that comes back anyway is not played: there is nothing to connect it through (HandleAnswer).
    m_no_broker = ygnet_status(m_net) == YGNET_ENOBROKER;
    if (ygnet_status(m_net) != 1 && !m_no_broker)
    {
      m_refused = APP_NOT_READY;
      Fail(NO_BROKER);
      return false;
    }
    m_phase = Phase::Asking;
    m_status = status;
    if (!m_quiet_status)
      Tell({News::Kind::Status, m_status});
    return true;
  }

  // The match's other player went (peer_left, their room_closed, the relay's players frame).
  void PeerGone()
  {
    m_peer_gone = true;
    s_peer_left.store(true, std::memory_order_relaxed);
  }

  // An app invite or queued Find can arrive outside the in-game mode picker.
  // Begin would replace the report's room before the next welcome can resend it.
  bool SetReportOutstanding() const { return !m_set_ticket.empty() && !m_set_frame.empty(); }

  void JoinRoom(const std::string& room)
  {
    if (SetReportOutstanding() || !CanStartOnline())
      return;
    if (RoomConfig().path == LivePath::HostedMesh && RoomConfig().code.empty())
      return Fail("Hosted 2v2 requires ORCA_ROOM from the page reservation.");
    // YouGame may name the same room twice. Once the other player has gone, the same lobby's join (a
    // friend invited into it, with a fresh token) is a new match there.
    if (room.empty() || (room == m_friend_room && !m_peer_gone))
      return;
    // The game is still ending that match (its last second on screen): the join waits for its
    // Leave(MATCH_OVER), which would otherwise end the new search too.
    if (room == m_friend_room)
    {
      NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: the lobby's next join, after the match ends here");
      m_lobby_join = room;
      return;
    }
    // The room this copy's own Direct or Room search opened keeps its mode on another try.
    const bool own = room == m_private_room;
    // Four players' ticket is bound by the short code: the same room is searched for again.
    if (own && FourInARoom(m_search.mode))
      return SearchIn({m_search.mode, m_private_code});
    if (!Begin("Waiting for your friend...", room))
      return;
    if (!own)
    {
      m_search = {};
      TeamRoom::Begin(m_search);
    }
    StartSearchTicket();
  }

  void StartRoomTicket()
  {
    m_ticket_request["room"] = picojson::value(m_friend_room);
    if (m_pool)
    {
      // Mint and refresh both name the delegated local player. Obtain the
      // delegation before the first mint and keep the same session on retries.
      AskSeat();
      if (!m_seat_ask)
        FailMesh("seat: playerSeat could not be asked");
      return;
    }
    Ask("mpTicket", m_ticket_request);
  }

  void Ask(const char* type, const picojson::object& request)
  {
    if (!CanStartOnline())
      return;
    const auto body = std::string_view(type) == "mpTicket" ?
                          WriteTicket(request, m_search.mode, m_ticket_caps) : Write(request);
    m_ask_id = RoomCall(type, body, &Finder::HandleAnswer);
    if (m_ask_id == 0 && m_phase == Phase::Matched)
      Rejoin();
    else if (m_ask_id == 0 && m_switch)
      FailSwitch("refused", "could not send ticket request");
    else if (m_ask_id == 0)
      Fail(Words("notAvailable", {}));
  }

  void HandleAnswer(const yg_result* result)
  {
    if (result->id != m_ask_id)
      return;
    m_ask_id = 0;

    // These refusals are final even on renewal. Never poll a connect code
    // again or reconnect with the old ticket after a version refusal.
    if (!result->ok && std::string_view(result->type) == "mpTicket")
    {
      const std::string_view code = result->code;
      // A match being played goes on: only the next ticket for its room was refused.
      if (OutOfDate(code) && m_phase != Phase::Matched)
      {
        m_refused = code;
        return Fail(OutOfDateLine());
      }
      const char* fallback = nullptr;
      if (code == "missing_fingerprint")
        fallback = "Couldn't check your game files. Try again.";
      else if (code == "unsupported_version")
        fallback = UPDATE_GAME;
      else if (code == "build_mismatch")
        fallback = m_search.mode == OnlineMode::Cup ?
                       "Your game files are different. Both players need the same version." :
                       "Your game version differs from the host's.";
      if (fallback)
      {
        m_refused = code;
        return Fail(result->error && result->error[0] ? result->error : fallback);
      }
    }

    // A long wait in the queue, or a match whose connection dropped, asked for a fresh ticket: a
    // refusal keeps the first one.
    const bool renewed = !m_queue_room.empty() || m_phase == Phase::Matched;
    if (!renewed && Info(m_search.mode).code != ModeCode::None && FriendNotThere(result))
    {
      // Only Direct can wait for a reciprocal request. A room needs a real room ticket.
      if (m_search.mode != OnlineMode::Direct)
        return Fail(NotHere(m_search.mode));
      if (!std::exchange(m_friend_wait_said, true))
        Tell({News::Kind::Status, "Waiting for your friend..."});
      m_friend_wait.Start();
      return;
    }
    if (!result->ok && !renewed)
    {
      // Find was pressed again while the sign-in page opens: the search carries on after it.
      if (m_signing_in && std::string_view(result->code) == "busy")
        return;
      if (m_without_app && !m_signing_in && std::string_view(result->code) == "signedOut")
        return SignIn();
      if (m_switch)
        return FailSwitch("refused", "ticket request refused");
      if (result->code == APP_NOT_READY)
      {
        if (++m_not_ready < NOT_READY_TRIES)
        {
          m_friend_wait.Start();
          return;
        }
        m_refused = APP_NOT_READY;
        return Fail(NO_BROKER);
      }
      m_refused = result->code;
      // Only a typed join may change mode. Never turn a host, Direct, a page invite or a
      // renewal by long code into another search. The destination gets the same short code.
      if ((m_refused == "room_mode" || m_refused.starts_with("room_mode.")) &&
          std::string_view(result->type) == "mpTicket" && Info(m_search.mode).code == ModeCode::Room &&
          !m_search.code.empty() && RoomCodes::RoomCode(m_search.code) == m_search.code &&
          Text(m_ticket_request, "room") == m_search.code)
      {
        if (m_room_redirected || m_search.mode == OnlineMode::LocalTeams)
          return Fail("This room isn't available right now.");
        OnlineMode mode;
        if (m_refused == "room_mode.2v2")
          mode = OnlineMode::PrivateTeams;
        else if (m_refused == "room_mode.ffa")
          mode = OnlineMode::RoomFreeForAll;
        else if (m_refused == "room_mode.unranked")
          mode = OnlineMode::Room;
        else
          return Fail("This room is for another mode.");
        if (!ModeReady(mode))
          return Fail("Not ready yet");
        m_refused.clear();
        return SearchIn({mode, m_search.code}, true);
      }
      if (m_refused == "search_unavailable")
        return Fail(NotHere(m_search.mode));
      if (const auto words = MeetingWords(m_search, result->code); !words.empty())
        return Fail(std::string(words));
      return Fail(Words(result->code, result->error));
    }
    // The site lets this copy play and names a newer one.
    const bool newer = result->ok && std::string_view(result->type) == "mpTicket" &&
                       !Text(Parse(result->result_json), "updateAvailable").empty();
    if (m_no_broker && !renewed && std::string_view(result->type) != "signIn")
    {
      // The app gives an old copy no way online and doesn't say why. The ticket does.
      m_refused = newer ? std::string_view("update_required") : APP_NOT_READY;
      return Fail(newer ? OutOfDateLine() : NO_BROKER);
    }
    if (std::string_view(result->type) == "signIn")
    {
      // No browser opened: the player can enter the code on any device.
      const auto code = Get<picojson::object>(Parse(result->result_json), "code");
      if (!code.empty())
        Tell({News::Kind::Status, fmt::format("Open {} and enter the code {}", Text(code, "verify_url"),
                                              Text(code, "user_code"))});
      return;
    }
    // A bridge that dropped create_room or room may return a perfectly valid
    // public ticket. Reject it before storing it or opening any socket. Invites
    // use the Unranked ticket mode. Renewals must repeat the bound long room.
    if (result->ok)
    {
      const auto answer = Parse(result->result_json);
      const bool bound = !m_friend_room.empty();
      const bool room_request = bound || m_ticket_request.contains("create_room") ||
                                m_ticket_request.contains("room");
      if (room_request && !m_switch && (!m_pool || FourInARoom(m_search.mode)) &&
          (bound ? Text(answer, "room") != m_friend_room :
                   !Meets(ModeCode::Room, m_ticket_request, answer)))
        return Fail("The room couldn't be opened. Update the YouGame app and try again.",
                    "room_closed");
      // Reserved mesh launches and room switches check their complete declaration below.
      if (!room_request && (!renewed || m_search.mode == OnlineMode::Cup) &&
          m_search.mode != OnlineMode::Unranked &&
          !Meets(Info(m_search.mode).code, m_ticket_request, answer))
        return Fail(NotHere(m_search.mode));
    }
    if (result->ok)
    {
      if (!m_pair_id.empty() && Text(Parse(result->result_json), "pair") != m_pair_id)
        return Fail("Could not search as a team. Try again.");
      m_ticket = result->result_json;
      m_ticket_age.Start();
      if (newer && m_phase != Phase::Matched && !std::exchange(m_newer_said, true))
        Tell({News::Kind::NewVersion, OutOfDateLine()});
      if (!renewed && m_search.mode == OnlineMode::Cup)
      {
        const auto cup = Get<picojson::object>(Parse(m_ticket), "cup");
        const auto opponent = Text(cup, "opponent");
        News waiting{News::Kind::Status, opponent.empty() ? "Waiting for your opponent..." :
                                                          "Waiting for " + opponent};
        waiting.mode = OnlineMode::Cup;
        Tell(std::move(waiting));
      }
      if (FourInARoom(m_search.mode) && !BindTeamRoom())
        return Fail(m_search.mode == OnlineMode::LocalTeams ?
                        "This room needs two players here. Update the YouGame app and try again." :
                        "Not ready yet");
      if (!renewed && (!m_pool || m_pool->menu_room))
        TakePrivateRoom();
    }
    if (m_switch)
    {
      const auto ticket = Parse(m_ticket);
      if (Text(ticket, "room") != m_switch->room.code)
        return FailSwitch("refused", "ticket room differs");
      if (const auto why = ContentMismatch(ticket); !why.empty())
        return FailSwitch("unsupported", fmt::format("ticket {}", why));
    }
    if (m_pool && !m_friend_room.empty())
    {
      const auto ticket = Parse(m_ticket);
      if (!result->ok)
        return FailMesh(fmt::format("ticket: the app refused it ({})", result->code));
      if (!m_seat)
        return FailMesh("ticket: no seat");
      if (Text(ticket, "room") != m_friend_room)
        return FailMesh("ticket: names another room");
      if (!m_pool->MatchesLaunch(m_ticket_request, *m_seat))
        return FailMesh("ticket: this seat doesn't match the launch");
      // The desktop can echo the launch on mint or renewal. Never replace
      // the accepted declaration or accept a conflicting echo.
      for (const auto& [key, value] : m_ticket_request)
        if (ticket.contains(key) && ticket.at(key) != value)
          return FailMesh(fmt::format("ticket: the app's echo changes the launch's {}", key));
      m_seat_before_ticket = false;
      // An owner may wait indefinitely for friends. Only an offer starts the clock.
      if (m_phase == Phase::Asking)
        m_phase = Phase::Room;
      return Connect({});
    }
    if (renewed)
      return Connect(m_queue_room);
    if (m_pool)
    {
      // Finish obtaining every local delegation before opening the socket. A
      // welcome must never race the seat reply or fall through to guest play.
      const auto ticket = Parse(m_ticket);
      if (!Text(ticket, "room").empty())
        return FailMesh("ticket: a queue ticket names a room");
      if (std::exchange(m_seat_before_ticket, false))
      {
        m_phase = Phase::Queue;
        m_room_age.Start();
        return Connect({});
      }
      AskSeat();
      if (!m_seat_ask)
        FailMesh("seat: playerSeat could not be asked");
      return;
    }
    if (!std::exchange(m_seat_before_ticket, false))
      AskSeat();
    // A friend's ticket opens its own room; any other opens the queue first.
    m_phase = Text(Parse(result->result_json), "room").empty() ? Phase::Queue : Phase::Room;
    // The queue's accepts prove this seat (AcceptIdentity), so its socket opens once the seat is
    // in: at its answer, or after SEAT_PROOF_WAIT without it (Update).
    if (m_phase == Phase::Queue && m_seat_ask)
    {
      m_connect_after_seat = true;
      m_seat_proof_wait.Start();
      return;
    }
    Connect({});
  }

  // YouGame's 202 "waiting": the friend hasn't asked for this code yet. No error for the player.
  static bool FriendNotThere(const yg_result* result)
  {
    if (!result->ok)
      return result->code && std::string_view(result->code) == "waiting";
    const auto answer = Parse(result->result_json);
    return Text(answer, "code") == "waiting" && Text(answer, "ticket").empty();
  }

  // The app's own declaration for a 2v2 room, checked against this build before any socket opens. On
  // a renewal it must be the same room and launch.
  bool BindTeamRoom()
  {
    if (m_pool && m_pool->BindRoom(picojson::value(Parse(m_ticket)), m_ticket_request,
                                   EnvVar("YOUGAME_GAME"), Orca::Mod::EngineVersion(),
                                   Common::GetScmRevGitStr()))
    {
      return true;
    }
    WARN_LOG_FMT(ROLLBACK, "omc: YouGame: the private room's declaration isn't this build's");
    return false;
  }

  // A renewal is display data only. Never re-enter the lobby or change a seat on this frame.
  void RenewRoomCode(const picojson::object& fields)
  {
    const auto code = Text(fields, "room_code");
    if (code.empty())
      return;
    const u64 until = QueueRules::ServerTimeMs(Get<double>(fields, "until"));
    std::lock_guard lock(Common().mutex);
    if (Common().room_code == code && until > Common().room_until)
      Common().room_until = until;
  }

  // The private room a Direct or Room ticket opened: from here on it is a friend's room like an
  // invite's, asked for again by its long code. The short one is for the player.
  void TakePrivateRoom()
  {
    if (Info(m_search.mode).code == ModeCode::None)
      return;
    const auto ticket = Parse(m_ticket);
    const std::string room = Text(ticket, "room");
    if (room.empty())
      return;
    m_friend_room = m_private_room = room;
    m_ticket_request.erase("direct");
    m_ticket_request.erase("create_room");
    m_ticket_request["room"] = picojson::value(room);
    if (const std::string code = Text(ticket, "room_code"); !code.empty())
    {
      m_private_code = code;
      std::lock_guard lock(Common().mutex);
      if (Common().room_code != code)
      {
        Common().room_until = 0;
        // Test copies only: whoever reads a player's log must not be able to join them.
        const auto test = EnvVar("ORCA_TEST_COMMANDS");
        if (test == "1" || test == "room_code")
          NOTICE_LOG_FMT(ROLLBACK, "omc: test switch: this room's code is {}", code);
      }
      Common().room_code = code;
      Common().room_until = std::max(Common().room_until,
                                     QueueRules::ServerTimeMs(Get<double>(ticket, "until")));
    }
  }

  // A fresh session key for the next ticket: the ticket names it (omc_session), the seat is asked
  // for it and the receipt is signed with it. Null: none could be made.
  const omc_key* NewSession()
  {
    m_ticket_session = omc_key_new(&m_seat_session) == 0;
    return m_ticket_session ? &m_seat_session : nullptr;
  }

  // So the match's result can be signed: by the session key the pending ticket named (its match, or
  // a requeue on the same held ticket), else by a fresh one. No answer, or a refusal, only means that
  // it isn't.
  void AskSeat()
  {
    m_seat = nullptr;
    if (!m_ticket_session && omc_key_new(&m_seat_session) != 0)
      return;
    CallSeat();
  }

  // A hosted seat whose delegation has under VOTE_SEAT_LEFT left, with an offer held: the same
  // session asks again. The ticket names that session and player, so both stay; the current seat
  // stays until the reply, which replays the held offer.
  void RefreshSeat()
  {
    if (std::exchange(m_seat_refresh, true))
      return;
    if (!m_ticket_session)
      return FailMesh("seat: no ticket session to refresh the delegation for");
    NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: OMC1 seat's delegation ends {:+} s from now: asking "
                   "for it again before voting",
                   static_cast<s64>(Signing::FirstExpiry(*m_seat) - Unix()));
    CallSeat();
    if (!m_seat_ask)
      FailMesh("seat: playerSeat could not be asked");
  }

  // Only the account seat comes from the app, even when two people share this computer.
  int AppSeats() const
  {
    return m_search.mode == OnlineMode::LocalTeams ? 1 : m_pool->local_players;
  }

  void CallSeat()
  {
    auto request = SeatRequest(m_seat_session, Common().hosted);
    if (m_pool)
    {
      auto fields = Parse(request);
      fields["localPlayers"] = picojson::value(double(AppSeats()));
      request = Write(std::move(fields));
    }
    m_seat_ask = RoomCall("playerSeat", request, &Finder::HandleSeat);
  }

  void HandleSeat(const yg_result* result)
  {
    if (result->id != m_seat_ask)
      return;
    m_seat_ask = 0;
    if (m_pool)
    {
      m_seat = result->ok ? Signing::FromPlayerSeats(result->result_json, m_seat_session,
                                                     AppSeats()) : nullptr;
      if (m_seat && m_search.mode == OnlineMode::LocalTeams)
      {
        m_seat = m_partner.Join(*m_seat, OMC_BPP0_PROFILE, Unix());
        if (!m_seat)
          return FailMesh("seat: cannot add the local teammate");
      }
      if (!m_seat)
      {
        if (m_switch && !result->ok)
          return FailMesh("seat: playerSeat refused");
        return FailMesh(result->ok ? "seat: the app's seat is malformed" :
                                     fmt::format("seat: the app gave none ({})", result->code));
      }
      if (RoomOfFour())
      {
        const auto seat = Parse(result->result_json);
        const auto& delegated = m_seat->seats[0];
        const u64 now = Unix();
        if (Text(seat, "player") != Common::BytesToHexString(delegated.player) ||
            Text(seat, "delegation") != Common::BytesToHexString(delegated.delegation) ||
            Get<double>(seat, "notAfter") != double(delegated.not_after))
          return FailMesh("seat: player, delegation or notAfter is not canonical");
        if (omc_seat_check(&delegated, OMC_BPP0_PROFILE, m_seat->session.id, 0, 0))
          return FailMesh("seat: the delegation doesn't verify");
        if (omc_seat_check(&delegated, OMC_BPP0_PROFILE, m_seat->session.id, 0, now))
        {
          return FailMesh(fmt::format(
              "seat: the delegation ends {:+} s from this PC's clock, outside 0 to {} s",
              static_cast<s64>(delegated.not_after - now), OMC_DAY));
        }
        if (std::exchange(m_seat_refresh, false))
        {
          if (!m_pool->MatchesLaunch(m_ticket_request, *m_seat))
            return FailMesh("seat: the refreshed seat doesn't match the launch's ticket");
          // Asking again until it lasts would only loop: the app gave what it gives.
          if (Signing::FirstExpiry(*m_seat) < now + VOTE_SEAT_LEFT)
          {
            return FailMesh(fmt::format(
                "seat: the refreshed delegation ends {:+} s from this PC's clock, under the {} s "
                "a vote needs",
                static_cast<s64>(delegated.not_after - now), VOTE_SEAT_LEFT));
          }
          if (auto pending = std::exchange(m_pending_offer, {}))
          {
            if (CommitLate())
              return FailMesh("offer: no commit within 60 s of the held offer");
            PrivateFrame(picojson::value(std::move(*pending)));
          }
          return;
        }
      }
      if (m_phase == Phase::Asking)
      {
        if (std::exchange(m_ticket_after_seat, false))
        {
          m_seat_before_ticket = true;
          if (m_search.mode == OnlineMode::LocalTeams)
            m_ticket_request["omc_player_2"] =
                picojson::value(Common::BytesToHexString(m_seat->seats[1].player));
          m_ticket_request["omc_player"] =
              picojson::value(Common::BytesToHexString(m_seat->seats[0].player));
          return Ask("mpTicket", m_ticket_request);
        }
        if (!m_friend_room.empty())
        {
          m_ticket_request["omc_player"] =
              picojson::value(Common::BytesToHexString(m_seat->seats[0].player));
          if (!m_pool->MatchesLaunch(m_ticket_request, *m_seat))
            return FailMesh("seat: doesn't match the launch's ticket");
          Ask("mpTicket", m_ticket_request);
          return;
        }
        m_phase = Phase::Queue;
        m_room_age.Start();
        Connect({});
      }
      return;
    }
    m_seat = result->ok ? Signing::FromPlayerSeat(result->result_json, m_seat_session) : nullptr;
    if (!Common().by_app && m_seat && RecordingSeat(result->result_json))
    {
      std::lock_guard lock(Common().mutex);
      Common().recording_seat = m_seat;
    }
    if (!m_seat)
      WARN_LOG_FMT(ROLLBACK, "omc: YouGame: no seat for this match ({})", result->code);
    if (std::exchange(m_ticket_after_seat, false))
    {
      if (m_seat)
      {
        m_seat_before_ticket = true;
        m_ticket_request["omc_player"] =
            picojson::value(Common::BytesToHexString(m_seat->seats[0].player));
      }
      // A private 1v1 plays without one, as an invite's does; a set can't be counted without.
      else if (const bool old = !result->ok && OutOfDate(result->code);
               old || Info(m_search.mode).code == ModeCode::None)
      {
        if (old)
          m_refused = result->code;
        return Fail(Words(result->ok ? "" : result->code, result->ok ? "" : result->error));
      }
      return Ask("mpTicket", m_ticket_request);
    }
    if (std::exchange(m_connect_after_seat, false))
    {
      m_seat_proof_wait.Stop();
      if (m_phase == Phase::Queue)
        Connect({});
    }
  }

  // This seat's proof for a 1v1 queue accept: the OMC1 vote's identity (DoublesIdentity) for the
  // proposal and its mode, so rooms can sign the match's omc ticket. Null, with the reason logged,
  // when the seat, its session or the card fingerprint isn't there. Only Unranked may omit it.
  picojson::value AcceptIdentity(std::string_view proposal, std::string_view mode) const
  {
    std::string why = !m_seat ? "no seat" : !m_ticket_session ? "no ticket session" : "";
    picojson::value identity;
    if (why.empty())
    {
      identity = DoublesIdentity(*m_seat, proposal, Text(m_ticket_request, "omc_fingerprint"),
                                 Unix(), &why,
                                 mode.empty() ? Text(m_ticket_request, "mode") : std::string(mode));
    }
    if (!identity.is<picojson::object>())
      NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: couldn't prove this seat for the proposal ({})", why);
    return identity;
  }

  // Me() for this match: carrying the omc ticket rooms signed for the accepted proposal, when its
  // go brought one, so both receipts name it (libomc binds identical tickets).
  std::shared_ptr<const omc_identity> MatchMe() const
  {
    if (!m_seat || m_match_ticket.empty())
      return m_seat;
    auto with = Signing::WithTicket(*m_seat, m_match_ticket);
    return with ? with : m_seat;
  }

  // A new search, a cancel, a requeue, a start that failed or a leave: no proposal accepted and no
  // ticket to carry. Never a session file's in its place.
  void ForgetMatchTicket()
  {
    m_accepted.clear();
    m_match_ticket.clear();
    m_connect_after_seat = false;
    m_seat_proof_wait.Stop();
  }

  // Null: the match signs with this computer's guest key.
  std::shared_ptr<const omc_identity> Me() const { return m_seat; }

  void ForgetSetTicket()
  {
    mbedtls_platform_zeroize(m_set_ticket.data(), m_set_ticket.size());
    m_set_ticket.clear();
  }

  void LoseSetRoom()
  {
    // The peer connection still owns the game. Live consumes this on the
    // first menu frame after play, even if a report was already pending.
    ForgetSetTicket();
    m_set_frame.clear();
    m_rejoin.Stop();
    if (std::exchange(m_set_decided, false))
      return;  // The organizer's word stands.
    std::lock_guard lock(Common().mutex);
    Common().lost_set = Text(Parse(m_set), "id");
  }

  void Connect(const std::string& room)
  {
    if (!CanStartOnline())
      return;
    ygnet_open_opts opts{};
    opts.room = room.empty() ? nullptr : room.c_str();
    // The ticket sets the phase. A friend's ticket already names its /room, so it too
    // opens without a room override. Only /match asks for proposals.
    const bool queue = m_phase == Phase::Queue && room.empty();
    if (queue)
      m_opted_in = false;
    m_set_refused = false;
    m_conn_error.clear();
    m_ping.Stop();
    EndParting(true);
    m_accept_open = queue;
    const bool set_room = !room.empty() && Info(m_search.mode).wins_needed > 1;
    const int conn = ygnet_open(m_net, (set_room ? m_set_ticket : m_ticket).c_str(), &opts);
    m_accept_open = false;
    if (conn > 0)
    {
      m_conn = conn;
      // Keep the same anonymous room number across reconnects. Never log the join code.
      if (!queue && m_room_label.empty())
        m_room_label = fmt::format("room {}", ++m_room_number);
      m_conn_rooms[conn] = queue ? "queue" : m_room_label;
      return;
    }
    WARN_LOG_FMT(ROLLBACK, "omc: no connection through YouGame ({})", ygnet_strerror(conn));
    if (m_admission)
      FailMesh("room: the socket could not reopen after the commit");
    else if (m_phase == Phase::Matched)
      Rejoin();
    else if (m_switch)
      FailSwitch("refused", fmt::format("could not open socket, status {}", conn));
    else
      Fail(Words({}, {}));
  }

  void HandleFrame(const picojson::value& message, std::string_view raw)
  {
    const auto& frame = message.get<picojson::object>();
    // An opted-in search's frames name their kind in `type` (the open wire); a room's, and an old
    // server's search, in `t`.
    const std::string type(QueueRules::Kind(Text(frame, "t"), Text(frame, "type")));
    if (type == "room-code")
      return RenewRoomCode(frame);
    if (type == "live")
      return Common().watch.Hear(frame, raw.size());
    // Rooms says a room is ending for everyone (the host's Close lobby, a cup decided) before its
    // close code: a link closing with that room closes with the lobby.
    if (QueueRules::RoomEnding(type) && !std::exchange(m_room_ending, true))
      NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: the room says it is ending ({})", type);
    // Asked for accept=1, but on the open protocol only once its frames say so (an app without
    // it passes plain matched frames).
    if (m_phase == Phase::Queue && !m_opted_in &&
        QueueRules::OptedIn(Text(frame, "t"), Text(frame, "type")))
    {
      m_opted_in = true;
      NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: the search is on the open queue protocol");
    }
    if (m_phase == Phase::Queue && m_search.mode == OnlineMode::Teams &&
        Text(frame, "code") == "unsupported_version")
    {
      if (type == "notice")
      {
        m_version_notice = true;
        Tell({News::Kind::VersionNotice, UPDATE_GAME});
        return;
      }
      if (type == "search-error" || type == "error")
      {
        m_refused = "unsupported_version";
        return Fail(UPDATE_GAME);
      }
    }
    if (m_phase == Phase::Queue && type == "notice" && Text(frame, "code") == "other_version" &&
        (m_search.mode == OnlineMode::Unranked || m_search.mode == OnlineMode::Ranked))
    {
      const auto count = frame.find("others");
      if (count == frame.end() || !count->second.is<double>())
        return;
      const double n = count->second.get<double>();
      if (!(n >= 0 && n <= 4294967295.0) || static_cast<u32>(n) != n)
        return;
      m_version_notice = n > 0;
      Tell({News::Kind::VersionNotice, m_version_notice ?
          "Players are searching on another version. Check for updates." : ""});
      return;
    }
    if (m_phase == Phase::Queue && type == "proposal")
    {
      // At once, from this thread: unanswered for ACCEPT_MS ends the search.
      if (m_pool)
      {
        m_offer = Text(Get<picojson::object>(frame, "omc1"), "offer");
        if (m_offer.empty())
          return FailMesh("queue: the proposal has no OMC1 offer");
        if (m_pool->menu_queue && MeshPool::QueueMatchId(m_offer).empty())
          return FailMesh("queue: proposal offer has no valid matchId");
      }
      const std::string id = Text(frame, "id");
      // Ranked and menu 2v2 need a proof. Unranked can still accept without one.
      const bool menu_teams = m_pool && m_pool->menu_queue;
      const std::string mode = Text(frame, "mode");
      if (menu_teams && !mode.empty() && mode != m_pool->mode)
        return FailMesh("queue: the proposal is for another mode");
      const picojson::value identity =
          m_pool && !menu_teams ? picojson::value() :
                                  AcceptIdentity(id, menu_teams ? m_pool->mode : mode);
      const bool proven = identity.is<picojson::object>();
      if (menu_teams && !proven)
        return FailMesh("queue: this seat can't prove itself for the proposal");
      if (Info(m_search.mode).wins_needed > 1 && !proven)
        return Fail("Couldn't verify your player identity. Try again.");
      const std::string accept = QueueRules::Accept(id, proven ? identity.serialize() : "");
      if (!accept.empty())
        m_accepted = id;
      if (!accept.empty() && ygnet_send(m_net, m_conn, accept.c_str()) == 0)
      {
        NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: accepted the matchmaker's proposal{}",
                       proven ? ", with this seat's proof" : "");
      }
      return;
    }
    if (m_phase == Phase::Queue && type == "cancelled")
    {
      m_offer.clear();
      ForgetMatchTicket();
      if (!m_pair_id.empty())
        return Fail("Team search cancelled.");
      // A proposal fell through: the search carries on as it is.
      NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: a proposal fell through ({}), still searching",
                     Text(frame, "reason").empty() ? "no reason" : Text(frame, "reason"));
      return;
    }
    if (m_phase == Phase::Queue && (type == "matched" || type == "go"))
    {
      if (std::exchange(m_version_notice, false))
        Tell({News::Kind::VersionNotice, {}});
      m_queue_room = Text(frame, "room");
      if (m_pool)
      {
        if (type != "go")
          return FailMesh("queue: matched without a go");
        if (m_pool->menu_queue && !MeshPool::MatchesGo(message, m_accepted, m_offer))
          return FailMesh("queue: go proposal, matchId or slot differs from the accepted match");
        if (std::string why; !Admit(message.get("omc1"), &why))
          return FailMesh(why);
      }
      else if (frame.contains("omc1"))
        return Fail("This match requires a multiplayer pool.");
      m_equiv = EquivOf(frame);
      if (m_equiv.empty())
        NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: the go has no equiv group: equal fingerprints only");
      else
        NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: equiv group from the go ({} tags): {}",
                       std::count(m_equiv.begin(), m_equiv.end(), ',') + 1, m_equiv);
      m_player = m_admission ? m_admission->Lineup().LocalPeer() :
                               QueueRules::QueuePlayer(Get<double>(frame, "slot"));
      const auto& grant = message.get("ticket");
      const std::string_view ticket = grant.is<std::string>() ? grant.get<std::string>() :
                                                                std::string_view{};
      const std::string proposal = Text(frame, "proposal");
      // Rooms' signed omc ticket, read only from the go of the proposal this search accepted: the
      // match's seat carries it (MatchMe), across the room's renewal and the session's rematches.
      m_match_ticket.clear();
      m_set.clear();
      m_cup.clear();
      if (!m_pool && type == "go" && !proposal.empty() && proposal == m_accepted)
      {
        if (const auto set = Get<picojson::object>(frame, "set");
            Info(m_search.mode).wins_needed > 1 && SetId(Text(set, "id")) &&
            QueueRules::ServerTimeMs(Get<double>(set, "expires")))
        {
          m_set_age.Start();
          if (m_search.mode == OnlineMode::Cup)
          {
            const auto cup = Get<picojson::object>(frame, "cup");
            const auto expected = Get<picojson::object>(Parse(m_ticket), "cup");
            if (Text(cup, "match").empty() || Text(cup, "match") != Text(expected, "match") ||
                Get<double>(set, "bestOf") != Get<double>(expected, "bestOf") ||
                !cup.contains("games") || !cup.at("games").is<picojson::array>() ||
                Get<picojson::array>(cup, "names").size() != 2)
              return Fail("Couldn't confirm your tournament match. Check your code.");
            m_cup = Write(cup);
          }
          m_set = Write(set);
          std::lock_guard lock(Common().mutex);
          Common().set_results.clear();
          Common().set_note = {};
          Common().waiting_for_void.Stop();
          Common().lost_set.clear();
        }
        m_match_ticket = SignedTicket(frame);
        if (m_search.mode == OnlineMode::Cup && m_match_ticket.empty())
          return Fail("Couldn't confirm your tournament match. Try again.");
        if (!m_match_ticket.empty())
          NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: the go carries rooms' signed ticket ({} bytes)",
                         m_match_ticket.size());
      }
      if (Info(m_search.mode).wins_needed > 1)
      {
        if (m_set.empty() || ticket.empty() || m_queue_room.empty())
        {
          WARN_LOG_FMT(ROLLBACK, "omc: YouGame: missing set, room or room ticket: dropped");
          return Fail(NotHere(m_search.mode));
        }
        // Keep the search answer for the launch declaration. Only go.ticket authorizes
        // this room for the whole set, well beyond the search ticket's lifetime.
        m_set_ticket = ticket;
      }
      m_match_connected = false;
      // After go the matchmaker keeps the search's socket for didnt-start: so does this side.
      if (QueueRules::HoldAfter(m_opted_in, type, proposal))
      {
        CloseHeld();
        m_held = std::exchange(m_conn, 0);
        omc_rr_socket(m_rr, 0);
        m_proposal = proposal;
        m_go_age.Start();
        m_held_ping.Start();
      }
      else
      {
        Disconnect();
      }
      m_phase = Phase::Room;
      m_room_age.Start();
      Tell({News::Kind::Status, m_pool && m_pool->menu_queue ? "Connecting players..." :
                                                              "Opponent found. Starting the match..."});
      // Outside a set the broker substitutes the renewed ticket from "matched" as before.
      if (ticket.empty() && m_ticket_age.Past(TICKET_FRESH))
        return Ask("mpTicket", m_ticket_request);
      Connect(m_queue_room);
    }
    else if (type == "set-result")
    {
      HandleSetResult(message);
    }
    else if (type == "set-note" && m_search.mode == OnlineMode::Ranked && !m_set.empty())
    {
      std::lock_guard lock(Common().mutex);
      Common().set_note.Read(raw);
    }
    else if (type == "search-error")
    {
      if (m_switch)
        return FailSwitch("refused", "search error before welcome");
      if (WaitingForDirect() && Text(frame, "code") == "direct_retry")
      {
        m_direct_retry = true;  // Only this room's corresponding 4409 close can renew it.
        return;
      }
      // The following close (4004) belongs to the retired socket. Only this exact
      // error renews the search. A replacement that expires immediately is broken.
      if (m_phase == Phase::Queue && Text(frame, "code") == "search_expired" &&
          (!m_renewed_search || m_ticket_age.Ms() >= 60'000))
      {
        Disconnect();
        m_renewed_search = true;
        m_phase = Phase::Asking;
        m_offer.clear();
        ForgetMatchTicket();
        m_expired_wait.Start();
        return;
      }
      if (m_search.mode == OnlineMode::Cup || OutOfDate(Text(frame, "code")))
        m_refused = Text(frame, "code");
      Fail(Words(Text(frame, "code"), Text(frame, "message").empty() ? Text(frame, "error") :
                                                                      Text(frame, "message")));
    }
    else if (type == "msg")
    {
      if (!m_peer.empty() && Text(frame, "from") == m_peer)
        HandlePeer(Get<picojson::object>(frame, "d"));
    }
    else if (frame.contains("players") || (m_switch && type == "welcome"))
    {
      // welcome, then join, back, leave and away: all with the room's players as they are now.
      // Whether the room relays (its room.omc) the room relay read from the same frame.
      if (type == "welcome")
      {
        if (frame.contains("omc1"))
          return Fail("This match requires a multiplayer pool.");
        if (!ConfirmSwitch(frame))
          return;
        m_me = Text(frame, "me");
        m_room_ending = false;
        if (m_returning && !m_returned.Running())
          m_returned.Start();
        m_set_retry = REJOIN_WAIT;
        PushSet();
        ygnet_send(m_net, m_conn, FRIEND_WATCH_READY);
      }
      if (m_phase == Phase::Room || m_phase == Phase::Matched)
      {
        Common().watch.Seats(m_queue_room.empty() ? m_friend_room : m_queue_room,
                             FriendWatchPermission::OtherPlayer(frame, m_me));
      }
      HandlePlayers(frame);
    }
  }

  void HandlePlayers(const picojson::object& frame)
  {
    // A relayed match has no link to say the other player left: the room's players do, and the room
    // relay judged them already (RelayPeerLeft).
    if (m_phase == Phase::Matched && omc_rr_relaying(m_rr))
      return;
    if (m_phase != Phase::Room || m_me.empty())
      return;

    const std::string host = Text(frame, "host");
    std::string host_name;
    std::string peer;
    for (const picojson::value& player : Get<picojson::array>(frame, "players"))
    {
      const std::string id =
          player.is<picojson::object>() ? Text(player.get<picojson::object>(), "id") : "";
      if (!host.empty() && id == host)
        host_name = Text(player.get<picojson::object>(), "name");
      if (!id.empty() && id != m_me && peer.empty())
        peer = id;
    }
    // Show the room owner even on the first welcome, before anyone else has joined.
    if (m_search.mode == OnlineMode::Room && (!host.empty() || Text(frame, "t") == "welcome"))
    {
      if (host_name.size() > 160 || std::ranges::any_of(host_name, [](unsigned char c) {
            return c < 0x20 || c == 0x7f;
          }))
        host_name.clear();
      std::lock_guard lock(Common().mutex);
      Common().room_host_name = std::move(host_name);
    }
    if (peer == m_peer)
      return;
    m_peer = peer;
    if (peer.empty())
    {
      omc_rr_peer(m_rr, nullptr);
      // The other copy leaves the room when the link didn't form: that's a failed start, not a
      // leave.
      if (!m_queue_room.empty())
        FailMatch(NoLinkReason() ? CONNECT_FAILED : "Your opponent left.");
      return;
    }

    // The queue numbered its two players. In a friend's room the host is player 0.
    if (m_queue_room.empty())
      m_player = QueueRules::RoomPlayer(host, m_me, peer);
    // The new peer forgets the last one's "relay", and, in a room that relays, this copy says its
    // own. Before LINK: the room keeps one socket's frames in order, so the other copy knows this
    // before it hears whether this side's link works.
    omc_rr_peer(m_rr, peer.c_str());
    OpenLink();
    if (m_player == 1)
      SendToPeer(WANT);
    else if (m_code.empty())
      Tell({News::Kind::CodeNeeded});
    else
      SendToPeer(CODE, m_code);
  }

  void HandlePeer(const picojson::object& message)
  {
    const std::string kind = Text(message, "k"), text = Text(message, "v");
    NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: peer said {}", kind);
    if (kind == LINK)
    {
      m_peer_link = text;
      // The other copy has no link, and this pair has no room relay: no match can start, so a Find a
      // match search goes back to searching now rather than when this side's link gives up.
      if (text == NO && m_phase == Phase::Room && m_my_link.empty() && !m_queue_room.empty() &&
          !omc_rr_can_relay(m_rr))
      {
        LogLink();
        return FailMatch(CONNECT_FAILED, QueueRules::StartFail::LinkFailed);
      }
      StartMatch();
    }
    else if (m_player == 0)
    {
      if (kind == WANT && !m_code.empty())
        SendToPeer(CODE, m_code);
      else if (kind == GOT && !m_code.empty())
        Ready();
    }
    else if (kind == CODE && !text.empty())
    {
      m_code = text;
      SendToPeer(GOT);
      Ready();
    }
    else if (kind == FAILED && m_phase == Phase::Room)
    {
      Fail("Your opponent's copy couldn't start the match.", "peer_no");
    }
  }

  void Ready()
  {
    m_ready = true;
    StartMatch();
  }

  void StartMatch()
  {
    // The other side may send its message twice.
    if (m_phase != Phase::Room || !m_ready || m_my_link.empty() || m_peer_link.empty())
      return LogLink();
    // Both answers are in: log the settled pair (the earlier lines may show the peer's as none).
    LogLink();
    // The match never connects to an address the other copy sent.
    const bool direct = m_link && m_my_link == YES && m_peer_link == YES;
    // Both copies can carry it through the room, which relays: the room relay, only now that direct
    // failed. The other copy decides the same from the same two LINK answers.
    if (!direct && omc_rr_can_relay(m_rr))
      CloseLink("the room relay carries the match");
    // The carrier's log line and the room's {"t":"carrier"} report are the room relay's.
    omc_link relay{};
    const int path = omc_rr_start(m_rr, m_link && m_my_link == YES ? OMC_RR_YES : OMC_RR_NO,
                                  m_peer_link == YES ? OMC_RR_YES : OMC_RR_NO,
                                  m_link_close.empty() ? nullptr : m_link_close.c_str(), &relay);
    if (path < 0 || (path == 0 && !direct))
      return FailMatch("YouGame couldn't connect you to your opponent. Please try again.");
    if (path == 1)
      return StartRelay(relay);
    m_phase = Phase::Matched;
    m_matched_age.Start();
    m_given = m_link;
    s_peer_left.store(false, std::memory_order_relaxed);
    s_room_final.store(0, std::memory_order_relaxed);
    NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: a match is ready, as player {}", m_player);
    News news{News::Kind::Matched, m_code, m_player, YouGameLink::Give(m_link), MatchMe(),
              !m_queue_room.empty(), m_queue_room.empty() ? m_friend_room : m_queue_room, m_equiv};
    news.declaration = Archive::FromMpTicket(m_ticket);
    news.mode = m_search.mode;
    news.paired = !m_pair_id.empty();
    news.set = m_set;
    news.cup = m_cup;
    Tell(std::move(news));
  }

  // The direct link failed on one side or both: the match's packets go through the room, on the
  // room relay's link.
  void StartRelay(const omc_link& relay)
  {
    m_relay_failed_send = false;
    m_relay_totals_said = false;
    m_phase = Phase::Matched;
    m_matched_age.Start();
    s_peer_left.store(false, std::memory_order_relaxed);
    s_room_final.store(0, std::memory_order_relaxed);
    NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: a match is ready, as player {} (room relay)", m_player);
    YouGameLinkCalls calls;
    calls.ctx = relay.ctx;
    calls.send = relay.send;
    calls.read = relay.read;
    calls.done = relay.done;
    calls.room_relay = true;
    News news{News::Kind::Matched, m_code, m_player, calls, MatchMe(), !m_queue_room.empty(),
              m_queue_room.empty() ? m_friend_room : m_queue_room, m_equiv};
    news.declaration = Archive::FromMpTicket(m_ticket);
    news.mode = m_search.mode;
    news.paired = !m_pair_id.empty();
    news.set = m_set;
    news.cup = m_cup;
    Tell(std::move(news));
  }

  // The room relay (libomc's omc_rr_*): every call on this thread. Its host's ctx is this Finder,
  // which is never freed (TheFinder), so it outlives the relay and every link it hands out.
  bool CreateRelay()
  {
    omc_room_host host{};
    host.ctx = this;
    host.send_frame = [](void* ctx, const char* frame, size_t len) {
      return static_cast<Finder*>(ctx)->SendRelayFrame({frame, len});
    };
    // The match thread queued packets: they go out on this thread.
    host.wake = [](void* ctx) {
      auto* const self = static_cast<Finder*>(ctx);
      Post([self] { omc_rr_pump(self->m_rr); });
    };
    host.log = [](void* ctx, const char* line) {
      const std::string_view text(line);
      // Orca says these two itself, in its own words: with the socket's error (SendRelayFrame), and
      // with the totals, only once the match connected (RelayPeerLeft).
      if (text == "omc: YouGame: a relayed packet did not go out" ||
          text == "omc: YouGame: the other player left the relayed match")
      {
        return;
      }
      // The totals, when SendResult said them already.
      if (static_cast<Finder*>(ctx)->m_relay_totals_said &&
          text.starts_with("omc: match carrier room-relay: "))
      {
        return;
      }
      NOTICE_LOG_FMT(ROLLBACK, "{}", text);
    };
    m_rr = omc_rr_new(&host);
    if (!m_rr)
      WARN_LOG_FMT(ROLLBACK, "omc: YouGame's room relay did not start");
    return m_rr != nullptr;
  }

  // One frame from the room relay for the room socket. A relayed packet goes as libomc wrote it;
  // the rest ("relay", the carrier report) in Orca's own JSON, byte for byte as before.
  int SendRelayFrame(std::string_view frame)
  {
    if (m_conn == 0)
      return YGNET_ENOCONN;
    if (frame.starts_with(R"({"t":"omc",)"))
    {
      // Test only (ORCA_TEST_FRAMELOG): its relay_send line, timed as it goes to ygnet.
      if (Orca::FrameLog::On())
        Orca::FrameLog::NoteRelay(true, frame);
      if (PeerWait::On())
        PeerWait::NoteRelay("relay_pump", frame, false);
      const int error = ygnet_send_n(m_net, m_conn, frame.data(), frame.size());
      if (error != 0 && PeerWait::On())
        PeerWait::NoteRelay("relay_error", frame, false);
      if (error != 0 && !std::exchange(m_relay_failed_send, true))
      {
        WARN_LOG_FMT(ROLLBACK, "omc: YouGame: a relayed packet did not go out ({})",
                     ygnet_strerror(error));
      }
      return error;
    }
    picojson::object parsed = Parse(frame);
    const std::string text = parsed.empty() ? std::string(frame) : Write(std::move(parsed));
    const int error = ygnet_send(m_net, m_conn, text.c_str());
    if (error != 0)
      WARN_LOG_FMT(ROLLBACK, "omc: YouGame: a message did not go out ({})", ygnet_strerror(error));
    return error;
  }

  // The room relay read a players frame without the relayed match's other player.
  void RelayPeerLeft()
  {
    omc_rr_stats stats;
    if ((!m_match_connected && !m_queue_room.empty()) || omc_rr_stats_get(m_rr, &stats) != 0)
      return;
    NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: the other player left the relayed match ({})",
                   RelayTotals(stats));
    PeerGone();
  }

  // The match is over, or the room is: the relayed match's link stops, and its totals are one line
  // (omc_rr_end's, unless SendResult said them). Also forgets the peer and its "relay", for the
  // next room.
  void EndRelay()
  {
    omc_rr_end(m_rr);
    m_relay_totals_said = false;
  }

  // ---- the link ----

  void OpenLink()
  {
    ForceRelay();  // logs the test switch once, as the first link starts
    CloseLink("a new link");
    m_my_link.clear();
    m_peer_link.clear();
    m_link_close.clear();
    m_link_retried = false;
    m_link_age.Start();
    AttachLink();
  }

  // The link opened but didn't come up (no path the app found, or it went before the match): open
  // it once more through YouGame's relay alone before telling the other copy NO. The other copy's
  // side of the link closes with this one, so a build with this retry tries again too.
  void RetryLink()
  {
    m_link_retried = true;
    NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: link retry relay-only");
    CloseLink("a relay-only retry");
    m_link_age.Start();
    AttachLink();
  }

  void AttachLink()
  {
    if (!m_links)
      return SettleLink(false);
    // The last match still has the link: CheckLink asks again.
    if (m_given.expired())
      AskLink("directAttach", {});
  }

  void AskLink(const char* type, picojson::object request)
  {
    m_link_ask = RoomCall(type, Write(std::move(request)), &Finder::HandleLinkAnswer);
    if (m_link_ask == 0)
      SettleLink(false);
  }

  void AttachChannel(picojson::object answer)
  {
    // On a Mac the app names file descriptors, by what this side does with them.
    if (const auto fds = Get<picojson::object>(answer, "posix"); !fds.empty())
    {
      answer["section"] = picojson::value(Get<double>(fds, "section"));
      answer["toApp"] = picojson::value(Get<double>(fds, "wake"));
      answer["toGame"] = picojson::value(Get<double>(fds, "wait"));
    }
    const auto number = [&answer](const char* name) {
      return static_cast<u64>(std::max(0.0, Get<double>(answer, name)));
    };
    // The app names the same handles every time.
    if (!m_channel || m_channel->Section() != number("section"))
      m_channel = YouGameChannel::Open(number("section"), number("toApp"), number("toGame"));
  }

  void HandleLinkAnswer(const yg_result* result)
  {
    picojson::object answer = Parse(result->result_json);
    const bool opened = std::string_view(result->type) == "directOpen";
    const auto number = [&answer](const char* name) {
      return static_cast<u64>(std::max(0.0, Get<double>(answer, name)));
    };
    if (result->id != m_link_ask)
    {
      // Nobody waits for this link any more.
      if (result->ok && opened)
        CloseLink(static_cast<u16>(number("link")), "nobody waits for it");
      return;
    }
    m_link_ask = 0;
    if (!result->ok)
    {
      WARN_LOG_FMT(ROLLBACK, "omc: YouGame: no link ({})", result->code);
      return SettleLink(false);
    }
    if (opened)
    {
      m_link = std::make_shared<YouGameLink>(m_channel, static_cast<u16>(number("link")));
      return;
    }

    AttachChannel(answer);
    const ygnet__conn* const conn = ygnet__by_handle(m_net, m_conn);
    if (!m_channel || !conn)
      return SettleLink(false);
    picojson::object request;
    request["conn"] = picojson::value(static_cast<double>(conn->app));
    request["peer"] = picojson::value(m_peer);
    // An app without relayOnly ignores it: the retry is then a plain new link.
    if (m_link_retried)
      request["relayOnly"] = picojson::value(true);
    AskLink("directOpen", std::move(request));
  }

  void CheckLink()
  {
    if (m_link && m_link->Finished())
      CloseLink("the game is done with it");
    if (m_phase != Phase::Room || m_peer.empty())
      return;
    if (m_my_link.empty())
    {
      using State = YouGameChannel::State;
      const State state = m_link ? m_link->State() : State::Connecting;
      // Not up in CONNECT_WAIT: no relay-only retry, which reaches nothing more (the link's paths
      // already include the relay). A pair with the room relay takes it from this NO.
      if (state == State::Connecting && m_link_age.Past(CONNECT_WAIT))
      {
        NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: link not up in {} s: giving it up",
                       std::chrono::duration_cast<std::chrono::seconds>(CONNECT_WAIT).count());
        if (!m_queue_room.empty() && !omc_rr_can_relay(m_rr))
        {
          m_my_link = NO;
          LogLink();
          SendToPeer(LINK, m_my_link);
          return FailMatch(CONNECT_FAILED, QueueRules::StartFail::LinkFailed);
        }
        return SettleLink(false);
      }
      if (state != State::Connecting || m_link_age.Past(LINK_WAIT))
      {
        if (state != State::Up && m_link && !m_link_retried)
          return RetryLink();
        SettleLink(state == State::Up);
      }
      else if (!m_link && m_link_ask == 0)
        AttachLink();
    }
    // The peer may retry its link once (RetryLink), so it can take two LINK_WAITs to settle.
    else if (m_peer_link.empty() && m_ready && m_link_age.Past(2 * LINK_WAIT + PING))
    {
      m_peer_link = NO;
      StartMatch();
    }
  }

  // Staging builds only: a test that needs the room relay (a UDP-blocked network, without
  // touching the machine's firewall) answers NO for a link that came up, so both copies take the
  // relay from the same two answers. ORCA_FORCE_RELAY=1 for a copy started by hand; a copy the app
  // starts gets only the ORCA_TEST_* names of orca-dev-env.ts, so ORCA_TEST_COMMANDS=no_direct
  // there (every other reader of it wants "1": it turns nothing else on, where ORCA_TEST_PERF
  // would start a perf run). Read once.
  static bool ForceRelay()
  {
    static const bool force = [] {
      const bool on = YOUGAME_STAGING &&
                      (EnvVar("ORCA_FORCE_RELAY") == "1" || EnvVar("OMC_TEST_NO_DIRECT") == "1" ||
                       EnvVar("ORCA_TEST_COMMANDS") == "no_direct");
      if (on)
        NOTICE_LOG_FMT(ROLLBACK, "omc: test switch: forcing room relay");
      return on;
    }();
    return force;
  }

  void SettleLink(bool up)
  {
    if (up && ForceRelay())
    {
      NOTICE_LOG_FMT(ROLLBACK, "omc: test: direct link refused (no_direct)");
      up = false;
    }
    m_my_link = up ? YES : NO;
    if (m_link_retried)
      NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: link retry relay-only: {}", up ? "up" : "no");
    LogLink();
    SendToPeer(LINK, m_my_link);
    StartMatch();
  }

  void LogLink() const
  {
    NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: link {} (mine), peer {}, ready {}",
                   m_my_link.empty() ? "none" : m_my_link,
                   m_peer_link.empty() ? "none" : m_peer_link, m_ready ? 1 : 0);
  }

  void CloseLink(std::string_view why)
  {
    m_link_ask = 0;
    if (!m_link)
      return;
    CloseLink(m_link->Id(), why);
    m_link = nullptr;
  }

  // Every local close says why: the library's own close event says only "closed".
  static void CloseLink(u16 id, std::string_view why)
  {
    NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: closing link {} ({})", id, why);
    picojson::object request;
    request["link"] = picojson::value(static_cast<double>(id));
    yg_call("directClose", Write(std::move(request)).c_str(), 0, nullptr, nullptr);
  }

  bool CanRejoinPrivateRoom() const
  {
    return !m_friend_room.empty() && !m_welcome.empty();
  }

  // The set's report or abort, on the match's room. A socket still opening refuses it: the room's
  // welcome sends it then.
  void PushSet()
  {
    if (m_start_leave.Running())
    {
      // Rooms treats set-abort as a deliberate quit. A plain leave with both
      // seats present ends an unfinished set without charging either player.
      if (!m_start_leave_sent && m_conn != 0)
        m_start_leave_sent = ygnet_send(m_net, m_conn, R"({"t":"leave"})") == 0;
      return;
    }
    if (m_set_frame.empty() || m_set_ticket.empty() || m_set_age.Ms() >= QueueRules::SET_WAIT_MS ||
        m_conn == 0 || m_queue_room.empty() ||
        (m_phase != Phase::Room && m_phase != Phase::Matched))
      return;
    const bool sent = ygnet_send(m_net, m_conn, m_set_frame.c_str()) == 0;
    NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: {} {}", Text(Parse(m_set_frame), "t"),
                   sent ? "sent" : "waits for the room");
    m_set_sent |= sent;
    if (sent && m_set_decided)  // Once. The organizer's word was the last answer.
    {
      ForgetSetTicket();
      m_set_frame.clear();
    }
  }

  // A cup's finished report that is still owed when the player goes on. The next bracket match never
  // waits for it: its room, ticket and socket leave the match with it. No "leave" goes out before it.
  struct SetErrand
  {
    std::string id, room, ticket, frame, label;
    bool decided = false;  // with the organizer: sent once, nothing answers it
    bool refused = false;
    int conn = 0;
    Age age, ping, rejoin;
    std::chrono::milliseconds retry = REJOIN_WAIT;
  };
  static constexpr size_t MAX_ERRANDS = 4;

  // Only the first has a socket: the app gives this copy four, and a search needs two.
  bool IsErrand(int conn) const
  {
    return conn != 0 && !m_errands.empty() && m_errands.front().conn == conn;
  }

  void KeepSetReport()
  {
    if (m_cup.empty() || !SetReportOutstanding() || m_queue_room.empty() ||
        m_set_age.Ms() >= QueueRules::SET_WAIT_MS ||
        Text(Parse(m_set_frame), "t") != "set-report")
      return;
    NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: the set's report goes on by itself ({})", m_room_label);
    if (m_errands.size() >= MAX_ERRANDS)
      EndErrand("newer reports wait");
    SetErrand errand{.id = Text(Parse(m_set), "id"),
                     .room = m_queue_room,
                     .ticket = m_set_ticket,
                     .frame = m_set_frame,
                     .label = m_room_label,
                     .decided = m_set_decided,
                     .age = m_set_age};
    if (m_errands.empty())
    {
      errand.conn = std::exchange(m_conn, 0);
      errand.ping = m_ping;
      errand.rejoin.Start();
      omc_rr_socket(m_rr, 0);
    }
    m_errands.push_back(std::move(errand));
  }

  void SendErrand()
  {
    auto& errand = m_errands.front();
    const bool sent = ygnet_send(m_net, errand.conn, errand.frame.c_str()) == 0;
    NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: the earlier set's report {} ({})",
                   sent ? "sent" : "waits for the room", errand.label);
    if (sent && errand.decided)
      EndErrand("sent");
  }

  void ErrandFrame(const picojson::value& message)
  {
    auto& errand = m_errands.front();
    const auto& frame = message.get<picojson::object>();
    const std::string type(QueueRules::Kind(Text(frame, "t"), Text(frame, "type")));
    if (type == "welcome")
    {
      errand.retry = REJOIN_WAIT;
      return SendErrand();
    }
    const std::string status = Text(frame, "status");
    if (type != "set-result" || Text(frame, "id") != errand.id ||
        (status != "confirmed" && status != "organizer"))
      return;
    EndErrand(status);
    // Without the app the match stayed on its page. It hears the end; a newer match ignores it.
    std::lock_guard lock(Common().mutex);
    if (Common().set_results.size() < 16)
      Common().set_results.push_back(message.serialize());
  }

  void ErrandClosed(int code)
  {
    auto& errand = m_errands.front();
    errand.conn = 0;
    if (code == 1006 && errand.refused)
    {
      if (m_set.empty() && !errand.decided)
      {
        std::lock_guard lock(Common().mutex);
        Common().lost_set = errand.id;
      }
      return EndErrand("the room is gone");
    }
    errand.rejoin.Start();
  }

  // Its socket makes room for a room switch. The report waits.
  void ParkErrand()
  {
    if (m_errands.empty() || m_errands.front().conn == 0)
      return;
    auto& errand = m_errands.front();
    CloseSocket(std::exchange(errand.conn, 0));
    errand.rejoin.Start();
  }

  void EndErrand(std::string_view why)
  {
    auto& errand = m_errands.front();
    NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: the earlier set's report is done: {} ({})", why,
                   errand.label);
    if (const int conn = std::exchange(errand.conn, 0); conn != 0)
    {
      ygnet_send(m_net, conn, "{\"t\":\"leave\"}");
      CloseSocket(conn);
    }
    mbedtls_platform_zeroize(errand.ticket.data(), errand.ticket.size());
    m_errands.pop_front();
  }

  void PumpErrand()
  {
    if (m_errands.empty())
      return;
    auto& errand = m_errands.front();
    if (errand.age.Ms() >= QueueRules::SET_WAIT_MS)
      return EndErrand("no answer in time");
    if (errand.conn != 0)
    {
      if (errand.ping.Running() && errand.ping.Past(PING))
      {
        errand.ping.Start();
        ygnet_send(m_net, errand.conn, "{\"t\":\"ping\",\"at\":0}");
      }
      return;
    }
    if (m_switch || !errand.rejoin.Past(errand.retry) || !CanStartOnline())
      return;
    errand.rejoin.Start();
    errand.retry = std::min(errand.retry * 2, 10000ms);
    errand.ping.Stop();
    errand.refused = false;
    ygnet_open_opts opts{};
    opts.room = errand.room.c_str();
    if (const int conn = ygnet_open(m_net, errand.ticket.c_str(), &opts); conn > 0)
    {
      errand.conn = conn;
      m_conn_rooms[conn] = errand.label;
    }
  }

  void HandleSetResult(const picojson::value& message)
  {
    const auto& frame = message.get<picojson::object>();
    const std::string status = Text(frame, "status");
    if (m_set_ticket.empty() || Text(frame, "id") != Text(Parse(m_set), "id") ||
        (status != "pending" && status != "confirmed" &&
         status != (m_search.mode == OnlineMode::Cup ? "organizer" : "void")))
      return;
    const u64 received_us = omc0_now_us();
    NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: the set is {}", status);
    // The server still takes a finished report after "organizer". One that hasn't gone out on this
    // socket goes once more; the final answer retires everything else.
    if (status == "organizer" && !m_set_sent &&
        (m_set_frame.empty() || Text(Parse(m_set_frame), "t") == "set-report"))
    {
      m_set_decided = true;
      PushSet();
    }
    else if (status != "pending")
    {
      ForgetSetTicket();
      m_set_frame.clear();
    }
    std::lock_guard lock(Common().mutex);
    // The player's copy reads them every frame; a room that repeats itself can't grow this.
    if (Common().set_results.size() >= 16)
    {
      if (status == "pending")
        return;
      Common().set_results.pop_back();  // leave room for the only final reply
    }
    Common().set_results.push_back(message.serialize());
    // Only an accepted final result opens this slot. Its ticket is already retired.
    if (m_search.mode == OnlineMode::Ranked && status != "pending" &&
        Text(frame, "t") == "set-result")
    {
      Common().waiting_for_void.Stop();
      Common().set_note = {Text(frame, "id"), status == "confirmed", RankedSetNote::Reason::None,
                           received_us};
    }
  }

  void Rejoin()
  {
    if (!m_dropped.Running())
      m_dropped.Start();
    if (m_set.empty() && m_dropped.Past(REJOIN))
      return m_pool ? FailMesh("room: the socket didn't come back") :
                      Leave("the room didn't come back");
    m_rejoin.Start();
  }

  // ---- OMC1 room ----

  // `why`: the check a refused grant failed, for FailMesh's line.
  bool Admit(const picojson::value& grant, std::string* why)
  {
    const auto refuse = [why](std::string_view check) {
      *why = check;
      return false;
    };
    const bool friends = !m_friend_room.empty();
    if (friends && !m_attempt)
      return refuse("commit: no voted offer");
    auto verified = Admission::Verify(*m_pool, grant,
                                      friends ? m_attempt->bytes : m_offer,
                                      friends ? m_friend_room : m_queue_room, friends,
                                      Text(m_ticket_request, "omc_fingerprint"), Me(), Unix(),
                                      &m_ticket_request,
                                      friends && m_attempt->doubles ? &*m_attempt->doubles :
                                                                      nullptr,
                                      why);
    if (!verified)
      return false;
    if (Common().hosted && verified->Udp())
      return refuse("commit: a hosted grant asks for UDP");
    if (m_admission)
    {
      // A reconnect redelivers the saved commit. Never replace a running
      // transport or open a second UDP socket for a duplicate start.
      const auto& old = m_admission->Config();
      const auto& next = verified->Config();
      if (old.n_pairs != next.n_pairs)
        return refuse("commit: a redelivered grant changes the pairs");
      for (size_t i = 0; i < old.n_pairs; ++i)
        if (old.pairs[i].peer_id != next.pairs[i].peer_id ||
            !std::ranges::equal(old.pairs[i].pair_secret, next.pairs[i].pair_secret))
          return refuse("commit: a redelivered grant changes the pairs");
      if (old.local_peer != next.local_peer ||
          !std::ranges::equal(ResultBytes{static_cast<const u8*>(old.ticket), old.ticket_len},
                              ResultBytes{static_cast<const u8*>(next.ticket), next.ticket_len}))
        return refuse("commit: a redelivered grant changes the ticket or machine");
      return true;
    }
    m_decisions.Track(*verified);
    m_admission = std::move(verified);
    return true;
  }

  // Every exit of an OMC1 room ends here, for everyone: one line names the check that ended it
  // (w5x4d: a seat left 8 ms after the offer and no log said why). Never keys, claims, tickets
  // or offer bytes.
  void FailMesh(std::string_view why)
  {
    if (m_switch)
      return FailSwitch("refused", why);
    WARN_LOG_FMT(ROLLBACK, "omc: YouGame: OMC1 room failed: {}", why);
    {
      std::lock_guard lock(s_failure_mutex);
      s_last_failure = why;
    }
    const bool menu = m_pool && (m_pool->menu_queue || m_pool->menu_room);
    if (menu && !m_handoff)
      return Fail("Couldn't start the match. Try again.", m_admission ? "void_all" : nullptr, true);
    Fail("The multiplayer match ended for everyone.", "void_all");
  }

  void VoidMesh(std::string_view why)
  {
    // The room closes right after this, so the reason is logged here, once: only when this
    // seat's leave is what voids the mesh (a peer's earlier void was logged by AttemptFailed).
    if (m_mesh && !m_mesh->Voided())
    {
      NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: OMC1 mesh voided: this seat left ({})", why);
      m_mesh->Lost(OMC_NO_PEER, "this seat left");
    }
    if (m_handoff)
      m_handoff->void_all = true;
    else
      VoidPending(*m_admission);
  }

  // A committed attempt binds this seat to its frozen roster and revision from its admission
  // until the CPU has reported this seat's receipt or void for it (Reported). From then on the
  // attempt is over here: a newer revision is the room's return to its lobby, not a conflict.
  bool CommittedLive() const { return m_admission && !(m_handoff && *m_handoff->reported); }

  // 8b9rwcte: rooms committed the next attempt while all four games still showed the last
  // result, then a guest left. Rooms voided that attempt (the leaver's matchVoid) and took the
  // room back to its lobby at a newer revision. The attempt is void here too: once, uncounted,
  // reported as any drop's (matchVoid "drop"). This seat stays in the room: no leave, no close,
  // and no void_all to the peers, who hear the same lobby from rooms before any frame of ours.
  // The caller takes the newer revision as an ordinary lobby frame.
  void RoomVoided(u64 revision)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "omc: YouGame: OMC1 attempt at rev {} voided by the room, back in its lobby at "
                   "rev {}: this seat stays",
                   m_admission->Revision(), revision);
    VoidAndStay();
    EndAttempt("the room voided the attempt");
    m_phase = Phase::Room;
  }

  // A committed attempt void here while this seat stays in the room: once, uncounted, its void
  // reported as any drop's (matchVoid "drop").
  void VoidAndStay()
  {
    if (m_handoff)
    {
      // The CPU owns the void's report, or Drop makes it for a match the CPU never took. A void
      // the CPU set itself (a refused Open) is the CPU's to act on: it already chose.
      if (!m_handoff->void_all)
      {
        m_handoff->room_stays = true;
        m_handoff->void_all = true;
      }
      m_unreported = m_handoff->reported;
      Withdraw(m_handoff);
    }
    else
    {
      VoidPending(*m_admission);
    }
    CountAttempt(false);
  }

  // Four players in a declared room: the page started this copy for it, or the menu made or joined it.
  bool RoomOfFour() const
  {
    return RoomConfig().path == LivePath::HostedMesh || (m_pool && m_pool->menu_room);
  }

  // A hosted friend's room: rooms owns its lobby, and settles every attempt's end there.
  bool HostedRoom() const { return m_pool && !m_friend_room.empty() && RoomOfFour(); }

  // The time for a commit is up. A page's room votes by itself, so it runs from the offer. In the
  // menu's room four people press Ready, however long they take: it runs once all have (CheckReady).
  bool CommitLate() const
  {
    return (!m_pool || !m_pool->menu_room || m_attempt_age.Running()) &&
           m_attempt_age.Past(COMMIT_WAIT);
  }

  // 8b9rwcte: in a hosted room the attempt's own failure (a peer's void_all, a peer that left or
  // never linked, a direct link closed before it finished, the CPU's void) ends the attempt, not
  // the room. A guest who leaves on purpose voids the mesh for every peer (its void_all) before
  // rooms broadcasts that leave and its lobby without that guest, and a faster seat's EndAttempt
  // closes direct links a slower one still reads. Void and end the attempt here, and stay for up
  // to ROOM_SETTLE: rooms' lobby at a newer revision settles it (PrivateFrame), a conflicting
  // rooms frame still fails at once, and no lobby by then leaves (Update). Anywhere else this is
  // the room's failure, as before.
  void AttemptFailed(std::string why)
  {
    if (!HostedRoom())
      return FailMesh(why);
    WARN_LOG_FMT(ROLLBACK,
                 "omc: YouGame: OMC1 attempt failed: {}; this seat waits up to {} s for the "
                 "room's lobby",
                 why, std::chrono::seconds(ROOM_SETTLE).count());
    if (CommittedLive())
      VoidAndStay();
    EndAttempt(why);
    m_phase = Phase::Room;
    Settle(why);
  }

  // The first failure's reason stands for the whole wait.
  void Settle(std::string_view why)
  {
    if (m_settle.Running())
      return;
    m_settle.Start();
    m_settle_why = why;
  }

  // A handed-off match still queued for the CPU (the game is still on the results screen): no
  // session ever opens on it. Drop reports its void and releases it.
  static void Withdraw(const std::shared_ptr<MeshMatch>& match)
  {
    std::optional<News> taken;
    {
      std::lock_guard lock(Common().mutex);
      auto& queued = Common().news;
      const auto it =
          std::ranges::find_if(queued, [&](const News& news) { return news.mesh == match; });
      if (it == queued.end())
        return;
      taken = std::move(*it);
      queued.erase(it);
    }
    Drop(*taken);  // SayVoid and Reported may take the mutex again.
  }

  // This seat's committed attempts in a row that ended void, here or on the CPU, and the seats
  // they had. From the MAX_VOIDS_IN_A_ROW-th, each makes this seat wait VOID_BACKOFF before its
  // next offer (RequestOffer, Update); at ROOM_VOID_LIMIT a hosted room's seat leaves instead, on
  // its next Update (never in the middle of the frame or report that counted it). A counted
  // result ends the streak, and so does someone new in the room (PrivateFrame), never the same
  // seats leaving and coming back.
  void CountAttempt(bool counted)
  {
    if (counted)
      return EndVoidStreak();
    if (m_attempt)
      m_void_group.insert(m_attempt->ids.begin(), m_attempt->ids.end());
    if (++m_voids_in_a_row < MAX_VOIDS_IN_A_ROW || VoidLimitReached())
      return;
    m_void_backoff.Start();
    WARN_LOG_FMT(ROLLBACK,
                 "omc: YouGame: OMC1: {} attempts in a row voided: this seat's next offer waits "
                 "{} s",
                 m_voids_in_a_row, std::chrono::seconds(VOID_BACKOFF).count());
  }

  bool VoidLimitReached() const { return HostedRoom() && m_voids_in_a_row >= ROOM_VOID_LIMIT; }

  void LeaveAfterVoids()
  {
    const int voids = m_voids_in_a_row;
    const auto why = fmt::format("room: {} attempts in a row voided", voids);
    WARN_LOG_FMT(ROLLBACK, "omc: YouGame: OMC1 {}: this seat leaves the room", why);
    {
      std::lock_guard lock(s_failure_mutex);
      s_last_failure = why;
    }
    Fail(fmt::format("Left the room: {} matches in a row didn't count.", voids), "void_all");
  }

  void EndVoidStreak()
  {
    m_voids_in_a_row = 0;
    m_void_group.clear();
    m_void_backoff.Stop();
  }

  // A player in this room snapshot who had no seat in any attempt of this seat's void streak.
  bool SomeoneNew(const picojson::object& fields) const
  {
    if (m_void_group.empty() || !fields.contains("players") ||
        !fields.at("players").is<picojson::array>())
    {
      return false;
    }
    return std::ranges::any_of(fields.at("players").get<picojson::array>(), [&](const auto& player) {
      return player.template is<picojson::object>() &&
             !m_void_group.contains(Text(player.template get<picojson::object>(), "id"));
    });
  }

  void EndMesh(std::string_view why)
  {
    EndAttempt(why);
    m_decisions = {};
    m_seat_refresh = false;
    if (!m_welcome.empty())
      m_hello_retry = 0;
    if (!m_room_report.empty())
      PublishRoom(true);
    m_welcome.clear();
  }

  // The attempt and its relay, not the room: its socket, welcome, ticket and seat stay.
  void EndAttempt(std::string_view why)
  {
    if (m_handoff)
      m_previous_mesh = m_handoff;
    m_handoff.reset();
    m_mesh.reset();
    m_admission.reset();
    m_attempt.reset();
    m_live.reset();
    m_not_live.clear();
    m_requested.Stop();
    m_pending_offer.reset();
    m_attempt_age.Stop();
    m_began = false;
    m_offer.clear();
    m_attach = 0;
    m_attached = false;
    m_attach_failed = false;
    for (auto& edge : m_edges)
    {
      if (edge.link)
        CloseLink(edge.link->Id(), why);
      edge = {};
    }
  }

  // Mirror the confirmed lobby to the page just as YouGameRoom::RoomMirror does.
  // A mint or socket open alone does not mean we have a seat. Never forward the
  // whole welcome (or a start grant) to the page.
  void PublishRoom(bool ended = false)
  {
    if (!Common().hosted)
      return;
    using Json = picojson::value;
    const auto me = Text(m_welcome, "me");
    auto players = Get<picojson::array>(m_welcome, "players");
    auto participants = Get<picojson::array>(m_welcome, "participants");
    const auto seated = [&](const picojson::array& rows, const char* key) {
      return std::ranges::any_of(rows, [&](const Json& row) {
        return row.is<picojson::object>() && row.get(key) == Json(me);
      });
    };
    if (ended || (!seated(players, "id") && !seated(participants, "connectionId")))
    {
      if (m_room_report.empty())
        return;
      players.clear();
      participants.clear();
      ended = true;
    }
    const auto match = Text(m_welcome, "matchId");
    const auto host = Text(m_welcome, "host");
    picojson::object room{{"lifecycle", Value("game")}, {"code", Json(m_friend_room)},
                          {"doubles", Json(m_pool->mode == "2v2")},
                          {"ready", Json(!ended && m_mesh && m_mesh->HasAnnouncedPeer())},
                          {"readyIds", Json(picojson::array{})},
                          {"matchId", ended || match.empty() || match.size() > 64 ? Json() : Json(match)},
                          {"queue", Value("private")}, {"mode", Json(m_pool->mode)},
                          {"size", Json(double(m_pool->k))}, {"lobby", m_pool->launch.at("lobby")},
                          {"me", Json(me)}, {"host", ended || host.empty() ? Json() : Json(host)},
                          {"players", Json(std::move(players))},
                          {"participants", Json(std::move(participants))},
                          {"revision", Json(double(RoomRevision(m_welcome).value_or(0)))}};
    auto report = Write(std::move(room));
    if (report == m_room_report)
      return;
    const auto sent = yg_call(
        "mpRoom", report.c_str(), 0,
        [](void* user, const yg_result* result) {
          auto& terminal = static_cast<Finder*>(user)->m_terminal_report;
          if (result->id == terminal)
            terminal = 0;
          if (!result->ok)
            WARN_LOG_FMT(ROLLBACK, "omc: YouGame: the app did not accept the private room report");
        },
        this);
    if (ended)
    {
      if (sent)
        m_terminal_report = sent;
      m_room_report.clear();
    }
    else if (sent)
      m_room_report = std::move(report);
  }

  void UpdateRoster(const picojson::object& fields)
  {
    if (!fields.contains("players") && !fields.contains("participants") &&
        !fields.contains("host") && !fields.contains("matchId"))
      return;
    for (const char* key : {"players", "participants", "host", "revision", "matchId"})
      if (fields.contains(key))
        m_welcome[key] = fields.at(key);
    PublishRoom();
  }

  // Only on a full idle four-seat lobby (m_live): a room short of a seat gets no offer, nor one
  // that hasn't settled a failed attempt yet (m_settle), nor during the wait after voids in a row
  // (m_void_backoff), nor one this seat is about to leave for them (VoidLimitReached).
  void RequestOffer()
  {
    if (!m_conn || !m_live || m_live->local || m_attempt || m_pending_offer ||
        m_void_backoff.Running() || m_settle.Running() || VoidLimitReached() || !CanStartOnline())
    {
      return;
    }
    m_requested.Start();
    // Retry the same revision on lost delivery, never on repeated lobby snapshots.
    SendRelayFrame(Write({{"t", Value("omc1-offer")}, {"revision", m_welcome.at("revision")}}));
  }

  // A lobby at the committed attempt's own revision that still plays its match, with seats gone
  // and none new, this seat still there: rooms' lobby as a guest leaves (8b9rwcte), before its
  // leave broadcast and its lobby at a newer revision. The first frozen seat missing, else none.
  std::optional<size_t> SeatLeftAttempt(const picojson::object& fields) const
  {
    if (!m_admission || !CommittedLive() || !m_attempt ||
        RoomRevision(fields) != m_attempt->revision || !fields.contains("playing") ||
        fields.at("playing") != picojson::value(true) || Text(fields, "matchId") != m_attempt->match ||
        !fields.contains("players") || !fields.at("players").is<picojson::array>())
    {
      return std::nullopt;
    }
    std::set<std::string> here;
    for (const auto& player : fields.at("players").get<picojson::array>())
    {
      const auto id = player.is<picojson::object>() ? Text(player.get<picojson::object>(), "id") :
                                                       std::string();
      if (std::ranges::find(m_attempt->ids, id) == m_attempt->ids.end() || !here.insert(id).second)
        return std::nullopt;
    }
    if (!here.contains(Text(m_welcome, "me")))
      return std::nullopt;
    for (size_t i = 0; i < m_attempt->ids.size(); ++i)
      if (!here.contains(m_attempt->ids[i]))
        return i;
    return std::nullopt;
  }

  bool MatchesFrozenSeats(const picojson::value& frame) const
  {
    const auto& fields = frame.get<picojson::object>();
    using Json = picojson::value;
    const auto connections = Get<picojson::array>(fields, "matchConnections");
    return Text(fields, "matchId") == m_attempt->match &&
           DoublesRoster::Read(frame, *m_pool, Text(m_welcome, "me"), true) ==
               m_attempt->doubles &&
           std::ranges::equal(connections, m_attempt->ids,
                              [](const Json& id, const auto& expected) { return id == Json(expected); });
  }

  // Validate before publishing either kind of snapshot. A committed roster
  // must still match both the live seats and the frozen match projection.
  bool ObserveDoubles(const picojson::value& state, std::string* why)
  {
    using Json = picojson::value;
    const auto& fields = state.get<picojson::object>();
    const auto me = Text(m_welcome.empty() ? fields : m_welcome, "me");
    const auto roster = DoublesRoster::Read(state, *m_pool, me);
    const auto refuse = [why](std::string_view check) {
      *why = check;
      return false;
    };
    if (m_pool->TwoLocal() && !DoublesRoster::ValidLocalLobby(state, me))
      return refuse("room: missing or inconsistent local teammates");
    // A vote, or a commit this seat has not reported yet. A reported attempt binds nothing.
    if (m_attempt && (!m_admission || CommittedLive()))
    {
      if (roster != m_attempt->doubles)
        return refuse("room: the snapshot's seats are not the voted roster");
      if (RoomRevision(fields) != m_attempt->revision)
        return refuse("room: the snapshot's revision is not the voted one");
      if ((m_admission || !state.get("matchId").is<picojson::null>()) && !MatchesFrozenSeats(state))
        return refuse("room: the snapshot's match seats are not the frozen ones");
    }
    const bool idle = state.get("full") == Json(true) && state.get("playing") == Json(false) &&
                      state.contains("matchId") && state.get("matchId").is<picojson::null>();
    m_live = idle ? roster : std::nullopt;
    // Why an offer would find no live roster here, for its line.
    m_not_live = !idle   ? "the room isn't a full idle lobby" :
                 !roster ? "the room's seats don't form this pool's four-seat roster with "
                           "this seat" :
                           "";
    if (!m_live || m_live->local || m_attempt || m_pending_offer)
      m_requested.Stop();
    return true;
  }

  bool MatchesGrant(const picojson::value& frame, const picojson::object& grant) const
  {
    const auto& fields = frame.get<picojson::object>();
    if (Text(grant, "claim") != m_attempt->claim || RoomRevision(grant) != m_attempt->revision ||
        Text(grant, "offer") != m_attempt->encoded || (!m_admission && CommitLate()))
      return false;
    if (Text(fields, "t") == "omc1-commit")
      return !fields.contains("omc1") && grant.size() == 7;
    return grant.size() == 6 && RoomRevision(fields) == m_attempt->revision &&
           DoublesRoster::Read(frame, *m_pool, Text(m_welcome, "me")) == m_attempt->doubles &&
           MatchesFrozenSeats(frame);
  }

  // Rooms' lobby with no match on (step 7): where rooms takes a room back after a result or void.
  static bool InLobby(const picojson::object& fields)
  {
    return fields.contains("playing") && fields.at("playing") == picojson::value(false) &&
           fields.contains("matchId") && fields.at("matchId").is<picojson::null>();
  }

  // The check a welcome for another room, launch or seat fails, or empty.
  std::string WelcomeConflict(const picojson::object& fields, bool hosted) const
  {
    const auto room = Get<picojson::object>(fields, "room");
    if (Text(fields, "me").empty())
      return "welcome: no me";
    if (hosted && Text(room, "slug") != Text(m_pool->launch, "slug"))
      return "welcome: game differs";
    if (hosted && Get<double>(room, "size") != 4)
      return fmt::format("welcome: size {}, wanted 4", Get<double>(room, "size"));
    if ((hosted || room.contains("code")) && Text(room, "code") != m_friend_room)
      return "welcome: another room code";
    if (((hosted || room.contains("queue")) && Text(room, "queue") != "private") ||
        ((hosted || room.contains("mode")) && Text(room, "mode") != m_pool->mode))
      return "welcome: queue or mode is not the launch's";
    if (!m_welcome.empty() && Text(m_welcome, "me") != Text(fields, "me"))
      return "welcome: this seat's id changed";
    return {};
  }

  void SearchTogether(const picojson::value& frame)
  {
    if (m_search.mode != OnlineMode::PrivateTeams || !m_pool->menu_room || m_welcome.empty() ||
        m_phase != Phase::Room || m_attempt || m_admission || !m_ticket_session || !m_seat ||
        !TeamRoom::AcceptPair() || !ModeReady(OnlineMode::Teams))
      return Fail("Could not search as a team. Try again.", "room_closed");
    auto pair = PairProof(m_seat_session, frame);
    if (!pair.is<picojson::object>())
      return Fail("Could not search as a team. Try again.", "room_closed");

    // The service retires this private room immediately. Detach its socket before its close,
    // retaining the two identities the other friend's signature names. Never mint a new session.
    EndRoom("the two teammates are searching together");
    ForgetMatchTicket();
    m_private_room.clear();
    m_private_code.clear();
    m_search = {OnlineMode::Teams, {}};
    TeamRoom::Begin(m_search);
    const auto pool = SearchPool();
    {
      std::lock_guard lock(Common().mutex);
      Common().room_code.clear();
      Common().room_until = 0;
      Common().room_host_name.clear();
      m_pool = MeshPool::Queue(Common().app_issuer, pool);
    }
    if (!m_pool)
      return Fail("Not ready yet");
    m_pair_id = Text(pair.get<picojson::object>(), "id");
    m_ticket_request.erase("room");
    m_ticket_request.erase("create_room");
    m_pool->Request(m_ticket_request);
    m_ticket_request["omc_pair"] = std::move(pair);
    m_ticket.clear();
    m_phase = Phase::Asking;
    m_seat_before_ticket = true;
    m_status = "Looking for opponents...";
    News status{News::Kind::Status, m_status};
    status.mode = OnlineMode::Teams;
    status.paired = true;
    Tell(std::move(status));
    Ask("mpTicket", m_ticket_request);
  }

  void PrivateFrame(const picojson::value& frame)
  {
    const auto& fields = frame.get<picojson::object>();
    const auto type = Text(fields, "t");
    const bool hosted = RoomOfFour();
    if (m_pool->menu_room && type == "pair")
      return SearchTogether(frame);
    if (m_pool->menu_room && type == "command-error" &&
        (Text(fields, "action") == "team" || Text(fields, "action") == "find-pair"))
      return TeamRoom::Refused(Text(fields, "code"), frame);
    if (hosted && (type == "welcome" || type == "lobby"))
    {
      const auto revision = RoomRevision(fields);
      const auto previous = RoomRevision(m_welcome);
      if (revision && previous && *revision < *previous)
        return;
      if (!revision)
        return FailMesh(fmt::format("room: a {} without a revision", type));
      if (type == "lobby" && Get<double>(fields, "size") != 4)
        return FailMesh("room: the lobby's size is not 4");
      if (previous && *revision > *previous)
      {
        // A failed attempt this seat stayed for (AttemptFailed): rooms settles it with its lobby.
        // A newer revision that still plays a match is no lobby but a conflict; every check below
        // still applies.
        if (m_settle.Running())
        {
          if (!InLobby(fields))
            return FailMesh("room: the revision moved on after the attempt failed");
          NOTICE_LOG_FMT(ROLLBACK,
                         "omc: YouGame: OMC1 room back in its lobby at rev {} after the attempt "
                         "failed ({}): this seat stays",
                         *revision, m_settle_why);
          m_settle.Stop();
          m_settle_why.clear();
        }
        // Before this seat's report the frozen attempt still binds. A newer revision with the
        // room back in its lobby is rooms voiding it: void it here too and stay; every other
        // check below still applies. One that still plays a match, or a welcome for another
        // room or seat, is no void but a conflict: it leaves as before.
        if (CommittedLive())
        {
          if (!InLobby(fields))
            return FailMesh("room: the revision moved on after the commit");
          if (const auto why = type == "welcome" ? WelcomeConflict(fields, hosted) : "";
              !why.empty())
          {
            return FailMesh(why);
          }
          if (m_handoff)
            m_handoff->NoteDeparture(frame.get("players"));
          RoomVoided(*revision);
        }
        else if (m_admission)
        {
          // w5x4e: rooms records the result (or void), then takes the room back to its lobby at
          // a newer revision for the next game. This seat already reported the attempt: release
          // it, never the room, and wait there for the room's next offer at this revision.
          NOTICE_LOG_FMT(ROLLBACK,
                         "omc: YouGame: OMC1 attempt at rev {} reported; the room is back in its "
                         "lobby at rev {}",
                         m_admission->Revision(), *revision);
          EndAttempt("the room is back in its lobby");
          m_phase = Phase::Room;
        }
        m_requested.Stop();
        m_live.reset();
        m_attempt.reset();
        m_pending_offer.reset();
        m_attempt_age.Stop();
        m_began = false;
      }
      // Rooms' own lobby as a seat leaves the committed attempt: the same revision, still
      // playing it. It can come before any mesh void, and is the attempt's failure, provisional
      // like any other, not a conflict with the frozen seats.
      if (const auto gone =
              type == "lobby" && HostedRoom() ? SeatLeftAttempt(fields) : std::optional<size_t>())
      {
        if (m_handoff)
          m_handoff->NoteDeparture(frame.get("players"));
        AttemptFailed(fmt::format("room: peer {} left the committed attempt", *gone));
      }
      if (m_voids_in_a_row && SomeoneNew(fields))
      {
        NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: OMC1: someone new in the room ends this seat's {} "
                                 "voided attempts in a row",
                       m_voids_in_a_row);
        EndVoidStreak();
      }
      if (std::string why; !ObserveDoubles(frame, &why))
        return FailMesh(why);
      if (m_pool->menu_room)
        TeamRoom::Observe(m_private_code, Text(m_welcome.empty() ? fields : m_welcome, "me"), frame,
                          m_search.mode == OnlineMode::PrivateTeams,
                          m_search.mode == OnlineMode::RoomFreeForAll);
    }
    if (type == "welcome")
    {
      if (const auto why = WelcomeConflict(fields, hosted); !why.empty())
        return FailMesh(why);
      if (!ConfirmSwitch(fields))
        return;
      // Give a desktop that did not know the declaration at boot one more
      // hello once it has minted the room. Keep the original ticket frozen.
      const bool refresh = m_welcome.empty() && m_pool->authority.issuer.empty();
      m_welcome = fields;
      PublishRoom();
      if (refresh)
      {
        m_hello_retry = ygnet_hello(m_net);
        if (m_hello_retry <= 0)
          return FailMesh("declaration: the hello refresh could not be sent");
      }
      if (hosted)
        CheckReady(fields, true);
      return;
    }
    if (m_welcome.empty())
      return FailMesh(fmt::format("room: a {} before the welcome", FrameName(type)));
    if (type == "msg" && m_attempt)
    {
      const auto msg = Get<picojson::object>(fields, "d");
      const auto from = std::ranges::find(m_attempt->ids, Text(fields, "from"));
      const auto me = Text(m_welcome, "me");
      if (Text(msg, "k") == "void_all" && from != m_attempt->ids.end() && *from != me &&
          (!msg.contains("to") || Text(msg, "to") == me) &&
          (!fields.contains("to") || Text(fields, "to") == me))
      {
        return AttemptFailed(fmt::format("peer {} voided the attempt before the mesh",
                                         from - m_attempt->ids.begin()));
      }
    }
    if (type == "omc1-offer")
    {
      if (!CanStartOnline())
        return;
      const auto revision = RoomRevision(fields);
      if (hosted && revision && revision < RoomRevision(m_welcome))
        return;
      if (hosted && (!revision || revision != RoomRevision(m_welcome)))
        return FailMesh("offer: its revision is not the room's");
      if (m_attempt && revision == m_attempt->revision)
      {
        if (Text(fields, "claim") != m_attempt->claim || Text(fields, "offer") != m_attempt->encoded)
          return FailMesh("offer: a different offer at the voted revision");
        if (!m_admission && CommitLate())
          return FailMesh("offer: no commit within 60 s of the offer");
        if (!m_admission && !HoldsVote() && SendRelayFrame(m_attempt->vote))
          return FailMesh("vote: could not resend");
        return;
      }
      m_requested.Stop();
      // A seat must outlive the commit wait and libomc's HELLO and SETUP checks: one with less
      // left holds the offer and asks for its seat again first (RefreshSeat replays it).
      const bool expiring =
          hosted && m_seat && Signing::FirstExpiry(*m_seat) < Unix() + VOTE_SEAT_LEFT;
      if (m_pool->authority.issuer.empty() || expiring)
      {
        // A fourth guest can receive the offer in the same batch as welcome.
        // Retain only one bounded envelope, never rules from the room.
        const auto claim = Text(fields, "claim");
        const auto encoded = Text(fields, "offer");
        if (!expiring && m_hello_retry <= 0)
          return FailMesh("offer: no OMC1 authority and no hello refresh pending");
        if (!revision || claim.empty() || encoded.empty() || encoded.size() > MAX_ENCODED_OFFER ||
            claim.size() != 32)
          return FailMesh("offer: early offer's revision, claim or size");
        picojson::object pending{{"t", Value("omc1-offer")}, {"revision", fields.at("revision")},
                                 {"claim", picojson::value(claim)}, {"offer", picojson::value(encoded)}};
        if (m_pending_offer && *revision <= *RoomRevision(*m_pending_offer))
        {
          if (*m_pending_offer != pending)
            return FailMesh("offer: a different early offer at the same revision");
          return;
        }
        m_attempt_age.Start();
        m_pending_offer = std::move(pending);
        if (expiring)
          RefreshSeat();
        return;
      }
      if (!m_seat)
        return FailMesh("offer: no seat yet");
      if (hosted && !m_live)
        return FailMesh(
            fmt::format("offer: {}", m_not_live.empty() ? "no live roster" : m_not_live));
      if (hosted && m_signed_claims.contains(Text(fields, "claim")))
        return FailMesh("offer: a claim this seat already voted on");
      const auto room = Get<picojson::object>(m_welcome, "room");
      const auto lobby = Get<picojson::object>(room, "lobby");
      std::string why;
      auto offer = RoomOffer::Read(fields, *m_pool, m_ticket_request, *m_seat,
                                   hosted ? &*m_live : nullptr, Text(lobby, "compatibility"),
                                   Unix(), &why);
      if (!offer)
        return FailMesh(why);
      if (m_admission)
        return FailMesh("offer: arrived after the commit");
      if (std::ranges::find(offer->ids, Text(m_welcome, "me")) == offer->ids.end())
        return FailMesh("offer: doesn't name this seat");
      if (m_attempt && offer->revision <= m_attempt->revision)
        return FailMesh("offer: revision not newer than the voted one");
      if (m_attempt || !m_attempt_age.Running())
        m_attempt_age.Start();
      m_began = false;
      if (hosted)
        m_signed_claims.insert(offer->claim);
      m_attempt = std::move(offer);
      if (m_pool->menu_room)
        m_attempt_age.Stop();  // CommitLate
      if (!HoldsVote() && SendRelayFrame(m_attempt->vote))
        return FailMesh("vote: could not send");
      return;
    }
    if (type == "start" || type == "omc1-commit")
    {
      const auto& value = frame.contains("omc1") ? frame.get("omc1") : frame;
      static const picojson::object empty;
      const auto& grant = value.is<picojson::object>() ? value.get<picojson::object>() : empty;
      // A late start must not change the welcome or void the replacement.
      // Only ignore an unambiguous older revision. Conflicts fail admission below.
      const auto revision = RoomRevision(fields.contains("revision") ? fields : grant);
      const auto current = hosted ? RoomRevision(m_welcome) :
                           m_attempt ? std::optional{m_attempt->revision} : std::nullopt;
      if (revision && revision < current &&
          (!grant.contains("revision") || RoomRevision(grant) == revision))
        return;
      std::string why;
      if (!m_attempt)
        why = "commit: no voted offer";
      else if (hosted && !MatchesGrant(frame, grant))
        why = "commit: the grant's claim, revision, offer or seats are not the vote's, or late";
      else if ((fields.contains("revision") &&
                fields.at("revision") != picojson::value(double(m_attempt->revision))) ||
               (fields.contains("claim") && Text(fields, "claim") != m_attempt->claim) ||
               (grant.contains("claim") && Text(grant, "claim") != m_attempt->claim) ||
               (grant.contains("revision") &&
                grant.at("revision") != picojson::value(double(m_attempt->revision))) ||
               (grant.contains("offer") && Text(grant, "offer") != m_attempt->encoded))
        why = "commit: revision, claim or offer is not the vote's";
      if (!why.empty() || !Admit(value, &why))
      {
        if (!m_admission && m_attempt)
        {
          // A peer can already be opening its transport for the same start.
          // Notify it even though this machine rejected T before creating MeshRoom.
          SendRelayFrame(MeshRoom::FailureFrame(m_attempt->commit_digest, true));
          for (const auto& id : m_attempt->ids)
          {
            if (id == Text(m_welcome, "me"))
              continue;
            picojson::object msg{{"k", Value("void_all")}, {"v", Value("1")},
                                 {"to", picojson::value(id)},
                                 {"commit_digest", picojson::value(m_attempt->commit_digest)}};
            SendRelayFrame(Write({{"t", Value("msg")}, {"d", picojson::value(msg)}}));
          }
          if (auto lines = VoidLines("admission", 0, m_friend_room, m_attempt->revision))
            SayVoid(*lines);
        }
        return FailMesh(why);
      }
      if (m_admission->Revision() != m_attempt->revision)
        return FailMesh("commit: the admitted revision is not the vote's");
      TeamRoom::Playing();
      UpdateRoster(fields);
      if (!m_mesh)
        StartMeshRoom(m_welcome);
      return;
    }
    if (hosted)
    {
      if (type != "lobby")
        return;
      for (const char* key : {"full", "playing", "ready", "lifecycle"})
        if (fields.contains(key))
          m_welcome[key] = fields.at(key);
    }
    UpdateRoster(fields);
    CheckReady(fields, hosted);
  }

  // In the menu's room the vote is the player's Ready (TeamRoom::TakeAction sends it).
  bool HoldsVote() const
  {
    return TeamRoom::HoldVote(static_cast<s64>(m_attempt->revision), m_attempt->vote);
  }

  void CheckReady(const picojson::object& fields, bool hosted)
  {
    if (hosted)
    {
      if (!m_live)
        return;
      if (!m_requested.Running())
        RequestOffer();
    }
    // The room owner is independent of the playing host. Wait for the
    // service's ready set for this exact revision before asking it to begin.
    if (m_attempt && !m_began && !m_admission && fields.contains("revision") &&
        fields.at("revision") == picojson::value(double(m_attempt->revision)))
    {
      const auto ready = Get<picojson::array>(fields, hosted ? "ready" : "readyIds");
      const bool all = ready.size() == m_attempt->ids.size() &&
                       std::ranges::all_of(m_attempt->ids, [&](const auto& id) {
                         return std::ranges::find(ready, picojson::value(id)) != ready.end();
                       });
      if (all && !m_attempt_age.Running())
        m_attempt_age.Start();
      if (all && Text(m_welcome, "host") == Text(m_welcome, "me"))
      {
        if (CommitLate())
          return FailMesh("offer: no commit within 60 s of the offer");
        m_began = true;
        if (SendRelayFrame(Write({{"t", Value("begin")}, {"revision", fields.at("revision")},
                                  {"claim", picojson::value(m_attempt->claim)}})))
          return FailMesh("begin: could not send");
      }
    }
  }

  void StartMeshRoom(const picojson::object& welcome)
  {
    m_player = m_admission->Lineup().LocalPeer();
    m_mesh = std::make_unique<MeshRoom>(
        *m_admission, Clock::now(),
        [this](std::string_view text) { return SendRelayFrame(text); });
    m_mesh->Frame(picojson::value(welcome), Clock::now());
    if (m_mesh->Voided())
      return FailMesh(m_mesh->Why());
    if (!m_friend_room.empty() && m_mesh->HasAnnouncedPeer())
      PublishRoom();
  }

  void MeshFrame(std::string_view text)
  {
    if (m_mesh && m_mesh->Packet(text))
      return;
    const RoomFrame message(text);
    const auto& frame = message.Value();
    const auto& fields = frame.get<picojson::object>();
    const auto type = Text(fields, "t");
    if (type == "room-code")
      return RenewRoomCode(fields);
    const bool hosted = RoomOfFour();
    if (type == "match-result" || type == "matchVoid")
      return m_decisions.Frame(frame);
    if (type == "roomClosed" || type == "kicked")
    {
      // Rooms can keep this socket open while saving. Detach it now so neither
      // the farewell nor a subsequent close callback can send or rejoin.
      Disconnect();
      const bool kicked = type == "kicked";
      m_refused = kicked ? "removed" : "room_closed";
      return Fail(kicked ? "The host removed you from this room." : "The room was closed.",
                  "room_closed");
    }
    // A faster peer may reject its grant before our start arrives. Never carry
    // a delayed failure over to the next offer in the same room.
    const auto& msg = frame.get("d");
    if (!m_mesh && type == "msg" && msg.is<picojson::object>() &&
        (msg.get("k") == Value("failed") ||
         (msg.get("k") == Value("void_all") && msg.contains("commit_digest"))))
    {
      std::optional<uint8_t> peer;
      if (m_admission)
      {
        const auto& ids = m_admission->Ids();
        peer = MeshRoom::FailedPeer(frame, ids, ids[m_admission->Lineup().LocalPeer()],
                                    ::Common::BytesToHexString(m_admission->Config().commit_digest));
      }
      else if (m_attempt)
        peer = MeshRoom::FailedPeer(frame, m_attempt->ids, Text(m_welcome, "me"),
                                    m_attempt->commit_digest);
      else
        WARN_LOG_FMT(ROLLBACK, "omc: ignored mesh failure without a current offer");
      if (peer)
        AttemptFailed(fmt::format("peer {} refused the attempt before the mesh", *peer));
      return;
    }
    if (!m_friend_room.empty() && (!m_mesh || type == "start" || type == "omc1-commit" ||
                                   type == "omc1-offer" || type == "welcome" ||
                                   (hosted && type == "lobby")))
      return PrivateFrame(frame);
    if (!m_mesh)
    {
      if (type != "welcome" || !m_admission)
        return FailMesh(fmt::format("room: a {} before the mesh", FrameName(type)));
      return StartMeshRoom(fields);
    }
    if (!hosted && !m_friend_room.empty())
      UpdateRoster(fields);
    const bool announced = m_mesh->HasAnnouncedPeer();
    m_mesh->Frame(frame, Clock::now());
    if (m_mesh->Voided())
    {
      // The relay adapter can report a missing peer before MeshRoom visits the rows.
      // Never attribute a forwarded failed/void_all to its sender.
      if (m_handoff && !m_mesh->RoomConflict() && type != "msg" && type != "omc")
        m_handoff->NoteDeparture(frame.get("players"));
      return m_mesh->RoomConflict() ? FailMesh(m_mesh->Why()) : AttemptFailed(m_mesh->Why());
    }
    if (!m_friend_room.empty() && !announced && m_mesh->HasAnnouncedPeer())
      PublishRoom();
  }

  long long AskMesh(const char* type, picojson::object fields)
  {
    return RoomCall(type, Write(std::move(fields)), &Finder::MeshAnswer);
  }

  void MeshAnswer(const yg_result* result)
  {
    const auto fields = Parse(result->result_json);
    if (std::string_view(result->type) == "directAttach")
    {
      if (!m_mesh || result->id != m_attach)
        return;
      m_attach = 0;
      m_attached = true;
      if (result->ok)
        AttachChannel(fields);
      m_attach_failed = !result->ok || !m_channel;
      if (!m_attach_failed)
        m_channel->BeginMesh();
      return;
    }
    const double number = Get<double>(fields, "link");
    const u16 id = number > 0 && number <= 65535 && static_cast<u16>(number) == number ?
                       static_cast<u16>(number) :
                       0;
    for (uint8_t i = 0; m_mesh && i < OMC_MAX_PEERS; ++i)
    {
      auto& edge = m_edges[i];
      if (result->id != edge.ask || !m_mesh->Pending(i))
        continue;
      edge.ask = 0;
      if (!result->ok || !id)
        return m_mesh->Answer(i, {});
      if (std::ranges::any_of(m_edges, [id](const auto& other) {
            return other.link && other.link->Id() == id;
          }))
        return FailMesh("mesh: the app gave one link to two peers");
      edge.link = std::make_shared<YouGameLink>(m_channel, id, true);
      return;
    }
    if (result->ok && id)
      CloseLink(id, "expired mesh request");
  }

  void CheckMesh()
  {
    const auto now = Clock::now();
    m_mesh->Tick(now);
    if (m_mesh->Voided())
      return AttemptFailed(m_mesh->Why());
    if (m_handoff && m_handoff->void_all)
      return AttemptFailed("the match voided (the game's report says why)");
    if (!m_admission->Udp())
    {
      const bool direct = m_links && !ForceRelay() && m_given.expired() &&
                          (m_handoff || m_previous_mesh.expired());
      if (direct && !m_attached && !m_attach)
      {
        m_attach = AskMesh("directAttach", {});
        if (!m_attach)
          m_attach_failed = m_attached = true;
      }
      for (uint8_t i = 0; i < m_admission->Ids().size(); ++i)
      {
        auto& edge = m_edges[i];
        if (!m_mesh->Pending(i))
        {
          if (edge.link && !edge.link->Finished() &&
              edge.link->State() == YouGameChannel::State::Closed)
          {
            m_mesh->Closed(i);
            if (m_mesh->Voided())
              return AttemptFailed(m_mesh->Why());
          }
          continue;
        }
        if (!edge.age.Running())
          edge.age.Start();
        const auto* conn = ygnet__by_handle(m_net, m_conn);
        if (!direct || !conn || edge.age.Past(CONNECT_WAIT) || m_attach_failed)
        {
          m_mesh->Answer(i, {});
          continue;
        }
        if (!m_attached || edge.ask)
          continue;
        if (!edge.link)
        {
          picojson::object open;
          open["conn"] = picojson::value(double(conn->app));
          open["peer"] = picojson::value(m_admission->Ids()[i]);
          edge.ask = AskMesh("directOpen", std::move(open));
          if (!edge.ask)
            m_mesh->Answer(i, {});
          continue;
        }
        if (edge.link->State() == YouGameChannel::State::Closed)
          m_mesh->Answer(i, {});
        else if (edge.link->State() == YouGameChannel::State::Up)
        {
          auto link = YouGameLink::Give(edge.link);
          m_mesh->Answer(i, {link.ctx, link.send, link.read, link.done});
        }
      }
    }
    if (m_handoff || !m_mesh->Ready())
      return;
    // The CPU leaves a room after a void unless this finder settles it (HostedRoom).
    auto match = std::make_shared<MeshMatch>(m_admission, HostedRoom());
    match->names = m_mesh->Names();
    match->callbacks.struct_size = sizeof(match->callbacks);
    if (m_admission->Udp() ? !m_admission->OpenUdp(&match->callbacks) :
                             !m_mesh->Start(&match->callbacks))
      return FailMesh(m_admission->Udp() ? "mesh: the UDP transport could not open" :
                                           m_mesh->Why());
    for (uint8_t i = 0; i < OMC_MAX_PEERS; ++i)
    {
      if (m_edges[i].link && !m_mesh->Direct(i))
      {
        CloseLink(m_edges[i].link->Id(), "room relay selected");
        m_edges[i].link.reset();
      }
    }
    m_handoff = match;
    m_phase = Phase::Matched;
    m_matched_age.Start();
    s_peer_left = false;
    s_room_final = 0;
    News news{News::Kind::Matched, {}, m_player, {}, Me(), !m_queue_room.empty(),
              m_queue_room.empty() ? m_friend_room : m_queue_room, {}, std::move(match)};
    news.mode = m_search.mode;
    news.paired = !m_pair_id.empty();
    news.set = m_set;
    news.cup = m_cup;
    Tell(std::move(news));
  }

  // ---- the room ----

  void SendToPeer(const char* kind, const std::string& text = {})
  {
    if (m_conn == 0)
      return;
    picojson::object message, frame;
    message["k"] = Value(kind);
    message["v"] = picojson::value(text);
    frame["t"] = Value("msg");
    frame["d"] = picojson::value(std::move(message));
    const int error = ygnet_send(m_net, m_conn, Write(std::move(frame)).c_str());
    if (error != 0)
      WARN_LOG_FMT(ROLLBACK, "omc: YouGame: a message did not go out ({})", ygnet_strerror(error));
  }

  void Disconnect()
  {
    EndNoteWait();
    // Cleared first: the close this causes is not news.
    const int conn = std::exchange(m_conn, 0);
    omc_rr_socket(m_rr, 0);
    if (conn != 0)
      CloseSocket(conn);
  }

  void CloseSocket(int handle)
  {
    m_closing[handle].Start();
    const int error = ygnet_close(m_net, handle, 1000, "left");
    if (error)
      WARN_LOG_FMT(ROLLBACK, "omc: YouGame: close deferred ({})", ygnet_strerror(error));
  }

  // A Find a match pairing that never connected, whatever stopped it on either side: the player
  // hears why and searches again (the Status closes the stuck session), never waits at the select.
  void GiveUpStart(std::string_view reason, std::string_view why)
  {
    WARN_LOG_FMT(ROLLBACK, "omc: YouGame: search ended: {}", reason);
    if (m_ticket_request.empty())
      return Fail(std::string(why));
    NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: searching again: {}", why);
    Requeue();
    Tell({News::Kind::Status, SearchingLine()});
  }

  // `reason`: matchFailed's; worked out from the link answers when not given.
  // `found`: the menu's 2v2 search had its match (News::queued).
  void Fail(std::string message, const char* reason = nullptr, bool found = false)
  {
    if (m_switch)
      return FailSwitch("refused", message);
    // Logged so a test harness can tell a search YouGame ended (replaced, refused, closed) from one
    // that found nobody; the player sees the same words in the join panel.
    WARN_LOG_FMT(ROLLBACK, "omc: YouGame: search ended: {}",
                 m_search.mode == OnlineMode::Cup ? "tournament search ended" : message);
    if (!reason)
      reason = NoLinkReason();
    if (!reason)
      reason = "other";
    TellMatchFailed(message, reason);
    // A friend's room (an invite, a page's room) whose match failed to start: the panel offers to
    // try it again. Not a room that closed for good, or a sign-in that failed: trying again there
    // fails the same way.
    const bool retry =
        std::string_view(reason) != "room_closed" && std::string_view(reason) != "signin";
    TeamRoom::Failed(message);
    News failed{News::Kind::Failed, std::move(message)};
    failed.mode = m_search.mode;
    failed.paired = !m_pair_id.empty();
    failed.queued = found;
    failed.mesh = m_handoff;
    failed.refused = std::exchange(m_refused, {});
    // A room that ends with the match can still let this seat in for a moment.
    failed.returning = m_returning && (!m_returned.Running() || !m_returned.Past(RETURN_SETTLES));
    if (retry)
      failed.room = m_friend_room;
    Leave("search ended");
    Tell(std::move(failed));
  }

  std::set<long long> m_receipts;
  u64 m_generation = 0;
  std::map<long long, std::pair<u64, Answer>> m_calls;
  std::shared_ptr<RoomSwitch> m_switch;
  Clock::time_point m_switch_deadline{};
  bool m_switch_joining = false;
  ygnet* m_net = nullptr;
  std::weak_ptr<std::promise<void>> m_flush_leave;
  bool m_flush_farewell = false;
  bool m_connected = false;
  // The app sent controllers (yg-pads); the first line was logged. Set on libyg's reading thread.
  std::atomic<bool> m_pads = false, m_pads_said = false;
  // Puts the controller in use first for a lone local player. libyg's reading thread only.
  Orca::UX::AppPadOrder m_pad_order;
  // No YouGame app is running, and the online library answers in its place.
  bool m_without_app = false;
  bool m_no_broker = false;  // this search was asked with no broker: only YouGame's refusal is of use
  static constexpr const char* NO_BROKER =
      "Online play isn't available right now. Restart the YouGame app and try again.";
  bool m_signed_in = false;
  Age m_hello_age;
  bool m_wait_for_card = false;
  bool m_version_notice = false;
  bool m_find_after_hello = false;  // FindMatch asked for before hello
  OnlineSearch m_search;  // the mode searched in, and what the player typed for it
  bool m_room_redirected = false;  // only one mode change per typed join
  std::string m_private_room;  // the room m_search's code led to
  std::string m_private_code;  // its short code
  std::string m_refused;       // for News::refused, from the answer to Fail
  bool m_ticket_after_seat = false;  // the ticket waits for the seat, to name its player
  bool m_seat_before_ticket = false;  // it did: the ticket's answer asks for no other seat
  Age m_friend_wait;  // the friend isn't there yet: ask again after FRIEND_WAIT
  bool m_friend_wait_said = false;
  int m_not_ready = 0;  // times this search heard APP_NOT_READY
  bool m_newer_said = false;  // once per start
  std::shared_future<bool> m_newer_asked;  // no app: is a newer version out? Asked once per start
  std::string m_cup;  // prior games and bracket names, never the personal code
  std::string m_set;  // the go's `set`, as JSON
  bool m_set_refused = false;
  std::chrono::milliseconds m_set_retry = REJOIN_WAIT;
  std::string m_set_ticket;  // go.ticket until confirmed, void, expiration or teardown
  Age m_set_age;
  Age m_start_leave;  // The room has a bounded time to answer a failed Ranked start.
  bool m_start_leave_sent = false;
  std::string m_set_frame;  // the report or abort the room hasn't answered for good
  bool m_set_sent = false;  // m_set_frame went out on the open socket
  bool m_set_decided = false;  // "organizer" came first: only a finished report still goes, once
  std::deque<SetErrand> m_errands;
  Age m_find_wait;
  int m_hello_tries = 0;
  long long m_hello_retry = 0;

  Phase m_phase = Phase::Idle;
  // The newest question to the app: an answer to an older one is dropped.
  long long m_ask_id = 0;
  int m_conn = 0;
  u64 m_room_number = 0;
  std::string m_room_label;
  std::map<int, std::string> m_conn_rooms;  // Open through on_close, including closing sockets.
  std::map<int, Age> m_closing;  // Retain ownership across synchronous and async refusal.
  Age m_ping;
  // Why the connection is about to close, as its error said.
  std::string m_conn_error;

  // The player is on the sign-in page. m_ticket_request is sent once they are signed in.
  bool m_signing_in = false;
  std::string m_status;

  picojson::object m_ticket_request;
  TicketCapabilities m_ticket_caps;
  std::string m_ticket;
  Age m_ticket_age;
  // The friend's room this copy is in, or joining.
  std::string m_friend_room;
  // The room the queue picked; empty in a friend's room.
  std::string m_queue_room;
  std::string m_equiv;  // the go's replay-equivalence group (EquivOf)
  Age m_room_age;
  // Since "a match is ready": CONNECT_BY.
  Age m_matched_age;

  Signing::LocalPartner m_partner;
  omc_key m_seat_session{};
  // m_seat_session is the key the pending ticket named (omc_session), until the search is left.
  bool m_ticket_session = false;
  // A hosted seat is being asked for again (RefreshSeat) with an offer held in m_pending_offer.
  bool m_seat_refresh = false;
  std::shared_ptr<const omc_identity> m_seat;
  long long m_seat_ask = 0;
  // The seat for matches YouGame didn't find, once one was asked for.
  bool m_seat_wanted = false;
  omc_key m_prepared_session{};
  std::shared_ptr<const omc_identity> m_prepared;
  long long m_prepared_ask = 0;
  bool m_prepared_recordable = false;

  struct Edge
  {
    std::shared_ptr<YouGameLink> link;
    long long ask = 0;
    Age age;
  };
  std::array<Edge, OMC_MAX_PEERS> m_edges{};
  picojson::object m_declared;
  bool m_launch_only = false;
  std::optional<MeshPool> m_pool;
  std::string m_offer;  // Queue proposal. Private rooms retain the entire attempt below.
  std::optional<RoomOffer> m_attempt;
  // Only the active attempt may replay a vote. Older claims stay spent until Leave.
  std::set<std::string> m_signed_claims;
  std::optional<picojson::object> m_pending_offer;
  std::optional<DoublesRoster> m_live;
  // This seat's committed attempts in this room that ended void, in a row (CountAttempt), the
  // seats they had, and from the MAX_VOIDS_IN_A_ROW-th the wait before its next offer.
  int m_voids_in_a_row = 0;
  static constexpr int MAX_VOIDS_IN_A_ROW = 2;
  std::set<std::string> m_void_group;
  Age m_void_backoff;
  // From a hosted attempt's failure (AttemptFailed) until rooms' lobby settles it: ROOM_SETTLE.
  Age m_settle;
  std::string m_settle_why;
  // The report of an attempt this seat ended while it stayed in the room (VoidAndStay): a room
  // left before the CPU queues it still waits for it (EndRoom).
  std::shared_ptr<std::atomic<bool>> m_unreported;
  Age m_requested;
  Age m_attempt_age;  // From each distinct private offer until its commit.
  picojson::object m_welcome;
  // Why m_live is empty (ObserveDoubles), for an offer's FailMesh line.
  std::string m_not_live;
  std::string m_room_report;
  long long m_terminal_report = 0;  // Outlives Disconnect until the SDK reply or shutdown deadline.
  // A room left while the CPU still owned its attempt's report (EndRoom, EndParting).
  struct Parting
  {
    int conn = 0;
    const char* farewell = nullptr;
    std::shared_ptr<std::atomic<bool>> reported;
    Clock::time_point deadline;
  };
  std::optional<Parting> m_parting;
  bool m_began = false;
  RoomDecisions m_decisions;
  std::shared_ptr<const Admission> m_admission;
  std::unique_ptr<MeshRoom> m_mesh;
  std::shared_ptr<MeshMatch> m_handoff;
  std::weak_ptr<MeshMatch> m_previous_mesh;
  long long m_attach = 0;
  bool m_attached = false, m_attach_failed = false;

  // Frozen OMC0 two-player exchange.
  std::string m_me, m_peer;
  int m_player = -1;
  std::string m_code;

  // Whether the app offers links. The channel is this copy's for as long as the app is there.
  bool m_links = false;
  std::shared_ptr<YouGameChannel> m_channel;
  std::shared_ptr<YouGameLink> m_link;
  // The link the last match was given: a new one waits until that match lets go of it.
  std::weak_ptr<YouGameLink> m_given;
  long long m_link_ask = 0;
  Age m_link_age;
  // A link that opened but never came up gets one more try, asking the app for relay only.
  bool m_link_retried = false;
  // Whether each copy has a working link, empty until known. It is used only if both have.
  std::string m_my_link, m_peer_link;
  // The room relay (libomc): whether the room relays omc frames (its welcome's room.omc) and the
  // other copy can ("relay"). With both links settled and either one NO, the match goes through
  // the room. Made once, in Run, never freed (nor is this Finder).
  omc_room_relay* m_rr = nullptr;
  // A relayed packet that didn't go out was logged, once a match.
  bool m_relay_failed_send = false;
  // SendResult logged this relayed match's totals: omc_rr_end's line is dropped.
  bool m_relay_totals_said = false;
  // How this match's link last closed (its push's code), for the relay's why and matchFailed.
  std::string m_link_close;
  // Both copies have the join code; the match waits for the link.
  bool m_ready = false;
  // The room's connection dropped during a match, and is being opened again.
  Age m_dropped, m_rejoin;

  // The search's socket after go (accept=1): held for didnt-start until the match connects, or the
  // matchmaker's grace is over. m_proposal: the proposal go named.
  int m_held = 0;
  std::string m_proposal;
  Age m_go_age, m_held_ping;
  // 1v1: the proposal this search accepted, and the omc ticket rooms signed for it (its go's
  // signedTicket), which the match's seat carries (MatchMe). ForgetMatchTicket clears both.
  std::string m_pair_id;
  std::string m_accepted;
  std::vector<u8> m_match_ticket;
  // The queue's socket waits for the ticket session's seat (SEAT_PROOF_WAIT at most).
  bool m_connect_after_seat = false;
  Age m_seat_proof_wait;
  // The match's session connected: never didnt-start for it.
  bool m_match_connected = false;
  // The room said it is ending for everyone (roomClosed, ended), ahead of its close code.
  bool m_room_ending = false;
  // The match's other player has gone (PeerGone): JoinRoom takes this room's join again.
  bool m_peer_gone = false;
  // A join for this room after its other player went, held for the game's Leave(MATCH_OVER).
  std::string m_lobby_join;
  // A later Leave can run before the posted lobby join, even when already idle.
  u64 m_leave_generation = 0;
  // WaitInRoom's join: Begin tells no Status, so the lobby's panel stays as it is.
  bool m_quiet_status = false;
  // This search is WaitInRoom's, and since when it is back in the room.
  bool m_return_next = false, m_returning = false;
  Age m_returned;
  // Only set during the synchronous write in ygnet_open.
  bool m_accept_open = false;
  // The search speaks the open queue protocol: a proposal or a `type` frame arrived on it.
  bool m_opted_in = false;
  // didnt-start went out: a fresh search starts when the matchmaker closes the held socket.
  bool m_requeueing = false;
  Age m_requeue_age;
  // The search's socket dropped, since then; and the next try to open it again.
  Age m_search_drop, m_redial, m_expired_wait;
  bool m_direct_retry = false;
  bool m_renewed_search = false;
};

Finder& TheFinder()
{
  static Finder* const finder = new Finder;
  return *finder;
}

bool TakePadLine(std::string_view line)
{
  return TheFinder().TakeLineNow(line);
}

void Post(std::function<void()> call)
{
  if (!Common().started)
    return;
  {
    std::lock_guard lock(Common().mutex);
    Common().calls.push_back(std::move(call));
  }
  Common().wake.notify_one();
}

// Post, counting a search asked for with its call, under the same lock (Searching).
void PostSearch(std::function<void()> call)
{
  if (!Common().started)
    return;
  {
    std::lock_guard lock(Common().mutex);
    // A pending miss may queue a press, but a refused session cannot even appear searching.
    if (const auto audit = Common().audit.lock(); audit && audit->Finished() &&
        !audit->OnlineAllowed())
      return;
    ++Common().finds_asked;
    Common().calls.push_back(std::move(call));
  }
  Common().wake.notify_one();
}
// All frontends finish the emulation thread here, after its last record write.
// The finder and SDK each have a FIFO. An answered request after the saved notice
// proves that both queues reached the host before yg_shutdown can discard lines.
void DrainRecords(Core::State state)
{
  if (state != Core::State::Uninitialized)
    return;
  const auto leave_deadline = std::exchange(Common().leave_deadline, Clock::time_point::max());
  if (!CanSignOut() || !Common().saved.exchange(false))
    return;
  // A standalone record may share this shutdown with the last network sends.
  const auto deadline = std::min(leave_deadline, Clock::now() + 250ms);
  Post([] {
    if (!yg_call("replayDrain", "{}", 0.24,
                 [](void*, const yg_result*) { Common().drained = true; }, nullptr))
      Common().drained = true;
  });
  // Never join a blocked filesystem, connection or token refresh on the exit path.
  Common().finished.wait_until(deadline);
}

std::string DeclaredPool()
{
  if (ReplayAsked() || Rollback::ReplayStream::ProductMode() || Orca::Mod::LocalPackRequested())
    return {};
  const std::string pool = EnvVar("OMC_POOL");
  if (ValidPool(pool))
    return pool;
  // An embedded listing must explicitly opt in, even beside a native build's manifest.
  if (Orca::Bridge::Ready())
    return {};

  std::vector<std::string> folders{File::GetExeDirectory()};
#ifdef __APPLE__
  folders.push_back(File::GetBundleDirectory() + "/..");
  folders.push_back(File::GetBundleDirectory() + "/Contents/Resources");
#endif
  for (const std::string& folder : folders)
  {
    std::string text;
    if (!File::ReadFileToString(folder + "/yougame-native.json", text))
      continue;
    const auto modes = Get<picojson::array>(Parse(text), "modes");
    for (const auto& mode : modes)
    {
      if (!mode.is<picojson::object>())
        continue;
      const auto& fields = mode.get<picojson::object>();
      const std::string declared = Text(fields, "pool");
      if (Text(fields, "id") == "unranked" && ValidPool(declared))
        return declared;
    }
    break;
  }
  return {};
}

void OverlayPush(const picojson::object& push)
{
  if (push.contains("slug"))
  {
    const std::string game = EnvVar("YOUGAME_GAME");
    if (!game.empty() && Text(push, "slug") == game && Text(push, "cmd") == "leave")
      Orca::Online::RequestLeave();
    return;
  }
  const std::string type = Text(push, "type");
  if (type == "leave")
    Orca::Online::RequestLeave();
  else if (type == "join")
  {
    const std::string room = Text(push, "room");
    if (room.size() >= 6 && room.size() <= 12 &&
        room.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789") == std::string::npos)
      Orca::Online::RequestJoin(room);
  }
}
}  // namespace

bool ArmedByBuild()
{
  return !DeclaredPool().empty();
}

bool HostedPool()
{
  return Orca::Bridge::Ready() && (ArmedByBuild() || (!ReplayAsked() && MeshRequested()));
}

bool CanSwitchRooms()
{
  if (!Orca::Bridge::Ready() || !ArmedByBuild())
    return false;
  const auto path = SelectLivePath(false);
  return path == LivePath::HostedMesh ||
         (path == LivePath::Standard && EnvVar("OMC_HOST").empty() &&
          EnvVar("OMC_JOIN").empty() && EnvVar("OMC_SECRET").empty());
}

bool OutOfDate(std::string_view refused)
{
  return refused == "update_required" || refused == "old_build" || refused == "build_replaced";
}

// This copy's site and listing.
static std::pair<std::string, std::string> Listing()
{
  // The app names both. A copy started on its own has this build's.
  std::string site = Orca::Net::ConfiguredRoomSite(EnvVar("ORCA_SITE"), false);
  if (site.empty())
    site = YOUGAME_STAGING ? "https://staging.yougame.co" : "https://yougame.co";
  std::string slug = EnvVar("YOUGAME_GAME");
  if (slug.empty() || slug.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != slug.npos)
    slug = YOUGAME_GAME_SLUG;
  return {std::move(site), std::move(slug)};
}

std::string OutOfDateLine()
{
  const auto [site, slug] = Listing();
  return fmt::format("This version is out of date. Get the new one at {}/g/{}.",
                     site.substr(std::string_view("https://").size()), slug);
}

bool PoolSearches(bool ranked)
{
  return HostedPool() && ModeReady(ranked ? OnlineMode::Ranked : OnlineMode::Unranked);
}

static std::atomic<u32> s_modes_for_tests = 0;  // a bit per OnlineMode

void AllModesForTests(bool on)
{
  s_modes_for_tests = on ? ~0u : 0u;
}

void SwitchOnForTests(OnlineMode mode)
{
  s_modes_for_tests |= 1u << static_cast<u32>(mode);
}

bool ModeReady(OnlineMode mode)
{
  if (!Started())
    return mode == OnlineMode::Unranked;
  const u32 bit = 1u << static_cast<u32>(mode);
  if (!ModeOn(mode) && !(s_modes_for_tests & bit))
    return false;
  std::lock_guard lock(Common().mutex);
  if (!(Common().menu_modes & bit))
    return false;
  if (mode == OnlineMode::Unranked)
    return true;
  // Four players also need to know who signs their grant.
  if (Info(mode).protocol == "omc-1:" && !Common().app_issuer_ok)
    return false;
  return Common().app_pools.contains(std::string(Info(mode).ticket_mode));
}

bool Searching()
{
  if (!Started())
    return false;
  const u64 reported = Common().finds_reported;
  {
    std::lock_guard lock(Common().mutex);
    if (Common().finds_asked != reported)
      return true;
  }
  return Common().searching;
}

static std::atomic<bool> s_overlay_leave_for_tests = false;

void OverlayLeaveForTests()
{
  s_overlay_leave_for_tests = true;
}

bool TakeOverlayLeave()
{
  if (s_overlay_leave_for_tests.exchange(false))
    return true;
  return Started() && Common().hosted && Orca::Online::TakeLeaveRequest();
}

void Start(const yg_host* online_for_tests, std::string_view mesh_test_fingerprint)
{
  const auto audit = Orca::BootAudit::SessionAudit();
  {
    std::lock_guard lock(Common().mutex);
    Common().audit = audit;
  }
  if (Started())
    return;
  s_injected_host = online_for_tests != nullptr;
  Common().hosted = Orca::Bridge::Ready();
  Common().room = HostedRoom::Launch();
  Common().room.pool = DeclaredPool();
  // A committed OMC1 launch needs the bridge for results without entering
  // the OMC0 finder or declaring a singles pool.
  if (Common().hosted && Common().room.pool.empty() && !MeshRequested())
    return;
  if (Common().room.pool.empty())
    Common().room.pool = DEFAULT_POOL;  // Explicit standalone menu without a declaration.
  Common().by_app = EnvVar("YOUGAME_STDIO") == "1";
  if (s_injected_host && (!Common().by_app || Common().hosted))
    Common().mesh_test_fingerprint = mesh_test_fingerprint;
  if (Common().hosted || !Common().by_app)
    Common().online = online_for_tests ? online_for_tests : yg_online_host();
  if (Common().hosted)
  {
    Orca::Status::StartAsyncOutput();
    Orca::Bridge::SetPushHandler(OverlayPush);
  }
  if (!Common().by_app)
  {
    if (Common().online && Records::KeepEveryMatch())
    {
      std::error_code ec;
      auto user = std::filesystem::absolute(StringToPath(File::GetUserPath(D_USER_IDX)), ec);
      if (!ec)
      {
        if (!user.has_filename())
          user = user.parent_path();
        yg_online_replay_root(PathToString(user.parent_path()).c_str());
        Common().on_stop = Core::AddOnStateChangedCallback(DrainRecords);
      }
    }
  }
  if (!Common().by_app && !Common().online)
    return;
  Common().started = true;
  // Only a miss waits. The process-wide finder must not keep a boot's audit alive.
  std::thread([pending = audit]() mutable {
    if (!Orca::BootAudit::WaitForOnline(pending))
      return;
    pending.reset();
    TheFinder().Run();
  }).detach();
}

bool Started()
{
  return Common().started;
}

bool StartedByApp()
{
  return Started() && Common().by_app;
}

bool CanSignOut()
{
  return Common().can_sign_out;
}

std::string PlayerName()
{
  std::lock_guard lock(Common().mutex);
  return Common().player_name;
}

bool CanRecord()
{
  std::lock_guard lock(Common().mutex);
  return !Common().by_app && CanSignOut() && Common().can_record_match;
}

void RecordSaved(std::string name, std::shared_ptr<u8> bytes, size_t size)
{
  Post([name = std::move(name), bytes = std::move(bytes), size] {
    u8 digest[32];
    omc_sha256(bytes.get(), size, digest);
    const std::string line = fmt::format(R"(yg {{"omr":"{}","sha256":"{}"}})", name,
                                         ::Common::BytesToHexString(digest));
    yg_write_line(line.data(), line.size());
  });
  Common().saved = true;
}

void PostForTests(void (*call)())
{
  Post(call);
}

void RepeatHelloForTests()
{
  if (s_injected_host)
    Post([] { yg__send_hello_line(1); });
}

void AdvanceRoomTimeForTests(Clock::duration elapsed)
{
  Post([elapsed] { TheFinder().AdvanceRoomTimeForTests(elapsed); });
}

int QuitCallsForTests()
{
  return s_quit_calls.load(std::memory_order_relaxed);
}

int LeaveCallsForTests()
{
  return s_leave_calls.load(std::memory_order_relaxed);
}

HostedRoom CommittedRoomForTests()
{
  std::lock_guard lock(Common().mutex);
  return Common().room;
}

int DiscardedRoomCallsForTests()
{
  return s_discarded_room_calls.load(std::memory_order_relaxed);
}

bool HasPendingMeshForTests()
{
  std::lock_guard lock(Common().mutex);
  return std::ranges::any_of(Common().news, [](const News& news) { return news.mesh != nullptr; });
}

std::string LastRoomFailureForTests()
{
  std::lock_guard lock(s_failure_mutex);
  return s_last_failure;
}

void SignOut()
{
  Post([] { TheFinder().SignOut(); });
}

bool CheckingFiles()
{
  if (!Started())
    return false;
  const auto audit = Orca::BootAudit::SessionAudit();
  return audit && !audit->CacheHit() && !audit->Finished();
}

void FindMatch()
{
  FindMatch(OnlineSearch{});
}

void FindMatch(OnlineSearch search)
{
  PostSearch([search = std::move(search)] { TheFinder().SearchIn(search); });
}

std::string TicketTextForTests(OnlineMode mode, const std::string& run_pool, bool hosted,
                               std::string code, std::string_view hello, bool paired)
{
  auto request = TicketRequest(nullptr, PoolFor(mode, run_pool), hosted, mode);
  AddMeeting(request, {mode, std::move(code)});
  if (paired)
    request["omc_pair"] = picojson::value(picojson::object{});
  return WriteTicket(std::move(request), mode, TicketCapabilities::Read(Parse(hello)));
}

bool MeetsForTests(OnlineMode mode, const std::string& code, const std::string& answer)
{
  auto request = TicketRequest(nullptr, "omc-0:pplus", true, mode);
  AddMeeting(request, {mode, code});
  return Meets(Info(mode).code, request, Parse(answer));
}

std::string TakeCupCode()
{
  std::lock_guard lock(Common().mutex);
  return std::exchange(Common().cup_code, {});
}

bool HasCupCode()
{
  std::lock_guard lock(Common().mutex);
  return !Common().cup_code.empty();
}

void CupCodeForTests(std::string code)
{
  std::lock_guard lock(Common().mutex);
  Common().cup_code = std::move(code);
}

std::string RoomCode()
{
  std::lock_guard lock(Common().mutex);
  return Common().room_code;
}

u64 RoomCodeUntil(std::string_view code)
{
  std::lock_guard lock(Common().mutex);
  return Common().room_code == code ? Common().room_until : 0;
}

std::string RoomHostName()
{
  std::lock_guard lock(Common().mutex);
  return Common().room_host_name;
}

int SetCallsForTests()
{
  return s_set_calls.load(std::memory_order_relaxed);
}

void SendSet(std::string frame)
{
  s_set_calls.fetch_add(1, std::memory_order_relaxed);
  Post([frame = std::move(frame)] { TheFinder().SendSet(frame); });
}

int FailedStartCallsForTests()
{
  return s_failed_start_calls.load(std::memory_order_relaxed);
}

void LeaveFailedStart(std::string id)
{
  s_failed_start_calls.fetch_add(1, std::memory_order_relaxed);
  Post([id = std::move(id)] { TheFinder().LeaveFailedStart(id); });
}

bool SetRoomLost(std::string_view id)
{
  std::lock_guard lock(Common().mutex);
  return !id.empty() && Common().lost_set == id;
}

std::string TakeSetResult()
{
  std::lock_guard lock(Common().mutex);
  auto& results = Common().set_results;
  if (results.empty())
    return {};
  std::string result = std::move(results.front());
  results.pop_front();
  return result;
}

bool WaitingForSetNote(u64 now_us)
{
  std::lock_guard lock(Common().mutex);
  const auto& note = Common().set_note;
  return !Common().waiting_for_void.Past(FAILED_START_WAIT) ||
         (note.reason == RankedSetNote::Reason::None && note.result_us != 0 &&
          now_us < note.result_us + 500'000);
}

void SetNoteForTests(RankedSetNote note)
{
  std::lock_guard lock(Common().mutex);
  Common().set_note = std::move(note);
}

RankedSetNote TakeSetNote()
{
  std::lock_guard lock(Common().mutex);
  return std::exchange(Common().set_note, {});
}

void SetJoinCode(std::string code)
{
  Post([code = std::move(code)] { TheFinder().SetJoinCode(code); });
}

void Requeue()
{
  PostSearch([] { TheFinder().Requeue(); });
}

void WaitInRoom(std::string room)
{
  if (!Started())
    return;
  Post([room = std::move(room)] { TheFinder().WaitInRoom(room); });
}

void RetryRoom(std::string room)
{
  Post([room = std::move(room)] { TheFinder().RetryRoom(room); });
}

void Connected()
{
  Post([] { TheFinder().Connected(); });
}

void SendResult(std::span<const u8> receipt)
{
  Post([receipt = Common::BytesToHexString(receipt)] { TheFinder().SendResult(receipt); });
}

void PrepareSeat()
{
  if (!Started())
    return;
  {
    std::lock_guard lock(Common().mutex);
    if (!Common().seat_asked)
      Common().seat_deadline = Clock::now() + SEAT_WAIT;
    Common().seat_asked = true;
  }
  Post([] { TheFinder().PrepareSeat(); });
}

std::shared_ptr<const omc_identity> MatchSeat()
{
  if (!Started())
    return nullptr;
  std::unique_lock lock(Common().mutex);
  Common().seat_wake.wait_until(lock, Common().seat_deadline, [] { return !Common().seat_asked; });
  const std::shared_ptr<const omc_identity> seat = Common().seat;
  Common().can_record_match = false;
  lock.unlock();
  if (!seat || seat->n_seats == 0 || seat->seats[0].not_after <= Unix() + 60)
    return nullptr;
  auto renewed = Signing::Renew(*seat);
  if (StartedByApp())
    return renewed;
  lock.lock();
  Common().can_record_match = renewed && seat == Common().seat && Common().prepared_recordable;
  return renewed;
}

FriendWatch Watching()
{
  return Common().watch.Current();
}

void Leave(std::string_view why)
{
  s_leave_calls.fetch_add(1, std::memory_order_relaxed);
  TeamRoom::Leave();  // the page too, whichever button it was
  if (!Started())
    return;
  std::vector<News> dropped;
  {
    std::lock_guard lock(Common().mutex);
    Common().can_record_match = false;
    ++Common().left;
    dropped.swap(Common().news);
  }
  for (const auto& news : dropped)
    Drop(news);
  s_peer_left.store(false, std::memory_order_relaxed);
  s_room_final.store(0, std::memory_order_relaxed);
  Post([why = std::string(why)] {
    TheFinder().Leave(why);
    std::lock_guard lock(Common().mutex);
    ++Common().left_done;
  });
}

void SwitchRoom(std::shared_ptr<RoomSwitch> request)
{
  if (!CanStartOnline())
  {
    Orca::Online::FinishRoomSwitch(*request, "refused");
    return;
  }
  Leave("switching rooms");  // Includes pending handoffs and their voids, before the next ticket.
  if (!Started())
  {
    Orca::Online::FinishRoomSwitch(*request, "unsupported");
    return;
  }
  Post([request = std::move(request)] { TheFinder().SwitchRoom(request); });
}

void SayVoid(std::string_view lines)
{
  // Admission can fail before match-on. Always emit the closing match-off.
  s_said_match.store(false, std::memory_order_relaxed);
  const bool hosted = Started() && Common().hosted;
  const auto say = [pair = std::string(lines), hosted] {
    std::string_view remaining(pair);
    while (!remaining.empty())
    {
      const auto end = remaining.find('\n');
      if (end == std::string_view::npos)
        return;
      if (hosted)
        Orca::Status::Line(remaining.substr(0, end));
      else
        yg_write_line(remaining.data(), end + 1);
      remaining.remove_prefix(end + 1);
    }
  };
  if (hosted || StartedByApp())
    say();
  else
    Post(say);
}

void Reported(std::shared_ptr<std::atomic<bool>> attempt, bool counted)
{
  // FIFO after SendResult's call and any posted SayVoid lines.
  Post([attempt = std::move(attempt), counted] {
    attempt->store(true);
    TheFinder().AttemptReported(attempt, counted);
    TheFinder().EndParting(false);
  });
}

void SetCardReadForTests(std::shared_future<std::string> read)
{
  s_card_read_for_tests = std::move(read);
}

void SetNewerVersionForTests(std::function<int(const std::string& url, std::string* body)> get)
{
  s_by_file_for_tests = std::move(get);
}

void SetCardFingerprintForTests(std::string hex)
{
  TestCardFingerprint() = std::move(hex);
}

void SetReportWaitForTests(Clock::duration wait)
{
  s_report_wait.store(wait.count(), std::memory_order_relaxed);
}

void FlushLeave(Clock::time_point deadline, bool farewell)
{
  if (!Started())
    return;
  Common().leave_deadline = deadline;
  auto done = std::make_shared<std::promise<void>>();
  auto sent = done->get_future();
  Post([done, farewell] { TheFinder().FlushLeave(done, farewell); });
  sent.wait_until(deadline);
}

void SayMatch(bool on)
{
  // Not ON/OFF: the build defines those as macros.
  constexpr std::string_view MATCH_ON = "yg {\"match\":1}\n", MATCH_OFF = "yg {\"match\":0}\n";
  const std::string_view line = on ? MATCH_ON : MATCH_OFF;
  if (s_said_match.exchange(on, std::memory_order_relaxed) == on)
    return;
  const auto say = [line, on] {
    if (yg_write_line(line.data(), line.size()) == 0)
      NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: told the app the match is {}", on ? "on" : "over");
  };
  if (Started() && Common().hosted)
  {
    if (on)
      Common().played = true;
    Orca::Status::Line(line.substr(0, line.size() - 1));
  }
  else if (StartedByApp())
    say();
  else
    Post(say);
}

void QuitToApp()
{
  NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: back to lobby: the game stops for the app's page");
  s_quit_calls.fetch_add(1, std::memory_order_relaxed);
  Host_Message(HostMessageID::WMUserStop);
}

bool TakePeerLeft()
{
  return s_peer_left.exchange(false, std::memory_order_relaxed);
}

std::string TakeRoomClosed()
{
  const char* words = RoomFinalWords(s_room_final.exchange(0, std::memory_order_relaxed));
  return words ? words : "";
}

std::vector<News> Take()
{
  std::lock_guard lock(Common().mutex);
  for (const News& news : Common().news)
  {
    if (!Common().by_app && news.kind == News::Kind::Matched)
      Common().can_record_match = news.me && news.me == Common().recording_seat.lock();
  }
  return std::exchange(Common().news, {});
}
}  // namespace Omc::YouGame
