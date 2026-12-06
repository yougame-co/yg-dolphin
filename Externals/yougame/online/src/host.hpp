// What a game started on its own hears when no YouGame app is open (with it open, only the net*/direct* requests come here): hello, signIn, signOut, playerSeat, matchReceipt, mpTicket and
// together and the net*/direct* requests, answered as the app's local channel answers them (desktop/src/local-channel.ts).
#pragma once
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "rooms.hpp"
#include "together.hpp"
#include "player_key.hpp"

namespace ygonline {
class Host {
public:
  // `say` takes one whole line for the game, newline included. Everything here runs on the loop's thread.
  Host(Loop& loop, Platform& platform, bool staging, std::function<void(const std::string&)> say);
  ~Host();
  void line(const std::string& text);  // one line from the game
  // With the app open: its lines to the game. leaves: whether it leaves the connections to us (1, 0), -1 when the
  // line doesn't say. concerns: heard() has something to do with it.
  static int leaves(const std::string& line);
  static bool concerns(const std::string& line);
  void heard(const std::string& line);
  void end(std::function<void()> done = {});  // `done`: the sign-in is kept safely, the loop may stop

private:
  using Ready = std::function<void(Answer)>;  // good, or why not

  void answer(int64_t id, const Answer& a, int retryAfter = 0);
  void push(const std::string& object);
  std::string hello() const;

  void load();
  void save();
  void forget();
  json::Value kept();
  bool adopt();
  void signIn(Answered done);
  void startSignIn(Answered done);
  void poll();
  void signOut(Answered done);
  void signInOver(const char* push);
  bool takeTokens(const std::string& body);

  void client(Ready done);  // the game's sign-in id
  void token(bool fresh, Ready done);
  void refresh(int waited);
  void spend(int tries);
  void refreshed(const Answer& a);
  void build(Ready done);  // which published build this program is
  void who(std::function<void()> done);
  void playerSeat(const json::Value& message, Answered done);
  void matchReceipt(const std::string& bytes, int tries, Answered done);
  void ticket(const json::Value& message, int tries, bool fresh, std::function<void(Answer, int)> done);

  Loop& loop_;
  Platform& platform_;
  std::string site_;
  std::function<void(const std::string&)> say_;
  Rooms rooms_;
  Together together_;
  PlayerKeys playerKeys_;

  std::string slug_, clientId_, buildId_, anonymousId_;
  bool testBuild_ = false;
  std::string refresh_, access_, playerId_, playerName_;
  int64_t accessUntil_ = 0;
  std::vector<Ready> waiting_;  // for the refresh that is running
  std::shared_ptr<void> held_;  // while the refresh token is being spent
  std::function<void()> ended_;
  int64_t player_ = 0;          // one more with each sign-out: an answer asked for before it is too late

  struct Code {
    std::string device, user, page, opened;
    int64_t until = 0, interval = 5000;
    int64_t run = 0;
  };
  Code code_;  // device is empty when no sign-in is running
  bool starting_ = false, askedName_ = false;
  int64_t runs_ = 0;
};
}  // namespace ygonline
