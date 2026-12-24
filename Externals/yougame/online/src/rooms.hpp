// The game's online connections and its direct links, as the YouGame app gives them to a game it
// started: the app's desktop/src/net-broker.ts and desktop/src/direct-links.ts, in C++. The wire
// format is theirs exactly, so a game on this library plays against one the app started.
#pragma once
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "json_write.hpp"
#include "loop.hpp"
#include "platform.hpp"

namespace ygonline {
// One answer to a game's request: `result` is a JSON value when ok, else a code and a plain sentence.
struct Answer {
  bool ok = false;
  std::string result = "{}", code, error, field;
  static Answer good(std::string value) { return {true, std::move(value), {}, {}, {}}; }
  static Answer bad(std::string why, std::string sentence) { return {false, "{}", std::move(why), std::move(sentence), {}}; }
};
using Answered = std::function<void(Answer)>;

class Rooms {
public:
  // `push` takes one push object's JSON ({"type":"net",...} or {"type":"direct",...}).
  Rooms(Loop& loop, Platform& platform, std::function<void(const std::string&)> push);
  ~Rooms();
  // The `netBroker` field of hello, a JSON object: mode "internet", the app's limits, and `direct`.
  std::string hello() const;
  // An mpTicket answer on its way to the game. Its ticket may open connections from now on.
  void remember(const json::Value& answer);
  // A guest queue answer's `socket` (POST /api/omc/queue, Host omcQueue): netOpen with its ticket and accept=1 opens
  // exactly that text, never rebuilt, with the upgrade headers `sign` makes for it (serverTime: the rooms server's clock
  // after its 401 "clock", once; else none). Returns the ticket; empty when it isn't a queue socket this library opens.
  using Signer = std::function<Headers(const std::string& url, std::optional<int64_t> serverTime)>;
  std::string guest(const std::string& socket, Signer sign);
  // The player's choice in the app: every link made from now on uses the relay.
  void relayOnly(bool on);
  // Current match room, else the last one closed in the past 15 minutes. Queue/world/watch sockets do not count.
  RecordRoom recordRoom() const;
  // netOpen, netSend, netClose, directAttach, directOpen, directClose. `done` may run before this returns.
  void request(const std::string& type, const json::Value& message, Answered done);
  // The player signed out or the game is ending: leaves rooms, closes every connection and link.
  void end();

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
}  // namespace ygonline
