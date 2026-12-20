// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// ORCA_BO_YOUGAME: Online::Matchmaking (the core's Online/Matchmaking.h, unchanged) on YouGame's
// queue in place of the core's ENet tickets to its own matchmaking server.
//
// A search is a YgQueue (YgNet.h) run on the matchmaking thread, through the YouGame app's network
// broker: Unranked and Ranked queue on YouGame for a 1v1 in this build's pool, Direct names the
// other player's code. The states the game reads follow the queue's:
//   Initializing        the ticket is being minted (mpTicket)
//   Matchmaking         queued (/match)
//   OpponentConnecting  matched: the room is opening, until its welcome and the other player
//   ConnectionSuccess   both in the room: the Match is filled (slot 0 hosts; the local player's
//                       index is its slot) and the room's connection kept for the session backend
//                       (TakeRoom(match_id), match_id being the room's code)
//   ErrorEncountered    the queue's plain words (ticket refusals as CreateTicket, the rest as
//                       Connection), or "Matchmaking shut down" when cancelled
// The callback gets the Match and an empty P2PLink: there is no ENet connection, the room is the
// link. Teams, Party and Twos end at once: "Not in this test build". Nothing here opens a socket of
// its own or resolves a name.
//
// The static helpers (ModeName, StateName, ErrorSourceName, IsFixedRulesMode, EncodeConnectCode)
// are the core's own, copied as they are: the game and the logs read their values.

#include "BrawlOnline/Online/Matchmaking.h"

#include <memory>
#include <optional>
#include <utility>

#include "BrawlOnline/Online/Ipv6.h"
#include "BrawlOnline/Online/User.h"
#include "Common/Logging/Log.h"
#include "Core/Orca/BrawlOnline/YgNet.h"

namespace Online
{
namespace
{
using Orca::BoMode::DirectRoomCode;
using Orca::BoMode::YgQueue;

constexpr char NOT_IN_BUILD[] = "Not in this test build";
constexpr char SHUT_DOWN[] = "Matchmaking shut down";

std::optional<YgQueue::Kind> QueueKind(Matchmaking::Mode mode)
{
  switch (mode)
  {
  case Matchmaking::Mode::Unranked:
    return YgQueue::Kind::Unranked;
  case Matchmaking::Mode::Ranked:
    return YgQueue::Kind::Ranked;
  case Matchmaking::Mode::Direct:
    return YgQueue::Kind::Direct;
  case Matchmaking::Mode::Teams:
  case Matchmaking::Mode::Party:
  case Matchmaking::Mode::Twos:
    break;
  }
  return std::nullopt;
}
}  // namespace

Matchmaking::Matchmaking(User* user, ConnectedCallback on_connected)
    : m_user(user), m_on_connected(std::move(on_connected))
{
}

Matchmaking::~Matchmaking()
{
  // The queue sees this within its poll and closes what it has open.
  m_is_mm_terminated = true;
  if (m_matchmake_thread.joinable())
    m_matchmake_thread.join();
  if (IsSearching())
  {
    m_state = State::ErrorEncountered;
    SetError(ErrorSource::Client, SHUT_DOWN);
  }
}

const char* Matchmaking::ModeName(Mode mode)
{
  switch (mode)
  {
  case Mode::Ranked:
    return "ranked";
  case Mode::Unranked:
    return "unranked";
  case Mode::Direct:
    return "direct";
  case Mode::Teams:
    return "teams";
  case Mode::Party:
    return "party";
  case Mode::Twos:
    return "twos";
  }
  return "?";
}

const char* Matchmaking::StateName(State state)
{
  switch (state)
  {
  case State::Idle:
    return "idle";
  case State::Initializing:
    return "initializing";
  case State::Matchmaking:
    return "matchmaking";
  case State::OpponentConnecting:
    return "opponent_connecting";
  case State::ConnectionSuccess:
    return "connection_success";
  case State::ErrorEncountered:
    return "error";
  }
  return "?";
}

const char* Matchmaking::ErrorSourceName(ErrorSource source)
{
  switch (source)
  {
  case ErrorSource::None:
    return "";
  case ErrorSource::Client:
    return "client";
  case ErrorSource::CreateTicket:
    return "create_ticket";
  case ErrorSource::GetTicket:
    return "get_ticket";
  case ErrorSource::Connection:
    return "connection";
  }
  return "?";
}

bool Matchmaking::IsFixedRulesMode(Mode mode)
{
  return mode == Mode::Unranked || mode == Mode::Ranked || mode == Mode::Party ||
         mode == Mode::Twos;
}

std::vector<u8> Matchmaking::EncodeConnectCode(const std::string& code)
{
  // JIS X 0208 row 3 (0x824F-0x829A) holds the full-width digits and Latin letters; '#' is
  // 0x8194. Anything else is sent as is.
  std::vector<u8> out;
  for (const char ch : code)
  {
    const u8 c = static_cast<u8>(ch);
    if (c >= '0' && c <= '9')
      out.insert(out.end(), {0x82, static_cast<u8>(0x4F + (c - '0'))});
    else if (c >= 'A' && c <= 'Z')
      out.insert(out.end(), {0x82, static_cast<u8>(0x60 + (c - 'A'))});
    else if (c >= 'a' && c <= 'z')
      out.insert(out.end(), {0x82, static_cast<u8>(0x81 + (c - 'a'))});
    else if (c == '#')
      out.insert(out.end(), {0x81, 0x94});
    else
      out.push_back(c);
  }
  return out;
}

void Matchmaking::FindMatch(const SearchSettings& settings)
{
  if (IsSearching())
    return;
  if (m_matchmake_thread.joinable())
    m_matchmake_thread.join();
  m_is_mm_terminated = false;
  m_search_settings = settings;
  {
    std::lock_guard lk(m_mutex);
    m_error_msg.clear();
    m_match.reset();
    m_link = P2PLink();
    m_last_ticket_response = picojson::value();
    m_server_address.clear();
  }
  m_error_source = ErrorSource::None;
  m_ticket_count = 0;
  m_connect_attempts = 0;
  if (!QueueKind(settings.mode))
  {
    NOTICE_LOG_FMT(NETPLAY, "[Matchmaking] {} search: {}", ModeName(settings.mode), NOT_IN_BUILD);
    SetError(ErrorSource::Client, NOT_IN_BUILD);
    m_state = State::ErrorEncountered;
    return;
  }
  if (settings.mode == Mode::Direct && settings.connect_code.empty())
  {
    SetError(ErrorSource::Client, "Enter the other player's code");
    m_state = State::ErrorEncountered;
    return;
  }
  NOTICE_LOG_FMT(NETPLAY, "[Matchmaking] {} search on YouGame", ModeName(settings.mode));
  m_state = State::Initializing;
  m_matchmake_thread = std::thread(&Matchmaking::MatchmakeThread, this);
}

void Matchmaking::MatchmakeThread()
{
  YgQueue::Params params;
  params.kind = *QueueKind(m_search_settings.mode);
  params.compatibility = YgQueue::DefaultCompatibility();
  if (m_search_settings.mode == Mode::Direct)
  {
    const std::string mine = m_user ? m_user->GetUserInfo().connect_code : std::string();
    params.direct = DirectRoomCode(mine, m_search_settings.connect_code);
  }
  params.cancelled = [this] { return m_is_mm_terminated.load(); };
  YgQueue queue(Orca::BoMode::ActiveNet(), std::move(params));
  // Where the search was when it failed: a refused ticket is the ticket's error, the rest the
  // connection's.
  YgQueue::State last = YgQueue::State::Minting;
  queue.SetStateListener([this, &last](YgQueue::State state) {
    switch (state)
    {
    case YgQueue::State::Minting:
      m_state = State::Initializing;
      break;
    case YgQueue::State::Queued:
      m_state = State::Matchmaking;
      break;
    case YgQueue::State::Joining:
      ++m_connect_attempts;
      m_state = State::OpponentConnecting;
      break;
    default:
      return;  // the end states are set below, once the Match is filled
    }
    last = state;
  });
  queue.Run();
  m_ticket_count = queue.Tickets();
  {
    std::lock_guard lk(m_mutex);
    m_last_ticket_response = queue.LastTicket();
  }

  std::optional<YgQueue::Matched> matched;
  if (queue.GetState() == YgQueue::State::Ready)
    matched = queue.TakeMatched();
  if (!matched)
  {
    if (queue.GetState() == YgQueue::State::Error)
    {
      SetError(last == YgQueue::State::Minting ? ErrorSource::CreateTicket :
                                                 ErrorSource::Connection,
               queue.ErrorMessage());
      WARN_LOG_FMT(NETPLAY, "[Matchmaking] {} search failed ({}): {}",
                   ModeName(m_search_settings.mode), queue.ErrorCode(), queue.ErrorMessage());
    }
    else
    {
      SetError(ErrorSource::Client, SHUT_DOWN);
    }
    m_state = State::ErrorEncountered;
    return;
  }

  // Both in the room. In-game ports follow the slots: slot 0 is port 1 and hosts.
  const int slot = matched->slot == 0 ? 0 : 1;
  Match match;
  match.match_id = matched->room;
  match.mode = static_cast<int>(m_search_settings.mode);
  match.is_host = slot == 0;
  match.local_player_index = slot;
  PlayerInfo me;
  me.uid = "yg:" + matched->my_id;
  me.display_name = matched->my_name;
  if (m_user)
  {
    const UserInfo info = m_user->GetUserInfo();
    me.connect_code = info.connect_code;
    if (me.display_name.empty())
      me.display_name = info.display_name;
  }
  me.port = slot + 1;
  me.is_local = true;
  me.chat_messages = User::GetDefaultChatMessages();
  PlayerInfo peer;
  peer.uid = "yg:" + matched->peer_id;
  peer.display_name = matched->peer_name;
  peer.port = 2 - slot;
  peer.chat_messages = User::GetDefaultChatMessages();
  if (slot == 0)
  {
    match.players.push_back(me);
    match.players.push_back(peer);
  }
  else
  {
    match.players.push_back(peer);
    match.players.push_back(me);
  }
  Orca::BoMode::KeepRoom(match.match_id, std::move(matched->conn));
  {
    std::lock_guard lk(m_mutex);
    m_server_address = "YouGame room " + match.match_id;
    m_match = match;
  }
  INFO_LOG_FMT(NETPLAY, "[Matchmaking] Matched in room {}: slot {}, against {}", match.match_id,
               slot, peer.display_name);
  m_state = State::ConnectionSuccess;
  P2PLink link;
  if (m_on_connected)
    m_on_connected(match, link);
  if (link.IsOpen())
  {
    std::lock_guard lk(m_mutex);
    m_link = std::move(link);
  }
}

bool Matchmaking::IsSearching() const
{
  const State s = m_state.load();
  return s == State::Initializing || s == State::Matchmaking || s == State::OpponentConnecting;
}

std::string Matchmaking::GetErrorMessage() const
{
  std::lock_guard lk(m_mutex);
  return m_error_msg;
}

std::optional<Match> Matchmaking::GetMatch() const
{
  std::lock_guard lk(m_mutex);
  return m_match;
}

int Matchmaking::LocalPlayerIndex() const
{
  std::lock_guard lk(m_mutex);
  return m_match ? m_match->local_player_index : 0;
}

u8 Matchmaking::RemotePlayerCount() const
{
  std::lock_guard lk(m_mutex);
  if (!m_match || m_match->players.empty())
    return 0;
  return static_cast<u8>(m_match->players.size() - 1);
}

P2PLink Matchmaking::TakeLink()
{
  std::lock_guard lk(m_mutex);
  return std::move(m_link);
}

std::string Matchmaking::GetLanAddress() const
{
  std::lock_guard lk(m_mutex);
  return m_lan_address;
}

std::string Matchmaking::GetServerAddress() const
{
  std::lock_guard lk(m_mutex);
  return m_server_address;
}

picojson::value Matchmaking::GetLastTicketResponse() const
{
  std::lock_guard lk(m_mutex);
  return m_last_ticket_response;
}

void Matchmaking::SetError(ErrorSource source, std::string message)
{
  {
    std::lock_guard lk(m_mutex);
    m_error_msg = std::move(message);
  }
  m_error_source = source;
}
}  // namespace Online
