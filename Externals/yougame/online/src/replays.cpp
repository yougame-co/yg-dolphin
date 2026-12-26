#include "replays.hpp"
#include "player_key.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <string_view>
#include <thread>

namespace ygonline {
namespace {
using V = json::Value;
using T = V::Type;
// Share the failure count across sessions and replay watchers in this process.
bool failStandaloneForTest(Platform& platform) {
  if (platform.env("YOUGAME_TEST_LABEL").empty()) return false;
  const auto value = platform.env("YOUGAME_TEST_FAIL_REPLAY_UPLOADS");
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

// SHA-256 (FIPS 180-4), with a deadline check every 64 KiB during final capture.
std::string sha256Hex(const std::string& m, const ReplayExpired& expired) {
  static const uint32_t K[64]={0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,
    0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,
    0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,
    0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,
    0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
  uint32_t h[8]={0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
  std::string b=m; b+='\x80'; while (b.size()%64!=56) b+=char(0);
  const uint64_t bits=uint64_t(m.size())*8; for (int i=7;i>=0;i--) b+=char(bits>>(i*8));
  const auto r=[](uint32_t x,int n){ return (x>>n)|(x<<(32-n)); };
  for (size_t at=0;at<b.size();at+=64) {
    if (expired && at % 65536 == 0 && expired()) return {};
    uint32_t w[64];
    for (int i=0;i<16;i++) w[i]=uint32_t(uint8_t(b[at+i*4]))<<24|uint32_t(uint8_t(b[at+i*4+1]))<<16|uint32_t(uint8_t(b[at+i*4+2]))<<8|uint8_t(b[at+i*4+3]);
    for (int i=16;i<64;i++) w[i]=w[i-16]+(r(w[i-15],7)^r(w[i-15],18)^(w[i-15]>>3))+w[i-7]+(r(w[i-2],17)^r(w[i-2],19)^(w[i-2]>>10));
    uint32_t a=h[0],bb=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
    for (int i=0;i<64;i++) {
      const uint32_t t1=hh+(r(e,6)^r(e,11)^r(e,25))+((e&f)^(~e&g))+K[i]+w[i], t2=(r(a,2)^r(a,13)^r(a,22))+((a&bb)^(a&c)^(bb&c));
      hh=g; g=f; f=e; e=d+t1; d=c; c=bb; bb=a; a=t1+t2;
    }
    h[0]+=a; h[1]+=bb; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
  }
  const char digits[] = "0123456789abcdef";
  std::string out;
  out.reserve(64);
  for (auto word : h)
    for (int shift = 28; shift >= 0; shift -= 4) out += digits[(word >> shift) & 15];
  return out;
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

// The scan supplies the actual path, never the journal. Store hashes even
// for relative names (some games include player names in their filenames).
struct Entry {
  std::string root, format, nameHash, id, sha, account, room, receipt, build, match, testScope;
  int64_t size = 0, began = 0, attempts = 0, next = 0;
  bool declared = false;
  std::string state = "pending";

  std::string json() const {
    Object out;
    if (!match.empty()) out.str("matchHash", match).str("accountHash", account);
    if (state == "done")
      return out.str("state", state).str("id", id).str("sha256", sha).num("began", began).text();
    if (!testScope.empty()) out.str("testScope", testScope);
    if (match.empty()) out.str("accountHash", account);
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
    if (!testScope.empty() && (!hexDigest(testScope) || build.empty() || !room.empty() || match.empty())) return false;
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
  // Another copy may have changed a claim while we were doing file I/O.
  Entry* current(const Entry& snapshot) {
    for (auto& e : entries)
      if (e.attemptKey() == snapshot.attemptKey() && e.json() == snapshot.json()) return &e;
    return nullptr;
  }
  bool claimed(const std::string& account, const std::string& match) const {
    return !match.empty() && std::any_of(entries.begin(), entries.end(), [&](const Entry& e) {
      return e.account == account && e.match == match;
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
    const auto text = Object().num("version", 2).num("standaloneAfter", cooldown)
      .raw("entries", rows).str("checksum", sha256Hex(rows)).text();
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
void Replays::stop() {
  if (active_) baseline_ = true;
  if (cancelled_) *cancelled_ = true;
  sender_.reset();
  active_ = false;
  ++run_;
  seat_.clear(); testScope_.clear(); records_.clear();
  known_.clear(); receipts_.clear(); attempted_.clear(); endedRoom_.clear();
  first_ = true; ended_ = nextCheck_ = 0; opt_.reset();
  cooldownWall_ = cooldown_ = 0;
}
void Replays::shutdown() {
  // A declared end can precede the next two-second poll. Capture the last file
  // locally only. An outstanding request is already durable before it starts.
  closed_ = true;
  const auto until = loop_.now() + 250;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
  if (active_ && opt_ && (ended_ || !receipts_.empty() || !records_.empty() || room_().over ||
      std::any_of(known_.begin(), known_.end(), [](const auto& item) {
        return item.second.state == File::watching && item.second.over;
      }))) {
    try {
      scan([&] { return loop_.now() >= until || std::chrono::steady_clock::now() >= deadline; });
    } catch (...) {} // always clean up
  }
  stop();
}
void Replays::session(const std::string& slug, const std::string& account, const std::string& recordsData) {
  const auto player = accountId(account) ? sha256Hex(account) : "";
  if (closed_ || (active_ && slug == slug_ && player == account_)) return;
  if (player.empty()) baseline_ = true;
  stop();
  if (player.empty() || slug.empty()) return;
  // No startup clock slack after sign-in or a change of player.
  if (baseline_) started_ = wallMs();
  slug_ = slug; account_ = player; active_ = true;
  cancelled_ = std::make_shared<std::atomic<bool>>(false);
  journalKey_ = sha256Hex(site_ + "/" + slug_);
  orca_ = !recordsData.empty();
  data_ = platform_.replayDataDir(orca_ ? recordsData : parse(platform_.nativeConfig()).str("replays_dir").value_or(""));
  begin();
}
void Replays::begin(int retry) {
  const auto config = parse(platform_.nativeConfig());
  if (data_.empty()) { stop(); return; }
  const auto fallback = config.get("replays") ? cleanReplaysOpt(*config.get("replays")) : std::nullopt;
  HttpRequest r; r.url = site_ + "/oauth/game-client?game=" + encoded(slug_); r.cancelled = cancelled_;
  platform_.http(std::move(r), [this, life = alive_, run = run_, fallback, retry](HttpReply reply) {
    if (!*life || run != run_ || !active_) return;
    const auto v = parse(reply.body);
    if (!reply.status || reply.status == 408 || reply.status == 429 || reply.status >= 500) {
      const int delay = std::max(2 << retry, std::min(reply.retryAfter, 3600));
      later(1000LL * delay, [this, retry] { begin(std::min(retry + 1, 7)); });
      return;
    }
    const auto* declaration = reply.status == 200 ? v.get("native_replays") : nullptr;
    opt_ = declaration ? cleanReplaysOpt(*declaration) : fallback;
    if (orca_ && opt_ && (opt_->folder != "Online/Records" || opt_->match != "*.omr" || opt_->format != "omr"))
      opt_.reset();
    if (!opt_) return;
    root_ = sha256Hex(sha256Hex(data_) + "/" + opt_->folder);
    poll();
  });
}
// A receipt claims one file: of the files there when its match ended, the newest that grew in the 30 s before; else the
// first to appear in the 30 s after (a game that writes its replay only once the match is over).
void Replays::receipt(const std::string& id, int64_t ended) {
  if (!active_ || !hexDigest(id) || !ended) return;
  if (receipts_.size() >= 4) receipts_.pop_front();
  receipts_.emplace_back(id, ended);
}
bool Replays::claim(const std::string& id, int64_t ended) {
  File* best = nullptr;
  bool there = false;
  for (auto& [key, f] : known_) {
    (void)key;
    if (f.state != File::watching || !f.room.empty() || !f.receipt.empty() || f.grew < ended - 30000 || f.at > ended + 30000) continue;
    const bool was = f.at <= ended;
    if (!best || (was && !there) || (was == there && (was ? f.grew > best->grew : f.at < best->at))) { best = &f; there = was; }
  }
  if (!best) return false;
  if (recordings_ >= 64) { best->state = File::skipped; return true; }
  ++recordings_;
  best->receipt = id; best->over = true;
  return true;
}
namespace {
// OMC fields.h: byte tag and big-endian length. Live::SendReceipt already checked
// every signature. Read only the public seats and the boundary before vouchers.
int field(std::string_view& in, std::string_view& value) {
  if (in.size() < 5) return 0;
  const auto tag = static_cast<unsigned char>(in[0]);
  uint32_t n = 0;
  for (size_t i = 1; i <= 4; ++i) n = (n << 8) | static_cast<unsigned char>(in[i]);
  if (n > in.size() - 5) return 0;
  value = in.substr(5, n);
  in.remove_prefix(5 + size_t(n));
  return tag;
}
bool recordName(const std::string& name, const std::string& room) {
  if (name.size() <= 16 || name[8] != '-' || name[15] != '-') return false;
  if (!chars(name.substr(0, 8), 8, 8, "0123456789") || !chars(name.substr(9, 6), 6, 6, "0123456789")) return false;
  const std::string seat = room.empty() ? "local" : room;
  if (name.compare(16, seat.size(), seat) != 0) return false;
  const auto tail = name.substr(16 + seat.size());
  if (tail == ".omr") return true;
  return tail.size() >= 6 && tail[0] == '-' && tail[1] != '0' && tail.substr(tail.size() - 4) == ".omr" &&
         chars(tail.substr(1, tail.size() - 5), 1, 2, "0123456789");
}
bool sealed(const std::string& bytes) {
  return bytes.size() >= 28 && bytes.compare(0, 8, "OMR0HEAD") == 0 &&
         bytes.compare(bytes.size() - 16, 8, "ENDS\0\0\0\x08", 8) == 0;
}
} // namespace

void Replays::matchStarted() {
  if (!active_ || !orca_ || seat_.size() != 32) return;
  if (records_.size() == maxEntries) records_.pop_front();
  records_.emplace_back();
  // Later seat requests must not change the proof for a match whose file arrives late.
  records_.back().player = seat_;
  records_.back().testScope = testScope_;
  records_.back().build = build_;
  records_.back().room = room_().code;
}
void Replays::saved(const std::string& name, const std::string& sha) {
  if (records_.empty() || !hexDigest(sha)) return;
  auto& r = records_.back();
  if (!r.ended || !r.name.empty() || loop_.now() - r.ended > 30000) return;
  if (recordName(name, "")) r.room.clear(); // direct match, even if a previous room just closed
  else if (!roomCode(r.room) || !recordName(name, r.room)) return;
  r.name = name;
  r.sha = sha;
}
void Replays::result(const std::string& bytes) {
  if (records_.empty()) return;
  auto& r = records_.back();
  if (!r.ended || r.player.empty() || loop_.now() - r.ended > 30000) return;
  const auto player = std::move(r.player);
  r.player.clear();
  std::string_view in(bytes), part, v;
  if (field(in, part) != 1) return;
  const auto match = sha256Hex(std::string(part));
  bool mine = false;
  while (!part.empty()) {
    const int tag = field(part, v);
    if (!tag) return;
    if (tag == 10 && v.size() == 34 && v.substr(2) == player) mine = true;
  }
  if (!mine) return; // a guest fallback or another launcher's seat
  bool final = false;
  size_t body = bytes.size();
  while (!in.empty()) {
    const auto before = bytes.size() - in.size();
    const int tag = field(in, v);
    if (!tag) return;
    if (tag == 16) { body = before; break; }
    if (tag == 2) final = true;
  }
  r.match = match;
  r.sidecar = sha256Hex(bytes);
  // Same id as omc_receipt_read and the results log. The results queue can land
  // after a restart. Until then the site answers no_receipt and we retain this id.
  if (final) r.receipt = sha256Hex(bytes.substr(0, body));
}
void Replays::observeRecords(const ReplayScan& scan, int64_t now, const ReplayExpired& expired) {
  first_ = false;
  for (auto it = records_.begin(); it != records_.end();) {
    if (expired && expired()) return;
    auto& r = *it;
    if (r.name.empty() || r.sidecar.empty() || (r.room.empty() && r.receipt.empty())) {
      if (r.ended && loop_.now() - r.ended > 30000) it = records_.erase(it);
      else ++it;
      continue;
    }
    const ReplayFile* record = nullptr;
    const ReplayFile* sidecar = nullptr;
    const auto receipt = r.name + ".receipt";
    for (const auto& st : scan.files) {
      if (expired && expired()) return;
      if (st.name == r.name) record = &st;
      if (st.name == receipt) sidecar = &st;
    }
    std::string bytes;
    if (record && record->plain && finishedFits(record->name, record->size) &&
        sidecar && sidecar->plain && sidecar->size && sidecar->size <= 32768 &&
        platform_.readReplay(data_, opt_->folder, *sidecar, bytes, expired) && sha256Hex(bytes, expired) == r.sidecar) {
      File f;
      f.stat = *record; f.room = r.room; f.expected = r.sha; f.match = r.match;
      f.build = r.build;
      if (r.room.empty()) {
        f.receipt = r.receipt;
        f.testScope = r.testScope;
      }
      f.began = now; f.over = f.declared = true;
      known_.emplace(std::make_pair(record->name, record->id), std::move(f));
    } else if (++r.reads < 5) {
      // Both notices arrived in time. A sharing violation can outlive the next poll.
      ++it;
      continue;
    }
    it = records_.erase(it);
  }
}
void Replays::matchOver() {
  if (orca_) {
    if (!records_.empty() && !records_.back().ended) records_.back().ended = loop_.now();
    return;
  }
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
      f.began = born && st.birth <= now ? st.birth : now;
      const bool old = baseline_ ? st.birth <= started_ : st.birth < started_ - 1000;
      if (!st.plain || (born ? old : first_)) f.state = File::skipped;
      else if (!roomCode(f.room)) f.room.clear();
      else if (recordings_ >= 64) f.state = File::skipped;
      else {
        ++recordings_;
        if (ended_) { f.over = f.declared = true; ended_ = 0; }
      }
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
  while (!receipts_.empty()) {
    const auto [id, ended] = receipts_.front();
    if (claim(id, ended) || loop_.now() - ended > 30000) receipts_.pop_front();
    else break;
  }
}
void Replays::poll() {
  if (!active_ || !opt_) return;
  try { scan(); } catch (...) { log("skipped a replay scan"); }
  // Timers drain until none is due. Even a very slow scan must give
  // posted HTTP answers and shutdown a turn before the next poll.
  if (active_) later(2000, [this] { poll(); });
}
// Convert each shared wall-clock deadline once to the loop's monotonic clock.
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
    // Normal polls never wait. On exit, reuse the verified bytes and the
    // remaining scan budget instead of starting another scan on contention.
    while (!exiting || !expired()) {
      journal.emplace(platform_, journalKey_);
      if (!journal->file.busy) return true;
      if (!exiting || expired()) return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
  };
  if (first_ || (canSend && nextCheck_ <= now)) {
    if (!acquire() || (journal->dirty && !journal->save(expired))) return;
    journal->file = {}; // Keep a read-only snapshot through observation and file I/O.
    // Don't let an existing recording consume a new room or receipt.
    if (first_) for (const auto& st : scan.files) {
      if (expired && expired()) return;
      if (journal->owner(st, root_)) known_[{st.name, st.id}].state = File::skipped;
    }
  }
  if (orca_) observeRecords(scan, now, expired);
  else observe(scan, room, now, expired);

  std::shared_ptr<Upload> upload;
  std::shared_ptr<void> sender;
  File* captured = nullptr;
  Entry* selected = nullptr;
  // New files can be saved while another upload is in flight. A guest
  // has no journal, so it must remain watching until it can actually send.
  for (const auto& st : scan.files) {
    if (expired && expired()) return;
    auto it = known_.find({st.name, st.id});
    if (it == known_.end()) continue;
    auto& f = it->second;
    if (f.state != File::watching || !st.size || (f.room.empty() && f.receipt.empty())) continue;
    if (exiting) {
      if (f.guest || !f.over) continue;
    } else {
      if (!f.over && room.code == f.room && !room.over) continue;
      if (!orca_ && (loop_.now() - f.grew < (f.over ? 3000 : 60000) || (f.guest && !canSend))) continue;
    }
    if (f.room.empty() && st.size > 8 * 1024 * 1024 - 65536) { f.state = File::skipped; continue; }
    if (expired && expired()) return;
    if (canSend) sender = platform_.lock("replay-send-" + journalKey_);
    if (f.guest && !sender) continue;
    auto u = std::make_shared<Upload>();
    if (!platform_.readReplay(data_, opt_->folder, st, u->bytes, expired) || u->bytes.size() != st.size) {
      if (++f.readFailures == 3) {
        f.state = File::skipped;
        log("skipped a replay: file changed or could not be read safely");
      }
      return;
    }
    u->file = st;
    u->guest = f.guest;
    auto& e = u->entry;
    e.root = root_; e.format = opt_->format; e.nameHash = sha256Hex(st.name); e.id = st.id;
    e.size = int64_t(st.size); e.began = f.began; e.account = account_; e.declared = f.declared;
    e.match = f.match; e.room = f.room; e.receipt = f.receipt; e.testScope = f.testScope;
    const auto& build = orca_ ? f.build : build_;
    e.build = buildId(build) ? build : "";
    if (!f.guest) {
      e.sha = sha256Hex(u->bytes, expired);
      if (e.sha.empty()) return;
      if (orca_ && (e.sha != f.expected || !sealed(u->bytes))) { f.state = File::skipped; sender.reset(); continue; }
    }
    if (!acquire()) return;
    auto* prev = journal->owner(st, root_);
    // Only the watcher that received no_receipt can change the binding.
    const bool rebind = prev && prev->state == "waiting" && prev->account == account_ &&
                        prev->receipt == f.rejected && !f.receipt.empty() && f.receipt != f.rejected;
    if ((prev && !rebind) || journal->claimed(account_, f.match)) {
      f.state = File::skipped;
      journal->file = {};
      sender.reset();
      continue;
    }
    if (!e.receipt.empty() && cooling(journal->cooldown)) {
      sender.reset();
      if (f.guest) { journal->file = {}; continue; }
    }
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
    const auto entries = std::move(journal->entries);
    const auto cooldown = journal->cooldown;
    journal.reset();
    for (const auto& e : entries) {
      if (e.state == "done" || e.root != root_ || e.account != account_ || e.format != opt_->format ||
          attempted_.count(e.attemptKey())) continue;
      if (orca_ && (!e.declared || e.id.empty())) continue;
      if (!e.receipt.empty() && cooling(cooldown)) { nextCheck_ = 0; continue; }
      if (e.next > now) { nextCheck_ = std::min(nextCheck_, e.next); continue; }
      sender = platform_.lock("replay-send-" + journalKey_);
      if (!sender) { nextCheck_ = 0; break; }

      // Only the sender lock spans the read, hash or removal. Apply the
      // result to the latest journal only if the entire claim still agrees.
      const auto current = [&]() -> Entry* {
        nextCheck_ = 0;
        return acquire() ? journal->current(e) : nullptr;
      };
      const auto* st = e.find(scan);
      if (e.state == "remove") {
        // A sharing violation can hide the file from a scan. Never POST a kept file again.
        if (st && (!st->plain || st->size != uint64_t(e.size) || e.nameHash != sha256Hex(st->name) ||
                   !replayNameMatches(opt_->match, st->name) || (orca_ && !recordName(st->name, e.room)) ||
                   removeKept(*st, e.sha))) {
          if (auto* row = current()) { row->state = "done"; journal->dirty = true; }
          break;
        }
        nextCheck_ = std::min(nextCheck_, now + 30000);
        sender.reset();
        continue;
      }
      if (!st || !st->plain || st->size != uint64_t(e.size)) {
        if (!st && scan.incomplete) { nextCheck_ = 0; sender.reset(); continue; }
        // A writer can add a file between the directory scan and the snapshot.
        const auto fresh = platform_.scanReplays(data_, opt_->folder, {});
        const auto* checked = e.find(fresh);
        if (fresh.available && ((!checked && !fresh.incomplete) ||
            (checked && e.state != "waiting" && (!checked->plain || checked->size != uint64_t(e.size))))) {
          if (auto* row = current()) { row->state = "done"; journal->dirty = true; }
          break;
        }
        nextCheck_ = 0;
        sender.reset();
        continue;
      }
      if (e.nameHash != sha256Hex(st->name) || !replayNameMatches(opt_->match, st->name)) {
        sender.reset();
        continue;
      }
      auto u = std::make_shared<Upload>();
      if (!platform_.readReplay(data_, opt_->folder, *st, u->bytes, {})) {
        if (auto* row = current()) { row->next = now + 30000; journal->dirty = true; }
        break;
      }
      const auto digest = sha256Hex(u->bytes);
      auto* row = current();
      if (!row || (!e.receipt.empty() && cooling(journal->cooldown))) return;
      if (u->bytes.size() != st->size || digest != e.sha ||
          (orca_ && (!recordName(st->name, e.room) || !sealed(u->bytes)))) {
        if (e.state != "waiting") { row->state = "done"; journal->dirty = true; }
        attempted_.insert(e.attemptKey());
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
    selected->state = "pending";
    // If shutdown cancels the answer, a quick relaunch still backs off.
    selected->next = wallMs() + selected->backoff();
    upload->entry = *selected;
    journal->dirty = true;
  }
  if (journal && journal->dirty && !journal->save()) { nextCheck_ = 0; return; }
  journal.reset();
  if (captured) {
    captured->state = File::pending;
    attempted_.erase(captured->stat.id); // a newly bound final receipt
  }
  if (!upload || !sender) return;
  sender_ = std::move(sender);
  attempted_.insert(upload->file.id);
  upload->name = recordFileName(upload->file.name);
  if (upload->entry.room.empty()) standalone(upload); else ticket(upload);
}

// True when done, including a same-size replacement whose timestamp was restored.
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
    if (!e.receipt.empty() && (status == 429 || (status == 503 && reply.retryAfter > 0))) {
      const int seconds = reply.retryAfter > 0 ? std::min(86400, reply.retryAfter) : 60;
      journal.cooldown = std::max<int64_t>(journal.cooldown, wallMs() + 1000LL * seconds);
      cooling(journal.cooldown);
      journal.dirty = true;
    }
    auto* row = journal.current(e);
    if (row) {
      if (remove) {
        row->state = "remove";
        row->next = 0;
      } else if (accepted || permanent) row->state = "done";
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
    } else if (remove && row && row->state == "remove") {
      // Commit the deletion-only state first. A crash or locked file cannot cause re-upload.
      journal.file = {};
      if (removeKept(u->file, e.sha)) {
        Journal completed(platform_, journalKey_);
        if (auto* saved = completed.current(*row)) {
          saved->state = "done";
          completed.dirty = true;
          completed.save();
        }
      } else {
        log("local replay removal deferred");
        attempted_.erase(e.id);
        nextCheck_ = 0;
      }
    }
    if (!accepted && !permanent) {
      // The journal enforces Retry-After across launches. Back off even on a first
      // failure, while still allowing an immediate fresh launch to retry.
      later(waiting && e.attempts == 1 ? 10000 : e.backoff(), [this, id = e.id] {
        attempted_.erase(id);
        nextCheck_ = 0;
      });
    }
  } else if (remove) {
    removeKept(u->file, sha256Hex(u->bytes));
  }
  auto it = known_.find({u->file.name, u->file.id});
  if (it != known_.end() && it->second.state == File::pending) {
    auto& f = it->second;
    if (waiting && !orca_) {
      f.state = File::watching; f.rejected = e.receipt; f.receipt.clear(); --recordings_;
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
      if (reply.status == 503 && tries < 2 && reply.retryAfter <= 0) {
        later(tries ? 6000 : 2000, [this, u, tries, fresh] { standalone(u, tries + 1, fresh); }); return;
      }
      finish(u, reply);
    });
  });
}
} // namespace ygonline
