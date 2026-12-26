// What a game started on its own hears when no YouGame app is open (with it open, only the net*/direct* requests and
// matchReceipt come here): hello, signIn, signOut, playerSeat, matchReceipt, mpTicket and
// together and the net*/direct* requests, answered as the app's local channel answers them (desktop/src/local-channel.ts).
#pragma once
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "rooms.hpp"
#include "together.hpp"
#include "player_key.hpp"
#include "replays.hpp"

namespace ygonline {
class Host {
public:
  // `say` takes one whole line for the game, newline included. Everything here runs on the loop's thread.
  Host(Loop& loop, Platform& platform, bool staging, std::function<void(const std::string&)> say,
       std::string recordsData = {});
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
  static const char* hostSystem();
  static std::string copyVersion(const std::string& v);
  void who(std::function<void()> done);
  void playerSeat(const json::Value& message, Answered done);
  // Match results: every results log gets the receipt, kept on disk until it lands (host.cpp, "Match results").
  struct Receipt {
    std::string name, url, hex;  // hex: the receipt
    int64_t added = 0, next = 0;  // wall-clock milliseconds
    int tries = 0;
  };
  void matchReceipt(const std::string& bytes, Answered done);
  std::vector<std::string> resultsLogs();
  void sendReceipt(Receipt r, std::function<void(int outcome, int status)> done);
  void keepReceipt(const Receipt& r, bool fresh);
  void dropReceipt(const std::string& name);
  std::vector<Receipt> loadReceipts();
  void drainReceipts();
  void drainNext(std::shared_ptr<std::vector<Receipt>> due, size_t at, std::shared_ptr<void> held);
  void planReceipts();
  void receiptsLater(int64_t ms);
  void ticket(const json::Value& message, int tries, bool fresh, std::function<void(Answer, int)> done);

  Loop& loop_;
  Platform& platform_;
  std::string site_;
  std::function<void(const std::string&)> say_;
  Rooms rooms_;
  Together together_;
  PlayerKeys playerKeys_;
  Replays replays_;
  const std::string recordsData_;
  bool replaysOff_;

  std::string slug_, clientId_, buildId_, anonymousId_;
  std::string version_;  // the first hello's version ("" when it sent none we can pass on)
  bool testBuild_ = false, standIn_ = false;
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

  std::multiset<std::string> sending_;       // receipts with a POST on its way
  std::map<std::string, Receipt> unsaved_;   // ones the disk wouldn't keep: tried while this copy runs
  bool draining_ = false;
  uint64_t drainTimer_ = 0;
  int64_t drainAt_ = 0;
};
}  // namespace ygonline
