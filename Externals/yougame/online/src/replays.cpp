#include "replays.hpp"
#include "player_key.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <thread>

namespace ygonline {
namespace {
using V = json::Value;
using T = V::Type;
// Share the failure count across sessions and replay watchers in this process.
bool failStandaloneForTest(Platform& platform) {
  const char* label = std::getenv("YOUGAME_TEST_LABEL");
  if (!label || !*label) return false;
  const char* raw = std::getenv("YOUGAME_TEST_FAIL_REPLAY_UPLOADS");
  if (!raw) return false;
  const std::string value(raw);
  unsigned count;
  if (value == "99") count = 99; // QA can keep failing uploads through quit.
  else if (value.size() == 1 && value[0] >= '1' && value[0] <= '9') count = value[0] - '0';
  else return false;
  static std::atomic<unsigned> attempts{0};
  const auto attempt = attempts.fetch_add(1, std::memory_order_relaxed);
  if (!attempt) platform.log("replays: test switch failing the first " + value + " standalone uploads");
  return attempt < count;
}
int64_t wallMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}
bool chars(const std::string& s, size_t min, size_t max, const std::string& allowed) {
  return s.size() >= min && s.size() <= max && s.find_first_not_of(allowed) == std::string::npos;
}
const std::string letters = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
// JS's file-name regex and string lengths work on UTF-16 units. Keep ASCII, one marker per other
// unit (two for an astral character), including replacement characters for invalid UTF-8 names.
std::string units(const std::string& s) {
  std::string out;
  for (size_t i = 0; i < s.size();) {
    const auto c = static_cast<unsigned char>(s[i++]);
    if (c < 128) { out += char(c); continue; }
    int n = c >= 0xf0 && c <= 0xf4 ? 3 : c >= 0xe0 && c <= 0xef ? 2 : c >= 0xc2 && c <= 0xdf ? 1 : 0;
    const int count = n;
    const unsigned low = c == 0xe0 ? 0xa0 : c == 0xf0 ? 0x90 : 0x80;
    const unsigned high = c == 0xed ? 0x9f : c == 0xf4 ? 0x8f : 0xbf;
    if (n && i < s.size() && static_cast<unsigned char>(s[i]) >= low && static_cast<unsigned char>(s[i]) <= high) {
      ++i; --n;
      while (n && i < s.size() && (static_cast<unsigned char>(s[i]) & 0xc0) == 0x80) { ++i; --n; }
    }
    out += '\1';
    if (count == 3 && !n) out += '\1';
  }
  return out;
}
std::string encoded(const std::string& s) {
  static const char* hex = "0123456789ABCDEF";
  std::string out;
  for (const unsigned char c : s) {
    if (letters.find(char(c)) != std::string::npos || std::string("-_.!~*'()").find(char(c)) != std::string::npos) out += char(c);
    else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
  }
  return out;
}
bool roomCode(const std::string& s) { return chars(s, 6, 12, "abcdefghijklmnopqrstuvwxyz0123456789"); }
V parse(const std::string& s) { auto v = json::parseLoose(s); return v ? std::move(*v) : V{}; }
std::string uploadUrl(const V& v, const std::string& room, const std::string& site) {
  const auto url = v.str("url").value_or(""), ticket = v.str("ticket").value_or("");
  if (v.str("record") != "/record/" + room || ticket.empty() || ticket.size() > 8192) return {};
  const size_t start = url.rfind("wss://", 0) == 0 ? 6 : url.rfind("https://", 0) == 0 ? 8 : 0;
  if (!start || url.find_first_of("\r\n\t\\") != std::string::npos || url.find('\0') != std::string::npos) return {};
  const auto host = url.substr(start, url.find_first_of("/?#", start) - start);
  // Same rooms hosts as Rooms::origin, with the site's environment pinned. No redirects or bearer on this POST.
  const std::string expected = site == "https://staging.yougame.co" ? "rooms-staging.yougame.co" : "rooms.yougame.co";
  if (host != expected && host != expected + ":443") return {};
  return "https://" + host + "/record/" + room + "?ticket=" + encoded(ticket);
}
}

std::optional<ReplayOpt> cleanReplaysOpt(const V& v) {
  if (v.type != T::Object) return {};
  for (const auto& [k, val] : v.object) {
    (void)val;
    if (k != "folder" && k != "match" && k != "format" && k != "open" && k != "live") return {};
  }
  ReplayOpt o;
  o.folder = v.str("folder").value_or(""); o.format = v.str("format").value_or("");
  if (o.folder.empty() || o.folder.size() > 200) return {};
  for (size_t at = 0; at <= o.folder.size();) {
    const auto end = std::min(o.folder.find('/', at), o.folder.size());
    const auto s = o.folder.substr(at, end - at);
    if (!chars(s, 1, 64, letters + " _.()+-") || s[0] == '.') return {};
    at = end + 1;
  }
  if (const auto* m = v.get("match")) {
    if (m->type != T::String || !chars(m->string, 1, 64, letters + "_.()+-*?")) return {};
    o.match = m->string;
  }
  if (!chars(o.format, 1, 16, "abcdefghijklmnopqrstuvwxyz0123456789-")) return {};
  if (const auto* live = v.get("live"); live && live->type != T::Bool) return {};
  if (const auto* open = v.get("open")) {
    if (open->type != T::Array || open->array.empty() || open->array.size() > 8) return {};
    size_t uses = 0;
    for (const auto& arg : open->array) {
      if (arg.type != T::String || arg.string.empty() || units(arg.string).size() > 64) return {};
      for (size_t at = 0; (at = arg.string.find("{replay}", at)) != std::string::npos; at += 8) ++uses;
    }
    if (uses != 1) return {};
  }
  return o;
}
bool replayNameMatches(const std::string& glob, const std::string& name) {
  if (name.empty() || (name[0] == '.' && (glob.empty() || glob[0] != '.'))) return false;
  if (name.find_first_of("\r\n") != std::string::npos || name.find("\xe2\x80\xa8") != std::string::npos || name.find("\xe2\x80\xa9") != std::string::npos) return false;
  const auto s = units(name);
  size_t i = 0, j = 0, star = std::string::npos, retry = 0;
  const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? char(c + 32) : c; };
  while (i < s.size()) {
    if (j < glob.size() && (glob[j] == '?' || lower(glob[j]) == lower(s[i]))) { ++i; ++j; }
    else if (j < glob.size() && glob[j] == '*') { star = j++; retry = i; }
    else if (star != std::string::npos) { j = star + 1; i = ++retry; }
    else return false;
  }
  while (j < glob.size() && glob[j] == '*') ++j;
  return j == glob.size();
}
std::string recordFileName(const std::string& name) {
  const auto slash = name.find_last_of("/\\");
  auto s = units(name.substr(slash == std::string::npos ? 0 : slash + 1));
  std::string out;
  for (const char c : s) {
    const char plain = letters.find(c) != std::string::npos || std::string(" _.()+-").find(c) != std::string::npos ? c : '_';
    if (plain != '.' || out.empty() || out.back() != '.') out += plain;
  }
  const auto trim = [](std::string& n) {
    const auto first = n.find_first_not_of(" .");
    n = first == std::string::npos ? "" : n.substr(first, n.find_last_not_of(" .") - first + 1);
  };
  trim(out);
  if (out.size() > 128) {
    std::string ext;
    const auto dot = out.find_last_of('.');
    if (dot != std::string::npos && chars(out.substr(dot + 1), 1, 16, letters)) ext = out.substr(dot);
    out.resize(128 - ext.size());
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
    out += ext;
  }
  return out.empty() ? "replay" : out;
}
bool finishedFits(const std::string& name, uint64_t bytes) {
  if (bytes > 8 * 1024 * 1024) return false;
  const auto header = Object().str("format", "file").str("name", name).num("first_frame", 0).text();
  return 12 + header.size() + ((bytes + 65535) / 65536) * 32 + bytes <= 8 * 1024 * 1024;
}
std::string replayRoot(const std::string& exe, const std::string& data, const std::string& overrideDir) {
  if (exe.empty() || data.find('\0') != std::string::npos || overrideDir.find('\0') != std::string::npos) return {};
  auto p = std::filesystem::u8path(overrideDir.empty() ? data : overrideDir);
  if (p.empty()) p = std::filesystem::u8path(exe);
  else if (!p.is_absolute()) p = std::filesystem::u8path(exe) / p;
  return p.lexically_normal().u8string();
}

namespace {
bool buildId(const std::string& s) { return chars(s, 1, 64, letters + "_-"); }
bool hexDigest(const std::string& s) { return chars(s, 64, 64, "0123456789abcdef"); }
bool accountId(const std::string& s) { return s.rfind("u-", 0) == 0 && chars(s, 3, 80, letters + "_-"); }
constexpr int64_t day = 86400000;
constexpr size_t maxEntries = 64;
constexpr int maxReadAttempts = 5;

// Older builds stored signed results beside each account's replay journal.
// Move those bytes to the site queue before dropping the old slot.
struct Results {
  Platform& platform;
  const std::string& key;
  ReplayJournalFile index;
  Results(Platform& p, const std::string& k) : platform(p), key(k), index(p.replayJournal(k)) {
    if (index.text.size() > maxEntries * 64 || index.text.size() % 64) index.replace = {};
  }
  ReplayJournalFile slot(size_t pos) {
    return platform.replayJournal(sha256Hex(key + "/" + std::to_string(pos / 64)));
  }
  size_t find(const std::string& hash) const {
    for (size_t i = 0; i < index.text.size(); i += 64)
      if (index.text.compare(i, 64, hash) == 0) return i;
    return index.text.size();
  }
  void ack(const std::string& hash) {
    const size_t i = find(hash);
    if (i == index.text.size() || !index.replace) return;
    index.text.replace(i, 64, 64, '-');
    while (!index.text.empty() && index.text.back() == '-') index.text.resize(index.text.size() - 64);
    if (!index.replace(index.text)) return;
    auto f = slot(i);
    if (f.replace) f.replace({});
  }
  std::string next(size_t& cursor) {
    if (!index.replace) return {};
    // A single bad submission must not starve every later result.
    for (size_t n = 0; n < index.text.size(); n += 64) {
      const auto i = (cursor + n) % index.text.size();
      if (index.text[i] == '-') continue;
      auto f = slot(i);
      if (!f.text.empty() && f.text.size() <= 32768 && sha256Hex(f.text) == index.text.substr(i, 64)) {
        cursor = i + 64;
        return f.text;
      }
    }
    return {};
  }
};

// The scan supplies the actual path, never the journal. Store hashes even
// for relative names (some games include player names in their filenames).
struct Entry {
  std::string root, format, nameHash, id, sha, account, room, receipt, build, match, testScope;
  int64_t size = 0, began = 0, attempts = 0, next = 0;
  bool declared = false;
  std::string state = "pending";

  std::string json() const {
    Object out;
    if (!match.empty()) out.str("matchHash", match);
    if (state != "done" || !match.empty()) out.str("accountHash", account);
    if (state == "done")
      return out.str("state", state).str("id", id).str("sha256", sha).num("began", began).text();
    if (!testScope.empty()) out.str("testScope", testScope);
    return out.str("rootHash", root).str("format", format).str("nameHash", nameHash).str("id", id)
      .num("size", size).str("sha256", sha).num("began", began)
      .str("room", room).str("receipt", receipt).str("build", build).flag("declared", declared)
      .num("attempts", attempts).num("nextTry", next).str("state", state).text();
  }
  bool read(const V& v, bool legacy) {
    state = v.str("state").value_or("");
    sha = v.str("sha256").value_or("");
    began = v.integer("began", 1, 9007199254740991LL).value_or(0);
    if (!legacy) id = v.str("id").value_or("");
    if (!began || !hexDigest(sha) || !chars(id, 0, 80, "0123456789:-")) return false;
    match = v.str("matchHash").value_or("");
    account = v.str("accountHash").value_or("");
    if (!match.empty() && (!hexDigest(match) || !hexDigest(account))) return false;
    if (state == "done") return !id.empty();
    root = v.str("rootHash").value_or("");
    if (!hexDigest(root)) return false;
    if (legacy) {
      const auto name = v.str("name").value_or(""), folder = v.str("folder").value_or("");
      const auto player = v.str("account").value_or("");
      if (name.empty() || folder.empty() || !accountId(player)) return false;
      root = sha256Hex(root + "/" + folder);
      nameHash = sha256Hex(name);
      account = sha256Hex(player);
    } else {
      nameHash = v.str("nameHash").value_or("");
    }
    format = v.str("format").value_or("");
    room = v.str("room").value_or(""); receipt = v.str("receipt").value_or("");
    build = v.str("build").value_or("");
    testScope = v.str("testScope").value_or("");
    if (!testScope.empty() && (!hexDigest(testScope) || build.empty() || !room.empty())) return false;
    declared = v.flag("declared").value_or(false);
    size = v.integer("size", 1, 8 * 1024 * 1024).value_or(0);
    attempts = v.integer("attempts", 0, 1000000).value_or(-1);
    next = v.integer("nextTry", 0, 9007199254740991LL).value_or(-1);
    return (state == "pending" || (state == "waiting" && !receipt.empty()) ||
            (state == "remove" && declared && !room.empty() && !id.empty() && !legacy)) &&
      hexDigest(account) && hexDigest(nameHash) &&
      chars(format, 1, 16, "abcdefghijklmnopqrstuvwxyz0123456789-") &&
      (room.empty() ? hexDigest(receipt) : roomCode(room) && receipt.empty()) && (build.empty() || buildId(build)) &&
      size && (!room.empty() || size <= 8 * 1024 * 1024 - 65536) && attempts >= 0 && next >= 0;
  }
  // Version 1 has no physical identity. Upgrade on the first verified read.
  bool owns(const ReplayFile& file, const std::string& folder) const {
    return id.empty() ? root == folder && nameHash == sha256Hex(file.name) : id == file.id;
  }
  const std::string& attemptKey() const { return id.empty() ? nameHash : id; }
  const ReplayFile* find(const ReplayScan& scan) const {
    for (const auto& st : scan.files) if (owns(st, root)) return &st;
    return nullptr;
  }
  int64_t backoff() const {
    return 60000LL << std::min<int64_t>(std::max<int64_t>(0, attempts - 2), 8);
  }
};

// Each transaction owns the lock until the atomic replacement completes.
// Never carry a snapshot across HTTP or write it back over a newer one.
struct Journal {
  ReplayJournalFile file;
  std::vector<Entry> entries;
  bool dirty = false;
  int64_t cooldown = 0;
  Journal(Platform& platform, const std::string& key) : file(platform.replayJournal(key)) {
    if (file.text.empty()) return;
    const auto v = json::parse(file.text);
    if (!v) return;
    const auto version = v->integer("version", 1, 2);
    if (!version) { file.replace = {}; return; }
    const auto* rows = v->get("entries");
    if (!rows || rows->type != T::Array || rows->array.size() > maxEntries ||
        v->str("checksum") != sha256Hex(dump(*rows))) return;
    const auto now = wallMs();
    cooldown = v->integer("standaloneAfter", 0, now + day).value_or(0);
    for (const auto& row : rows->array) {
      Entry e;
      if (e.read(row, *version == 1) && e.began >= now - 7 * day && e.began <= now + 60000) entries.push_back(std::move(e));
      else dirty = true;
    }
  }
  Entry* owner(const ReplayFile& st, const std::string& root) {
    for (auto& e : entries) if (e.owns(st, root)) return &e;
    return nullptr;
  }
  bool claimed(const std::string& account, const std::string& match, const Entry* replacing) const {
    return !match.empty() && std::any_of(entries.begin(), entries.end(), [&](const Entry& e) {
      return &e != replacing && e.account == account && e.match == match;
    });
  }
  bool save(const ReplayExpired& expired = {}) {
    if (!file.replace) return false;
    if (!dirty) return true;
    // Keep completed identities to stop a second watcher claiming a file
    // after success. Prefer dropping old completions to evicting pending work.
    while (entries.size() > maxEntries) {
      auto done = std::find_if(entries.begin(), entries.end(), [](const Entry& e) { return e.state == "done"; });
      entries.erase(done == entries.end() ? entries.begin() : done);
    }
    std::string rows = "[";
    for (const auto& e : entries) {
      if (expired && expired()) return false;
      if (e.state == "done" && e.id.empty()) continue; // stale version 1 row
      if (rows.size() > 1) rows += ',';
      rows += e.json();
    }
    rows += ']';
    const auto text = Object().num("version", 2).num("standaloneAfter", cooldown).raw("entries", rows).str("checksum", sha256Hex(rows)).text();
    if (text.size() > file.limit || (expired && expired()) || !file.replace(text)) return false;
    dirty = false;
    return true;
  }
};
} // namespace

struct Replays::Upload {
  Entry entry;
  ReplayFile file;
  std::string name, bytes, url, testProof;
  bool guest = false, renewed = false, remove = false;
  int lockRetries = 0;
};
Replays::Replays(Loop& l, Platform& p, std::string site, Auth auth, std::function<RecordRoom()> room, PlayerKeys* keys)
    : loop_(l), platform_(p), site_(std::move(site)), auth_(std::move(auth)), room_(std::move(room)), keys_(keys), started_(wallMs()) {}
Replays::~Replays() { *alive_ = false; stop(); }
void Replays::log(const char* text) { platform_.log(std::string("replays: ") + text); }
void Replays::later(int64_t ms, Loop::Task task) {
  loop_.after(ms, [this, life = alive_, run = run_, task = std::move(task)] { if (*life && run == run_ && active_) task(); });
}
void Replays::retryLater(const std::string& id, int64_t delay) {
  retries_[id].after = loop_.now() + delay;
  // A timer for a replaced receipt may wake the scan, never clear a newer delay.
  later(delay, [this] { nextCheck_ = 0; });
}
void Replays::stop() {
  if (active_) baseline_ = true;
  if (cancelled_) *cancelled_ = true;
  sender_.reset();
  resultCursor_ = 0;
  cooldown_ = cooldownWall_ = 0;
  active_ = false;
  ++run_;
  known_.clear(); receipts_.clear(); lastResult_.clear(); retries_.clear(); endedRoom_.clear();
  testScope_.clear();
  first_ = true; ended_ = nextCheck_ = 0; opt_.reset();
}
void Replays::shutdown() {
  // A declared end can precede the next two-second poll. Capture the last file
  // locally only. An outstanding request is already durable before it starts.
  closed_ = true;
  const auto until = loop_.now() + 250;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
  const auto expired = [&] { return loop_.now() >= until || std::chrono::steady_clock::now() >= deadline; };
  try {
    if (active_ && opt_ && (ended_ || !receipts_.empty() || room_().over ||
        std::any_of(known_.begin(), known_.end(), [](const auto& item) {
          return item.second.state == File::watching && item.second.over;
        }))) {
      do {
        retryCapture_ = false;
        scan(expired);
        if (!retryCapture_ || expired()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      } while (!expired());
    }
  } catch (...) {} // always clean up
  stop();
  watcher_ = {};
}
void Replays::session(const std::string& slug, const std::string& account, Loop::Task beforeScan) {
  const auto player = accountId(account) ? sha256Hex(account) : "";
  if (closed_ || (active_ && slug == slug_ && player == account_)) return;
  if (player.empty()) baseline_ = true;
  stop();
  if (watchKey_.empty()) {
    data_ = platform_.replayDataDir(parse(platform_.nativeConfig()).str("replays_dir").value_or(platform_.replayBase));
    if (!data_.empty()) registerWatcher();
  }
  if (player.empty() || slug.empty() || data_.empty()) return;
  // No startup clock slack after sign-in or a change of player.
  if (baseline_) started_ = wallMs();
  slug_ = slug; account_ = player; active_ = true;
  cancelled_ = std::make_shared<std::atomic<bool>>(false);
  journalKey_ = sha256Hex(site_ + "/" + slug_);
  queueKey_ = sha256Hex("results/" + journalKey_ + account_);
  importResults();
  if (beforeScan) beforeScan(); // deliver queued results before claiming their replay files
  declarationAt_ = loop_.now();
  declarationWall_ = wallMs();
  begin();
}
// The generic file format has no writer id. Timing can associate files
// with this process's match only if it was the sole writer throughout.
// Every watcher holds one OS lock. Remember overlaps even if the other
// copy exits between polls. A crash releases its slot automatically.
void Replays::registerWatcher() {
  std::error_code ec;
  auto root = std::filesystem::weakly_canonical(std::filesystem::u8path(data_), ec).u8string();
  if (ec) root = data_;
  while (root.size() > 1 && (root.back() == '/' || root.back() == '\\')) root.pop_back();
#if defined(_WIN32) || defined(__APPLE__)
  for (auto& c : root) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
#endif
  watchKey_ = sha256Hex("watch/" + root);
  auto registry = platform_.replayWatch(watchKey_);
  for (int i = 0; registry.busy && i < 50; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    registry = platform_.replayWatch(watchKey_);
  }
  if (!registry.replace || registry.text.size() > maxEntries) return;
  // Probe all previously occupied slots under the registration lock.
  // Only an empty group starts a new, unambiguous capture interval.
  size_t count = 0;
  for (size_t i = 0; i < maxEntries && (i < registry.text.size() || !watcher_.replace); ++i) {
    auto slot = platform_.replayWatch(sha256Hex(watchKey_ + "/" + std::to_string(i)));
    if (!slot.replace) count = i + 1;
    else if (!watcher_.replace) { watcherSlot_ = i; watcher_ = std::move(slot); }
  }
  if (!watcher_.replace) return;
  const auto size = std::max(count, watcherSlot_ + 1);
  if (!registry.replace(std::string(size, 'x'))) watcher_ = {};
}
bool Replays::soleWatcher(bool rearm) {
  if (!watcher_.replace) return false;
  auto registry = platform_.replayWatch(watchKey_);
  if (registry.busy) retryCapture_ = true;
  if (!registry.replace || registry.text.empty() || registry.text.size() > maxEntries) return false;
  if (registry.text == "x") return watcherSlot_ == 0;
  if (!rearm) return false;

  // After an overlap, start a fresh baseline only once everyone else
  // has gone. Never spend a previous end notice on the next recording.
  ReplayJournalFile first;
  for (size_t i = 0; i < registry.text.size(); ++i) {
    if (i == watcherSlot_) continue;
    auto slot = platform_.replayWatch(sha256Hex(watchKey_ + "/" + std::to_string(i)));
    if (!slot.replace) return false;
    if (!i) first = std::move(slot);
  }
  if (!registry.replace("x")) return false;
  if (watcherSlot_) { watcher_ = std::move(first); watcherSlot_ = 0; }
  baseline_ = first_ = true;
  started_ = wallMs();
  known_.clear(); receipts_.clear(); ended_ = 0;
  return true;
}

void Replays::importResults() {
  if (!importResult) return;
  Results queue(platform_, queueKey_);
  const auto bytes = queue.next(resultCursor_);
  if (bytes.empty() && !queue.index.busy) return;
  const bool saved = !bytes.empty() && importResult(bytes);
  if (saved) queue.ack(sha256Hex(bytes));
  later(saved ? 1 : 2000, [this] { importResults(); });
}
void Replays::begin(int retry) {
  const auto config = parse(platform_.nativeConfig());
  const auto fallback = config.get("replays") ? cleanReplaysOpt(*config.get("replays")) : std::nullopt;
  HttpRequest r; r.url = site_ + "/oauth/game-client?game=" + encoded(slug_); r.cancelled = cancelled_;
  platform_.http(std::move(r), [this, life = alive_, run = run_, fallback, retry](HttpReply reply) {
    if (!*life || run != run_ || !active_) return;
    if (!reply.status || reply.status == 408 || reply.status == 429 || reply.status >= 500) {
      const int delay = std::max(2 << retry, std::min(reply.retryAfter, 3600));
      later(1000LL * delay, [this, retry] { begin(std::min(retry + 1, 7)); });
      return;
    }
    const auto v = parse(reply.body);
    const auto* declaration = reply.status == 200 ? v.get("native_replays") : nullptr;
    opt_ = declaration ? cleanReplaysOpt(*declaration) : fallback;
    if (!opt_) return;
    root_ = sha256Hex(sha256Hex(data_) + "/" + opt_->folder);
    poll();
  });
}
// OMC fields have a byte tag and a big-endian length. As in the results log,
// field 1 identifies the match. The receipt id covers the body up to the first
// voucher (16). Only a result (2), never a checkpoint, can finish a replay.
// The site still verifies the signatures and the sender's seat.
bool Replays::result(const std::string& bytes) {
  if (!active_ || guest_ || bytes.empty() || bytes.size() > 32768) return false;
  size_t at = 0, body = bytes.size();
  std::string match;
  bool final = false;
  while (at < bytes.size()) {
    if (bytes.size() - at < 5) return false;
    const auto tag = static_cast<unsigned char>(bytes[at]);
    uint32_t n = 0;
    for (size_t i = 1; i <= 4; ++i) n = (n << 8) | static_cast<unsigned char>(bytes[at + i]);
    if (n > bytes.size() - at - 5) return false;
    if (tag == 16) { body = at; break; }
    if (!at) {
      if (tag != 1 || !n) return false;
      match = sha256Hex(bytes.substr(5, n));
    } else if (tag == 2 && n) final = true;
    at += 5 + n;
  }
  if (match.empty()) return false;
  // The log also accepts checkpoints. Do not let their ids take the
  // opaque-receipt fallback and claim a file ahead of the final result.
  if (!final) return true;
  const auto id = sha256Hex(bytes.substr(0, body));
  // The immediate driver notice and the host's queued request describe one result.
  if (id == lastResult_) return true;
  lastResult_ = id;
  if (receipts_.size() >= 4) receipts_.pop_front();
  receipts_.push_back({id, match, room_().code, testScope_, loop_.now()});
  return true;
}
// A receipt claims one file: of the files there when its match ended, the newest that grew in the 30 s before; else the
// first to appear in the 30 s after (a game that writes its replay only once the match is over).
void Replays::receipt(const std::string& id, int64_t ended) {
  if (!active_ || guest_ || !hexDigest(id) || !ended) return;
  if (receipts_.size() >= 4) receipts_.pop_front();
  receipts_.push_back({id, id, "", testScope_, ended});
}
bool Replays::claim(Receipt& receipt, bool claimed) {
  // Look up the match before looking for a *new* candidate. A different
  // final body (or an old reply) must never spend the next match's file.
  for (auto& item : known_) {
    auto& f = item.second;
    if (f.match != receipt.match) continue;
    if (!f.room.empty() || f.receipt == receipt.id || f.rejected == receipt.id ||
        f.state == File::done || f.state == File::skipped) return true;
    if (f.state == File::pending || !f.receipt.empty() || sender_) {
      // Wait for the older request. Only no_receipt permits replacement.
      receipt.ended = loop_.now();
      return false;
    }
    if (!f.rejected.empty()) f.receipt = receipt.id;
    return true;
  }
  if (claimed) {
    // Another copy already saved this signed match. Do not let room
    // completion send its duplicate through the unsigned path either.
    if (!receipt.room.empty()) for (auto& item : known_) {
      auto& f = item.second;
      if (f.room == receipt.room && f.at <= receipt.ended && f.state == File::watching &&
          f.match.empty()) f.state = File::skipped;
    }
    return true;
  }
  const auto ended = receipt.ended;
  File* best = nullptr;
  bool there = false;
  for (auto& [key, f] : known_) {
    (void)key;
    if (f.state != File::watching || f.room != receipt.room || !f.receipt.empty() ||
        f.grew < ended - 30000 || f.at > ended + 30000) continue;
    // A later final result can replace an earlier receipt, but never
    // attach a different signed match to the file waiting for this one.
    if (!f.match.empty() && (f.rejected.empty() || f.rejected == receipt.id ||
        (f.match != f.rejected && f.match != receipt.match))) continue;
    const bool was = f.at <= ended;
    if (!best || (was && !there) || (was == there && (was ? f.grew > best->grew : f.at < best->at))) { best = &f; there = was; }
  }
  if (!best) return false;
  best->match = receipt.match;
  if (best->room.empty()) {
    best->receipt = receipt.id;
    best->testScope = receipt.testScope;
    // A subsequent guest search can start before this match's file appears.
    // The signed test receipt still needs a durable claim and the file digest.
    if (!receipt.testScope.empty()) best->guest = false;
  }
  best->over = true;
  return true;
}
void Replays::matchOver() {
  // A declaration is for this room only. Outside rooms it is the receipt
  // that identifies a finished file, never another game's match_over.
  endedRoom_ = room_().code;
  ended_ = roomCode(endedRoom_) ? loop_.now() : 0;
  for (auto& item : known_) {
    auto& f = item.second;
    if (f.state == File::watching && !f.room.empty() && f.room == endedRoom_) {
      f.over = f.declared = true;
      ended_ = 0; // already associated, never spend this end on a later file
    }
  }
}
void Replays::observe(const ReplayScan& scan, const RecordRoom& room, int64_t now, const ReplayExpired& expired) {
  if (room.code != endedRoom_ || loop_.now() - ended_ > 30000) ended_ = 0;
  for (const auto& st : scan.files) {
    if (expired && expired()) return;
    if (!replayNameMatches(opt_->match, st.name)) continue;
    const auto key = std::make_pair(st.name, st.id);
    auto it = known_.find(key);
    if (it == known_.end()) {
      if (known_.size() >= 20000) continue;
      File f; f.stat = st; f.at = f.grew = loop_.now(); f.over = room.over; f.room = room.code;
      f.guest = guest_;
      const bool born = st.birth >= 978307200000LL;
      // A delayed declaration may arrive long after both the final
      // receipt and the file. Project trusted file times onto loop time.
      if (first_ && born && loop_.now() - declarationAt_ > 2000 && st.birth <= now &&
          st.written >= st.birth && st.written <= now) {
        f.at = std::min(f.at, declarationAt_ + (st.birth - declarationWall_));
        f.grew = std::min(f.grew, declarationAt_ + (st.written - declarationWall_));
      }
      f.began = born && st.birth <= now ? st.birth : now;
      const bool old = baseline_ ? st.birth <= started_ : st.birth < started_ - 1000;
      if (!st.plain || (born ? old : first_)) f.state = File::skipped;
      else if (!roomCode(f.room)) f.room.clear();
      else if (ended_) { f.over = f.declared = true; ended_ = 0; }
      it = known_.emplace(key, std::move(f)).first;
    }
    auto& f = it->second;
    if (f.state != File::watching) continue;
    if (!st.plain || st.size < f.stat.size || !finishedFits(recordFileName(st.name), st.size)) {
      f.state = File::skipped; continue;
    }
    if (st.size != f.stat.size || st.modified != f.stat.modified) { f.stat = st; f.grew = loop_.now(); }
    if (room.code == f.room && room.over) f.over = true;
    if (f.room.empty() && f.receipt.empty() && loop_.now() - f.grew >= 600000) f.state = File::skipped;
  }
  first_ = false;
}
void Replays::poll() {
  if (!active_ || !opt_) return;
  try { scan(); } catch (...) { log("skipped a replay scan"); }
  // Timers drain until none is due. Even a very slow scan must give
  // posted HTTP answers and shutdown a turn before the next poll.
  if (active_) later(2000, [this] { poll(); });
}
bool Replays::cooling(int64_t until) {
  if (until > cooldownWall_) {
    cooldownWall_ = until;
    cooldown_ = loop_.now() + std::max<int64_t>(0, until - wallMs());
  }
  return loop_.now() < cooldown_;
}
void Replays::scan(const ReplayExpired& expired) {
  const bool exiting = bool(expired);
  const auto room = room_();
  const auto scan = platform_.scanReplays(data_, opt_->folder, expired);
  if (expired && expired()) return;
  if (scan.refused) {
    if (!refused_) { refused_ = true; log("replay folder is not a plain folder; skipped"); }
    return;
  }
  if (!scan.available) return;
  const auto now = wallMs();
  const bool canSend = !exiting && !sender_;
  std::optional<Journal> journal;
  const auto acquire = [&] {
    journal.emplace(platform_, journalKey_);
    if (journal->file.busy) { retryCapture_ = exiting; return false; }
    return true;
  };
  const bool exclusive = soleWatcher(!exiting);
  if (first_ || !receipts_.empty() || (canSend && nextCheck_ <= now)) {
    if (!acquire()) return;
    if (journal->dirty && !journal->save(expired)) return; // expire old rows
    journal->file = {}; // snapshot only, release before observation and file I/O
    // Don't let an existing recording consume a new room or receipt.
    if (first_) for (const auto& st : scan.files) {
      if (expired && expired()) return;
      if (const auto* owner = journal->owner(st, root_)) {
        auto& prior = known_[{st.name, st.id}];
        prior.state = File::skipped;
        if (owner->account == account_) prior.match = owner->match;
      }
    }
  }
  if (exclusive) {
    observe(scan, room, now, expired);
    for (auto it = receipts_.begin(); it != receipts_.end();) {
      if (claim(*it, journal->claimed(account_, it->match, nullptr)) || loop_.now() - it->ended > 30000)
        it = receipts_.erase(it);
      else ++it;
    }
  }

  std::shared_ptr<Upload> upload;
  std::shared_ptr<void> sender;
  File* captured = nullptr;
  Entry* selected = nullptr;
  // New files can be saved while another upload is in flight. A guest
  // has no journal, so it must remain watching until it can actually send.
  if (exclusive) for (const auto& st : scan.files) {
    if (expired && expired()) return;
    auto it = known_.find({st.name, st.id});
    if (it == known_.end()) continue;
    auto& f = it->second;
    if (f.state != File::watching || !st.size || (f.room.empty() && f.receipt.empty())) continue;
    if (exiting) {
      if (f.guest || !f.over) continue;
    } else {
      if (!f.over && room.code == f.room && !room.over) continue;
      if (loop_.now() - f.grew < (f.over ? 3000 : 60000) || (f.guest && !canSend)) continue;
    }
    if (f.room.empty() && st.size > 8 * 1024 * 1024 - 65536) { f.state = File::skipped; continue; }
    if (expired && expired()) return;
    if (canSend) sender = platform_.lock("replay-send-" + journalKey_);
    if (f.guest && !sender) continue;
    auto u = std::make_shared<Upload>();
    if (!platform_.readReplay(data_, opt_->folder, st, u->bytes, expired) || u->bytes.size() != st.size) {
      sender.reset();
      if (++f.readFailures >= maxReadAttempts) {
        f.state = File::skipped;
        log("skipped a replay: file changed or could not be read safely");
      }
      continue;
    }
    u->file = st;
    u->guest = f.guest;
    auto& e = u->entry;
    e.root = root_; e.format = opt_->format; e.nameHash = sha256Hex(st.name); e.id = st.id;
    e.size = int64_t(st.size); e.began = f.began; e.account = account_; e.declared = f.declared;
    e.match = f.match; e.room = f.room; e.receipt = f.receipt; e.build = buildId(build_) ? build_ : "";
    e.testScope = f.testScope;
    if (!f.guest) {
      e.sha = sha256Hex(u->bytes, expired);
      if (e.sha.empty()) return;
    }
    if (!soleWatcher() || !acquire()) return;
    auto* prev = journal->owner(st, root_);
    const bool rebind = prev && prev->state == "waiting" && prev->account == account_ &&
                        prev->receipt == f.rejected && !f.receipt.empty() && f.receipt != f.rejected;
    if ((prev && !rebind) || journal->claimed(account_, f.match, prev)) {
      f.state = File::skipped;
      journal->file = {};
      sender.reset();
      continue;
    }
    if (!e.receipt.empty() && cooling(journal->cooldown)) sender.reset();
    if (!f.guest) {
      selected = prev ? prev : &journal->entries.emplace_back();
      *selected = e;
      journal->dirty = true;
      nextCheck_ = 0;
    }
    if (exiting) {
      selected = nullptr;
      // Save each completed file within the same budget, so running out
      // partway through a later read does not lose an earlier capture.
      if (!journal->save(expired)) return;
      f.state = File::pending;
      journal.reset();
      continue;
    }
    captured = &f;
    upload = std::move(u);
    break;
  }

  if (!journal || exiting) return;
  if (canSend && !upload) {
    nextCheck_ = INT64_MAX;
    auto entries = std::move(journal->entries);
    const auto cooldown = journal->cooldown;
    journal.reset();
    for (auto& e : entries) {
      if (e.state == "done" || e.root != root_ || e.account != account_ || e.format != opt_->format) continue;
      if (!e.receipt.empty() && cooling(cooldown)) { nextCheck_ = 0; continue; }
      const auto retry = retries_.find(e.attemptKey());
      if (retry != retries_.end() && retry->second.after > loop_.now()) continue;
      if (e.next > now) { nextCheck_ = std::min(nextCheck_, e.next); continue; }
      sender = platform_.lock("replay-send-" + journalKey_);
      if (!sender) { nextCheck_ = 0; break; }

      // Never hold the journal over a read, hash or deletion. Re-open it
      // and compare the whole claim before committing a snapshot's change.
      const auto current = [&]() -> Entry* {
        nextCheck_ = 0;
        if (!acquire()) return nullptr;
        for (auto& row : journal->entries) if (row.json() == e.json()) return &row;
        return nullptr;
      };
      const auto* st = e.find(scan);
      if (e.state == "remove") {
        // A sharing violation can hide a file from a scan. Never turn this
        // entry back into an upload, even if the path is reused.
        if (st && (!st->plain || st->size != uint64_t(e.size) || e.nameHash != sha256Hex(st->name) ||
                   !replayNameMatches(opt_->match, st->name) || removeKept(*st, e.sha))) {
          retries_.erase(e.id);
          if (auto* row = current()) { row->state = "done"; journal->dirty = true; }
          break;
        }
        retryLater(e.id, 30000);
        sender.reset();
        continue;
      }
      if (!st || !st->plain || st->size != uint64_t(e.size)) {
        if (!st && (!scan.inaccessible.empty() || ++retries_[e.attemptKey()].reads < maxReadAttempts)) {
          nextCheck_ = 0;
          sender.reset();
          continue;
        }
        const auto fresh = platform_.scanReplays(data_, opt_->folder, {});
        const auto* checked = e.find(fresh);
        if (fresh.available && ((!checked && fresh.inaccessible.empty()) ||
            (checked && e.state != "waiting" && (!checked->plain || checked->size != uint64_t(e.size))))) {
          if (auto* row = current()) { row->state = "done"; journal->dirty = true; }
          retries_.erase(e.attemptKey());
        } else retryLater(e.attemptKey(), 30000);
        nextCheck_ = 0;
        break;
      }
      if (e.nameHash != sha256Hex(st->name) || !replayNameMatches(opt_->match, st->name)) {
        sender.reset();
        continue;
      }
      auto u = std::make_shared<Upload>();
      nextCheck_ = 0;
      if (!platform_.readReplay(data_, opt_->folder, *st, u->bytes, {}) || u->bytes.size() != st->size) {
        auto& failure = retries_[e.attemptKey()];
        if (++failure.reads >= maxReadAttempts) failure.after = INT64_MAX;
        sender.reset();
        continue;
      }
      retries_.erase(e.attemptKey());
      const auto digest = sha256Hex(u->bytes);
      auto* row = current();
      if (!row || (!e.receipt.empty() && cooling(journal->cooldown))) return;
      if (digest != e.sha) {
        if (e.state != "waiting") { row->state = "done"; journal->dirty = true; }
        else retries_[e.attemptKey()].after = INT64_MAX;
        break;
      }
      row->id = st->id;
      u->file = *st;
      selected = row;
      upload = std::move(u);
      break;
    }
  }
  if (selected && sender) {
    ++selected->attempts;
    // A retry is still replaceable if a prior request got no_receipt.
    // If shutdown cancels the answer, a quick relaunch still backs off.
    selected->next = wallMs() + selected->backoff();
    upload->entry = *selected;
    journal->dirty = true;
  }
  if (journal && journal->dirty && !journal->save()) { nextCheck_ = 0; return; }
  journal.reset();
  if (captured) {
    captured->state = File::pending;
    retries_.erase(captured->stat.id); // a newly bound final receipt
  }
  if (!upload || !sender) return;
  sender_ = std::move(sender);
  upload->name = recordFileName(upload->file.name);
  if (upload->entry.room.empty()) standalone(upload); else ticket(upload);
}

// False means retry. A same-size edit with restored timestamps must stay local.
bool Replays::removeKept(const ReplayFile& file, const std::string& digest) {
  std::string current;
  if (!platform_.readReplay(data_, opt_->folder, file, current, {})) return false;
  return sha256Hex(current) != digest || platform_.removeReplay(data_, opt_->folder, file);
}

// A 401 can be a spent bearer or expired recorder ticket. A 403 normally
// denies recording or this seat. The site's not_seated also covers a valid
// player who left over 15 minutes ago. Only the site knows the leave time.
void Replays::finish(const std::shared_ptr<Upload>& u, const HttpReply& reply, bool ticket) {
  const auto v = parse(reply.body);
  const auto code = v.str("code").value_or("");
  const int status = reply.status;
  const bool accepted = !ticket && status / 100 == 2 && (v.flag("ok") == true || v.flag("duplicate") == true);
  const bool late = ticket && status == 403 && code == "not_seated";
  const bool waiting = !u->entry.receipt.empty() && status == 404 && code == "no_receipt";
  // The room reports an identical resend as 200 duplicate. Conflicts
  // (stream_taken, conflict) are final, unlike a recorder still in flight.
  const bool permanent = status >= 400 && status < 500 && status != 401 && status != 408 && status != 429 &&
      !late && !waiting && !(status == 409 && code == "recorder_busy");
  const auto& e = u->entry;
  const bool remove = accepted && !e.room.empty() && e.declared && u->remove &&
                      v.flag("ok") == true && v.flag("kept") == true;
  if (!u->guest) {
    Journal journal(platform_, journalKey_);
    auto* row = journal.owner(u->file, root_);
    const bool ours = row && row->account == e.account && row->sha == e.sha && row->receipt == e.receipt &&
                      row->room == e.room && row->attempts == e.attempts && row->state == e.state;
    if (!e.receipt.empty() && (status == 429 || (status == 503 && reply.retryAfter > 0))) {
      const int seconds = reply.retryAfter > 0 ? std::min(86400, reply.retryAfter) : 60;
      journal.cooldown = std::max<int64_t>(journal.cooldown, wallMs() + 1000LL * seconds);
      cooling(journal.cooldown);
      journal.dirty = true;
    }
    if (ours) {
      if (remove) { row->state = "remove"; row->next = 0; }
      else if (accepted || permanent) row->state = "done";
      else {
        if (waiting) row->state = "waiting";
        const int64_t delay = late ? day : e.attempts <= 1 ? 0 : e.backoff();
        row->next = wallMs() + std::max<int64_t>(delay, std::min(reply.retryAfter, 86400) * 1000LL);
      }
      journal.dirty = true;
    }
    if (journal.file.busy || (journal.dirty && !journal.save())) {
      if (u->lockRetries++ < 10) {
        later(100, [this, u, reply, ticket] { finish(u, reply, ticket); });
        return;
      }
    } else if (ours && remove) {
      // Persist the deletion-only state before trying. A crash here or a
      // blocked delete must never cause another ticket request or POST.
      journal.file = {};
      if (removeKept(u->file, e.sha)) {
        Journal completed(platform_, journalKey_);
        auto* saved = completed.owner(u->file, root_);
        if (saved && saved->state == "remove" && saved->sha == e.sha && saved->account == e.account) {
          saved->state = "done";
          completed.dirty = true;
          completed.save();
        }
      } else retryLater(e.id, 30000);
    }
    // Allow a fresh launch after the first failure. In this session wait
    // even then. The journal still enforces any longer server delay.
    if (!accepted && !permanent) retryLater(e.id, waiting && e.attempts == 1 ? 10000 : e.backoff());
  } else if (remove) {
    removeKept(u->file, sha256Hex(u->bytes));
  }
  auto it = known_.find({u->file.name, u->file.id});
  if (it != known_.end() && (it->second.state == File::pending ||
      (!e.receipt.empty() && it->second.rejected == e.receipt))) {
    auto& f = it->second;
    if (waiting) {
      f.state = File::watching; f.rejected = e.receipt; f.receipt.clear();
    } else if (accepted || permanent) f.state = File::done;
  }
  sender_.reset();
  if (accepted) log("server accepted a finished replay");
  else if (permanent) log("finished replay already recorded or refused");
  else log("finished replay upload did not complete");
}
void Replays::ticket(std::shared_ptr<Upload> u, int tries, bool fresh) {
  auth_(fresh, [this, life = alive_, run = run_, u, tries, fresh](std::string bearer) {
    if (!*life || run != run_ || !active_) return;
    if (bearer.empty()) return finish(u, {});
    HttpRequest r; r.cancelled = cancelled_; r.method = "POST"; r.url = site_ + "/api/multiplayer/ticket"; r.type = "application/json";
    auto body = Object().str("slug", slug_).str("record", u->entry.room).flag("finished", true);
    // The build that wrote it, so Watch in game opens that build rather than the listing's newest.
    if (buildId(u->entry.build)) body.str("record_build", u->entry.build);
    r.body = body.text(); r.bearer = std::move(bearer);
    platform_.http(std::move(r), [this, life, run, u, tries, fresh](HttpReply reply) {
      if (!*life || run != run_ || !active_) return;
      if (reply.status == 401 && !fresh) return ticket(u, tries, true);
      if ((reply.status == 503 || reply.status == 429) && tries < 2 && reply.retryAfter <= (tries ? 6 : 2)) {
        later(tries ? 6000 : 2000, [this, u, tries, fresh] { ticket(u, tries + 1, fresh); }); return;
      }
      const auto v = parse(reply.body);
      u->url = reply.status / 100 == 2 ? uploadUrl(v, u->entry.room, site_) : "";
      if (u->url.empty()) return finish(u, reply, true);
      u->remove = v.flag("local") == false; // Only the current ticket, including after renewal.
      send(u);
    });
  });
}
void Replays::send(std::shared_ptr<Upload> u, int tries) {
  HttpRequest r; r.cancelled = cancelled_; r.method = "POST"; r.url = u->url; r.type = "application/octet-stream"; r.body = u->bytes;
  r.headers = {{"x-replay-name", encoded(u->name)}, {"x-replay-age", std::to_string(std::max<int64_t>(0, wallMs() - u->entry.began))}};
  platform_.http(std::move(r), [this, life = alive_, run = run_, u, tries](HttpReply reply) {
    if (!*life || run != run_ || !active_) return;
    if ((reply.status == 503 || reply.status == 429) && tries < 2 && reply.retryAfter <= (tries ? 6 : 2)) {
      later(tries ? 6000 : 2000, [this, u, tries] { send(u, tries + 1); }); return;
    }
    if (reply.status == 401 && !u->renewed) {
      u->renewed = true;
      return ticket(u);
    }
    finish(u, reply);
  });
}
// Outside rooms a voucher or a test guest's signature proves the seat. The local file always stays.
void Replays::standalone(std::shared_ptr<Upload> u, int tries, bool fresh) {
  const auto& e = u->entry;
  if (!e.testScope.empty() && u->testProof.empty()) {
    if (!keys_) return finish(u, {});
    return keys_->testReplay(e.testScope, e.receipt, e.sha, u->name,
        [this, life = alive_, run = run_, u](std::string proof) {
      if (!*life || run != run_ || !active_) return;
      if (proof.empty()) return finish(u, {});
      u->testProof = std::move(proof);
      standalone(u);
    });
  }
  auth_(fresh, [this, life = alive_, run = run_, u, tries, fresh](std::string bearer) {
    if (!*life || run != run_ || !active_) return;
    if (bearer.empty()) return finish(u, {});
    if (failStandaloneForTest(platform_)) return finish(u, {});
    HttpRequest r; r.cancelled = cancelled_; r.method = "POST"; r.type = "application/octet-stream"; r.body = u->bytes; r.bearer = std::move(bearer);
    r.url = site_ + "/api/replays/standalone?slug=" + encoded(slug_) + "&receipt=" + u->entry.receipt;
    if (buildId(u->entry.build)) r.url += "&build=" + u->entry.build;
    r.headers = {{"x-yougame-replay-name", u->name}};
    if (!u->testProof.empty()) r.headers.emplace_back("x-yougame-test-replay", u->testProof);
    platform_.http(std::move(r), [this, life, run, u, tries, fresh](HttpReply reply) {
      if (!*life || run != run_ || !active_) return;
      if (reply.status == 401 && !fresh) return standalone(u, tries, true);
      if (reply.status == 503 && tries < 2 && reply.retryAfter <= (tries ? 6 : 2)) {
        later(tries ? 6000 : 2000, [this, u, tries, fresh] { standalone(u, tries + 1, fresh); }); return;
      }
      finish(u, reply);
    });
  });
}
} // namespace ygonline
