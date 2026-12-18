// Finished native replay files. All work runs on the online loop, never the game's frame thread.
#pragma once
#include <deque>
#include <map>
#include <optional>

#include "rooms.hpp"

namespace ygonline {
class PlayerKeys;
struct ReplayOpt { std::string folder, match = "*", format; };
std::optional<ReplayOpt> cleanReplaysOpt(const json::Value& value);
bool replayNameMatches(const std::string& glob, const std::string& name);
std::string recordFileName(const std::string& name);
bool finishedFits(const std::string& name, uint64_t bytes);
// Shared path resolution; platform supplies the executable folder and YOUGAME_DATA, never the cwd.
std::string replayRoot(const std::string& exe, const std::string& data, const std::string& overrideDir);

// Implemented in posix.cpp / win.cpp. Each operation traverses real folders again, pins handles,
// refuses links (hard links too), and checks the opened file's identity and final path before reading or removing.
ReplayScan scanReplayFiles(const std::string& data, const std::string& folder, const ReplayExpired& expired = {});
bool readReplayFile(const std::string& data, const std::string& folder, const ReplayFile& file, std::string& bytes, const ReplayExpired& expired = {});
bool removeReplayFile(const std::string& data, const std::string& folder, const ReplayFile& file);
ReplayJournalFile openReplayJournal(const std::string& dir, const std::string& key);
std::string sha256Hex(const std::string& bytes, const ReplayExpired& expired = {}); // match.cpp

class Replays {
public:
  using Auth = std::function<void(bool fresh, std::function<void(std::string)> done)>;
  Replays(Loop& loop, Platform& platform, std::string site, Auth auth, std::function<RecordRoom()> room,
          PlayerKeys* keys = nullptr);
  ~Replays();
  void session(const std::string& slug, const std::string& account, Loop::Task beforeScan = {});
  void guest(bool value, const std::string& testScope = {}) { guest_ = value; testScope_ = testScope; }
  void shutdown();
  void stop(); // app-started, signed out, account changed, or run ended: invalidate pending answers
  void matchOver();
  // The driver's final receipt can precede both the results log and the next loop tick.
  // True when the OMC fields were recognized (including a non-final checkpoint).
  bool result(const std::string& bytes);
  std::function<bool(const std::string&)> importResult; // migrate older account queues to the host journal
  // Fallback for an opaque receipt the log accepted. Never for leftovers from a prior run.
  void receipt(const std::string& id, int64_t ended);
  void build(const std::string& id) { build_ = id; }

private:
  struct File {
    ReplayFile stat;
    std::string room;
    int64_t at = 0, grew = 0;
    enum State { watching, skipped, pending, done } state = watching;
    // Room closure permits an upload. Only the game's match_over also permits removal.
    bool over = false, declared = false, guest = false;
    int readFailures = 0;
    int64_t began = 0; // wall clock, survives a restart
    std::string match; // digest of the signed match, independent of its result, vouchers and replay
    std::string rejected; // only this watcher can replace a no_receipt claim
    std::string receipt; // a file of no room: the receipt id used by the results log
    std::string testScope;
  };
  struct Upload;
  struct Receipt {
    std::string id, match, room, testScope;
    int64_t ended;
  };
  void begin(int retry = 0);
  void poll();
  void scan(const ReplayExpired& expired = {});
  void observe(const ReplayScan& scan, const RecordRoom& room, int64_t now, const ReplayExpired& expired);
  void finish(const std::shared_ptr<Upload>& u, const HttpReply& reply, bool ticket = false);
  void ticket(std::shared_ptr<Upload> upload, int tries = 0, bool fresh = false);
  void send(std::shared_ptr<Upload> upload, int tries = 0);
  void standalone(std::shared_ptr<Upload> upload, int tries = 0, bool fresh = false);
  bool claim(Receipt& receipt, bool claimed);
  void registerWatcher();
  bool soleWatcher(bool rearm = false);
  void importResults();
  bool cooling(int64_t until);
  bool removeKept(const ReplayFile& file, const std::string& digest);
  void later(int64_t ms, Loop::Task task);
  void retryLater(const std::string& id, int64_t delay);
  void log(const char* text);
  Loop& loop_;
  Platform& platform_;
  std::string site_, slug_, data_, build_, account_, journalKey_, root_;
  std::shared_ptr<std::atomic<bool>> cancelled_;
  std::shared_ptr<void> sender_;
  std::string watchKey_, queueKey_;
  ReplayJournalFile watcher_;
  size_t watcherSlot_ = 0, resultCursor_ = 0;
  bool retryCapture_ = false;
  std::deque<Receipt> receipts_; // ended matches waiting to claim their file
  std::string lastResult_;
  Auth auth_;
  std::function<RecordRoom()> room_;
  PlayerKeys* keys_;
  std::string testScope_;
  std::optional<ReplayOpt> opt_;
  std::map<std::pair<std::string, std::string>, File> known_;
  struct Retry { int reads = 0; int64_t after = 0; };
  std::map<std::string, Retry> retries_; // per session, in addition to persisted nextTry
  std::string endedRoom_;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
  int64_t started_, run_ = 0, nextCheck_ = 0, ended_ = 0, cooldown_ = 0;
  int64_t cooldownWall_ = 0;
  int64_t declarationAt_ = 0, declarationWall_ = 0;
  bool guest_ = false, baseline_ = false, closed_ = false;
  bool active_ = false, first_ = true, refused_ = false;
};
} // namespace ygonline
