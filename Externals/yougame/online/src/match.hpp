// Match flow ported, without Qt, from YouGame's own Dolphin plugin code (YouGameMatch, which YouGame
// wrote; MIT here like the rest of this library).
#pragma once
#include <map>
#include <mutex>
#include <set>
#include <utility>
#include <vector>
#include "rooms.hpp"

struct omc_room_relay; // third_party/omc: libomc's room relay

namespace ygonline {
struct MatchLinkCalls {
  void* ctx = nullptr;
  void (*send)(void*, const void*, size_t) = nullptr;
  size_t (*read)(void*, uint8_t*, uint32_t) = nullptr;
  void (*done)(void*) = nullptr;
};
class MatchChannel {
public:
  enum State { Connecting, Up, Closed };
  virtual ~MatchChannel() = default;
  static std::shared_ptr<MatchChannel> open(const json::Value& handles);
  virtual State state(uint16_t id) const = 0;
  virtual void send(uint16_t id, const void*, size_t) = 0;
  virtual size_t read(uint16_t id, uint8_t*, uint32_t) = 0;
};
struct MatchConfig {
  std::string slug, version, pool, fingerprint, profile, dataDir, copyBuild;
  bool staging = false;
  bool agentTest = false;  // YOUGAME_AGENT_TEST=1 (agent_test.hpp): never online unless staging; not read from JSON
  enum class PeerFault { None, Drop, Silent };
  PeerFault peerFault = PeerFault::None; // agent environment only, never read from game options
  // "guest": true, in yougame-native.json or a queue Find's target: the search queues in the shared pool with no YouGame
  // account (POST /api/omc/queue), signed by the Find's session key. Needs omc_fingerprint and a profile.
  bool guest = false;
  int seats = 1;
  struct Mode {
    std::string id, pool;
    int players, minPlayers, seatsPerComputer;
  };
  std::vector<Mode> modes;
  // Resolved for each Find. Keep the declaration intact for the next search.
  Mode selected{};
  static MatchConfig read(const std::string& json, MatchConfig defaults);
  bool validCounts() const;
  std::string roomTarget(const json::Value& invite) const;
};
// State and requests live on Loop. Snapshot methods take a mutex; frame/driver calls
// never wait for HTTP, sign-in, an app reply or a socket. Send must deliver answers asynchronously.
class Match {
public:
  using Send = std::function<bool(const std::string&)>;
  Send localSend; // the in-process broker, even after switching out of a guest search
  using Channel = std::function<std::shared_ptr<MatchChannel>(const json::Value&)>;
  Match(Loop&, Platform&, MatchConfig, Send, Channel = MatchChannel::open);
  ~Match();
  void configure(MatchConfig defaults) { config_ = std::move(defaults); } // loop thread, before find
  void resetSnapshot(); // calling thread, before posting find/cancel
  bool claimHelloRoom() { if (joinedHello_) return false; joinedHello_=true; return true; }
  bool requestedHello(int64_t id) const {
    const auto it=pending_.find(id);
    return it!=pending_.end() && it->second.generation==generation_ && it->second.type=="hello";
  } // loop thread
  bool guest() const { return mode_=="queue" && active_.guest; } // loop thread: this search's lines go to the in-process host
  void find(const std::string& mode, const std::string& target);
  void find(const std::string& mode, const std::string& target, MatchConfig active);
  void cancel();
  // The dual queue (yougame_online.h hold): pause or resume this queue's ticket.
  void hold(bool paused);
  void over(bool closing = false);
  bool finishLink(bool closing = false); // also checked at close, before discarding a driver's done()
  std::function<void(const std::string&)> onResult;
  std::function<void()> onOver;
  void receipt(const std::string& bytes);
  void tick();
  void disconnected();
  // True: a private answer or connection event. Other pushes may still matter to this flow.
  enum class Broker { Current, App, Local };
  bool line(const std::string&, Broker source = Broker::Current);
  int take(void* out, size_t cap);
  int status(char* out, size_t cap) const;
  int link(void* out);
  // Version 2: status changes, or the link and ticket together (1 status, 2 ready, 3 failed, 0 none).
  int next(std::string& phase, std::string& text, void* link, std::string& ticket, size_t max);
private:
  friend struct MatchTest;
  using V = json::Value;
  struct Pending { std::string type; int64_t until; uint64_t generation; std::function<void(const V&)> done; bool always = false, local = false; };  // always: answered even after a cancel
  struct Link;
  void ask(const std::string&, const std::string&, std::function<void(const V&)> = {}, int64_t timeout = 30000, bool local = false);
  void hello();
  void begin();
  void ticket(bool renew = false);
  void seat();
  void findKey();
  void connect(const std::string& room);
  void frame(const V&, bool held = false);
  void players(const V&);
  void preparing(const V&);
  void stopPreparing(bool show);
  void peer(const V&);
  void send(int64_t conn, const std::string&);
  void peerSend(const std::string&, const std::string& = "");
  void sendCode();
  void openLink();
  void settle(bool);
  void start();
  void endRoom();
  void closeConn(int64_t&);
  void closeSocket(int64_t id, bool local);
  void closeHeld();
  void closeLink();
  void closeDirect(int64_t id, bool local);
  void tellMatchFailed(const std::string& text, const char* reason);
  void failMatch(const std::string&, bool ours = false, const char* reason = nullptr);
  void searchAgain();
  void rejoin();
  void fail(const std::string&, const char* reason = nullptr);
  std::string refusal(const std::string& type,const V& answer); // words(answer); logs a request the app doesn't know
  void sweepReceipts(bool ending);
  void show(const std::string& phase, const std::string& text, const std::string& error = "");
  std::string ticketBytes() const;
  Loop& loop_; Platform& platform_; MatchConfig config_, active_; Send write_; Channel channelOpen_;
  std::map<int64_t, Pending> pending_;
  std::set<int64_t> connections_, linkIds_;
  int64_t next_ = 0x100000000LL;
  uint64_t generation_ = 0, linkRun_ = 0;
  std::string phase_ = "idle", mode_, target_, request_, requestType_ = "mpTicket", searchText_;
  V ticket_, hello_;
  bool finding_ = false, signing_ = false, broker_ = false, links_ = false, withoutApp_ = true;
  bool paused_ = false, joinedHello_ = false;
  int64_t resumeUntil_ = 0;
  std::string accepted_; // accepted proposal, until go or its cancellation
  bool ready_ = false, requeue_ = false, opening_ = false, askingSeat_ = false;
  int helloTries_ = 0, player_ = -1;
  int64_t helloAt_ = 0, conn_ = 0, held_ = 0, ticketAt_ = 0, roomAt_ = 0, goAt_ = 0;
  // An invited friend still getting the build (the app's roomPreparing push): the room waits for them. At = their
  // last word (it counts for 60 s), since = their first (15 min at most). 0 = nobody preparing.
  int64_t preparingAt_ = 0, preparingSince_ = 0;
  int64_t pingAt_ = 0, heldPingAt_ = 0, requeueAt_ = 0, linkAt_ = 0, droppedAt_ = 0, rejoinAt_ = 0;
  int rejoinDelay_ = 0;
  std::string room_, friendRoom_, me_, peer_, secret_, proposal_, myLink_, peerLink_, connError_;
  std::string equiv_; // OMC_EQUIV: the site's signed equivalence group for this match, "" = none
  bool framed_=false;  // a queue matched/go frame named this room: its equiv (or none) is the only one
  std::string sessionSeed_, identity_, voucher_, playerName_;
  std::string peerName_; // the room's name for the opponent: the matched status's "opponent"
  std::string opponent_;  // peerName_ as the match started, under snapshot_: take() runs on the game's thread
  std::string findSeed_; // a queue Find's session key seed: its public key went on the ticket (omc_session), so the seat signs with it
  std::shared_ptr<MatchChannel> channel_;
  std::string channelHandles_;
  std::shared_ptr<Link> current_;
  std::weak_ptr<Link> given_;
  mutable std::mutex snapshot_;
  std::string status_ = "{\"phase\":\"idle\",\"text\":\"\"}", output_;
  bool failed_ = false, handed_ = false, receiptSeen_ = false, taken_ = false;
  std::string shownPhase_ = "idle", text_; // snapshot includes proposed while the socket remains in queue
  uint64_t shown_ = 0, seen_ = 0;  // snapshot: show() count, and the count next() last reported
  int64_t sweepAt_ = 0;
  std::set<std::string> sending_;   // receipt files with an upload in flight
  std::map<std::string, int64_t> retryAt_; // next file sweep allowed by the host
  std::map<std::string, int> refused_;  // receipt files YouGame turned down, and how often
  std::set<std::string> before_;  // receipt files already there when this match started
  // libomc's room relay: when the direct link fails, the match's packets go over the room's socket.
  omc_room_relay* rr_ = nullptr;
  bool peerSilent_ = false;  // the other copy never sent its LINK answer
  std::string linkClose_;    // how our direct link closed (the app's close code), for the relay's why
};
std::string matchHex(const std::string&);
std::string matchJoinCode(const std::string& secret10);
std::string matchCodeSecret(const std::string& code); // the 10-byte secret, or empty
} // namespace ygonline
