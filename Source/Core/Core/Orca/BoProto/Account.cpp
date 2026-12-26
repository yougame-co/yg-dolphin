// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BoProto/Account.h"

#include <algorithm>
#include <cstdint>

#include "BrawlOnline/Rollback/PeerData.h"

namespace Orca::BoProto
{
namespace
{
// Node's Buffer.toString("base64url"): no padding, no standard alphabet, zero unused bits.
bool Decode(std::string_view input, std::string& output)
{
  constexpr std::string_view alphabet =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  if (input.empty() || input.size() % 4 == 1)
    return false;
  output.reserve(input.size() * 3 / 4);
  uint32_t bits = 0;
  unsigned count = 0;
  for (char c : input)
  {
    const auto n = alphabet.find(c);
    if (n == alphabet.npos)
      return false;
    bits = (bits << 6) | static_cast<uint32_t>(n);
    count += 6;
    if (count >= 8)
    {
      count -= 8;
      output.push_back(static_cast<char>((bits >> count) & 255));
    }
  }
  return (bits & ((1u << count) - 1)) == 0;
}

bool Parse(const std::string& text, picojson::value& root)
{
  if (!Gprb::PeerData::JsonSafeToParse(text, 32))
    return false;
  std::string error;
  const auto end = picojson::parse(root, text.begin(), text.end(), &error);
  const bool ok = error.empty() && root.is<picojson::object>() &&
                  std::all_of(end, text.end(), [](char c) {
                    return c == ' ' || c == '\r' || c == '\n' || c == '\t';
                  });
  WipeAccountString(error);  // picojson diagnostics quote the input.
  if (!ok)
    return false;
  // Same required strings as the app. Leave the entire object, including extensions, intact.
  for (const char* key : {"uid", "playKey", "connectCode"})
  {
    const auto& field = root.get(key);
    if (!field.is<std::string>() || field.get<std::string>().empty())
      return false;
  }
  return true;
}
}  // namespace

void WipeAccountString(std::string& value)
{
  volatile char* data = value.data();
  for (size_t i = 0; i < value.size(); ++i)
    data[i] = 0;
  value.clear();
}

void WipeAccountJson(picojson::value& value)
{
  if (value.is<std::string>())
    WipeAccountString(value.get<std::string>());
  else if (value.is<picojson::object>())
    for (auto& entry : value.get<picojson::object>())
      WipeAccountJson(entry.second);
  else if (value.is<picojson::array>())
    for (auto& entry : value.get<picojson::array>())
      WipeAccountJson(entry);
  value = picojson::value();
}

Account& AppAccount()
{
  static Account account;
  return account;
}

Account::~Account()
{
  Drop();
}

void Account::Begin()
{
  m_fell_back = false;
  m_state = State::Starting;
}

void Account::Offered(Clock::time_point now)
{
  if (m_state == State::Starting)
  {
    // Older hosts may never answer caps. Start this grace period at the offer, not at boot.
    m_deadline = now + std::chrono::seconds(2);
    m_state = State::Offered;
  }
}

std::string_view Account::Agree(bool agreed, Clock::time_point now)
{
  if (m_state == State::Offered)
  {
    if (agreed)
    {
      m_deadline = now + std::chrono::seconds(10);
      m_state = State::Requested;
      return "orca need boaccount";
    }
    m_state = State::Legacy;
  }
  else if (!agreed && InMemory())
  {
    Drop();
  }
  return {};
}

std::string_view Account::Tick(Clock::time_point now)
{
  if (m_state == State::Offered && now >= m_deadline)
    m_state = State::Legacy;
  if (m_state == State::Requested && now >= m_deadline)
  {
    Drop();
    return "orca boaccount error timeout";
  }
  return {};
}

std::string_view Account::Command(std::string& line, Clock::time_point now)
{
  const bool drop = line == "boaccount -";
  std::string text;
  const bool decoded = m_state == State::Requested && line.starts_with("boaccount ") && !drop &&
                       Decode(std::string_view(line).substr(10), text);
  WipeAccountString(line);
  line = "boaccount <redacted>";

  std::string_view result = "orca boaccount error not_requested";
  if (drop)  // Sign-out and quit can both clear the same account.
  {
    Drop();
    return "orca boaccount ok";
  }
  if (const auto timeout = Tick(now); !timeout.empty())
    result = timeout;
  else if (m_state == State::Requested)
  {
    std::lock_guard lock(m_mutex);
    if (decoded && Parse(text, m_root))
    {
      m_state = State::Received;
      result = "orca boaccount ok";
    }
    else
    {
      // No account came: fall back to the linked sign-in file (Legacy), never a dead sign-out.
      WipeAccountJson(m_root);
      m_fell_back = true;
      m_state = State::Legacy;
      result = decoded ? "orca boaccount error bad_json" : "orca boaccount error bad_base64";
    }
  }
  WipeAccountString(text);
  return result;
}

bool Account::Waiting() const
{
  const State state = m_state;
  return state == State::Starting || state == State::Offered || state == State::Requested;
}

bool Account::InMemory() const
{
  const State state = m_state;
  return state == State::Requested || state == State::Received || state == State::SignedOut;
}

bool Account::SignedIn() const
{
  return m_state == State::Received;
}

bool Account::FellBack() const
{
  return m_fell_back;
}

bool Account::Take(picojson::value& root)
{
  std::lock_guard lock(m_mutex);
  if (!SignedIn() || !m_root.is<picojson::object>())
    return false;
  root.swap(m_root);
  return true;
}

void Account::Drop()
{
  std::lock_guard lock(m_mutex);
  WipeAccountJson(m_root);
  // Before an account arrives (timeout, "boaccount -", a withdrawn agreement), the handoff
  // failed: use the linked sign-in file. After one arrived, a drop is a sign-out and stays one.
  if (m_state == State::Requested)
  {
    m_fell_back = true;
    m_state = State::Legacy;
  }
  else if (InMemory())
  {
    m_state = State::SignedOut;
  }
}
}  // namespace Orca::BoProto
