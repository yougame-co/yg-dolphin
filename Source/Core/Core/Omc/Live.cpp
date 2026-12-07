// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// A match against another build, through libomc's session (omc/session.h). Everything here runs on
// the CPU thread. The other build may be any: what comes from it is checked before the game gets it.

#include "Core/Omc/Match.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <future>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <picojson.h>

#include "Common/FileUtil.h"
#include "Common/HttpRequest.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/CPU.h"
#include "Core/Omc/CardFingerprint.h"
#include "Core/Omc/Guest.h"
#include "Core/Omc/JoinPanel.h"
#include "Core/Omc/LoadWait.h"
#include "Core/Omc/LocalPad.h"
#include "Core/Omc/Picks.h"
#include "Core/Omc/QueueRules.h"
#include "Core/Omc/SecondSeat.h"
#include "Core/Omc/SelectExit.h"
#include "Core/Omc/Signing.h"
#include "Core/Omc/YouGameMatch.h"
#include "Core/Orca/UX/Overlay.h"
#include "Core/Rollback/OnlineMatch.h"
#include "Core/Rollback/SessionPort.h"
#include "Core/System.h"
#include "omc/session.h"
#include "omc/udp.h"
#include "InputCommon/GCPadStatus.h"
#include "VideoCommon/OnScreenDisplay.h"

namespace Omc
{
namespace
{
constexpr u32 FRAME_US = 16683;
constexpr u32 PACKET_WAIT_US = 2000;
constexpr u64 LINGER_US = 1'000'000;
constexpr u64 WAITING_US = 5'000'000, WAITING_AFTER_US = 500'000;
constexpr u32 ALONE_FRAMES = 120;
constexpr u32 MEET_US = 30'000'000;  // for a player YouGame found, who is there now or never
constexpr int MAX_PACKETS = 200;  // read at once
constexpr u8 MAX_PREDICTION = 7;
constexpr const char* MODE = OMC_BPP0_1V1;
constexpr int MESSAGE_MS = 8000;

using Cause = QueueRules::Cause;

template <auto Free>
struct Deleter
{
  template <typename T>
  void operator()(T* p) const
  {
    Free(p);
  }
};

using UdpPtr = std::unique_ptr<omc_udp, Deleter<omc_udp_free>>;
using RecordPtr = std::unique_ptr<omc_record, Deleter<omc_record_free>>;

class Live final : public Match
{
public:
  Live()
      : m_menu(!EnvVar("OMC_MENU").empty()), m_out(EnvVar("OMC_OUT"))
  {
    // Every match signs its result, so YouGame is asked for this player's seat whatever starts it.
    YouGame::Start();
    YouGame::PrepareSeat();
    const bool matchmade = !m_menu && !EnvVar("OMC_SECRET").empty();
    if (m_menu)
      JoinPanel::Ask();
    else if (const char* error =
                 matchmade ? Open("", EnvVar("OMC_MACHINE") == "0", true) :
                             Open(EnvVar("OMC_JOIN"), EnvVar("OMC_JOIN").empty()))
    {
      Fail(error);
      return;
    }
    // Both sides must have the same gameplay files. Reading the card takes a few seconds.
    m_reading = std::async(std::launch::async, [this] { return OwnFingerprint(); });
  }

private:
  static u32 Number(const char* name, u32 otherwise)
  {
    const std::string value = EnvVar(name);
    return value.empty() ? otherwise : static_cast<u32>(std::strtoul(value.c_str(), nullptr, 10));
  }

  // Every match signs its result: as the player its launcher handed it (omc-client, whose ticket names
  // that player), else as the player YouGame names, else as this computer's guest.
  void Sign()
  {
    if (!m_me)
    {
      int handed = 1;
      m_me = Signing::Handed(OMC_BPP0_PROFILE, &handed);
      if (m_me)
        NOTICE_LOG_FMT(ROLLBACK, "omc: this match's result is signed as the player omc-client handed");
      else if (handed < 0)
        WARN_LOG_FMT(ROLLBACK, "omc: the seat omc-client handed doesn't check; not using it");
    }
    if (!m_me)
      m_me = YouGame::MatchSeat();
    if (!m_me)
    {
      const auto key = Signing::GuestKey(File::GetUserPath(D_USER_IDX) + "Omc/guest.key");
      m_me = key ? Signing::Guest(*key, OMC_BPP0_PROFILE, static_cast<u64>(std::time(nullptr))) :
                   nullptr;
      if (m_me)
        NOTICE_LOG_FMT(ROLLBACK, "omc: this match's result is signed as a guest");
      else
        WARN_LOG_FMT(ROLLBACK, "omc: no key here to sign this match's result");
    }
    // A matchmade match carries the matchmaker's signed ticket, so its receipt names who matched it.
    if (m_me && m_me->ticket_len == 0)
    {
      const std::vector<u8> ticket = SessionTicket();
      if (!ticket.empty())
      {
        if (auto with = Signing::WithTicket(*m_me, ticket))
        {
          m_me = std::move(with);
          NOTICE_LOG_FMT(ROLLBACK, "omc: the result carries the matchmaker's ticket ({} bytes)",
                         ticket.size());
        }
      }
    }
    // The next match's.
    YouGame::PrepareSeat();
  }

  // Their seats, before the match counts. A wrong one only means no result; the match still plays.
  static void CheckTheirSeats(const omc_peer_info& peer)
  {
    omc_identity them{};
    const bool shown = peer.identity &&
                       omc_identity_read(&them, peer.identity, peer.identity_len) == 0;
    switch (Signing::Check(shown ? &them : nullptr, OMC_BPP0_PROFILE,
                           static_cast<u64>(std::time(nullptr))))
    {
    case Signing::Seats::None:
      NOTICE_LOG_FMT(ROLLBACK, "omc: the other player shows no seat, so no signed result");
      break;
    case Signing::Seats::Wrong:
      WARN_LOG_FMT(ROLLBACK, "omc: the other player's seat doesn't check: no result will count");
      break;
    case Signing::Seats::Good:
      NOTICE_LOG_FMT(ROLLBACK, "omc: the other player's seat checks, {}",
                     them.seats[0].n_vouchers > 0 ? "with an account" : "as a guest");
      break;
    }
  }

  static std::vector<u8> FromHex(const std::string& hex)
  {
    std::vector<u8> out;
    if (hex.size() % 2 != 0)
      return out;
    for (std::size_t i = 0; i < hex.size(); i += 2)
    {
      char* end = nullptr;
      const std::string pair = hex.substr(i, 2);
      const unsigned long b = std::strtoul(pair.c_str(), &end, 16);
      if (end != pair.c_str() + 2)
        return {};
      out.push_back(static_cast<u8>(b));
    }
    return out;
  }

  // A matchmaker's go (omc-client -matchmade): OMC_SECRET (hex), OMC_MACHINE (0 hosts),
  // OMC_UDP_PORT, OMC_PEERS (comma separated, best first), OMC_RELAY, OMC_RELAY_KEY (hex) and
  // OMC_TICKET_ID (hex). Both sides send at once, which opens both routers; the relay carries it
  // when a direct path can't.
  const char* OpenMatchmade(std::vector<u8>* secret)
  {
    *secret = FromHex(EnvVar("OMC_SECRET"));
    const std::string machine = EnvVar("OMC_MACHINE");
    if (secret->size() < OMC_SECRET || (machine != "0" && machine != "1") ||
        EnvVar("OMC_UDP_PORT").empty())
      return "the matchmaker's go can't be read";
    m_udp.reset(omc_udp_open(static_cast<u16>(Number("OMC_UDP_PORT", 0))));
    if (!m_udp)
      return "the port can't be opened";
    std::vector<std::string> peers;
    const std::string list = EnvVar("OMC_PEERS");
    for (std::size_t at = 0; at <= list.size();)
    {
      const std::size_t comma = std::min(list.find(',', at), list.size());
      if (comma > at)
        peers.push_back(list.substr(at, comma - at));
      at = comma + 1;
    }
    std::vector<const char*> addresses;
    for (const std::string& peer : peers)
      addresses.push_back(peer.c_str());
    const int n = static_cast<int>(std::min<std::size_t>(addresses.size(), 4));
    const bool direct = n > 0 && omc_udp_peers(m_udp.get(), addresses.data(), n) == 0;
    bool relay = false;
    if (const std::string address = EnvVar("OMC_RELAY"); !address.empty())
    {
      const std::vector<u8> id = FromHex(EnvVar("OMC_TICKET_ID"));
      const std::vector<u8> key = FromHex(EnvVar("OMC_RELAY_KEY"));
      const int seat = machine == "0" ? 0 : 1;
      relay = omc_udp_relay(m_udp.get(), address.c_str(), id.data(), id.size(), seat, key.data(),
                            key.size()) == 0;
    }
    if (!direct && !relay)
      return "the matchmaker's go has no way to reach the other player";
    NOTICE_LOG_FMT(ROLLBACK, "omc: matchmade as machine {}: {} direct address(es){}", machine,
                   direct ? n : 0, relay ? ", relay" : "");
    return nullptr;
  }

  // `join`: the other side's code, or with a link the one both have. `matchmade`: a matchmaker's go
  // in the environment instead. nullptr, or what is wrong.
  const char* Open(const std::string& join, bool host, bool matchmade = false)
  {
    m_host = host;
    m_left_select = false;
    SelectExit::Stop();
    m_play = static_cast<u8>(Number("OMC_PORT", m_host ? 0 : 1));
    const std::string record = EnvVar("OMC_RECORD");
    if (!record.empty() && !LoadRecord(record))
      return "OMC_RECORD can't be played";

    m_code.fill(0);
    std::vector<u8> secret(OMC_SECRET);
    if (matchmade)
    {
      if (const char* error = OpenMatchmade(&secret))
        return error;
    }
    else if (m_link.ctx)
    {
      if (omc_code_secret(join.c_str(), secret.data()) != 0)
        return "that is not a join code";
    }
    else
    {
      m_udp.reset(m_host ? omc_udp_host(static_cast<u16>(Number("OMC_HOST", 0)), nullptr,
                                        m_code.data()) :
                           omc_udp_join(join.c_str()));
      if (!m_udp)
        return m_host ? "the port can't be opened" : "that is not a join code";
      std::memcpy(secret.data(), omc_udp_secret(m_udp.get()), secret.size());
    }

    omc_config config{};
    config.host = m_host;
    config.secret = secret.data();
    config.secret_len = secret.size();
    config.profile = OMC_BPP0_PROFILE;
    config.build = "orca";
    config.input_bytes = OMC_BPP0_PAD_BYTES;
    config.first_frame = OMC_BPP0_START_FRAME;
    config.hash_every = OMC_BPP0_EVERY;
    config.frame_us = FRAME_US;
    m_delay = Number("OMC_DELAY", m_record ? 0 : 1);
    config.delay = static_cast<u8>(m_delay);
    config.max_prediction = MAX_PREDICTION;
    config.send = SendPacket;
    config.ctx = this;
    config.check = omc_bpp0_check;
    config.clean = omc_bpp0_clean;
    config.meet_us = (m_link.ctx || matchmade) ? MEET_US : 0;
    Sign();
    config.me = m_me.get();
    config.unix_time = static_cast<u64>(std::time(nullptr));
    m_session.reset(omc_session_new(&config));
    if (!m_session && config.me)
    {
      WARN_LOG_FMT(ROLLBACK, "omc: this player can't sign the match's result");
      config.me = nullptr;
      m_session.reset(omc_session_new(&config));
    }
    if (!m_session)
      return "the session can't be opened";
    if (m_host && !matchmade)
      NOTICE_LOG_FMT(ROLLBACK, "omc: join code {}", m_code.data());
    return nullptr;
  }

  // ---- its packets: through YouGame's link when there is one, else the socket ----

  static void SendPacket(void* live, const void* packet, std::size_t len)
  {
    const auto* const self = static_cast<const Live*>(live);
    if (self->m_link.ctx)
      self->m_link.send(self->m_link.ctx, packet, len);
    else
      omc_udp_send(self->m_udp.get(), packet, len);
  }

  std::size_t ReadPacket(std::array<u8, OMC_PACKET>* packet, u32 wait_us)
  {
    return m_link.ctx ? m_link.read(m_link.ctx, packet->data(), wait_us) :
                        omc_udp_read(m_udp.get(), packet->data(), wait_us);
  }

  void ReceivePackets(u32 wait_us)
  {
    for (int left = MAX_PACKETS; left != 0 && ReceivePacket(wait_us) != Came::Nothing; --left)
      wait_us = 0;
    // Orca reads the socket itself, so it names the path (direct or relay) the way omc_udp_poll would.
    if (!m_link.ctx && m_udp && m_session)
      omc_udp_say_path(m_udp.get(), m_session.get());
  }

  enum class Came
  {
    Nothing,
    Junk,
    Theirs,
  };

  Came ReceivePacket(u32 wait_us)
  {
    std::array<u8, OMC_PACKET> packet;
    const std::size_t size = ReadPacket(&packet, wait_us);
    if (size == 0)
      return Came::Nothing;
    if (omc_receive(m_session.get(), packet.data(), size, omc_now_us()) == 0)
      return Came::Junk;
    if (!m_link.ctx)
      omc_udp_accept(m_udp.get());
    return Came::Theirs;
  }

  // ---- between matches ----

  void OnYouGame(const YouGame::News& news)
  {
    using Kind = YouGame::News::Kind;
    if (news.kind == Kind::Status)
    {
      CloseSession();
      JoinPanel::Wait({}, news.text);
      return;
    }
    if (news.kind == Kind::Failed)
    {
      CloseSession();
      JoinPanel::Ask(news.text);
      return;
    }
    if (news.kind == Kind::CodeNeeded)
      return YouGame::SetJoinCode(NewCode());
    CloseSession();
    m_link = news.link;
    m_me = news.me;
    m_queued = news.queued;
    if (const char* error = Open(news.text, news.player == 0))
      Fail(error);
  }

  // Only its secret is used: the match goes over YouGame's link.
  static std::string NewCode()
  {
    std::array<char, OMC_CODE> code{};
    const UdpPtr udp(omc_udp_host(0, nullptr, code.data()));
    return udp ? code.data() : "";
  }

  // "Play by Join Code" asks again once the other side is gone, but not over a match's results.
  void Menu(bool results)
  {
    for (const YouGame::News& news : YouGame::Take())
      OnYouGame(news);
    if (m_session && m_closed && (!m_over_us || omc_now_us() - *m_over_us >= LINGER_US))
    {
      // From Find a match, and it never started: straight back into the same queue, the message
      // staying up while it searches.
      if (m_end && m_end->requeue)
      {
        NOTICE_LOG_FMT(ROLLBACK, "omc: the match never started: searching again");
        YouGame::Requeue();
        CloseSession();
        JoinPanel::Wait({}, m_message);
        return;
      }
      YouGame::Leave();
      CloseSession();
      m_ask = true;
    }
    JoinPanel::Answer answer = JoinPanel::Take();
    if (answer.choice == JoinPanel::Choice::None && std::exchange(m_find, false))
      answer.choice = JoinPanel::Choice::Find;
    if (answer.choice == JoinPanel::Choice::None)
    {
      if (m_ask && !results)
      {
        m_ask = false;
        JoinPanel::Ask(m_message);
      }
      return;
    }
    m_ask = false;
    const bool playing = m_connected && !m_closed;
    if (answer.choice == JoinPanel::Choice::Open)
      return JoinPanel::Ask({}, playing ? "Keep playing" : "Play offline");
    if (answer.choice == JoinPanel::Choice::Offline)
      return ClosePanel();
    YouGame::Leave();
    CloseSession();
    if (answer.choice == JoinPanel::Choice::SignOut)
    {
      YouGame::SignOut();
      JoinPanel::Ask("Signed out of YouGame");
    }
    else if (answer.choice == JoinPanel::Choice::Cancel)
    {
      JoinPanel::Ask();
    }
    else if (answer.choice == JoinPanel::Choice::Find)
      YouGame::FindMatch();
    else if (const char* error = Open(answer.code, answer.code.empty()))
      Fail(error);
    else
      JoinPanel::Wait(m_code.data());
  }

  static void ClosePanel()
  {
    JoinPanel::Close();
    Core::DisplayMessage("Press Escape, or hold Z and Start, for the online menu", MESSAGE_MS);
  }

  void CloseSession()
  {
    if (m_session && !m_closed)
      omc_leave(m_session.get(), "quit");
    m_session.reset();
    m_udp.reset();
    if (m_link.ctx)
      m_link.done(m_link.ctx);
    m_link = {};
    m_me = nullptr;
    m_ask = m_chose = m_offered = m_connected = m_closed = m_started = m_early = m_queued = false;
    m_end.reset();
    m_their_picks = {};
    m_their_name.clear();
    m_their_live.reset();
    m_sent_live.reset();
    m_next.reset();
    m_barrier.reset();
    m_over_us.reset();
  }

  bool LoadRecord(const std::string& path)
  {
    m_record.reset(omc_record_load_file(path.c_str()));
    u32 first = 0, count = 0;
    int n_ports = 0;
    u16 bytes = 0;
    u8 ports[OMC_MAX_PORTS] = {};
    if (!m_record ||
        omc_record_inputs(m_record.get(), &first, &count, ports, &n_ports, &bytes) != 0 ||
        n_ports != 2 || bytes != OMC_BPP0_PAD_BYTES || first != OMC_BPP0_START_FRAME || count == 0)
    {
      return false;
    }
    m_record_ports = {ports[0], ports[1]};
    return m_play == ports[0] || m_play == ports[1];
  }

  // A record's own when there is one: its match was played with those files. OMC_OWN_FP=1 uses this
  // machine's files all the same.
  std::optional<Fingerprint> OwnFingerprint() const
  {
    if (!m_record || EnvVar("OMC_OWN_FP") == "1")
      return CardFingerprint(File::GetUserPath(F_WIISDCARDIMAGE_IDX));
    Fingerprint print{};
    const char* hex = omc_record_get(m_record.get(), "fingerprint");
    for (std::size_t i = 0; hex && i < print.size() && hex[2 * i] && hex[2 * i + 1]; ++i)
      print[i] = static_cast<u8>(std::strtoul(std::string(hex + 2 * i, 2).c_str(), nullptr, 16));
    return print;
  }

  void Fail(const char* why)
  {
    ERROR_LOG_FMT(ROLLBACK, "omc: {}", why);
    YouGame::Leave();
    CloseSession();
    if (m_menu)
      JoinPanel::Ask(fmt::format("Can't connect: {}", why));
    else
      m_finished = true;
  }

  // ---- the session ----

  // The other build is gone, or never was one we can play.
  void Close(const std::string& message, Cause cause = Cause::GaveUp)
  {
    if (m_closed)
      return;
    m_closed = true;
    // On the select screens no match starts without them: back to the menu.
    if (Choosing())
    {
      m_left_select = true;
      SelectExit::Start();
    }
    MatchOver(message, 0, cause);
  }

  // On this player's select screens with the other player, no match loading or played.
  bool Choosing() const { return m_chose && Waiting() && !m_next; }

  // After a match, that the other player went is only for the panel.
  void MatchOver(const std::string& message, u32 different = 0, Cause cause = Cause::GaveUp)
  {
    NOTICE_LOG_FMT(ROLLBACK, "omc: {}", message);
    m_message = message;
    if (m_over_us)
      return;
    omc_stats stats{};
    if (m_session)
      omc_get_stats(m_session.get(), &stats);
    // Before its first checkpoint a match never started: no receipt, and from Find a match, back into
    // the queue.
    m_end = QueueRules::After(stats.checks_equal + different, m_queued, cause);
    if (m_end->requeue)
      m_message = QueueRules::RequeueText(message);
    Core::DisplayMessage(m_message, MESSAGE_MS);
    NOTICE_LOG_FMT(ROLLBACK, "omc: checkpoints: {} compared, {} equal; end: {}",
                   stats.checks_equal + different, stats.checks_equal, message);
    NOTICE_LOG_FMT(ROLLBACK, "omc: {} rollbacks, {} frames at most; round trip {} us",
                   stats.rollbacks, stats.longest_rollback, stats.rtt_us);
    if (m_end->didnt_start)
      DidntStart(message);
    // Before a match's setup there is nothing either side signed: the receipt is a match's.
    if (!m_end->receipt || (Waiting() && !m_next))
      NOTICE_LOG_FMT(ROLLBACK, "omc: no match had started, so there is no result to sign");
    else
      SendReceipt();
    m_over_us = omc_now_us();
    // An Escape from during the match isn't for now.
    if (m_menu)
      JoinPanel::Take();
    const omc_record* record = m_out.empty() ? nullptr : omc_session_record(m_session.get());
    if (!record)
      return;
    const RecordPtr cut = m_quit ? BeforeQuit(record, *m_quit) : nullptr;
    if (omc_record_save_file(cut ? cut.get() : record, m_out.c_str()) != 0)
      ERROR_LOG_FMT(ROLLBACK, "omc: the match record could not be saved");
  }

  // A launcher holding this computer's matchmaker socket (omc-client, refmm) puts the other player
  // back in its queue. Not on the side the other player left: their side says it. Nothing listens
  // for a join code (-2). YouGame's own queue hears it from YouGameMatch, when the link failed.
  void DidntStart(const std::string& why)
  {
    const int told = omc_didnt_start(m_session.get(), why.c_str());
    if (told == 0)
      NOTICE_LOG_FMT(ROLLBACK, "omc: told the launcher the match didn't start");
    else if (told == -1)
      NOTICE_LOG_FMT(ROLLBACK, "omc: a checkpoint had passed: not didnt-start");
  }

  // The matchmaker's signed ticket in omc-client's session file (OMC_SESSION, "ticket": standard
  // base64), or empty.
  static std::vector<u8> SessionTicket()
  {
    const std::string session = EnvVar("OMC_SESSION");
    std::string text;
    if (session.empty() || !File::ReadFileToString(session, text))
      return {};
    picojson::value v;
    if (!picojson::parse(v, text).empty() || !v.is<picojson::object>() || !v.contains("ticket") ||
        !v.get("ticket").is<std::string>())
      return {};
    std::vector<u8> out;
    u32 bits = 0;
    int have = 0;
    for (const char c : v.get("ticket").get<std::string>())
    {
      int x;
      if (c >= 'A' && c <= 'Z')
        x = c - 'A';
      else if (c >= 'a' && c <= 'z')
        x = c - 'a' + 26;
      else if (c >= '0' && c <= '9')
        x = c - '0' + 52;
      else if (c == '+' || c == '-')
        x = 62;
      else if (c == '/' || c == '_')
        x = 63;
      else if (c == '=')
        break;
      else
        return {};
      bits = (bits << 6) | static_cast<u32>(x);
      have += 6;
      if (have >= 8)
      {
        have -= 8;
        out.push_back(static_cast<u8>(bits >> have));
      }
    }
    return out;
  }

  // A matchmaker's session file (omc-client's OMC_SESSION) may name its results log: the receipt
  // goes there too, as raw bytes to <results>/receipts.
  static void PostToMatchmaker(std::span<const u8> receipt)
  {
    const std::string session = EnvVar("OMC_SESSION");
    std::string text;
    if (session.empty() || !File::ReadFileToString(session, text))
      return;
    picojson::value v;
    if (!picojson::parse(v, text).empty() || !v.is<picojson::object>() || !v.contains("results") ||
        !v.get("results").is<std::string>())
      return;
    std::string url = v.get("results").get<std::string>();
    while (!url.empty() && url.back() == '/')
      url.pop_back();
    if (url.empty())
      return;
    url += "/receipts";
    std::thread([url, body = std::vector<u8>(receipt.begin(), receipt.end())] {
      Common::HttpRequest request(std::chrono::seconds(10));
      const Common::HttpRequest::Headers headers{{"Content-Type", "application/octet-stream"}};
      const auto response = request.Post(url, std::span<const u8>(body), headers);
      // HttpRequest only counts 200 as a reply; a log that answers 201 Created took it too.
      const s32 code = request.GetLastResponseCode();
      if (response || (code >= 200 && code < 300))
        NOTICE_LOG_FMT(ROLLBACK, "omc: signed result sent to the matchmaker's log");
      else
        WARN_LOG_FMT(ROLLBACK, "omc: the matchmaker's log didn't take the signed result ({})",
                     code);
    }).detach();
  }

  void SendReceipt()
  {
    std::size_t size = 0;
    const void* bytes = m_session ? omc_session_receipt(m_session.get(), &size) : nullptr;
    omc_receipt receipt{};
    if (!bytes || omc_receipt_read(&receipt, bytes, size) != 0)
    {
      // Before its first checkpoint a match never started: nothing to sign, and no one's result.
      NOTICE_LOG_FMT(ROLLBACK, "omc: no signed result (no checkpoint yet, or no seat shown)");
      return;
    }
    // One receipt per match: the library gives the last match's again until the next one, so a leave
    // after the result would post it twice.
    std::array<u8, sizeof receipt.match> match{};
    std::memcpy(match.data(), receipt.match, match.size());
    if (m_receipt_match == match)
    {
      NOTICE_LOG_FMT(ROLLBACK, "omc: this match's signed result went out already");
      return;
    }
    m_receipt_match = match;
    NOTICE_LOG_FMT(ROLLBACK, "omc: signed result: kind {}, {} bytes", static_cast<int>(receipt.kind),
                   size);
    // The library sends it to every results log it knows, and keeps it until they have it.
    YouGame::SendResult({static_cast<const u8*>(bytes), size});
    PostToMatchmaker({static_cast<const u8*>(bytes), size});
    if (!m_out.empty())
      File::IOFile(m_out + ".receipt", "wb").WriteBytes(bytes, size);
  }

  // A pause screen's quit ends the match, each build in its own way: the record ends before it.
  static RecordPtr BeforeQuit(const omc_record* r, u32 quit)
  {
    RecordPtr out(omc_record_new());
    for (const char* key : {"contract", "profile", "mode", "build", "fingerprint"})
    {
      if (const char* value = omc_record_get(r, key))
        omc_record_set(out.get(), key, value);
    }
    std::size_t size = 0;
    if (const u8* setup = omc_record_setup(r, &size))
      omc_record_set_setup(out.get(), setup, size);
    u64 hash = 0;
    if (omc_record_start_l1(r, &hash) == 0)
      omc_record_set_start_l1(out.get(), hash);
    u32 first = 0, count = 0, frame = 0;
    int n_ports = 0;
    u16 bytes = 0;
    u8 ports[OMC_MAX_PORTS] = {};
    if (omc_record_inputs(r, &first, &count, ports, &n_ports, &bytes) == 0)
    {
      omc_record_input_format(out.get(), first, ports, n_ports, bytes);
      for (frame = first; frame < std::min(first + count, quit); ++frame)
        omc_record_add_input(out.get(), frame, omc_record_input(r, frame));
    }
    for (u32 i = 0; omc_record_hash_at(r, i, &frame, &hash) == 0 && frame < quit; ++i)
      omc_record_add_hash(out.get(), frame, hash);
    return out;
  }

  void OnEvent(const omc_event& e)
  {
    switch (e.type)
    {
    case OMC_CONNECTED:
    {
      omc_peer_info peer{};
      omc_peer(m_session.get(), &peer);
      m_connected = true;
      m_their_name = SelectExit::Them(peer.name ? peer.name : "");
      m_sent_live.reset();
      if (m_menu)
      {
        ClosePanel();
        Core::DisplayMessage("Found a player. Pick your character", MESSAGE_MS);
      }
      NOTICE_LOG_FMT(ROLLBACK, "omc: connected to {}", peer.build ? peer.build : "?");
      CheckTheirSeats(peer);
      if (m_queued)
        YouGame::Connected();
      break;
    }
    case OMC_REJECTED:
      Close(RefusedText(e.text ? e.text : ""));
      break;
    case OMC_PROPOSAL:
      // A pick for the match already set up, sent late, isn't for the next one.
      if (Waiting() && !m_next)
      {
        m_their_picks = DecodePicks({e.data, e.len});
        if (m_their_picks.character != Picks{}.character)
          m_their_live = m_their_picks;
      }
      break;
    case OMC_SELECT:
    {
      // Their pick as they choose (libomc's SELECT, 0.2): only shown, never binding. One that doesn't
      // read as the profile's picks is dropped.
      const Picks live = DecodePicks({e.data, e.len});
      if (live.character == Picks{}.character)
        break;
      m_their_live = live;
      break;
    }
    case OMC_SETUP:
      OnSetup(e);
      break;
    case OMC_BARRIER:
      m_barrier = Decode(e);
      if (!m_barrier)
        Leave("error", "The other player's game sent a match start that can't be played");
      break;
    case OMC_START:
      m_started = true;
      SetDelay();
      break;
    case OMC_RESULT:
      MatchOver("Match over: both games agree on the result");
      break;
    case OMC_DESYNC:
      MatchOver("This match doesn't count: the two games drifted apart", e.mine != e.theirs);
      NOTICE_LOG_FMT(ROLLBACK, "omc: frame {}: {:016x} here, {:016x} there", e.frame, e.mine,
                     e.theirs);
      break;
    case OMC_LEFT:
    {
      // unreachable, timeout, error: this side couldn't play it. Anything else (load and load-here
      // included): they left.
      const std::string_view why = e.text ? e.text : "";
      const bool lost = why == "unreachable" || why == "timeout" || why == "error";
      Close(m_over_us || Choosing() ? Them() + " left" : LeftText(why),
            lost ? Cause::GaveUp : Cause::TheyLeft);
      break;
    }
    default:
      break;
    }
  }

  static std::string RefusedText(std::string_view what)
  {
    if (what == "fingerprint")
      return "Your game files are not the same as the other player's";
    return "The other player's game can't play against this version";
  }

  std::string Them() const { return m_their_name.empty() ? "The other player" : m_their_name; }

  std::string LeftText(std::string_view why) const
  {
    if (why == "unreachable")
      return "Couldn't reach the other player. Try again";
    if (why == "timeout")
      return "The connection to the other player was lost";
    if (why == "error")
      return "The match was ended: the two games don't agree on it";
    if (why == "load")
      return Them() + "'s game didn't finish loading";
    if (why == "load-here")
      return "This game didn't finish loading in time";
    return Them() + " left";
  }

  // omc_bpp0_check has been over its rules.
  static std::unique_ptr<omc_bpp0_setup> Decode(const omc_event& e)
  {
    auto setup = std::make_unique<omc_bpp0_setup>();
    if (omc_bpp0_setup_decode(setup.get(), e.data, e.len) != 0 ||
        !ValidStage(StageKind(*setup)))
    {
      return nullptr;
    }
    for (u32 port = 0; port < 4; ++port)
    {
      if ((PlayedPorts(*setup) >> port & 1) && !ValidCharacter(setup->ports[port].character))
        return nullptr;
    }
    return setup;
  }

  void OnSetup(const omc_event& e)
  {
    m_next = Decode(e);
    if (!m_next || std::popcount(e.ports) != 1 || (m_picked.ready && !Plays(m_picked, *m_next, e)))
    {
      m_next.reset();
      Leave("error", "The other player's game sent a match that can't be played");
      return;
    }
    m_play = static_cast<u8>(std::countr_zero(e.ports));
    m_their_picks = {};
    m_early = false;
    m_barrier.reset();
    m_started = false;
  }

  // The character and controls this player picked. The stage is the host's to say.
  static bool Plays(const Picks& picked, const omc_bpp0_setup& setup, const omc_event& e)
  {
    const int port = std::countr_zero(e.ports);
    return setup.ports[port].character == picked.character &&
           std::ranges::equal(setup.pad_layout[port], picked.layout);
  }

  // Input delay for this connection: the same pick as an Orca match's.
  void SetDelay()
  {
    if (m_record || !EnvVar("OMC_DELAY").empty())
      return;
    omc_stats stats{};
    omc_get_stats(m_session.get(), &stats);
    m_delay = static_cast<u32>(Rollback::OnlineMatch::DelayForOneWay(stats.rtt_us / 2000.0));
    omc_set_delay(m_session.get(), static_cast<u8>(m_delay));
    INFO_LOG_FMT(ROLLBACK, "omc: input delay {}, round trip {} us", m_delay, stats.rtt_us);
  }

  // "quit": this player chose to leave. Anything else: this side couldn't go on, unless `cause` says.
  void Leave(const char* why, const std::string& message, std::optional<Cause> cause = {})
  {
    if (m_closed || !m_session)
      return;
    omc_leave(m_session.get(), why);
    Close(message, cause.value_or(std::string_view(why) == "quit" ? Cause::Quit : Cause::GaveUp));
  }

  // Outside the match's own frames.
  void Poll(u32 wait_us)
  {
    if (!m_session)
      return;
    if (!m_offered)
    {
      if (m_reading.valid())
      {
        if (m_reading.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
          return;
        m_fingerprint = m_reading.get();
      }
      const char* mode = m_record ? omc_record_get(m_record.get(), "mode") : nullptr;
      if (!m_fingerprint ||
          omc_offer_mode(m_session.get(), mode ? mode : MODE, m_fingerprint->data()) != 0)
        return Fail("the game's files can't be read");
      m_offered = true;
    }
    ReceivePackets(wait_us);
    const u64 now = omc_now_us();
    if (now - m_updated_us < FRAME_US)
      return;
    for (const omc_event& e : Update(now))
      OnEvent(e);
  }

  std::span<const omc_event> Update(u64 now)
  {
    m_updated_us = now;
    int n = 0;
    const omc_event* events = omc_update(m_session.get(), now, &n);
    return {events, static_cast<std::size_t>(n)};
  }

  struct Stall
  {
    ~Stall()
    {
      if (told_us != 0)
        OSD::DiscardTypedMessage(OSD::MessageType::OrcaJoin);
    }
    u64 since_us = omc_now_us();
    u64 told_us = 0;
    bool picks = false;  // waiting for the other player's picks
  };

  // The game stands still for the other side, which the session gives a limit. Leaves when the player
  // presses Escape, or holds Z and Start.
  void StandStill(Stall* stall)
  {
    const u64 now = omc_now_us(), waited = now - stall->since_us;
    Orca::UX::RepresentDuringStall(static_cast<int>(waited / 1000));
    if (waited < WAITING_AFTER_US)
      return;
    if (m_menu)
      WatchMenuCombo();
    const JoinPanel::Choice choice = m_menu ? JoinPanel::Take().choice : JoinPanel::Choice::None;
    // An Escape from before the message doesn't count.
    if (stall->told_us != 0 &&
        (choice == JoinPanel::Choice::Open || choice == JoinPanel::Choice::Cancel))
    {
      return Leave("quit", "You left the match");
    }
    const u64 every = WAITING_US;
    if (now - stall->told_us >= every)
    {
      // One line, gone when the game goes on. Its last second fades, so it lasts past the next one.
      OSD::AddTypedMessage(OSD::MessageType::OrcaJoin,
                           stall->picks ? SelectExit::WaitingText(Them(), m_menu) :
                           m_menu ? "Waiting for the other player. Press Escape, or hold Z and "
                                    "Start, to leave" :
                                    "Waiting for the other player",
                           static_cast<u32>(every / 1000 + 1500));
      stall->told_us = now;
    }
  }

  // Holds the game until the other side is as far. False: it won't be.
  template <typename F>
  bool WaitFor(Core::System& system, F&& ready, bool picks = false)
  {
    Stall stall;
    stall.picks = picks;
    while (!ready())
    {
      StandStill(&stall);
      if (!m_session || m_closed || m_over_us || Stopping(system))
        return false;
      if (m_reading.valid())
        m_reading.wait_for(std::chrono::microseconds(PACKET_WAIT_US));
      Poll(PACKET_WAIT_US);
    }
    system.GetCoreTiming().ResetThrottleToNow();
    return true;
  }

  // For the other player to finish picking, with no time limit: someone still choosing isn't gone.
  // libomc closes the session (OMC_LEFT) when their link goes quiet for 7 s or they back out.
  template <typename F>
  bool WaitForPicks(Core::System& system, F&& ready)
  {
    return WaitFor(system, std::forward<F>(ready), true);
  }

  static bool Stopping(Core::System& system)
  {
    return Core::GetState(system) == Core::State::Stopping ||
           system.GetCPU().GetState() != CPU::State::Running;
  }

  // ---- the match's start ----

  bool Prepare(Core::System& system, const Guest& g, u32 stage_kind) override
  {
    m_game_set.reset();
    m_sudden_death.clear();
    m_alone = 0;
    // A select the other player left starts no match of its own: the game's is quit (LeaveAloneMatch).
    m_online = (m_session && !m_closed) || std::exchange(m_left_select, false);
    if (!m_session || m_closed)
      return false;
    m_waited_before_load.reset();
    m_over_us.reset();
    m_quit.reset();
    m_start_held = 0;
    m_frame_differs = false;
    m_ran.reset();
    m_events.clear();
    m_new_frame = true;
    m_picked = {};
    if (!WaitFor(system, [&] { return m_connected; }))
      return false;
    if (!(m_record ? SendRecordedSetup() : Pick(system, g, stage_kind)) ||
        !WaitForPicks(system, [&] { return m_next != nullptr; }))
    {
      return false;
    }
    // The guest is past its select screens with the host's setup in hand, so the match is loading now: from
    // here libomc gives the load 120 s (OMC_LEFT load / load-here). Before this, slow picks have no limit.
    if (!m_host)
      omc_accept(m_session.get());
    m_setup = *m_next;
    m_next.reset();
    // Whatever was pressed there isn't for after the match.
    if (m_menu)
      JoinPanel::Close();
    return true;
  }

  bool SendRecordedSetup()
  {
    if (!m_host)
      return true;
    std::size_t size = 0;
    const u8* setup = omc_record_setup(m_record.get(), &size);
    const u8 mine = static_cast<u8>(1 << m_play);
    const u8 all = static_cast<u8>(1 << m_record_ports[0] | 1 << m_record_ports[1]);
    return setup && omc_setup(m_session.get(), setup, size, mine, all & ~mine) == 0;
  }

  // The first player's character and stage, as chosen on this machine's select screens.
  bool Pick(Core::System& system, const Guest& g, u32 stage_kind)
  {
    Picks mine;
    const omc_bpp0_port player = SelectedPlayer(g, 0);
    if (!ValidCharacter(player.character))
      return false;
    mine.character = player.character;
    mine.costume = player.costume;
    mine.ready = true;
    if (stage_kind == 0)
      stage_kind = SelectedStage(g);
    if (ValidStage(stage_kind))
      mine.stage = static_cast<u16>(stage_kind);
    m_picked = mine;
    // The host set the match up from the picks sent as this player left the character select.
    if (!m_host && m_next)
    {
      if (m_next->ports[m_play].character == mine.character)
        return true;
      Leave("error", "Your pick changed after the match was set up");
      return false;
    }
    const auto proposal = EncodePicks(mine, m_host ? 0 : 1);
    if (omc_propose(m_session.get(), proposal.data(), proposal.size()) != 0)
      return false;
    if (!m_host)
      return true;
    if (!WaitForPicks(system, [&] { return m_their_picks.ready; }))
      return false;
    Picks theirs = m_their_picks;
    theirs.costume = LoadableCostume(g, theirs.character, theirs.costume);
    // Two players with the same pick must still look different.
    if (theirs.character == mine.character && theirs.costume == mine.costume)
      theirs.costume = OtherCostume(g, theirs.character, theirs.costume);
    const auto setup = BuildSetup({mine, theirs}, ChooseStage(mine.stage, theirs.stage));
    return omc_setup(m_session.get(), setup.data(), setup.size(), 1 << 0, 1 << 1) == 0;
  }

  bool AtStart(Core::System& system, const Guest& g) override
  {
    if (m_host)
    {
      std::vector<u8> bytes(OMC_BPP0_MAX_SETUP);
      if (!ReadSetup(g, &m_setup) ||
          omc_bpp0_add_value(m_setup.start, &m_setup.n_start, FEEDS_GPU, 1) != 0)
      {
        return GiveUp("the match's start can't be read");
      }
      omc_bpp0_rules(&m_setup);
      bytes.resize(omc_bpp0_setup_encode(&m_setup, bytes.data(), bytes.size()));
      if (omc_barrier(m_session.get(), bytes.data(), bytes.size()) != 0)
        return GiveUp("the match's start was refused");
    }
    else
    {
      if (!WaitFor(system, [&] { return m_barrier != nullptr; }))
        return GiveUp("the host never got to the match's start");
      m_setup = *m_barrier;
    }
    const std::string refused = WriteBarrier(g, m_setup);
    omc_bpp0_l1 l1;
    const u64 hash = ReadL1(g, &l1);
    NOTICE_LOG_FMT(ROLLBACK, "omc: at the start ({:016x}); refused: {}", hash,
                   refused.empty() ? "none" : refused);
    HoldLoadForTest(system);
    if (omc_ready(m_session.get(), hash) != 0 ||
        !WaitFor(system, [&] { return m_started; }))
    {
      return GiveUp("the other side isn't at the same start");
    }
    return true;
  }

  // Test seats only: YG_HOLD_LOAD_S=<seconds> holds this game at the match's start, link alive, as a load
  // that doesn't finish would. libomc's load limit then ends it (OMC_LEFT load / load-here).
  void HoldLoadForTest(Core::System& system)
  {
    const char* const env = std::getenv("YG_HOLD_LOAD_S");
    const long seconds = env ? std::strtol(env, nullptr, 10) : 0;
    if (seconds <= 0)
      return;
    NOTICE_LOG_FMT(ROLLBACK, "omc: holding the load {} s (YG_HOLD_LOAD_S)", seconds);
    const u64 until = omc_now_us() + static_cast<u64>(seconds) * 1'000'000;
    WaitFor(system, [&] { return omc_now_us() >= until; });
  }

  bool GiveUp(const char* why)
  {
    ERROR_LOG_FMT(ROLLBACK, "omc: {}", why);
    Leave("error", fmt::format("The match was ended: {}", why));
    return false;
  }

  // ---- its frames ----

  void NextFrame(Core::System& system, const Guest& g) override
  {
    if (!m_port)
    {
      m_port = std::make_unique<Rollback::RingPort>(system, MAX_PREDICTION);
      Core::SetIsThrottlerTempDisabled(false);
    }
    if (m_ran)
      FrameRan(g);
    m_ran.reset();

    Stall stall;
    bool waited = false;
    while (true)
    {
      while (!m_events.empty())
      {
        const omc_event e = m_events.front();
        m_events.pop_front();
        if (RunEvent(system, e))
        {
          if (waited)
            m_port->ResetPacing();
          return;
        }
      }
      // A rollback that ended without a new frame.
      SetResimulating(system, false);
      if (QuitIsFinal())
        Leave("quit", "Match over: a player quit");
      if (m_closed || m_over_us || Stopping(system))
      {
        End();
        Idle(system, g, true);
        return;
      }
      if (!m_new_frame)
      {
        waited = true;
        WaitForUpdate();
        StandStill(&stall);
      }
      else if (RollBackEarly(system))
      {
        continue;
      }
      // Nothing runs past a quit: the game takes the match down a few frames later.
      if (!m_quit)
        AddInput(g);
      m_new_frame = false;
      ReceivePackets(0);
      const auto events = Update(omc_now_us());
      m_events.assign(events.begin(), events.end());
    }
  }

  // A wrong guess is put right as soon as the input is here, in the time the next frame waits for. An
  // update without inputs only rolls back. The next frame's input is read when it is due.
  bool RollBackEarly(Core::System& system)
  {
    if (!Rollback::CanRollBackEarly(system))
      return false;
    system.GetCoreTiming().SetEarlyPoll(
        [this] { return m_events.empty() && !m_port->Resimulating() && WrongFrames() > 0; },
        m_alive);
    if (!Rollback::EarlyRollbackDue(system, [this] { return WrongFrames(); }))
      return false;
    const auto events = Update(omc_now_us());
    m_events.assign(events.begin(), events.end());
    return true;
  }

  int WrongFrames()
  {
    if (!m_session)
      return 0;
    ReceivePackets(0);
    omc_stats stats{};
    omc_get_stats(m_session.get(), &stats);
    return static_cast<int>(stats.wrong_frames);
  }

  // Before `frame` runs: it and the frames after it use the inputs that came since the update, which
  // saves another rollback.
  void TakeLateInputs(u32 frame)
  {
    ReceivePackets(0);
    omc_refresh(m_session.get(), frame);
  }

  // Every input before this frame is here.
  u32 Confirmed() const
  {
    omc_stats stats{};
    omc_get_stats(m_session.get(), &stats);
    return stats.confirmed;
  }

  // The session counts time in updates, one a frame. Waiting for the other side: sooner when
  // something came, else a frame later.
  void WaitForUpdate()
  {
    bool came = false;
    while (true)
    {
      const u64 since = omc_now_us() - m_updated_us;
      if (since >= FRAME_US || (came && since >= PACKET_WAIT_US))
        return;
      came |= ReceivePacket(PACKET_WAIT_US) == Came::Theirs;
    }
  }

  void SetResimulating(Core::System& system, bool resimulating)
  {
    m_port->SetResimulating(resimulating);
    if (resimulating || !m_waited_before_load)
      return;
    // The schedule is the one from before the load: the frames may have waited longer this time.
    LoadWait::SkipOnSchedule(system, LoadWait::WaitedTicks() - *m_waited_before_load);
    m_waited_before_load.reset();
  }

  // True: a frame is to run.
  bool RunEvent(Core::System& system, const omc_event& e)
  {
    const int frame = static_cast<int>(e.frame);
    switch (e.type)
    {
    case OMC_SAVE:
      TakeLateInputs(e.frame);
      // A rollback goes back to a frame that ran on a guess, never to one whose inputs were all here.
      // The newest frame is saved even so: a save copies what changed since the last one.
      if (!m_events.empty() && m_events.front().rolling_back && Confirmed() > e.frame)
        return false;
      m_port->Save(frame);
      m_waited[e.frame % m_waited.size()] = LoadWait::WaitedTicks();
      return false;
    case OMC_LOAD:
      if (!m_waited_before_load)
        m_waited_before_load = LoadWait::WaitedTicks();
      LoadWait::SetWaitedTicks(m_waited[e.frame % m_waited.size()]);
      if (!m_port->Load(frame))
        GiveUp("a rollback went back too far");
      TakeLateInputs(e.frame);
      return false;
    case OMC_ADVANCE:
    {
      SetResimulating(system, e.rolling_back != 0);
      m_port->SetPads(frame, Orca::Net::Pads{});
      u32 n = 0;
      for (u32 port = 0; port < 4; ++port)
      {
        if (PlayedPorts(m_setup) >> port & 1)
          std::memcpy(m_pads[port].data(), e.inputs + OMC_BPP0_PAD_BYTES * n++, OMC_BPP0_PAD_BYTES);
      }
      m_new_frame = m_new_frame || !e.rolling_back;
      m_ran = e.frame;
      return true;
    }
    default:
      OnEvent(e);
      return false;
    }
  }

  void AddInput(const Guest& g)
  {
    if (!m_record)
    {
      GCPadStatus pad = ReadLocalPad();
      m_start_held = (pad.button & PAD_BUTTON_START) != 0 ? m_start_held + 1 : 0;
      if (m_start_held < START_HOLD && StartNeedsHold(g))
        pad.button &= ~PAD_BUTTON_START;
      const auto input = GamePad(pad, m_setup.pad_layout[m_play]);
      omc_add_input(m_session.get(), m_play, input.data());
      return;
    }
    omc_stats stats{};
    omc_get_stats(m_session.get(), &stats);
    // Input given now is played m_delay frames later. The last frames have none that late.
    const u8* input = nullptr;
    for (u32 ahead = m_delay + 1; !input && ahead-- != 0;)
      input = omc_record_input(m_record.get(), stats.frame + ahead);
    if (input)
      omc_add_input(m_session.get(), m_play,
                    input + (m_play == m_record_ports[1] ? OMC_BPP0_PAD_BYTES : 0));
  }

  void FrameRan(const Guest& g)
  {
    const u32 frame = *m_ran;
    if (!m_record || frame % OMC_BPP0_EVERY == 0)
    {
      omc_bpp0_l1 l1;
      const u64 hash = ReadL1(g, &l1);
      // The pause screen stops the game's own count.
      if (l1.game_frame != frame && !std::exchange(m_frame_differs, true))
        WARN_LOG_FMT(ROLLBACK, "omc: the game is at {}, not {}", l1.game_frame, frame);
      const bool over = IsOver(g, l1, frame);
      const bool quit = !over && QuitRequested(g);
      if (frame % OMC_BPP0_EVERY == 0)
        omc_add_hash(m_session.get(), frame, quit ? 0 : hash);
      if (quit && (!m_quit || frame < *m_quit))
        m_quit = frame;
      else if (!quit && m_quit && frame <= *m_quit)
        m_quit.reset();  // a rollback took it back
      if (m_record ? frame == LastCheckpoint() : GameSetAt(over, frame))
      {
        const omc_result result = Result(l1, frame, hash);
        omc_finish(m_session.get(), &result);
      }
    }
  }

  bool QuitIsFinal() const
  {
    if (!m_quit || !m_session)
      return false;
    omc_stats stats{};
    omc_get_stats(m_session.get(), &stats);
    // Frames that ran on a wrong guess still have to run again, and that may take the quit back.
    return stats.confirmed > *m_quit && stats.frame - stats.wrong_frames > *m_quit;
  }

  // Up to a record's last checkpoint, whatever the game says.
  u32 LastCheckpoint() const
  {
    u32 frame = 0;
    u64 hash = 0;
    const auto count = omc_record_hash_count(m_record.get());
    if (count > 0)
      omc_record_hash_at(m_record.get(), count - 1, &frame, &hash);
    return frame;
  }

  // Game set, but not a tie's: that goes on to sudden death.
  bool IsOver(const Guest& g, const omc_bpp0_l1& l1, u32 frame)
  {
    while (!m_sudden_death.empty() && m_sudden_death.back() >= frame)
      m_sudden_death.pop_back();  // a rollback took it back
    const size_t step = m_sudden_death.size();
    if (step == 0)
    {
      if (!l1.game_set || !SuddenDeathFollows(g))
        return l1.game_set;
    }
    else
    {
      const bool shown = SceneShowsGameSet(g);
      if (step == 3)
        return shown;
      if (shown != (step == 1))
        return false;
    }
    m_sudden_death.push_back(frame);
    NOTICE_LOG_FMT(ROLLBACK, "omc: {} at {}",
                   std::array{"a tie", "the tie's game set", "sudden death"}[step], frame);
    return false;
  }

  // The frame that ends the match. A rollback can take that back.
  bool GameSetAt(bool over, u32 frame)
  {
    if (m_game_set && frame > *m_game_set)
      return false;
    m_game_set = over ? std::optional<u32>(frame) : std::nullopt;
    return m_game_set.has_value();
  }

  omc_result Result(const omc_bpp0_l1& l1, u32 frame, u64 hash) const
  {
    omc_result r{};
    r.final_frame = frame;
    r.final_l1 = hash;
    if (m_record)
      return r;
    for (u32 port = 0; port < 4; ++port)
    {
      if (!(PlayedPorts(m_setup) >> port & 1))
        continue;
      const omc_bpp0_fighter& f = l1.fighter[r.n_ports];
      omc_port_result& p = r.ports[r.n_ports++];
      p.port = static_cast<u8>(port);
      p.stocks = static_cast<u8>(std::min<u32>(f.stocks, 255));
      p.damage_bits = f.damage;
    }
    // More stocks, then less damage; level on both: both first.
    const auto behind = [](const omc_port_result& a, const omc_port_result& b) {
      if (a.stocks != b.stocks)
        return a.stocks < b.stocks;
      return std::bit_cast<float>(a.damage_bits) > std::bit_cast<float>(b.damage_bits);
    };
    r.ports[0].placement = behind(r.ports[0], r.ports[1]) ? 2 : 1;
    r.ports[1].placement = behind(r.ports[1], r.ports[0]) ? 2 : 1;
    return r;
  }

  // ---- after it ----

  void Left() override
  {
    if (!m_over_us)
      Leave("quit", "You left the match");
  }

  // Without the other player there is no match: the game goes back to its menus, once the player
  // could read why.
  void LeaveAloneMatch(const Guest& g)
  {
    if (!m_online || !Waiting() || m_game_set || !InFight(g) || ++m_alone != ALONE_FRAMES)
      return;
    if (!QuitRequested(g))
      RequestQuit(g);
  }

  void Idle(Core::System& system, const Guest& g, bool boundary) override
  {
    // Only between frames: it resets the rollback's state.
    if (boundary && m_port && !DrivesPacing())
      m_port.reset();
    // Not while a match loads: that match needs its session.
    if (boundary && m_menu && Waiting() && !InMatchScene(g))
      Menu(CurrentScene(g, "scVsResult").has_value());
    if (boundary)
    {
      SelectExit::Frame(g);
      // Back out of character select, there is no next match with this player.
      if (CurrentScene(g, "scSelctCharacter"))
      {
        m_chose = m_connected;
      }
      else if (CurrentScene(g, "muMenuMain"))
      {
        m_left_select = false;
        // Join code or menu alike: the other side hears it now, not after its 60 s wait.
        if (std::exchange(m_chose, false))
          Leave("quit", "You left the other player");
      }
      if (!m_record)
        HoldForPicks(system, g);
    }
    // Every live match, by menu, join code or a matchmaker's go: one controller per side picks,
    // and the second seat shows the other player's pick.
    if (boundary && !m_record)
    {
      SecondSeat::Frame(g, m_connected && !m_closed, m_online, m_their_live);
      SendLivePick(g);
    }
    if (boundary && m_menu)
      LeaveAloneMatch(g);
    Poll(0);
    // A moment for the other side to hear the last of it.
    if (boundary && m_record && m_over_us && omc_now_us() - *m_over_us >= LINGER_US)
      m_finished = true;
  }

  // Each side's picks go to the other as it leaves the character select, and neither goes past the
  // stage select until the other's have come: then both copies load the match, or neither does.
  void HoldForPicks(Core::System& system, const Guest& g)
  {
    if (!m_session || !m_connected || m_closed || !Waiting() || m_next)
      return;
    const auto propose = [this](const Picks& picks) {
      const auto bytes = EncodePicks(picks, m_host ? 0 : 1);
      return omc_propose(m_session.get(), bytes.data(), bytes.size()) == 0;
    };
    if (CurrentScene(g, "scSelctCharacter"))
    {
      // Back to choose again: what was sent no longer holds.
      if (std::exchange(m_early, false))
      {
        Picks again = m_picked;
        again.ready = false;
        propose(again);
        m_picked = {};
      }
      return;
    }
    if (!CurrentScene(g, "scSelStage"))
      return;
    if (!m_early)
    {
      const omc_bpp0_port player = SelectedPlayer(g, 0);
      if (!ValidCharacter(player.character))
        return;
      Picks mine;
      mine.character = player.character;
      mine.costume = player.costume;
      mine.ready = true;
      if (!propose(mine))
        return;
      m_picked = mine;
      m_early = true;
    }
    WaitForPicks(system, [&] { return m_their_picks.ready; });
  }

  // This player's pick, as it changes on the character select, for the other side to show: libomc's
  // SELECT (0.2), the profile's picks with ready 0, hovering included. Builds before it skip the
  // packet, and it never binds: the match is still set up from the PROPOSALs sent as the select ends.
  void SendLivePick(const Guest& g)
  {
    const SelectPanel own = ReadSelectPanel(g, 0);
    if (!own.readable)
    {
      // Each select sends it again: the other side may have a new one since.
      m_sent_live.reset();
      return;
    }
    if (!m_session || !m_connected || m_closed || own.kind != 1 || own.flying)
      return;
    const auto character = SlotCharacter(g, own.character);
    if (!character)
      return;  // over no fighter, or Random: the game picks it as the select ends
    // The token down: the exact pick. In the hand over a fighter: that fighter, costume 0, as
    // Brawlback and Brawl Online send it.
    Picks live;
    live.character = *character;
    live.costume = own.in_hand ? 0 : CostumeFile(g, *character, static_cast<u8>(own.costume));
    const std::pair sent{live.character, live.costume};
    if (m_sent_live == sent)
      return;
    const auto picks = EncodePicks(live, m_host ? 0 : 1);
    // Refused while a match is set up or played: tried again next frame.
    if (omc_select(m_session.get(), picks.data(), picks.size()) != 0)
      return;
    m_sent_live = sent;
    NOTICE_LOG_FMT(ROLLBACK, "omc: this player picked character {:#x} costume {}", live.character,
                   live.costume);
  }

  const bool m_menu;
  bool m_host = true;
  std::string m_out;
  std::string m_message;  // the last match's end
  // Find a match found this match.
  bool m_queued = false;
  // What follows the match's end: its receipt, the queue again, or the menu.
  std::optional<QueueRules::End> m_end;
  // The match whose signed result went out last.
  std::optional<std::array<u8, 16>> m_receipt_match;
  u8 m_play = 0;  // the port played here
  u32 m_delay = 0;  // frames between an input and the frame that plays it
  UdpPtr m_udp;
  std::array<char, OMC_CODE> m_code{};  // the host's join code
  YouGameLinkCalls m_link;
  std::shared_ptr<const omc_identity> m_me;
  RecordPtr m_record;
  std::array<u8, 2> m_record_ports{};
  std::unique_ptr<omc_session, Deleter<omc_session_free>> m_session;
  std::future<std::optional<Fingerprint>> m_reading;
  std::optional<Fingerprint> m_fingerprint;
  bool m_ask = false;  // the panel is to open, once the results are gone
  // Tests only, where nobody can press "Find a match".
  bool m_find = EnvVar("OMC_FIND") == "1";
  bool m_offered = false;
  bool m_chose = false;  // has been to character select with this player
  u64 m_updated_us = 0;
  bool m_connected = false;
  bool m_closed = false;
  std::string m_their_name;  // as their game says, or empty
  bool m_early = false;  // this select's picks are sent
  bool m_left_select = false;  // the other player went while this one was picking

  // The next match, then the running one.
  Picks m_picked, m_their_picks;
  std::optional<Picks> m_their_live;  // their last pick, ready or not, for the second seat
  std::optional<std::pair<u8, u8>> m_sent_live;  // character and costume sent on this select
  std::unique_ptr<omc_bpp0_setup> m_next, m_barrier;
  bool m_started = false;
  std::unique_ptr<Rollback::RingPort> m_port;
  std::shared_ptr<void> m_alive = std::make_shared<char>();  // for CoreTiming's early poll
  std::deque<omc_event> m_events;  // not done yet; inputs are valid until the next update
  std::array<s64, MAX_PREDICTION + 1> m_waited{};  // LoadWait::WaitedTicks() at each save
  std::optional<s64> m_waited_before_load;
  std::optional<u32> m_ran;        // the frame that just ran
  bool m_new_frame = true;         // the last update had one
  std::optional<u32> m_game_set;
  // The frames of a tie, of the scene's game set after it, and of the sudden death's start.
  std::vector<u32> m_sudden_death;
  bool m_online = false;  // the match was started to play someone
  u32 m_alone = 0;        // frames of it without them
  u32 m_start_held = 0;
  bool m_frame_differs = false;
  std::optional<u32> m_quit;  // the frame after which a player quit from the pause screen
  std::optional<u64> m_over_us;
};
}  // namespace

std::unique_ptr<Match> MakeLive()
{
  return std::make_unique<Live>();
}
}  // namespace Omc
