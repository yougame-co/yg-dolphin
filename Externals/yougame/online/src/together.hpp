// The game's party, lobby and chat when its own sign-in takes the place of the app's page.
#pragma once
#include "rooms.hpp"

namespace ygonline {
class Together {
public:
  // token answers with the game's bearer (a new one when asked for a fresh one), or a refusal. Nothing here leaves the loop's thread.
  Together(Loop& loop, Platform& platform, std::string site, std::function<void(bool fresh, Answered)> token,
           std::function<void(const std::string&)> push);
  ~Together();
  static std::string hello();  // the protocol's version, level, ops and kinds
  void request(const std::string& slug, const json::Value& message, Answered done);
  void end(const char* reason = nullptr);  // sign-out ("account"), or the game ending (silent)

private:
  struct State;
  std::shared_ptr<State> state_;
};
}  // namespace ygonline
