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
class OmcSession;  // omc_sign.hpp
class Host {
public:
  // `say` takes one whole line for the game, newline included. Everything here runs on the loop's thread.
  Host(Loop& loop, Platform& platform, bool staging, std::function<void(const std::string&)> say, bool appStarted = false);
  ~Host();
  void line(const std::string& text);  // one line from the game
  // With the app open: its lines to the game. leaves: whether it leaves the connections to us (1, 0), -1 when the
  // line doesn't say. concerns: heard() has something to do with it.
  static int leaves(const std::string& line);
  static bool concerns(const std::string& line);
  void heard(const std::string& line);
  void end(std::function<void()> done = {});  // `done`: the sign-in is kept safely, the loop may stop
  void appStarted() { appStarted_ = true; replays_.stop(); }
  void matchOver() { replays_.matchOver(); }
  bool replayResult(const std::string& bytes);
  bool agentTest = false;  // YOUGAME_AGENT_TEST=1 (agent_test.hpp): tickets say so, so production can refuse the seat
  std::function<int64_t()> wallClock;  // Unix seconds, for the guest queue's signatures; empty: this computer's clock

private:
  using Ready = std::function<void(Answer)>;  // good, or why not

  void answer(int64_t id, const Answer& a, int retryAfter = 0);
  void push(const std::string& object);
  std::string hello() const;
  void http(HttpRequest request, std::function<void(HttpReply)> done);
  uint64_t after(int64_t ms, Loop::Task task);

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
  struct Receipt {
    std::string id, bytes;
    int64_t added = 0, next = 0;
    int tries = 0;
    bool file = false;
  };
  struct ReceiptStore;
  std::map<std::string, Receipt> unsaved_;
  std::set<std::string> sending_;
  std::vector<std::string> deliveredFiles_; // fallback when the journal is unavailable
  void flushReceipts(int budgetMs);
  bool queueReceipt(const std::string& bytes);
  uint64_t drainTimer_ = 0;
  int64_t drainAt_ = 0;
  bool draining_ = false;
  void matchReceipt(const std::string& bytes, std::function<void(Answer, int)> done, int64_t ended, int64_t player, bool file);
  void sendReceipt(Receipt r, std::function<void(HttpReply)> done);
  void receiptsLater(int64_t delay);
  void drainReceipts();
  void ticket(const json::Value& message, int tries, bool fresh, std::function<void(Answer, int)> done);
  void omcQueue(const json::Value& message, Answered done);
  struct OmcAsk;  // a guest search's pool and seat fields (host.cpp)
  void omcSeat(std::shared_ptr<const OmcSession> session, std::shared_ptr<const OmcAsk> ask, bool again, Answered done);
  void omcPost(std::shared_ptr<const OmcSession> session, std::shared_ptr<const OmcAsk> ask, std::string body, bool again, Answered done);

  Loop& loop_;
  Platform& platform_;
  std::string site_;
  std::function<void(const std::string&)> say_;
  Rooms rooms_;
  Together together_;
  PlayerKeys playerKeys_;
  Replays replays_;
  bool appStarted_ = false;

  std::string slug_, clientId_, buildId_, anonymousId_;
  std::string programSha_;  // this program's SHA-256 (64 lower-case hex), read once by build()
  std::string version_;  // the first hello's version ("" when it sent none we can pass on)
  bool testBuild_ = false;
  bool standIn_ = false;  // buildId_ is the live build the site stood in for a copy no row names (by-file `by: "listing"`)
  std::string refresh_, access_, playerId_, playerName_;
  int64_t accessUntil_ = 0;
  std::vector<Ready> waiting_;  // for the refresh that is running
  std::shared_ptr<void> held_;  // while the refresh token is being spent
  std::function<void()> ended_;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
  int64_t player_ = 0;          // one more with each sign-out: an answer asked for before it is too late
  std::shared_ptr<int64_t> omcSkew_ = std::make_shared<int64_t>(0);  // seconds the site's clock is ahead of this one's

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
