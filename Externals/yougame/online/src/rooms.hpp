// The game's online connections and its direct links, as the YouGame app gives them to a game it
// started: the app's desktop/src/net-broker.ts and desktop/src/direct-links.ts, in C++. The wire
// format is theirs exactly, so a game on this library plays against one the app started.
#pragma once
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "json_write.hpp"
#include "loop.hpp"
#include "platform.hpp"

namespace ygonline {
// One answer to a game's request: `result` is a JSON value when ok, else a code and a plain sentence.
struct Answer {
  bool ok = false;
  std::string result = "{}", code, error, field;
  std::vector<std::pair<std::string, std::string>> more;  // a refusal's further members: name, JSON value
  static Answer good(std::string result) { return {true, std::move(result), {}, {}, {}, {}}; }
  static Answer bad(std::string code, std::string error) { return {false, "{}", std::move(code), std::move(error), {}, {}}; }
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
