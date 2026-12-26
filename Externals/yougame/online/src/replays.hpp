// Finished native replay files. All work runs on the online loop, never the game's frame thread.
#pragma once
#include <deque>
#include <map>
#include <optional>
#include <set>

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
std::string sha256Hex(const std::string& bytes, const ReplayExpired& expired = {});

class Replays {
public:
  using Auth = std::function<void(bool fresh, std::function<void(std::string)> done)>;
  Replays(Loop& loop, Platform& platform, std::string site, Auth auth, std::function<RecordRoom()> room,
          PlayerKeys* keys = nullptr);
  ~Replays();
  void session(const std::string& slug, const std::string& account, const std::string& recordsData = {});
  void guest(bool value) { guest_ = value; }
  void shutdown();
  void stop(); // app-started, signed out, account changed, or run ended: invalidate pending answers
  // Standalone Orca supplies the recording seat, match hints, signed result and closed file separately.
  void seat(const std::string& player, const std::string& testScope = {}) {
    seat_ = player;
    testScope_ = testScope;
  }
  void matchStarted();
  void matchOver();
  void saved(const std::string& name, const std::string& sha);
  void result(const std::string& bytes);
  // The match that just ended outside our rooms (a queue or direct match whose result both machines signed): YouGame
  // logged its receipt with this id (64 hex); `ended` is when the game handed it over (loop time). That match's file
  // goes to /api/replays/standalone with it.
  void receipt(const std::string& id, int64_t ended);
  void build(const std::string& id) { build_ = id; }

private:
  struct Record {
    int64_t ended = 0;
    std::string room, player, name, sha, sidecar, receipt, match, testScope, build;
    int reads = 0;
  };
  std::string seat_, testScope_;
  std::deque<Record> records_;
  bool orca_ = false;
  void observeRecords(const ReplayScan& scan, int64_t now, const ReplayExpired& expired);
  struct File {
    ReplayFile stat;
    std::string room;
    int64_t at = 0, grew = 0;
    enum State { watching, skipped, pending, done } state = watching;
    // Room closure permits an upload. Only the game's match_over also permits removal.
    bool over = false, declared = false, guest = false;
    int readFailures = 0;
    int64_t began = 0; // wall clock, survives a restart
    std::string match; // digest of the signed match, independent of file identity
    std::string testScope, build;
    std::string expected; // digest of the complete OMR supplied after close
    std::string rejected; // only this watcher can replace a no_receipt claim
    std::string receipt; // a file of no room: the match receipt it was played under, once YouGame logged one
  };
  struct Upload;
  void begin(int retry = 0);
  void poll();
  void scan(const ReplayExpired& expired = {});
  void observe(const ReplayScan& scan, const RecordRoom& room, int64_t now, const ReplayExpired& expired);
  bool removeKept(const ReplayFile& file, const std::string& digest);
  void finish(const std::shared_ptr<Upload>& u, const HttpReply& reply, bool ticket = false);
  void ticket(std::shared_ptr<Upload> upload, int tries = 0, bool fresh = false);
  void send(std::shared_ptr<Upload> upload, int tries = 0);
  void standalone(std::shared_ptr<Upload> upload, int tries = 0, bool fresh = false);
  bool claim(const std::string& id, int64_t ended);
  bool cooling(int64_t until);
  void later(int64_t ms, Loop::Task task);
  void log(const char* text);
  Loop& loop_;
  Platform& platform_;
  std::string site_, slug_, data_, build_, account_, journalKey_, root_;
  std::shared_ptr<std::atomic<bool>> cancelled_;
  std::shared_ptr<void> sender_;
  std::deque<std::pair<std::string, int64_t>> receipts_; // ended matches waiting to claim their file
  Auth auth_;
  std::function<RecordRoom()> room_;
  PlayerKeys* keys_;
  std::optional<ReplayOpt> opt_;
  std::map<std::pair<std::string, std::string>, File> known_;
  std::set<std::string> attempted_;
  std::string endedRoom_;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
  int64_t started_, run_ = 0, nextCheck_ = 0, ended_ = 0;
  int64_t cooldownWall_ = 0, cooldown_ = 0;
  bool guest_ = false, baseline_ = false, closed_ = false;
  size_t recordings_ = 0;
  bool active_ = false, first_ = true, refused_ = false;
};
} // namespace ygonline
