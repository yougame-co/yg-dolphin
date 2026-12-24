// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BrawlOnline/YgRoomLink.h"

#include <algorithm>
#include <charconv>
#include <iterator>
#include <string>
#include <system_error>
#include <utility>

#include <fmt/format.h>
#include <picojson.h>

#include "Common/Logging/Log.h"
#include "Core/Orca/SafeJson.h"

namespace Orca::BoMode
{
namespace
{
using namespace std::chrono_literals;

constexpr char BASE64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
// How long the reader waits for an event before it looks at the queues again (frames the budget
// held back, a close).
constexpr auto READ_WAIT = 5ms;
// {"t":"msg","d":"  ...  ","to":  ...  }
constexpr size_t FRAME_HEAD = 16;
constexpr size_t FRAME_TAIL = 8;
// "c" + index + "/" + count + ":", each number at most 10 digits.
constexpr size_t CHUNK_HEAD_MAX = 23;

int Base64Value(char c)
{
  if (c >= 'A' && c <= 'Z')
    return c - 'A';
  if (c >= 'a' && c <= 'z')
    return c - 'a' + 26;
  if (c >= '0' && c <= '9')
    return c - '0' + 52;
  if (c == '+')
    return 62;
  if (c == '/')
    return 63;
  return -1;
}

const picojson::value* Field(const picojson::object& o, const char* key)
{
  const auto it = o.find(key);
  return it == o.end() ? nullptr : &it->second;
}

std::string Str(const picojson::object& o, const char* key)
{
  const picojson::value* v = Field(o, key);
  return v && v->is<std::string>() ? v->get<std::string>() : std::string();
}

// A non-negative decimal number of at most 10 digits, or nullopt.
std::optional<size_t> Number(std::string_view text)
{
  if (text.empty() || text.size() > 10)
    return std::nullopt;
  u64 n = 0;
  const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), n);
  if (ec != std::errc() || end != text.data() + text.size())
    return std::nullopt;
  return static_cast<size_t>(n);
}

// The down reason for the room's connection closing with `code` and `reason`.
std::string ConnectionClosed(int code, const std::string& reason)
{
  return fmt::format("the room's connection closed ({}{}{})", code, reason.empty() ? "" : " ",
                     reason);
}
}  // namespace

// ---- Base64 ----

std::string Base64Encode(std::string_view bytes)
{
  std::string out;
  out.reserve((bytes.size() + 2) / 3 * 4);
  for (size_t i = 0; i < bytes.size(); i += 3)
  {
    const u32 a = static_cast<u8>(bytes[i]);
    const u32 b = i + 1 < bytes.size() ? static_cast<u8>(bytes[i + 1]) : 0u;
    const u32 c = i + 2 < bytes.size() ? static_cast<u8>(bytes[i + 2]) : 0u;
    const u32 n = (a << 16) | (b << 8) | c;
    out.push_back(BASE64[(n >> 18) & 63]);
    out.push_back(BASE64[(n >> 12) & 63]);
    out.push_back(i + 1 < bytes.size() ? BASE64[(n >> 6) & 63] : '=');
    out.push_back(i + 2 < bytes.size() ? BASE64[n & 63] : '=');
  }
  return out;
}

std::optional<std::string> Base64Decode(std::string_view text)
{
  if (text.size() % 4 != 0)
    return std::nullopt;
  std::string out;
  out.reserve(text.size() / 4 * 3);
  for (size_t i = 0; i < text.size(); i += 4)
  {
    const bool last = i + 4 == text.size();
    int v[4];
    for (int k = 0; k < 4; ++k)
    {
      // Padding only at the very end: "xx==" or "xxx=".
      if (text[i + k] == '=' && last && k >= 2 && (k == 3 || text[i + 3] == '='))
        v[k] = -2;
      else
        v[k] = Base64Value(text[i + k]);
      if (v[k] == -1)
        return std::nullopt;
    }
    if (v[0] < 0 || v[1] < 0)
      return std::nullopt;
    const u32 n = (static_cast<u32>(v[0]) << 18) | (static_cast<u32>(v[1]) << 12) |
                  (static_cast<u32>(std::max(v[2], 0)) << 6) |
                  static_cast<u32>(std::max(v[3], 0));
    out.push_back(static_cast<char>((n >> 16) & 0xff));
    if (v[2] >= 0)
      out.push_back(static_cast<char>((n >> 8) & 0xff));
    else if ((n & 0xffff) != 0)
      return std::nullopt;  // not canonical: bits under the padding
    if (v[3] >= 0)
      out.push_back(static_cast<char>(n & 0xff));
    else if (v[2] >= 0 && (n & 0xff) != 0)
      return std::nullopt;
  }
  return out;
}

// ---- YgSendBudget ----

YgSendBudget::YgSendBudget(double messages_per_second, double message_burst,
                           double bytes_per_second, double byte_burst)
    : m_message_rate(messages_per_second), m_message_burst(message_burst),
      m_byte_rate(bytes_per_second), m_byte_burst(byte_burst), m_messages(message_burst),
      m_bytes(byte_burst)
{
}

void YgSendBudget::Refill(Clock::time_point now)
{
  if (m_at && now > *m_at)
  {
    const double dt = std::chrono::duration<double>(now - *m_at).count();
    m_messages = std::min(m_message_burst, m_messages + dt * m_message_rate);
    m_bytes = std::min(m_byte_burst, m_bytes + dt * m_byte_rate);
  }
  if (!m_at || now > *m_at)
    m_at = now;
}

bool YgSendBudget::TrySpend(size_t bytes, Clock::time_point now)
{
  Refill(now);
  if (m_messages < 1.0 || m_bytes < static_cast<double>(bytes))
    return false;
  m_messages -= 1.0;
  m_bytes -= static_cast<double>(bytes);
  return true;
}

// ---- YgRoomLink ----

YgRoomLink::YgRoomLink(std::shared_ptr<YgConn> conn, std::string my_id, std::string peer_id)
    : YgRoomLink(std::move(conn), std::move(my_id), std::move(peer_id), Options())
{
}

YgRoomLink::YgRoomLink(std::shared_ptr<YgConn> conn, std::string my_id, std::string peer_id,
                       Options options)
    : m_conn(std::move(conn)), m_my_id(std::move(my_id)), m_peer_id(std::move(peer_id)),
      m_to_json(picojson::value(m_peer_id).serialize()), m_options(options),
      m_budget(options.messages_per_second, options.message_burst, options.bytes_per_second,
               options.byte_burst)
{
  if (!m_conn || m_conn->IsClosed())
  {
    m_connected = false;
    m_down_reason = "the match's room is gone";
    return;
  }
  m_thread = std::thread([this] { Run(); });
}

YgRoomLink::~YgRoomLink()
{
  m_stop = true;
  if (m_thread.joinable())
    m_thread.join();
  if (m_conn)
    m_conn->Close(1000, "left");
}

std::string YgRoomLink::MsgFrame(std::string_view to_json, std::string_view d)
{
  std::string frame;
  frame.reserve(FRAME_HEAD + d.size() + FRAME_TAIL + to_json.size());
  frame += R"({"t":"msg","d":")";
  frame += d;
  frame += R"(","to":)";
  frame += to_json;
  frame += '}';
  return frame;
}

size_t YgRoomLink::ChunkRaw() const
{
  const size_t fixed = FRAME_HEAD + FRAME_TAIL + m_to_json.size() + CHUNK_HEAD_MAX;
  const size_t text = m_options.max_frame > fixed + 4 ? m_options.max_frame - fixed : 4;
  return text / 4 * 3;
}

void YgRoomLink::SendControl(std::string message)
{
  if (!m_connected)
    return;
  const size_t raw = ChunkRaw();
  const size_t count = std::max<size_t>(1, (message.size() + raw - 1) / raw);
  std::vector<std::string> frames;
  frames.reserve(count);
  for (size_t i = 0; i < count; ++i)
  {
    const std::string_view piece =
        std::string_view(message).substr(std::min(i * raw, message.size()), raw);
    const std::string d = "c" + std::to_string(i) + "/" + std::to_string(count) + ":" +
                          Base64Encode(piece);
    frames.push_back(MsgFrame(m_to_json, d));
  }
  {
    std::lock_guard lock(m_out_mutex);
    if (m_close_reason)
      return;
    for (std::string& frame : frames)
      m_ordered.push_back(std::move(frame));
  }
  {
    std::lock_guard lock(m_stats_mutex);
    ++m_stats.control_sent;
  }
  Flush();
}

void YgRoomLink::SendSession(std::string packet)
{
  if (!m_connected)
    return;
  std::string text = Base64Encode(packet);
  const size_t frame = FRAME_HEAD + FRAME_TAIL + m_to_json.size() + 1 + text.size();
  if (frame > m_options.max_frame)
  {
    // Fixed sessions send inputs, never keyframes: nothing should come near this.
    WARN_LOG_FMT(BRAWLBACK, "BO room link: a {}-byte session packet is too big for one frame",
                 packet.size());
    std::lock_guard lock(m_stats_mutex);
    ++m_stats.session_dropped;
    return;
  }
  u64 dropped = 0;
  {
    std::lock_guard lock(m_out_mutex);
    if (m_close_reason)
      return;
    m_session_out.emplace_back(Clock::now(), std::move(text));
    while (m_session_out.size() > m_options.max_session_queue)
    {
      m_session_out.pop_front();
      ++dropped;
    }
  }
  if (dropped)
  {
    std::lock_guard lock(m_stats_mutex);
    m_stats.session_dropped += dropped;
  }
  Flush();
}

bool YgRoomLink::SendRoomFrame(std::string text)
{
  if (!m_connected || text.size() > m_options.max_frame)
    return false;
  {
    std::lock_guard lock(m_out_mutex);
    if (m_close_reason)
      return false;
    m_ordered.push_back(std::move(text));
  }
  Flush();
  return true;
}

void YgRoomLink::Close(std::string reason)
{
  {
    std::lock_guard lock(m_out_mutex);
    if (m_close_reason)
      return;
    m_close_reason = reason.empty() ? std::string("left") : std::move(reason);
    m_close_by = Clock::now() + m_options.close_flush;
    m_session_out.clear();
  }
  // The reader closes the connection once the queue is out (or the time is up).
  Flush();
}

void YgRoomLink::Flush()
{
  std::lock_guard lock(m_out_mutex);
  if (m_conn_closed || !m_conn)
    return;
  const auto now = Clock::now();
  u64 frames = 0, bytes = 0, session = 0, dropped = 0;
  // Nothing goes before the connection is open (or after it closes): the frames wait.
  while (m_connected && m_conn->IsOpen())
  {
    std::string frame;
    size_t packets = 0;
    if (!m_ordered.empty())
    {
      if (!m_budget.TrySpend(m_ordered.front().size(), now))
        break;
      frame = std::move(m_ordered.front());
      m_ordered.pop_front();
    }
    else if (!m_session_out.empty())
    {
      while (!m_session_out.empty() && now - m_session_out.front().first > m_options.session_max_age)
      {
        m_session_out.pop_front();
        ++dropped;
      }
      if (m_session_out.empty())
        break;
      // As many of the waiting packets as fit one frame, oldest first.
      size_t size = FRAME_HEAD + FRAME_TAIL + m_to_json.size() + 1;
      for (const auto& waiting : m_session_out)
      {
        const size_t more = waiting.second.size() + (packets ? 1 : 0);
        if (packets && size + more > m_options.max_frame)
          break;
        size += more;
        ++packets;
      }
      if (!m_budget.TrySpend(size, now))
        break;
      std::string d = "s";
      d.reserve(size);
      for (size_t i = 0; i < packets; ++i)
      {
        if (i)
          d.push_back('.');
        d += m_session_out.front().second;
        m_session_out.pop_front();
      }
      frame = MsgFrame(m_to_json, d);
    }
    else
    {
      break;
    }
    const size_t size = frame.size();
    if (!m_conn->Send(frame))
    {
      // Open, yet not sent (no bridge to write to): this frame is lost. The reader sees a close
      // and takes the link down.
      std::lock_guard stats_lock(m_stats_mutex);
      ++m_stats.errors;
      continue;
    }
    ++frames;
    bytes += size;
    session += packets;
  }
  if (m_close_reason && !m_conn_closed &&
      (m_ordered.empty() || !m_connected || now >= m_close_by))
  {
    m_conn_closed = true;
    m_ordered.clear();
    m_conn->Close(1000, *m_close_reason);
  }
  if (frames || dropped)
  {
    std::lock_guard stats_lock(m_stats_mutex);
    m_stats.frames_sent += frames;
    m_stats.bytes_sent += bytes;
    m_stats.session_sent += session;
    m_stats.session_dropped += dropped;
  }
}

void YgRoomLink::Run()
{
  while (!m_stop)
  {
    std::optional<YgEvent> event = m_conn->WaitEvent(READ_WAIT);
    while (event && !m_stop)
    {
      Handle(*event);
      event = m_conn->Pop();
    }
    Flush();
  }
}

void YgRoomLink::Handle(const YgEvent& event)
{
  switch (event.kind)
  {
  case YgEvent::Kind::Open:
    return;
  case YgEvent::Kind::Error:
  {
    // A refused send: a message is lost, which a control message can't afford. The budget keeps
    // this from happening; say so loudly when it does.
    ERROR_LOG_FMT(BRAWLBACK, "BO room link: the broker refused a send: {} {}", event.code,
                  event.message);
    std::lock_guard lock(m_stats_mutex);
    ++m_stats.errors;
    return;
  }
  case YgEvent::Kind::Close:
    Down(ConnectionClosed(event.close_code, event.reason));
    return;
  case YgEvent::Kind::Message:
    HandleFrame(event.data);
    return;
  }
}

void YgRoomLink::HandleFrame(const std::string& text)
{
  picojson::value value;
  if (!Json::ParseJson(text, &value, Json::NumberPolicy::Finite) ||
      !value.is<picojson::object>())
  {
    std::lock_guard lock(m_stats_mutex);
    ++m_stats.ignored;
    return;
  }
  const picojson::object& frame = value.get<picojson::object>();
  const std::string t = Str(frame, "t");
  if (t == "leave")
  {
    const picojson::value* player = Field(frame, "player");
    if (player && player->is<picojson::object>() &&
        Str(player->get<picojson::object>(), "id") == m_peer_id)
    {
      Down("the other player left the room (" + Str(frame, "reason") + ")");
    }
    return;
  }
  const picojson::value* d = Field(frame, "d");
  if (t != "msg" || Str(frame, "from") != m_peer_id || !d || !d->is<std::string>() ||
      d->get<std::string>().empty())
  {
    // The room's own frames (welcome, join, ping, ...) and anyone else's messages.
    std::lock_guard lock(m_stats_mutex);
    ++m_stats.ignored;
    return;
  }
  const std::string& payload = d->get<std::string>();
  const std::string_view rest = std::string_view(payload).substr(1);
  if (payload[0] == 'c')
  {
    HandleControlChunk(rest);
    return;
  }
  if (payload[0] != 's')
  {
    std::lock_guard lock(m_stats_mutex);
    ++m_stats.malformed;
    return;
  }
  std::vector<std::string> packets;
  bool bad = false;
  size_t start = 0;
  while (start <= rest.size())
  {
    const size_t end = std::min(rest.find('.', start), rest.size());
    std::optional<std::string> packet = Base64Decode(rest.substr(start, end - start));
    if (packet && !packet->empty())
      packets.push_back(std::move(*packet));
    else
      bad = true;
    start = end + 1;
  }
  {
    std::lock_guard lock(m_in_mutex);
    for (std::string& packet : packets)
      m_session_in.push_back(std::move(packet));
    while (m_session_in.size() > m_options.max_session_inbox)
      m_session_in.pop_front();
  }
  std::lock_guard lock(m_stats_mutex);
  m_stats.session_received += packets.size();
  if (bad)
    ++m_stats.malformed;
}

void YgRoomLink::HandleControlChunk(std::string_view payload)
{
  const size_t slash = payload.find('/');
  const size_t colon = payload.find(':');
  std::optional<size_t> index, count;
  std::optional<std::string> bytes;
  if (slash != std::string_view::npos && colon != std::string_view::npos && slash < colon)
  {
    index = Number(payload.substr(0, slash));
    count = Number(payload.substr(slash + 1, colon - slash - 1));
    bytes = Base64Decode(payload.substr(colon + 1));
  }
  bool complete = false;
  bool bad = false;
  {
    std::lock_guard lock(m_in_mutex);
    if (!index || !count || !bytes || *count == 0 || *index >= *count)
    {
      bad = true;
    }
    else if (*index == 0)
    {
      // A new message (one cut short before it is dropped).
      bad = m_rx_count != 0;
      m_rx_count = *count;
      m_rx_next = 0;
      m_rx_buffer.clear();
    }
    else if (*index != m_rx_next || *count != m_rx_count)
    {
      bad = true;
      m_rx_count = 0;
      m_rx_next = 0;
      m_rx_buffer.clear();
    }
    if (index && count && bytes && *count != 0 && *index < *count && m_rx_count == *count &&
        *index == m_rx_next)
    {
      if (m_rx_buffer.size() + bytes->size() > m_options.max_control)
      {
        bad = true;
        m_rx_count = 0;
        m_rx_next = 0;
        m_rx_buffer.clear();
      }
      else
      {
        m_rx_buffer += *bytes;
        ++m_rx_next;
        if (m_rx_next == m_rx_count)
        {
          m_control_in.push_back(std::move(m_rx_buffer));
          m_rx_buffer = std::string();
          m_rx_count = 0;
          m_rx_next = 0;
          complete = true;
        }
      }
    }
  }
  {
    // Count before waking a waiter: a caller that has just taken this message may read the stats.
    std::lock_guard lock(m_stats_mutex);
    if (complete)
      ++m_stats.control_received;
    if (bad)
      ++m_stats.malformed;
  }
  if (complete)
    m_arrived.notify_all();
}

void YgRoomLink::Down(std::string reason)
{
  {
    std::lock_guard lock(m_in_mutex);
    if (!m_connected)
      return;
    m_down_reason = std::move(reason);
    m_connected = false;
  }
  NOTICE_LOG_FMT(BRAWLBACK, "BO room link: down: {}", DownReason());
  m_arrived.notify_all();
  std::lock_guard lock(m_out_mutex);
  m_ordered.clear();
  m_session_out.clear();
}

std::vector<std::string> YgRoomLink::TakeControl()
{
  std::lock_guard lock(m_in_mutex);
  std::vector<std::string> taken(std::make_move_iterator(m_control_in.begin()),
                                 std::make_move_iterator(m_control_in.end()));
  m_control_in.clear();
  return taken;
}

std::vector<std::string> YgRoomLink::TakeSession()
{
  std::lock_guard lock(m_in_mutex);
  std::vector<std::string> taken(std::make_move_iterator(m_session_in.begin()),
                                 std::make_move_iterator(m_session_in.end()));
  m_session_in.clear();
  return taken;
}

std::optional<std::string> YgRoomLink::WaitControl(std::chrono::milliseconds timeout)
{
  std::unique_lock lock(m_in_mutex);
  m_arrived.wait_for(lock, timeout, [this] { return !m_control_in.empty() || !m_connected; });
  if (m_control_in.empty())
    return std::nullopt;
  std::string message = std::move(m_control_in.front());
  m_control_in.pop_front();
  return message;
}

bool YgRoomLink::Connected() const
{
  return m_connected && m_conn && !m_conn->IsClosed();
}

bool YgRoomLink::ControlWaiting() const
{
  std::lock_guard lock(m_in_mutex);
  return !m_control_in.empty();
}

std::string YgRoomLink::DownReason() const
{
  std::lock_guard lock(m_in_mutex);
  // Closed, and the reader hasn't got to the Close event yet: the same reason it will give.
  if (m_connected && m_conn && m_conn->IsClosed())
  {
    const auto [code, reason] = m_conn->CloseStatus();
    return ConnectionClosed(code, reason);
  }
  return m_down_reason;
}

YgRoomLink::Stats YgRoomLink::GetStats() const
{
  std::lock_guard lock(m_stats_mutex);
  return m_stats;
}

void RankedFinish::Begin(const std::shared_ptr<YgRoomLink>& link, bool ranked)
{
  std::lock_guard lock(m_mutex);
  m_link = link;
  m_ranked = ranked;
  m_reported = false;
}

void RankedFinish::End(const std::shared_ptr<YgRoomLink>& link)
{
  std::lock_guard lock(m_mutex);
  if (m_link.lock() == link)
    m_link.reset();
}

bool RankedFinish::Report(bool i_won)
{
  std::shared_ptr<YgRoomLink> link;
  {
    std::lock_guard lock(m_mutex);
    link = m_link.lock();
    if (!link || !m_ranked || m_reported)
      return false;
    m_reported = true;
  }
  const std::string& winner = i_won ? link->MyId() : link->PeerId();
  const bool sent = link->SendRoomFrame(FinishFrame(winner));
  NOTICE_LOG_FMT(BRAWLBACK, "BO orca session: ranked result ({}, winner {}) {}",
                 i_won ? "won" : "lost", winner,
                 sent ? "sent to the room" : "not sent: the room is gone");
  return sent;
}

std::string RankedFinish::FinishFrame(const std::string& winner_id)
{
  picojson::object finish;
  finish["t"] = picojson::value(std::string("finish"));
  finish["winner"] = picojson::value(winner_id);
  return picojson::value(std::move(finish)).serialize();
}

std::optional<bool> RankedWinFromGames(const std::vector<Orca::Engine::GameResult>& games,
                                       int local_seat)
{
  for (const Orca::Engine::GameResult& game : games)
  {
    if (game.kind != Orca::Engine::GameResult::Kind::Win)
      continue;
    // A 1v1 on ports 1 and 2 only.
    if (game.players != 2 || (game.winner_port != 0 && game.winner_port != 1))
      continue;
    return game.winner_port == local_seat;
  }
  return std::nullopt;
}
}  // namespace Orca::BoMode
