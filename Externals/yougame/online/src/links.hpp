#pragma once
#include "rooms.hpp"

namespace ygonline {
struct DirectRoom {
  int64_t conn = 0;
  std::string code, game, me;
  std::optional<std::string> account;
  std::string search, ice = "null";
};

// The rooms broker supplies authenticated metadata; games cannot send these signals themselves.
class Links {
public:
  using Send = std::function<bool(int64_t, const std::string &, const std::string &)>;
  Links(Loop &loop, Platform &platform, Send send, std::function<void(const std::string &)> push);
  ~Links();
  static std::string hello();
  void request(const std::string &type, const json::Value &message, Answered done);
  void frame(const DirectRoom &meta, const json::Value &frame);
  void closeRoom(int64_t conn, bool unexpected = false);
  void relayOnly(bool on); // for every link made from now on
  void end();

private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};
} // namespace ygonline
