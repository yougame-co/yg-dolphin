// Offline: the real folder/handle operations, fake site and rooms, and a deterministic loop clock.
// Assertions also perform test steps, so keep them active in Release builds.
#undef NDEBUG
#include "agent_test.hpp"
#include "replays.hpp"
#include "host.hpp"
#include "../third_party/monocypher/monocypher-ed25519.h"
#include <algorithm>
#include <cassert>
#include <chrono>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <system_error>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#endif

using namespace ygonline;
namespace {
namespace fs = std::filesystem;
json::Value value(const std::string& s) { auto v = json::parse(s); assert(v); return *v; }
std::string b64(const std::string& bytes) {
  const char* alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  std::string out; uint32_t bits = 0; int count = 0;
  for (const unsigned char c : bytes) {
    bits = bits << 8 | c; count += 8;
    while (count >= 6) { count -= 6; out += alphabet[(bits >> count) & 63]; }
  }
  if (count) out += alphabet[(bits << (6 - count)) & 63];
  return out;
}
struct Socket : Ws {
  WsHandlers on;
  explicit Socket(WsHandlers h) : on(std::move(h)) { on.open(); }
  bool send(const std::string&) override { return true; }
  void close(int code, const std::string& reason) override { on.close(code, reason, false); }
};
struct Clock : Loop {
  int64_t at = 1000000;
  int64_t now() const override { return at; }
  void pass(int64_t ms) { for (turn(); ms > 0; ms -= 1000) { at += std::min<int64_t>(ms, 1000); turn(); } }
};
struct Site : Platform {
  fs::path dir;
  std::string config = "{}", declaration = R"({"native_replays":{"folder":"Replays","match":"*.slp","format":"slp","live":true}})";
  std::vector<HttpRequest> asked;
  std::vector<std::string> logs;
  std::deque<HttpReply> tickets, posts, stands, declarations;
  std::string recordsData;
  std::string buildReply = R"({"build_id":"build_1"})";
  fs::path journalDir;
  int blockedReads = 0, blockedRemoves = 0;
  std::map<std::string, std::string> secrets;
  bool noBirth = false, delay = false;
  std::set<std::string> old;
  std::vector<std::function<void()>> pending;
  int reads = 0, removes = 0, scans = 0;
  bool failWrite = false;
  std::function<void()> afterScan, afterRead, beforeRemove, journalBusy;
  bool inaccessible = false;
  std::map<std::string, std::string> queue, variables;
  std::vector<std::string> queued(const std::string& folder) override {
    std::vector<std::string> names;
    for (const auto& item : queue)
      if (item.first.rfind(folder + "/", 0) == 0) names.push_back(item.first.substr(folder.size() + 1));
    return names;
  }
  std::string loadQueued(const std::string& folder, const std::string& name) override {
    auto it = queue.find(folder + "/" + name);
    return it == queue.end() ? "" : it->second;
  }
  bool saveQueued(const std::string& folder, const std::string& name, const std::string& bytes) override {
    queue[folder + "/" + name] = bytes;
    return true;
  }
  void dropQueued(const std::string& folder, const std::string& name) override { queue.erase(folder + "/" + name); }
  std::string env(const std::string& name) override { return variables[name]; }
  std::string readFile(const std::string&, size_t) override { return {}; }
  Site() {
    static int serial = 0;
    do {
      dir = fs::temp_directory_path() / ("replays-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                                       "-" + std::to_string(++serial));
    } while (!fs::create_directory(dir));
    fs::create_directory(dir / "Replays");
  }
  ~Site() override { fs::remove_all(dir); }
  void write(const std::string& name, const std::string& bytes = "replay-bytes", bool append = false) {
    std::ofstream f(dir / "Replays" / name, std::ios::binary | (append ? std::ios::app : std::ios::trunc)); f << bytes;
  }
  static HttpReply pop(std::deque<HttpReply>& q, HttpReply fallback) {
    if (q.empty()) return fallback;
    auto r = q.front(); q.pop_front(); return r;
  }
  void http(HttpRequest r, std::function<void(HttpReply)> done) override {
    asked.push_back(r);
    auto answer = [this, r, done] {
      if (r.url.find("/oauth/game-client?") != std::string::npos) return done(pop(declarations, {200, declaration, 0}));
      if (r.url.find("/api/native/builds/by-file?") != std::string::npos) return done({200, buildReply});
      if (r.url.find("/api/multiplayer/code") != std::string::npos) return done({200, R"({"account":"fixture","name":"Fixture"})"});
      if (r.url.find("/oauth/token") != std::string::npos) return done({200, R"({"access_token":"fixture-access","refresh_token":"fixture-refresh","expires_in":3600})", 0});
      if (r.url.find("/api/multiplayer/ticket") != std::string::npos)
        return done(pop(tickets, {200, R"({"url":"wss://rooms-staging.yougame.co/path","record":"/record/abcdef","ticket":"fixture-ticket"})", 0}));
      if (r.url.find("/record/") != std::string::npos) return done(pop(posts, {200, R"({"ok":true,"kept":true})", 0}));
      if (r.url.find("/api/replays/standalone?") != std::string::npos) return done(pop(stands, {200, R"({"ok":true,"stored":1})", 0}));
      if (r.url.find("/api/results/receipts") != std::string::npos)
        return done({201, R"({"n":1,"id":")" + std::string(64, 'e') + R"(","added":true})", 0});
      done({});
    };
    if (delay) pending.push_back(answer); else answer();
  }
  void flush() { auto batch = std::move(pending); pending.clear(); for (auto& f : batch) f(); }
  int requests(const std::string& path) const { int n = 0; for (const auto& r : asked) if (r.url.find(path) != std::string::npos) ++n; return n; }
  std::unique_ptr<Ws> connect(const std::string&, size_t, WsHandlers on) override { return std::make_unique<Socket>(std::move(on)); }
  bool openBrowser(const std::string&) override { assert(false); return false; }
  std::string random(size_t n) override { return std::string(n, 'x'); }
  std::string loadSecret(const std::string& name) override { return secrets[name]; }
  void saveSecret(const std::string& name, const std::string& v) override { secrets[name] = v; }
  std::map<std::string, std::weak_ptr<void>> locks;
  std::shared_ptr<void> lock(const std::string& key) override {
    if (!locks[key].expired()) return {};
    auto held = std::make_shared<int>(0);
    locks[key] = held;
    return held;
  }
  std::string nativeConfig() override { return config; }
  std::string programSha256() override { return std::string(64, 'a'); }
  std::string replayDataDir(const std::string& o) override { return replayRoot(dir.u8string(), "", o); }
  ReplayScan scanReplays(const std::string& d, const std::string& f, const ReplayExpired& expired) override {
    ++scans; auto s = scanReplayFiles(d, f, expired);
    if (inaccessible) { s.files.clear(); s.incomplete = true; }
    for (auto& st : s.files) {
      if (old.count(st.name)) st.birth = 1000000000000LL;
      else if (noBirth) st.birth = 0;
    }
    if (afterScan) afterScan();
    return s;
  }
  bool readReplay(const std::string& d, const std::string& f, const ReplayFile& s, std::string& b, const ReplayExpired& expired) override {
    ++reads;
    if (blockedReads > 0) { --blockedReads; return false; }
    if (afterRead) afterRead();
    return readReplayFile(d, f, s, b, expired);
  }
  bool removeReplay(const std::string& d, const std::string& f, const ReplayFile& s) override {
    ++removes;
    if (beforeRemove) beforeRemove();
    if (blockedRemoves > 0) { --blockedRemoves; return false; }
    return removeReplayFile(d, f, s);
  }
  ReplayJournalFile replayJournal(const std::string& key) override {
    auto file = openReplayJournal(((journalDir.empty() ? dir : journalDir) / ".yougame-online").u8string(), key);
    if (file.busy && journalBusy) journalBusy();
    if (failWrite && file.replace) file.replace = [lock = file.replace](const std::string&) { return false; };
    return file;
  }
  bool startLinks(Handles*, Handles*, std::function<void(std::string)>) override { return false; }
  void links(const std::string&) override {}
  void log(const std::string& s) override { logs.push_back(s); }
};
void orca(Site& site) {
  fs::create_directories(site.dir / "Online/Records");
  site.declaration = R"({"native_replays":{"folder":"Online/Records","match":"*.omr","format":"omr","live":false}})";
  site.recordsData = site.dir.u8string();
  site.secrets["https://staging.yougame.co/toy"] = R"({"refresh":"fixture-refresh","client":"fixture-client","id":"u-fixture","name":"Fixture"})";
}
std::string asHex(const std::string& bytes) {
  std::string h;
  for (unsigned char c : bytes) {
    h += "0123456789abcdef"[c >> 4]; h += "0123456789abcdef"[c & 15];
  }
  return h;
}
std::string asBytes(const std::string& s) {
  std::string bytes;
  for (size_t i = 0; i < s.size(); i += 2) bytes += char(std::stoi(s.substr(i, 2), nullptr, 16));
  return bytes;
}
std::string tag(int key, const std::string& body) {
  assert(body.size() < 256);
  return char(key) + std::string(3, '\0') + char(body.size()) + body;
}
const std::string omr = std::string("OMR0HEAD\0\0\0\0ENDS\0\0\0\x08", 20) + "checksum";
const std::string localName = "20261213-010203-local.omr", roomName = "20261213-010203-abcdef.omr";
std::string resultBody(const std::string& player) {
  return tag(1, tag(10, std::string(2, '\0') + player)) + tag(2, "result");
}
std::string resultBytes(const std::string& player) { return resultBody(player) + tag(16, "voucher"); }
void writeOmr(Site& site, const std::string& name, const std::string& bytes, const std::string& receipt) {
  const auto dir = site.dir / "Online/Records";
  std::ofstream(dir / name, std::ios::binary) << bytes;
  if (!receipt.empty()) std::ofstream(dir / (name + ".receipt"), std::ios::binary) << receipt;
}
std::string savedLine(const std::string& name, const std::string& bytes = omr) {
  return "yg " + Object().str("omr", name).str("sha256", sha256Hex(bytes)).text();
}
std::string resultLine(const std::string& bytes) {
  return "yg " + Object().num("id", 13).str("type", "matchReceipt").str("receipt", asHex(bytes)).text();
}
void signIn(Host& host, const std::string& profile = "omc") {
  host.line(R"(yg {"id":1,"type":"hello","game":"toy"})");
  host.line("yg " + Object().num("id", 11).str("type", "playerSeat").str("profile", profile)
            .str("session", std::string(64, 'a')).text());
}
void readSeat(const std::string& line, std::string& player) {
  const auto v = value(line.substr(3));
  if (auto* r = v.get("result"); r && r->str("player")) {
    assert(r->flag("accountSeat") == true && !r->get("testReplaySeat"));
    player = asBytes(*r->str("player"));
  }
}
const std::string on = R"(yg {"match":1})", off = R"(yg {"match":0})";
struct Run {
  Clock clock;
  Site site;
  RecordRoom room{"abcdef", false};
  Replays replays;
  Run() : replays(clock, site, "https://staging.yougame.co",
    [](bool, std::function<void(std::string)> done) { done("fixture-access"); }, [this] { return room; }) {}
  void start() { replays.session("toy", "u-fixture", site.recordsData); }
  void file(const std::string& name = "match.slp") { site.write(name); clock.pass(2000); }
  void end() { replays.matchOver(); clock.pass(4000); }
  void sent(int n = 1) { assert(site.requests("/record/") == n); }
};
void testPool() {
  const std::string plain = "YouGameOnline/1", agent = plain + " YouGameAgentTest/1";
  assert(onlineUserAgent(nullptr, "pool") == plain && onlineUserAgent("", "pool") == plain);
  assert(onlineUserAgent("test", nullptr) == agent);
  for (const auto* pool : {"", "a b", "a/b", "a\r\nb", "é", "a.b"})
    assert(onlineUserAgent("test", pool) == agent);
  for (const std::string pool : {std::string("a"), std::string("A-z_09"), std::string(40, 'x')})
    assert(onlineUserAgent("private-label", pool.c_str()) == agent + " YouGameTestPool/" + pool);
  assert(onlineUserAgent("test", std::string(41, 'x').c_str()) == agent);
}
void rules() {
  assert(sha256Hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  assert(cleanReplaysOpt(value(R"({"folder":"Replays/round 1","format":"slp","match":"*.slp","open":["-i","{replay}"],"live":true})")));
  for (const auto& raw : {
    R"({"folder":"../Replays","format":"slp"})", R"({"folder":".hidden","format":"slp"})",
    R"({"folder":"Replays//one","format":"slp"})", R"({"folder":"/Replays","format":"slp"})",
    R"({"folder":"C:/Replays","format":"slp"})", R"({"folder":"a\\b","format":"slp"})",
    R"({"folder":"Replays","format":"SLP"})", R"({"folder":"Replays","format":"slp","match":"**/x"})",
    R"({"folder":"Replays","format":"slp","unknown":1})", R"({"folder":"Replays","format":"slp","live":1})",
    R"({"folder":"Replays","format":"slp","open":[]})", R"({"folder":"Replays","format":"slp","open":["x"]})",
    R"({"folder":"Replays","format":"slp","open":["{replay}{replay}"]})", R"([])"}) assert(!cleanReplaysOpt(value(raw)));
  assert(replayNameMatches("*.slp", "Test.SLP") && !replayNameMatches("*", ".hidden"));
  assert(replayNameMatches(".*", ".hidden") && replayNameMatches("m?*.(slp)", "m1.(slp)"));
  assert(!replayNameMatches("match?.slp", "match12.slp"));
  assert(!replayNameMatches("*", "line\nbreak") && !replayNameMatches("*", "line\xe2\x80\xa8" "break"));
  assert(replayNameMatches("?.slp", "é.slp") && !replayNameMatches("?.slp", "🎮.slp"));
  assert(recordFileName("a/b\\ ..hello... world?.slp. ") == "hello. world_.slp");
  assert(recordFileName(" ... ") == "replay" && recordFileName("é🎮.slp") == "___.slp");
  assert(recordFileName("\xe0\x80\x80.slp") == "___.slp" && recordFileName("\xf0\x9f\x8e.slp") == "_.slp");
  assert(recordFileName(std::string(200, 'a') + ".slp") == std::string(124, 'a') + ".slp");
  uint64_t n = 8 * 1024 * 1024;
  while (!finishedFits("match.slp", n)) --n;
  assert(finishedFits("match.slp", n) && !finishedFits("match.slp", n + 1));
  const auto root = fs::temp_directory_path();
  const auto exe = (root / "bin").u8string(), data = (root / "data").u8string();
  assert(replayRoot(exe, "", "") == exe);
  assert(replayRoot(exe, data, "") == data);
  assert(replayRoot(exe, data, "User") == (root / "bin" / "User").u8string());
  assert(replayRoot(exe, data, root.u8string()) == root.u8string());
}
void files() {
  Site s; s.write("one.slp");
  fs::create_directory(s.dir / "Replays" / "folder.slp");
  std::error_code ec;
  fs::create_symlink(s.dir / "Replays" / "one.slp", s.dir / "Replays" / "link.slp", ec);
  if (ec) std::cerr << "SKIP replay file symlink check: " << ec.message() << '\n';
  fs::create_hard_link(s.dir / "Replays" / "one.slp", s.dir / "Replays" / "hard.slp");
  const auto hard = scanReplayFiles(s.dir.u8string(), "Replays");
  assert(hard.files.size() == 2 && !hard.files[0].plain && !hard.files[1].plain);
  std::string rejected;
  assert(!readReplayFile(s.dir.u8string(), "Replays", hard.files[0], rejected));
  fs::remove(s.dir / "Replays" / "hard.slp");
  auto scan = scanReplayFiles(s.dir.u8string(), "Replays");
  assert(scan.available && scan.files.size() == 1 && scan.files[0].name == "one.slp");
  const auto st = scan.files[0]; std::string bytes;
  assert(readReplayFile(s.dir.u8string(), "Replays", st, bytes) && bytes == "replay-bytes");
  s.write("one.slp", "changed");
  assert(!readReplayFile(s.dir.u8string(), "Replays", st, bytes));
  assert(!removeReplayFile(s.dir.u8string(), "Replays", st));
  fs::rename(s.dir / "Replays", s.dir / "moved");
  fs::create_directory_symlink(s.dir / "moved", s.dir / "Replays", ec);
  if (ec) {
    std::cerr << "SKIP replay directory symlink checks: " << ec.message() << '\n';
  } else {
    assert(scanReplayFiles(s.dir.u8string(), "Replays").refused);
    assert(!readReplayFile(s.dir.u8string(), "Replays", st, bytes));
    assert(!removeReplayFile(s.dir.u8string(), "Replays", st));
    assert(scanReplayFiles(s.dir.u8string(), "Replays/missing").refused);
  }
  // A real folder whose declared child is not there yet: nothing of the parent is ever seen, read or removed.
  fs::create_directory(s.dir / "Real");
  std::ofstream(s.dir / "Real" / "offline.slp") << "offline";
  const auto absent = scanReplayFiles(s.dir.u8string(), "Real/Online");
  assert(!absent.refused && !absent.available && absent.files.empty());
  ReplayFile parent = scanReplayFiles(s.dir.u8string(), "Real").files.at(0);
  assert(!readReplayFile(s.dir.u8string(), "Real/Online", parent, bytes));
  assert(!removeReplayFile(s.dir.u8string(), "Real/Online", parent) && fs::exists(s.dir / "Real" / "offline.slp"));
}
void completion() {
  Run early; early.site.write("early.slp"); early.start(); early.end(); early.sent(); // birth time covers the first scan
  Run r; r.start(); r.file(); r.clock.pass(4000); r.sent(0);
  r.site.write("match.slp", "more", true); r.clock.pass(2000); r.replays.matchOver();
  r.clock.pass(2000); r.sent(0); r.clock.pass(2000); r.sent();
  const auto& ticket = r.site.asked[r.site.asked.size() - 2];
  const auto body = value(ticket.body);
  assert(body.str("slug") == "toy" && body.str("record") == "abcdef" && body.flag("finished") == true);
  assert(ticket.bearer == "fixture-access");
  const auto& post = r.site.asked.back();
  assert(post.url == "https://rooms-staging.yougame.co/record/abcdef?ticket=fixture-ticket");
  assert(post.type == "application/octet-stream" && post.body == "replay-bytesmore" && post.bearer.empty());
  assert(post.headers[0] == std::make_pair(std::string("x-replay-name"), std::string("match.slp")));
  r.site.write("match.slp", "changed", true); r.clock.pass(100000); r.sent();
  fs::rename(r.site.dir / "Replays" / "match.slp", r.site.dir / "old");
  r.file(); r.end(); r.sent(2); // a new identity may reuse a completed name
  for (const auto& log : r.site.logs) assert(log.find("fixture-ticket") == std::string::npos && log.find("replay-bytes") == std::string::npos && log.find("?ticket") == std::string::npos);
  // While its match room is open and nothing says the match is over, a quiet file never ends (a pause menu).
  Run quiet; quiet.start(); quiet.file(); quiet.clock.pass(120000); quiet.sent(0);
  quiet.room = {"ghijkl", false}; quiet.clock.pass(2000); quiet.sent(); // the run moved on: 60 s quiet ends it
  Run still; still.start(); still.file(); still.room = {"ghijkl", false}; still.clock.pass(58000); still.sent(0); still.clock.pass(2000); still.sent();
  Run closed; closed.start(); closed.file(); closed.room.over = true; closed.clock.pass(4000); closed.sent();
  Run two; two.start(); two.file("one.slp"); two.file("two.slp"); two.end(); two.clock.pass(4000); two.sent(2);
  Run names; names.start(); names.file("my match!.slp"); names.end(); names.sent();
  assert(names.site.asked.back().headers[0].second == "my%20match_.slp");
}
void eligibility() {
  Run r; r.site.noBirth = true; r.site.write("old.slp"); r.start();
  r.site.write("old.slp", "more", true); r.file("fresh.slp"); r.site.write("wrong.txt"); r.site.write(".hidden.slp");
  r.end(); r.sent(); assert(r.site.asked.back().headers[0].second == "fresh.slp");
  Run old; old.site.old.insert("old.slp"); old.site.write("old.slp"); old.start();
  old.site.write("old.slp", "more", true); old.clock.pass(100000); old.sent(0);
  Run hard; hard.site.write("hard.slp");
  fs::create_hard_link(hard.site.dir / "Replays" / "hard.slp", hard.site.dir / "hard-copy");
  hard.start(); fs::remove(hard.site.dir / "hard-copy"); hard.end(); hard.clock.pass(60000); hard.sent(0);
  Run missing; fs::remove(missing.site.dir / "Replays"); missing.site.noBirth = true; missing.start();
  fs::create_directory(missing.site.dir / "Replays"); missing.site.write("first.slp"); missing.clock.pass(2000); missing.end(); missing.sent(0);
  missing.file("new.slp"); missing.end(); missing.sent();
  Run cap; cap.start(); cap.site.write("large.slp", std::string(8 * 1024 * 1024, 'x')); cap.clock.pass(2000); cap.end(); cap.sent(0);
  cap.file("small.slp"); cap.end(); cap.sent();
  Run many; many.start(); for (int i = 0; i < 66; ++i) many.site.write(std::to_string(i) + ".slp");
  many.clock.pass(2000); many.replays.matchOver(); many.clock.pass(140000); many.sent(64);
}
void retries() {
  Run r; r.site.posts = {{503, "", 0}, {429, "", 0}, {200, R"({"ok":true,"kept":true})", 0}};
  r.start(); r.file(); r.end(); r.sent(); r.clock.pass(1000); r.sent(); r.clock.pass(1000); r.sent(2);
  r.clock.pass(5000); r.sent(2); r.clock.pass(1000); r.sent(3); r.clock.pass(10000); r.sent(3);
  Run giveup; giveup.site.posts = {{503,"",0},{503,"",0},{503,"",0}};
  giveup.start(); giveup.file(); giveup.end(); giveup.clock.pass(20000); giveup.sent(3);
  giveup.file("later.slp"); giveup.end(); giveup.sent(4);
  Run tickets; tickets.site.tickets = {{503,"",0},{429,"",0},{200,R"({"url":"https://rooms-staging.yougame.co","record":"/record/abcdef","ticket":"fixture-ticket"})",0}};
  tickets.start(); tickets.file(); tickets.end(); tickets.sent(0); tickets.clock.pass(8000); tickets.sent();
  assert(tickets.site.requests("/api/multiplayer/ticket") == 3);
  for (const auto& code : {"already_recorded", "duplicate", "stream_taken"}) {
    Run conflict; conflict.site.posts = {{409, Object().str("code", code).text(), 0}};
    conflict.start(); conflict.file(); conflict.end(); conflict.clock.pass(100000); conflict.sent();
    conflict.file("next.slp"); conflict.end(); conflict.sent(2);
  }
  Run denied; denied.site.tickets = {{403,"{}",0}};
  denied.start(); denied.file(); denied.end(); denied.sent(0); denied.file("next.slp"); denied.end(); denied.sent();
  Run host; host.site.tickets = {{200,R"({"url":"https://evil.invalid","record":"/record/abcdef","ticket":"fixture-ticket"})",0}};
  host.start(); host.file(); host.end(); host.sent(0);
}
const HttpReply noLocal{200, R"({"url":"wss://rooms-staging.yougame.co","record":"/record/abcdef","ticket":"fixture-ticket","local":false})", 0};
void replayRooms() {
  Site site; Clock clock;
  Rooms rooms(clock, site, [](const std::string&) {});
  auto open = [&](const std::string& extra) {
    const auto ticket = b64(R"({"p":"fixture","g":"game","m":"default","q":"casual","k":2,"exp":2000000000)" + extra + "}") + ".fixture";
    rooms.remember(value(Object().str("url", "wss://rooms-staging.yougame.co").str("ticket", ticket).text()));
    rooms.request("netOpen", value(Object().str("ticket", ticket).text()), [](Answer a) { assert(a.ok); });
    clock.pass(1);
  };
  open(""); // queue
  assert(rooms.recordRoom().code.empty());
  open(R"(,"c":"abcdef")");
  assert(rooms.recordRoom().code == "abcdef" && !rooms.recordRoom().over);
  rooms.request("netClose", value(R"({"conn":2})"), [](Answer a) { assert(a.ok); });
  clock.pass(900000);
  assert(rooms.recordRoom().code == "abcdef" && rooms.recordRoom().over);
  clock.pass(1); assert(rooms.recordRoom().code.empty());
  open(R"(,"c":"ghijkl")");
  assert(rooms.recordRoom().code == "ghijkl" && !rooms.recordRoom().over);
  rooms.end(); assert(rooms.recordRoom().code.empty());
}
void localAndSession() {
  Run r; r.site.tickets = {noLocal}; r.start(); r.file(); r.end(); r.sent();
  assert(!fs::exists(r.site.dir / "Replays" / "match.slp") && r.site.removes == 1);
  Run absent; absent.start(); absent.file(); absent.end(); absent.sent();
  assert(absent.site.removes == 0 && fs::exists(absent.site.dir / "Replays" / "match.slp"));
  Run renewed; renewed.site.tickets = {noLocal}; renewed.site.posts = {{401, "{}"}};
  renewed.start(); renewed.file(); renewed.end(); renewed.sent(2);
  assert(renewed.site.removes == 0); // the replacement ticket omitted local
  Run kept; kept.site.tickets = {noLocal}; kept.site.posts = {{200,R"({"ok":true,"kept":false})",0}};
  kept.start(); kept.file(); kept.end(); assert(kept.site.removes == 0);
  Run quiet; quiet.site.tickets = {noLocal}; quiet.start(); quiet.file(); quiet.room = {"ghijkl", false}; quiet.clock.pass(60000); quiet.sent(); assert(quiet.site.removes == 0);
  // The room closing is not the game saying its match is over: sent, never removed.
  Run closed; closed.site.tickets = {noLocal}; closed.start(); closed.file(); closed.room.over = true; closed.clock.pass(4000); closed.sent(); assert(closed.site.removes == 0);
  Run conflict; conflict.site.tickets = {noLocal}; conflict.site.posts = {{409,"{}",0}};
  conflict.start(); conflict.file(); conflict.end(); assert(conflict.site.removes == 0);
  Run changed; changed.site.tickets = {noLocal}; changed.start(); changed.file(); changed.site.delay = true; changed.end();
  changed.site.flush(); // ticket -> pending POST
  changed.site.write("match.slp", "still writing", true); changed.site.flush();
  assert(fs::exists(changed.site.dir / "Replays" / "match.slp"));
  Run alone; alone.room = {}; alone.start(); alone.file(); alone.clock.pass(100000); alone.sent(0);
  assert(alone.site.logs.empty()); alone.room = {"abcdef",false}; alone.clock.pass(100000); alone.sent(0);
  alone.file("next.slp"); alone.end(); alone.sent();
  Run out; out.replays.session("toy", ""); out.file(); out.end(); assert(out.site.asked.empty() && out.site.scans == 0);
  Run stop; stop.start(); stop.file(); stop.replays.stop(); stop.clock.pass(100000); stop.sent(0);
  Run late; late.site.delay = true; late.start(); late.replays.stop(); late.site.flush(); assert(late.site.scans == 0);
  Run pending; pending.start(); pending.file(); pending.site.delay = true; pending.end();
  pending.replays.stop(); pending.site.flush(); pending.sent(0);
  Run fallback; fallback.site.declaration = "{}";
  fallback.site.config = R"({"replays":{"folder":"Replays","format":"slp"}})";
  fallback.start(); fallback.file(); fallback.end(); fallback.sent();
  Run cleared; cleared.site.declaration = R"({"native_replays":null})"; cleared.site.config = fallback.site.config;
  cleared.start(); cleared.file(); cleared.end(); cleared.sent(0);
  // Real Host integration: load the game's sign-in, get/refresh the same bearer as match tickets;
  // app Play runs never even scan/request metadata, and sign-out cancels the follower.
  for (auto name : {"YOUGAME_GAME", "YOUGAME_STDIO", "ORCA_BO_MODE", "OMC_OUT", "OMC_REPLAY", "OMC_RECORD", "YG_INPUT", "ORCA_TEST_COMMANDS"}) {
    Clock clock; Site site; orca(site); site.variables[name] = "1";
    Host app(clock, site, true, [](const std::string&) {}, site.recordsData);
    app.line(R"(yg {"id":1,"type":"hello","game":"toy"})");
    app.line(on); app.line(off); app.line(savedLine(localName)); clock.pass(6000);
    assert(!site.scans && site.asked.empty());
  }
  Clock clock; Site site; orca(site);
  Host host(clock, site, true, [](const std::string&) {}, site.recordsData);
  host.line(R"(yg {"id":1,"type":"hello","game":"toy"})"); assert(site.requests("/oauth/game-client?") == 1);
  host.heard(R"(yg {"result":{"netBroker":{"own":1}}})"); const int scans = site.scans; clock.pass(10000); assert(site.scans == scans);
  Clock integratedClock; Site integratedSite; orca(integratedSite);
  std::string player;
  Host integrated(integratedClock, integratedSite, true, [&](const std::string& line) { readSeat(line, player); }, integratedSite.recordsData);
  signIn(integrated);
  const auto token = b64(R"({"p":"fixture","g":"game","m":"default","q":"casual","k":2,"exp":2000000000,"c":"abcdef"})") + ".fixture";
  integratedSite.tickets.push_back({200, Object().str("url", "wss://rooms-staging.yougame.co").str("ticket", token).text()});
  integrated.line(R"(yg {"id":5,"type":"mpTicket"})");
  integrated.line("yg " + Object().num("id", 2).str("type", "netOpen").str("ticket", token).text());
  integratedClock.pass(2000); assert(player.size() == 32);
  integrated.line(on); integrated.line(off);
  writeOmr(integratedSite, roomName, omr, resultBytes(player));
  integrated.line(resultLine(resultBytes(player)));
  integrated.line(savedLine(roomName));
  integratedSite.tickets.push_back(noLocal);
  integrated.line(R"(yg {"match":0})"); integrated.line(R"(yg {"id":3,"type":"netClose","conn":1})"); integratedClock.pass(4000);
  assert(!fs::exists(integratedSite.dir / "Online/Records" / roomName));
  assert(integratedSite.requests("/api/replays/standalone?") == 0);
  assert(integratedSite.requests("/record/") == 1 && integratedSite.requests("/oauth/token") == 1);
  for (const auto& request : integratedSite.asked) if (request.url.find("/api/multiplayer/ticket") != std::string::npos)
    assert(request.bearer == "fixture-access");
  integrated.line(R"(yg {"id":4,"type":"signOut"})");
  const int stoppedScans = integratedSite.scans; integratedClock.pass(10000); assert(integratedSite.scans == stoppedScans);
}
}
// Matches outside our rooms: the file waits for its match's receipt and goes to /api/replays/standalone with it.
void receipts() {
  const std::string a(64, 'a'), b(64, 'b');
  const auto stands = [](Run& r) { return r.site.requests("/api/replays/standalone?"); };
  const auto last = [](Run& r) {
    for (auto it = r.site.asked.rbegin(); it != r.site.asked.rend(); ++it)
      if (it->url.find("/api/replays/standalone?") != std::string::npos) return *it;
    assert(false); return HttpRequest{};
  };
  // Played, then the receipt: claimed, sent 3 s after the last write, never through a room ticket, never removed.
  Run live; live.room = {}; live.replays.build("build_1"); live.start(); live.file(); live.replays.receipt(a, live.clock.at); live.clock.pass(6000);
  assert(stands(live) == 1 && live.site.requests("/api/multiplayer/ticket") == 0 && live.site.removes == 0);
  const auto sent = last(live);
  assert(sent.url == "https://staging.yougame.co/api/replays/standalone?slug=toy&receipt=" + a + "&build=build_1");
  assert(sent.bearer == "fixture-access" && sent.type == "application/octet-stream" && sent.body == "replay-bytes");
  bool named = false; for (const auto& [k, v] : sent.headers) named |= k == "x-yougame-replay-name" && v == "match.slp";
  assert(named && fs::exists(live.site.dir / "Replays" / "match.slp"));
  live.replays.receipt(b, live.clock.at); live.clock.pass(10000); assert(stands(live) == 1); // one receipt, one file
  // No receipt: nothing goes anywhere.
  Run waiting; waiting.room = {}; waiting.start(); waiting.file(); waiting.replays.matchOver(); waiting.clock.pass(100000);
  assert(waiting.site.asked.size() == 1);
  // An older file (an offline match well before) is not this match's.
  waiting.replays.receipt(a, waiting.clock.at); waiting.clock.pass(10000); assert(stands(waiting) == 0);
  // A game that writes its replay once the match is over: the first file within 30 s of the receipt.
  Run late; late.room = {}; late.start(); late.clock.pass(2000); late.replays.receipt(a, late.clock.at); late.clock.pass(10000);
  late.file("after.slp"); late.clock.pass(4000); assert(stands(late) == 1);
  Run tooLate; tooLate.room = {}; tooLate.start(); tooLate.clock.pass(2000); tooLate.replays.receipt(a, tooLate.clock.at); tooLate.clock.pass(40000);
  tooLate.file("after.slp"); tooLate.clock.pass(100000); assert(stands(tooLate) == 0);
  // Two files in reach: the newest.
  Run two; two.room = {}; two.start(); two.file("old.slp"); two.clock.pass(20000); two.file("new.slp");
  two.replays.receipt(a, two.clock.at); two.clock.pass(10000); assert(stands(two) == 1);
  for (const auto& [k, v] : last(two).headers) if (k == "x-yougame-replay-name") assert(v == "new.slp");
  // A rematch's file that appears after the match ended is never the ended match's while that match's file is there.
  Run rematch; rematch.room = {}; rematch.start(); rematch.file("first.slp"); rematch.replays.receipt(a, rematch.clock.at - 1000);
  rematch.site.write("second.slp"); rematch.clock.pass(6000); assert(stands(rematch) == 1);
  for (const auto& [k, v] : last(rematch).headers) if (k == "x-yougame-replay-name") assert(v == "first.slp");
  // Larger than the site takes (8 MiB less 64 KiB), though a room's stream would hold it.
  Run big; big.room = {}; big.start(); big.file(); big.site.write("match.slp", std::string(8 * 1024 * 1024 - 60 * 1024, 'x'));
  big.replays.receipt(a, big.clock.at); big.clock.pass(6000); assert(stands(big) == 0);
  // Not a final result yet: the file waits for the next receipt.
  Run early; early.room = {}; early.site.stands = {{404, R"({"code":"no_receipt"})", 0}};
  early.start(); early.file(); early.replays.receipt(a, early.clock.at); early.clock.pass(6000); assert(stands(early) == 1);
  early.site.write("match.slp", "-final", true);
  early.replays.receipt(b, early.clock.at); early.clock.pass(6000);
  assert(stands(early) == 2 && last(early).url.find(b) != std::string::npos && last(early).body == "replay-bytes-final");
  // Refused for good (not a player, replays off): never again.
  Run refused; refused.room = {}; refused.site.stands = {{403, R"({"code":"not_a_player"})", 0}};
  refused.start(); refused.file(); refused.replays.receipt(a, refused.clock.at); refused.clock.pass(6000); refused.replays.receipt(b, refused.clock.at); refused.clock.pass(6000);
  assert(stands(refused) == 1);
  // A stale bearer is refreshed once; busy answers are retried.
  Run fresh; fresh.room = {}; fresh.site.stands = {{401, "{}", 0}, {503, "{}", 0}};
  fresh.start(); fresh.file(); fresh.replays.receipt(a, fresh.clock.at); fresh.clock.pass(10000); assert(stands(fresh) == 3);
  // Only a receipt id.
  Run bad; bad.room = {}; bad.start(); bad.file(); bad.replays.receipt("xyz", bad.clock.at); bad.replays.receipt(std::string(64, 'G'), bad.clock.at); bad.clock.pass(10000);
  assert(stands(bad) == 0);
  // A room's finished ticket names the build that wrote the file.
  Run room; room.replays.build("build_1"); room.start(); room.file(); room.end(); room.sent();
  for (const auto& r : room.site.asked) if (r.url.find("/api/multiplayer/ticket") != std::string::npos)
    assert(r.body.find(R"("record_build":"build_1")") != std::string::npos);
  // Real Host: a receipt YouGame logged sends the file played under it.
  Clock clock; Site site; orca(site);
  std::string player;
  Host host(clock, site, true, [&](const std::string& line) { readSeat(line, player); }, site.recordsData);
  signIn(host); clock.pass(4000); assert(player.size() == 32);
  const auto receipt = resultBytes(player);
  const auto send = resultLine(receipt);
  writeOmr(site, "20261213-010102-local.omr", omr, receipt); // unannounced neighbour
  writeOmr(site, localName, omr, receipt);
  host.line(send); host.line(savedLine(localName)); clock.pass(6000); // no matching start and end
  assert(site.requests("/api/results/receipts") == 1 && site.requests("/api/replays/standalone?") == 0);
  host.line(on); host.line(off); host.line(savedLine(localName)); host.line(send);
  clock.pass(6000);
  assert(site.requests("/api/results/receipts") == 2);
  assert(site.requests("/api/replays/standalone?slug=toy&receipt=" + sha256Hex(resultBody(player))) == 1);
  assert(site.asked.back().body == omr && site.asked.back().headers[0].second == localName);
  host.line(off); host.line(savedLine(localName)); host.line(send); clock.pass(120000);
  host.line(on); host.line(off); host.line(savedLine("20261213-010102-local.omr")); host.line(send);
  clock.pass(6000); // same signed match, different filename
  assert(site.requests("/api/replays/standalone?") == 1);
}
namespace {
const auto key = sha256Hex("https://staging.yougame.co/toy");
std::string journal(Site& s) { return s.replayJournal(key).text; }
std::vector<json::Value> pending(Site& s) {
  const auto text = journal(s);
  if (text.empty()) return {};
  const auto v = value(text);
  assert(v.integer("version", 1, 2) && v.get("entries"));
  std::vector<json::Value> out;
  for (const auto& row : v.get("entries")->array) if (row.str("state") != "done") out.push_back(row);
  return out;
}
const std::string testBuild = R"({"build_id":"test-1","test_build":true})";
const std::string origin = "https://staging.yougame.co";
const std::string sep(1, '\0');
const std::string testScope = sha256Hex(origin + sep + "toy" + sep + "test-1" + sep + "fixture" + sep + "toy@0");

bool verifies(const std::string& player, const std::string& proof, const std::string& message) {
  assert(player.size() == 32 && proof.size() == 128);
  const auto sig = asBytes(proof);
  return crypto_ed25519_check(reinterpret_cast<const uint8_t*>(sig.data()),
                              reinterpret_cast<const uint8_t*>(player.data()),
                              reinterpret_cast<const uint8_t*>(message.data()), message.size()) == 0;
}

// Distinct mock seeds make a key mix-up visible across scopes and launches.
struct TestSite : Site {
  int serial = 0;
  std::string random(size_t n) override { return std::string(n, char('x' + serial++)); }
};

void testGuestKeys() {
  TestSite site;
  Clock clock;
  PlayerKeys keys(clock, site, origin), later(clock, site, origin);
  const auto request = value(Object().str("profile", "toy@0").str("session", std::string(64, '1')).text());
  const auto seat = [&](PlayerKeys& owner, const std::string& account, const std::string& scope) {
    Answer answer;
    owner.seat("toy", request, account, [](auto, auto) { assert(false); },
               [&](Answer a) { answer = a; }, 0, scope);
    assert(answer.ok);
    const auto out = value(answer.result);
    assert(!out.get("voucher") && out.flag("testReplaySeat").value_or(false) == !scope.empty());
    return asBytes(*out.str("player"));
  };
  const auto guest = seat(keys, "", testScope);
  assert(guest == seat(later, "", testScope) && guest != seat(keys, "", std::string(64, 'b')));
  assert(guest != seat(keys, "", "") && guest != seat(keys, "fixture", ""));
  std::string proof;
  // Same deterministic input as #5484's testBuildReplay, including its mock platform's random bytes.
  const auto id = sha256Hex(tag(1, "match") + tag(2, "result"));
  const auto digest = sha256Hex("replay-bytes");
  later.testReplay(testScope, id, digest, "test.slp", [&](std::string s) { proof = s; });
  const auto message = "yougame test replay1" + sep + testScope + sep + id + sep + digest + sep + "test.slp";
  assert(verifies(guest, proof, message));
  // Independent CryptoKit signature for the same fixture. Verify the message, since
  // Ed25519 implementations may randomize their signing nonce.
  assert(verifies(guest, "eef654bd97fbe9009389f9857544da18d0f13e26399c40d81170221c1ea5a268"
                         "270b303877723a7b499f82ad9456982f8c277c145617288edbb975f75c80df0b", message));
  const auto before = site.serial;
  later.testReplay(std::string(64, 'c'), id, digest, "test.slp", [&](std::string s) { proof = s; });
  assert(proof.empty() && site.serial == before); // no replacement key on retry
}

void testBuildReplay() {
  TestSite site; orca(site); site.buildReply = testBuild;
  site.secrets[origin + "/toy"] = R"({"refresh":"fixture-refresh","client":"fixture-client"})";
  std::string player, receipt;
  {
    Clock clock;
    Host host(clock, site, true, [&](const std::string& line) {
      const auto v = value(line.substr(3));
      const auto* seat = v.get("result");
      if (v.integer("re", 14, 14)) {
        assert(seat && !seat->get("testReplaySeat") && !seat->get("accountSeat") && !seat->get("voucher"));
        assert(asBytes(*seat->str("player")) != player);
      }
      if (!v.integer("re", 11, 11)) return;
      assert(seat && seat->flag("testReplaySeat") == true && !seat->get("accountSeat") && !seat->get("voucher"));
      player = asBytes(*seat->str("player"));
      // A test result delegates the session with the scoped guest, never the account key.
      std::string delegation = "omc deleg1toy@0" + asBytes(std::string(64, 'a')) + '\0';
      const auto until = *seat->integer("notAfter", 1, INT64_MAX);
      for (int i = 7; i >= 0; --i) delegation += char(until >> (8 * i));
      assert(verifies(player, *seat->str("delegation"), delegation));
    }, site.recordsData);
    signIn(host, "toy@0"); clock.pass(2000);
    assert(player.size() == 32 && site.requests("/api/multiplayer/code"));
    assert(site.secrets.count(origin + "/test-replay/" + testScope));
    assert(!site.secrets.count(origin + "/player/toy/toy@0/fixture"));
    receipt = resultBody(player);
    host.line(on); host.line(off); host.line(resultLine(receipt));
    // Another seat is prepared before the first file closes.
    host.line("yg " + Object().num("id", 12).str("type", "playerSeat").str("profile", "next")
              .str("session", std::string(64, 'b')).text());
    host.line("yg " + Object().num("id", 14).str("type", "playerSeat").flag("guest", true)
              .str("profile", "toy@0").str("session", std::string(64, 'c')).text());
    writeOmr(site, localName, omr, receipt);
    host.line(savedLine(localName)); host.end();
    const auto rows = pending(site);
    assert(rows.size() == 1 && rows[0].str("testScope") == testScope && rows[0].str("build") == "test-1");
    assert(!site.requests("/api/replays/standalone?") && site.requests("/api/results/receipts") == 1);
  }
  site.buildReply = R"({"build_id":"test-2","test_build":true})";
  site.declarations.push_back({503, ""}); // resolve the new build before the retry scan
  Clock clock;
  Host retry(clock, site, true, [](const std::string&) {}, site.recordsData);
  signIn(retry, "toy@0"); clock.pass(10000);
  assert(!site.requests("/api/results/voucher") && site.requests("/api/replays/standalone?") == 1);
  assert(pending(site).empty());
  for (const auto& r : site.asked) {
    if (r.url.find("/api/results/receipts") != std::string::npos)
      assert(r.body == receipt && r.bearer.empty() && r.headers.empty());
    if (r.url.find("/api/replays/standalone?") == std::string::npos) continue;
    assert(r.url == origin + "/api/replays/standalone?slug=toy&receipt=" + sha256Hex(receipt) + "&build=test-1");
    assert(!r.bearer.empty() && r.body == omr);
    std::string proof, name;
    for (const auto& h : r.headers) {
      if (h.first == "x-yougame-test-replay") proof = h.second;
      if (h.first == "x-yougame-replay-name") name = h.second;
    }
    assert(name == localName);
    const auto message = "yougame test replay1" + sep + testScope + sep + sha256Hex(receipt) + sep + sha256Hex(r.body) + sep + name;
    assert(verifies(player, proof, message) && !verifies(player, proof, message + "x"));
  }
  retry.end();
}

void excludedTestBuilds() {
  for (const auto& mode : {"YOUGAME_STDIO", "YOUGAME_GAME", "ORCA_BO_MODE", "YG_INPUT", "listing", "signed-out"}) {
    Clock clock; Site site; orca(site); site.buildReply = testBuild;
    if (std::string(mode) == "listing") site.buildReply = R"({"build_id":"test-1","test_build":true,"by":"listing"})";
    else if (std::string(mode) == "signed-out") site.secrets.clear();
    else site.variables[mode] = "1";
    std::string player;
    Host host(clock, site, true, [&](const std::string& line) {
      const auto v = value(line.substr(3));
      if (auto* seat = v.get("result"); seat && seat->str("player")) {
        assert(!seat->get("testReplaySeat") && !seat->get("accountSeat") && !seat->get("voucher"));
        player = asBytes(*seat->str("player"));
      }
    }, site.recordsData);
    signIn(host); clock.pass(2000); assert(player.size() == 32);
    host.line(on); host.line(off);
    writeOmr(site, localName, omr, resultBody(player));
    host.line(resultLine(resultBody(player))); host.line(savedLine(localName));
    clock.pass(10000); host.end();
    assert(!site.requests("/api/results/voucher") && !site.requests("/api/replays/standalone?"));
    assert(!site.requests("/record/") && pending(site).empty());
  }
}

void replaceRow(Site& site, const json::Value& row, int version = 2) {
  const auto rows = "[" + dump(row) + "]";
  assert(site.replayJournal(key).replace(Object().num("version", version).raw("entries", rows)
                                         .str("checksum", sha256Hex(rows)).text()));
}
void expireBackoff(Site& site) {
  auto row = pending(site).front();
  assert(row.integer("nextTry", 1, 9007199254740991LL));
  for (auto& field : row.object) if (field.first == "nextTry") field.second.number = 0;
  replaceRow(site, row);
}
struct Launch {
  Clock clock;
  Replays replays;
  explicit Launch(Site& site, std::string account = "u-fixture") :
    replays(clock, site, "https://staging.yougame.co",
      [](bool, std::function<void(std::string)> done) { done("new-access"); }, [] { return RecordRoom{}; }) {
    replays.build("new-build");
    replays.session("toy", account, site.recordsData);
    clock.pass(10000);
  }
};
void testUploadFailures() {
  const std::string path = "/api/replays/standalone?";
  const auto upload = [](Run& r) {
    r.room = {};
    r.start(); r.file(); r.replays.receipt(std::string(64, 'a'), r.clock.at);
    r.clock.pass(6000); r.replays.shutdown();
  };
  Run plain;
  plain.site.variables["YOUGAME_TEST_FAIL_REPLAY_UPLOADS"] = "2";
  upload(plain);
  assert(plain.site.requests(path) == 1 && pending(plain.site).empty());

  Run room;
  room.site.variables = plain.site.variables;
  room.site.variables["YOUGAME_TEST_LABEL"] = "replay-retry";
  room.start(); room.file(); room.end(); room.sent();
  assert(room.site.requests("/api/multiplayer/ticket") == 1);

  Run r;
  r.site.variables = room.site.variables;
  upload(r);
  assert(!r.site.requests(path) && pending(r.site).size() == 1);
  { Launch retry(r.site); } // New watcher, same process and failure count.
  assert(!r.site.requests(path) && pending(r.site).size() == 1);
  assert(pending(r.site).front().integer("attempts", 2, 2));
  expireBackoff(r.site);
  { Launch retry(r.site); }
  assert(r.site.requests(path) == 1 && pending(r.site).empty());
  { Launch again(r.site); }
  assert(r.site.requests(path) == 1);
  assert(std::count(r.site.logs.begin(), r.site.logs.end(),
                    "replays: test switch failing the first 2 standalone uploads") == 1);
}
void fail(Run& r) {
  r.site.posts = {{0, "", 0}};
  r.replays.build("old-build");
  r.start(); r.file(); r.end(); r.sent();
  r.replays.shutdown();
  r.site.old.insert("match.slp");
  assert(pending(r.site).size() == 1);
}
void localOnRetry() {
  // The first ticket omitted local. The retry's own ticket opts out of a local copy.
  Run r; fail(r); r.site.tickets = {noLocal};
  { Launch retry(r.site); r.sent(2); }
  assert(pending(r.site).empty() && r.site.removes == 1 && !fs::exists(r.site.dir / "Replays" / "match.slp"));

  // Conversely, never carry local:false forward from a failed request.
  Run absent; absent.site.tickets = {noLocal}; fail(absent);
  { Launch retry(absent.site); absent.sent(2); }
  assert(absent.site.removes == 0 && fs::exists(absent.site.dir / "Replays" / "match.slp"));
  for (const auto* body : {R"({"ok":true,"kept":false})", R"({"ok":true})", R"({"duplicate":true,"kept":true})"}) {
    Run kept; fail(kept); kept.site.tickets = {noLocal}; kept.site.posts = {{200, body}};
    Launch retry(kept.site); kept.sent(2);
    assert(kept.site.removes == 0 && fs::exists(kept.site.dir / "Replays" / "match.slp"));
  }

  // Room closure alone did not declare the match over, even across launches.
  Run closed; closed.site.posts = {{500, ""}}; closed.start(); closed.file();
  closed.room.over = true; closed.clock.pass(4000); closed.sent(); closed.replays.shutdown();
  closed.site.tickets = {noLocal};
  { Launch retry(closed.site); closed.sent(2); }
  assert(closed.site.removes == 0 && fs::exists(closed.site.dir / "Replays" / "match.slp"));

  // The bytes can change while the POST is in flight, even with identical metadata.
  Run changed; fail(changed); changed.site.tickets = {noLocal}; changed.site.delay = true;
  Launch retry(changed.site);
  changed.site.flush(); changed.site.flush(); changed.sent(2);
  const auto path = changed.site.dir / "Replays" / "match.slp";
  const auto modified = fs::last_write_time(path);
  changed.site.write("match.slp", "replay-bytez");
  fs::last_write_time(path, modified);
  changed.site.flush();
  assert(pending(changed.site).empty() && changed.site.removes == 0 && fs::exists(path));
}
void recovery() {
  Run r; fail(r);
  auto text = journal(r.site);
  for (const auto* forbidden : {"fixture-ticket", "fixture-access", "replay-bytes", "https:", "Bearer", "?ticket", "match.slp", "Replays", "u-fixture"})
    assert(text.find(forbidden) == std::string::npos);
  assert(text.find(r.site.dir.u8string()) == std::string::npos);
  const auto entry = pending(r.site).front();
  assert(entry.str("sha256") == "d9670d435b6ddc50db172aaffadf8612a4632e7880bd55787c6938b01d1fce59");
  assert(entry.integer("size", 12, 12) && entry.str("nameHash") == sha256Hex("match.slp") && !entry.str("id")->empty());
  assert(entry.str("state") == "pending" && entry.str("accountHash") == sha256Hex("u-fixture") && entry.str("room") == "abcdef");
  assert(entry.integer("attempts", 1, 1) && entry.integer("began", 1, 9007199254740991LL));
  const int reads = r.site.reads;
  { Launch other(r.site, "u-other"); r.sent(); assert(r.site.reads == reads && journal(r.site) == text); }
  const auto declaration = r.site.declaration;
  r.site.declaration = R"({"native_replays":null})";
  { Launch disabled(r.site); r.sent(); assert(journal(r.site) == text && r.site.reads == reads); }
  r.site.declaration = declaration;
  { Launch retry(r.site); r.sent(2); }
  assert(r.site.asked.back().body == "replay-bytes" && pending(r.site).empty());
  const auto& ticket = r.site.asked[r.site.asked.size() - 2];
  assert(ticket.bearer == "new-access" && value(ticket.body).str("record_build") == "old-build");
  { Launch again(r.site); r.sent(2); }

  Run stop; stop.start(); stop.file(); stop.site.delay = true; stop.end();
  stop.site.flush(); stop.sent(); // the POST is in flight
  const auto cancel = stop.site.asked.back().cancelled;
  assert(cancel && !*cancel && pending(stop.site).size() == 1);
  stop.replays.shutdown(); stop.site.delay = false; stop.site.flush();
  assert(*cancel && pending(stop.site).size() == 1);
  { Launch tooSoon(stop.site); stop.sent(); }
  expireBackoff(stop.site);
  { Launch retry(stop.site); stop.sent(2); assert(pending(stop.site).empty()); }

  Run final; final.start(); final.site.write("match.slp");
  final.replays.matchOver(); final.replays.shutdown(); final.sent(0);
  assert(final.site.requests("/api/multiplayer/ticket") == 0 && pending(final.site).size() == 1);
  { Launch retry(final.site); final.sent(); }

  Run change; change.start(); change.file(); change.site.delay = true; change.end();
  change.site.flush(); change.sent();
  auto aborted = change.site.asked.back().cancelled;
  change.site.delay = false; change.replays.session("toy", "u-other"); change.site.flush();
  change.end(); change.sent(); assert(*aborted && pending(change.site).size() == 1);
  expireBackoff(change.site);
  change.replays.session("toy", "u-fixture"); change.sent(2);
  assert(pending(change.site).empty());

  Run guest; guest.replays.session("toy", ""); guest.file(); guest.start(); guest.end(); guest.sent(0);
  assert(journal(guest.site).empty());
  Run signedGuest; signedGuest.start(); signedGuest.replays.guest(true); signedGuest.file();
  signedGuest.site.posts = {{500,"",0}}; signedGuest.end(); signedGuest.sent();
  assert(journal(signedGuest.site).empty());

  Run receipt; receipt.room = {}; receipt.site.stands = {{500, "", 0}};
  receipt.start(); receipt.file(); receipt.replays.receipt(std::string(64, 'b'), receipt.clock.at);
  receipt.clock.pass(6000); receipt.replays.shutdown();
  assert(pending(receipt.site).front().str("receipt") == std::string(64, 'b'));
  receipt.site.stands = {{200, R"({"ok":true,"local":false,"kept":true})"}};
  { Launch retry(receipt.site); }
  assert(receipt.site.requests("/api/replays/standalone?slug=toy&receipt=" + std::string(64, 'b')) == 2);
  assert(pending(receipt.site).empty() && receipt.site.requests("/api/multiplayer/ticket") == 0);
  assert(receipt.site.removes == 0 && fs::exists(receipt.site.dir / "Replays" / "match.slp"));
}
void legacyJournal() {
  Run r; fail(r);
  auto row = pending(r.site).front();
  for (auto& field : row.object) {
    if (field.first == "rootHash") field.second.string = sha256Hex(r.site.dir.u8string());
    if (field.first == "nameHash") { field.first = "name"; field.second.string = "match.slp"; }
    if (field.first == "id") { field.first = "folder"; field.second.string = "Replays"; }
    if (field.first == "accountHash") { field.first = "account"; field.second.string = "u-fixture"; }
  }
  replaceRow(r.site, row, 1);
  { Launch other(r.site, "u-other"); r.sent(); }
  { Launch retry(r.site); r.sent(2); }
  assert(pending(r.site).empty() && journal(r.site).find("match.slp") == std::string::npos);
}
void stale() {
  for (const std::string replacement : {"", "other", "replay-bytez"}) {
    Run r; fail(r);
    const auto path = r.site.dir / "Replays" / "match.slp";
    if (replacement.empty()) fs::remove(path);
    else r.site.write("match.slp", replacement);
    Launch retry(r.site); r.sent();
    assert(pending(r.site).empty() && fs::exists(path) == !replacement.empty());
  }
  for (const auto* bad : {"{", "garbage", R"({"version":1,"entries":false})", R"({"version":3,"entries":[]})"}) {
    Run r; fail(r);
    assert(r.site.replayJournal(key).replace(bad));
    Launch retry(r.site); r.sent();
    assert(journal(r.site) == bad);
  }
  Run corrupt; fail(corrupt);
  auto text = journal(corrupt.site);
  text[text.find("abcdef")] = 'x'; // still JSON, wrong checksum
  assert(corrupt.site.replayJournal(key).replace(text));
  { Launch retry(corrupt.site); corrupt.sent(); }
  Run newer; newer.start(); newer.file();
  assert(newer.site.replayJournal(key).replace(R"({"version":3})"));
  newer.end(); newer.sent(0); assert(journal(newer.site) == R"({"version":3})");
}
void responses() {
  for (const auto& reply : std::vector<HttpReply>{{200, R"({"ok":true,"duplicate":true})"}, {409, R"({"code":"duplicate"})"},
       {409, R"({"code":"stream_taken"})"}, {400, R"({"code":"bad_file"})"}, {413, "{}"}, {403, R"({"code":"not_finished"})"}}) {
    Run r; fail(r); r.site.posts = {reply};
    { Launch retry(r.site); r.sent(2); assert(pending(r.site).empty()); }
    { Launch again(r.site); r.sent(2); }
  }
  Run disabled; fail(disabled); disabled.site.tickets = {{403, R"({"code":"record_off"})"}};
  { Launch retry(disabled.site); disabled.sent(); assert(pending(disabled.site).empty()); }
  Run late; fail(late); late.site.tickets = {{403, R"({"code":"not_seated"})"}};
  { Launch retry(late.site); late.sent(); assert(pending(late.site).size() == 1); }
  { Launch again(late.site); assert(late.site.requests("/api/multiplayer/ticket") == 2); }
  Run auth; auth.site.tickets = {{401, "{}"}, {401, "{}"}};
  auth.start(); auth.file(); auth.end(); auth.sent(0); auth.replays.shutdown();
  assert(pending(auth.site).size() == 1);
  { Launch retry(auth.site); auth.sent(); assert(pending(auth.site).empty()); }
  Run expired; expired.site.posts = {{401,"{}"}}; expired.start(); expired.file(); expired.end(); expired.sent(2);
  assert(expired.site.requests("/api/multiplayer/ticket") == 2 && pending(expired.site).empty());
  for (int status : {429, 503, 502, 500, 409}) {
    Run r; r.site.posts.assign(3, {status, R"({"code":"recorder_busy"})"});
    r.start(); r.file(); r.end(); r.clock.pass(10000); r.replays.shutdown();
    assert(pending(r.site).size() == 1);
    r.site.posts.clear(); Launch retry(r.site); assert(pending(r.site).empty());
  }
}
void failRecord(Run& r) {
  orca(r.site);
  r.site.posts = {{500, ""}};
  r.start();
  const std::string player(32, 'p');
  r.replays.seat(player); r.replays.matchStarted(); r.replays.matchOver();
  writeOmr(r.site, roomName, omr, resultBytes(player));
  r.replays.saved(roomName, sha256Hex(omr)); r.replays.result(resultBytes(player));
  r.clock.pass(4000); r.sent(); r.replays.shutdown();
  assert(pending(r.site).size() == 1);
}
void onlyOurRecord() {
  const std::string player(32, 'p'), guest(32, 'g');
  for (auto what : {"guest", "other-seat", "bad-sidecar", "missing", "no-end", "no-close", "partial",
                    "changed", "wrong-room", "late", "signed-out", "no-listing", "wrong-listing", "unsafe"}) {
    const std::string why = what;
    Run r; orca(r.site);
    if (why == "no-listing") r.site.declaration = R"({"native_replays":null})";
    if (why == "wrong-listing") r.site.declaration = R"({"native_replays":{"folder":"Online/Records","match":"*","format":"omr"}})";
    r.start();
    if (why != "guest") r.replays.seat(player);
    r.replays.matchStarted();
    if (why != "no-end") r.replays.matchOver();
    if (why == "late") r.clock.pass(31000);
    if (why == "signed-out") r.replays.stop();
    auto name = why == "wrong-room" ? "20261213-010203-ghijkl.omr" : roomName;
    auto bytes = why == "partial" ? omr.substr(0, 18) : omr;
    const auto receipt = resultBytes(why == "other-seat" ? guest : player);
    writeOmr(r.site, name, why == "changed" ? bytes + "x" : bytes,
             why == "bad-sidecar" ? "unrelated" : why == "missing" ? "" : receipt);
    if (why == "unsafe") fs::create_hard_link(r.site.dir / "Online/Records" / name, r.site.dir / "copy");
    r.replays.result(receipt);
    if (why != "no-close") r.replays.saved(name, sha256Hex(bytes));
    r.room.over = true;
    r.clock.pass(65000); r.replays.shutdown();
    r.sent(0); assert(pending(r.site).empty() && !r.site.requests("/api/replays/standalone?"));
  }
  // A test guest in a room uses only the normal room ticket, even without a proof signer.
  Run room; orca(room.site); room.start();
  room.replays.build("test-1"); room.replays.seat(player, testScope);
  room.replays.matchStarted(); room.replays.matchOver();
  writeOmr(room.site, roomName, omr, resultBody(player));
  room.replays.result(resultBody(player)); room.replays.saved(roomName, sha256Hex(omr));
  room.clock.pass(4000); room.sent();
  assert(room.site.requests("/api/multiplayer/ticket") == 1 && !room.site.requests("/api/replays/standalone?"));
  for (const auto& request : room.site.asked)
    for (const auto& h : request.headers) assert(h.first != "x-yougame-test-replay");
  // The replay-only scope cannot bypass the direct match's seat, sidecar or seal checks.
  for (const std::string why : {"other-seat", "bad-sidecar", "changed", "partial"}) {
    Run direct; orca(direct.site); direct.start();
    direct.replays.build("test-1"); direct.replays.seat(player, testScope);
    direct.replays.matchStarted(); direct.replays.matchOver();
    const auto receipt = resultBody(why == "other-seat" ? guest : player);
    const auto bytes = why == "partial" ? omr.substr(0, 18) : omr;
    writeOmr(direct.site, localName, why == "changed" ? bytes + "x" : bytes,
             why == "bad-sidecar" ? "unrelated" : receipt);
    direct.replays.result(receipt); direct.replays.saved(localName, sha256Hex(bytes));
    direct.replays.shutdown();
    assert(pending(direct.site).empty());
  }
  Run r; failRecord(r);
  { Launch wrong(r.site, "u-other"); r.sent(); }
  { Launch retry(r.site); r.sent(2); }
  assert(pending(r.site).empty());
}
void record(Run& r, const std::string& name, const std::string& receipt, int wait = 0) {
  r.replays.seat(std::string(32, 'p'));
  r.replays.matchStarted(); r.replays.matchOver();
  r.clock.pass(wait);
  writeOmr(r.site, name, omr, receipt);
  r.replays.result(receipt); r.replays.saved(name, sha256Hex(omr));
}
void contentionOnExit() {
  const auto receipt = resultBytes(std::string(32, 'p'));
  Run r; orca(r.site); r.start(); record(r, localName, receipt);
  auto held = r.site.replayJournal(key);
  assert(held.replace);
  int attempts = 0;
  r.site.journalBusy = [&] { if (++attempts == 3) held = {}; };
  r.replays.shutdown();
  assert(attempts == 3 && r.site.reads == 2 && pending(r.site).size() == 1);
  assert(!r.site.requests("/api/replays/standalone?"));
  { Launch recover(r.site); }
  assert(r.site.requests("/api/replays/standalone?") == 1 && pending(r.site).empty());

  // Both file reads and every lock attempt consume the same exit budget.
  Run busy; orca(busy.site); busy.start(); record(busy, localName, receipt);
  held = busy.site.replayJournal(key);
  busy.site.afterRead = [&] { busy.clock.at += 100; };
  int tries = 0;
  busy.site.journalBusy = [&] { ++tries; busy.clock.at += 30; };
  busy.replays.shutdown();
  held = {};
  assert(tries == 2 && pending(busy.site).empty());

  // The sidecar, upload, immediate removal and deferred removal all leave
  // the journal available for another copy's final capture.
  Run d; orca(d.site); d.start(); d.site.tickets = {noLocal}; d.site.blockedRemoves = 1;
  d.site.afterRead = d.site.beforeRemove = [&] { assert(d.site.replayJournal(key).replace); };
  record(d, roomName, receipt); d.clock.pass(2000); d.sent();
  assert(d.site.removes == 1 && pending(d.site).front().str("state") == "remove");
  d.replays.shutdown();
  { Launch retry(d.site); }
  d.sent(); assert(d.site.removes == 2 && pending(d.site).empty());
}
void changedDuringRead() {
  Run r; failRecord(r);
  auto row = pending(r.site).front();
  for (auto& field : row.object) if (field.first == "nextTry") field.second.number = 9007199254740991LL;
  r.site.afterRead = [&] { replaceRow(r.site, row); };
  Launch retry(r.site);
  r.sent();
  assert(dump(pending(r.site).front()) == dump(row));
}
void cooldown() {
  const std::string path = "/api/replays/standalone?";
  const auto receipt = [](char id) {
    return tag(1, tag(9, std::string(1, id)) + tag(10, std::string(2, '\0') + std::string(32, 'p'))) + tag(2, "result");
  };
  for (const auto& reply : std::vector<HttpReply>{{429, "", 60}, {429, "", 0}, {503, "", 60}}) {
    Run a, b; orca(a.site); orca(b.site); b.site.journalDir = a.site.dir;
    a.start(); b.start();
    a.site.stands = {reply};
    record(a, localName, receipt('a')); a.clock.pass(2000);
    assert(a.site.requests(path) == 1 && pending(a.site).size() == 1);
    record(a, "20261213-010203-local-1.omr", receipt('b'));
    record(b, localName, receipt('c'));
    a.clock.pass(4000); b.clock.pass(4000);
    assert(pending(a.site).size() == 3 && a.site.requests(path) == 1 && !b.site.requests(path));
    { Launch retry(b.site); retry.clock.pass(30000); }
    assert(!b.site.requests(path)); // a fresh process sees the same deadline
    record(a, roomName, receipt('d')); a.clock.pass(2000); a.sent(); // room tickets are independent
    a.clock.pass(50000); b.clock.pass(50000);
    assert(a.site.requests(path) == 1 && !b.site.requests(path));
    a.clock.pass(8000); b.clock.pass(8000);
    assert(a.site.requests(path) >= 2 && b.site.requests(path) == 1);
  }
}
void inaccessiblePending() {
  Run r; failRecord(r);
#ifdef _WIN32
  const auto path = r.site.dir / "Online/Records" / roomName;
  HANDLE held = CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  assert(held != INVALID_HANDLE_VALUE);
  const auto scan = scanReplayFiles(r.site.recordsData, "Online/Records");
  assert(scan.available && scan.incomplete && scan.files.size() == 1 && scan.files.front().name == roomName + ".receipt");
#else
  r.site.inaccessible = true;
#endif
  { Launch blocked(r.site); blocked.clock.pass(30000); }
  Launch retry(r.site); r.sent(); assert(pending(r.site).size() == 1);
#ifdef _WIN32
  assert(CloseHandle(held));
#else
  r.site.inaccessible = false;
#endif
  retry.clock.pass(4000); r.sent(2); assert(pending(r.site).empty());
}
void recordRecovery() {
  const std::string player(32, 'p'), receipt = resultBytes(player);
  Run a, b;
  orca(a.site); orca(b.site); b.site.journalDir = a.site.dir;
  a.start(); b.start();
  a.site.delay = true;
  record(a, roomName, receipt); record(b, "20261213-010203-abcdef-1.omr", receipt);
  a.clock.pass(2000); b.clock.pass(2000);
  assert(pending(a.site).size() == 1 && pending(a.site).front().str("matchHash") == sha256Hex(tag(10, std::string(2, '\0') + player)));
  assert(journal(a.site).find(roomName) == std::string::npos);
  a.site.delay = false; a.site.flush(); a.sent(); b.sent(0);
  record(b, "20261213-010203-abcdef-2.omr", receipt);
  b.clock.pass(4000); b.sent(0); // completed digest still wins across roots
  Run many; orca(many.site); many.start();
  for (int i = 1; i <= 66; ++i) {
    const auto bytes = tag(1, tag(9, std::to_string(i)) + tag(10, std::string(2, '\0') + player)) + tag(2, "result");
    record(many, "20261213-010203-abcdef-" + std::to_string(i) + ".omr", bytes);
    many.clock.pass(2000); many.sent(i);
  }
  assert(value(journal(many.site)).get("entries")->array.size() == 64);
  assert(journal(many.site).size() <= ReplayJournalFile::limit);
  Run delayed; orca(delayed.site); delayed.start(); delayed.site.blockedReads = 1;
  record(delayed, roomName, receipt, 29999);
  delayed.clock.pass(1001); delayed.sent(0);
  delayed.clock.pass(4000); delayed.sent();
  Run waiting; orca(waiting.site); waiting.start();
  waiting.site.stands.push_back({404, R"({"code":"no_receipt"})"});
  record(waiting, localName, receipt);
  waiting.clock.pass(4000);
  assert(pending(waiting.site).front().str("state") == "waiting");
  waiting.clock.pass(12000);
  assert(waiting.site.requests("/api/replays/standalone?") == 2 && pending(waiting.site).empty());
  Run retry; orca(retry.site);
  retry.site.declarations = {{0, ""}, {503, ""}};
  retry.start(); record(retry, roomName, receipt); retry.clock.pass(10000);
  retry.sent(); assert(retry.site.requests("/oauth/game-client?") == 3);
  Run disabled; orca(disabled.site); disabled.site.declarations = {{429, ""}, {200, R"({"native_replays":null})"}};
  disabled.start(); record(disabled, roomName, receipt); disabled.clock.pass(120000);
  disabled.sent(0); assert(disabled.site.requests("/oauth/game-client?") == 2 && disabled.site.scans == 0);
  for (bool change : {false, true}) {
    Run r; orca(r.site); r.start(); r.site.tickets = {noLocal}; r.site.blockedRemoves = 1;
    record(r, roomName, receipt); r.clock.pass(2000); r.sent();
    assert(pending(r.site).front().str("state") == "remove");
    r.replays.shutdown();
    { Launch wrong(r.site, "u-other"); assert(r.site.removes == 1); }
    if (change) writeOmr(r.site, roomName, omr.substr(0, omr.size() - 1) + "x", receipt);
    { Launch retryRemoval(r.site); r.sent(); }
    assert(fs::exists(r.site.dir / "Online/Records" / roomName) == change && pending(r.site).empty());
    assert(r.site.requests("/api/multiplayer/ticket") == 1);
  }
}
void drainAndAccount() {
  Site site; orca(site); Clock clock;
  std::string player;
  bool captured = false;
  Host host(clock, site, true, [&](const std::string& line) {
    readSeat(line, player);
    auto v = value(line.substr(3));
    if (v.integer("re", 42, 42)) captured = v.flag("ok") == true && pending(site).size() == 1;
  }, site.recordsData);
  signIn(host); clock.pass(4000); assert(player.size() == 32);
  host.line(on); host.line(off);
  writeOmr(site, localName, omr, resultBytes(player));
  host.line(resultLine(resultBytes(player))); host.line(savedLine(localName));
  host.line(R"(yg {"id":42,"type":"replayDrain"})");
  host.end();
  assert(captured && site.requests("/api/replays/standalone?") == 0);
  { Launch recover(site); assert(site.requests("/api/replays/standalone?") == 1); }

  Run r; failRecord(r);
  Clock otherClock;
  Host other(otherClock, r.site, true, [](const std::string&) {}, r.site.recordsData);
  r.site.delay = true;
  other.line(R"(yg {"id":1,"type":"hello","game":"toy"})");
  r.site.secrets["https://staging.yougame.co/toy"] = R"({"refresh":"another-fixture","client":"fixture-client","id":""})";
  r.site.delay = false; r.site.flush(); otherClock.pass(70000);
  assert(r.site.requests("/oauth/token") == 0 && pending(r.site).size() == 1);
  r.sent();
}
void identity() {
  // Shutdown cancels the replay but must keep the answer to a submitted refresh.
  Run closing; failRecord(closing);
  closing.site.secrets["https://staging.yougame.co/toy"] = R"({"refresh":"old-fixture","client":"fixture-client","id":"u-fixture","name":"Fixture"})";
  Clock ending;
  Host last(ending, closing.site, true, [](const std::string&) {}, closing.site.recordsData);
  closing.site.delay = true;
  last.line(R"(yg {"id":1,"type":"hello","game":"toy"})");
  closing.site.flush();
  assert(closing.site.requests("/oauth/token") == 1);
  bool ended = false;
  last.end([&] { ended = true; });
  assert(!ended && pending(closing.site).size() == 1);
  closing.site.flush(); closing.sent();
  assert(ended && value(closing.site.secrets.begin()->second).str("refresh") == "fixture-refresh");

  Run r; failRecord(r);
  // Recover only after who() resolves an otherwise valid sign-in missing its id.
  r.site.secrets["https://staging.yougame.co/toy"] = R"({"refresh":"fixture-refresh","client":"fixture-client"})";
  Clock clock;
  Host host(clock, r.site, true, [](const std::string&) {}, r.site.recordsData);
  r.site.delay = true;
  host.line(R"(yg {"id":1,"type":"hello","game":"toy"})");
  r.site.flush(); r.sent(); // waiting for the account id
  assert(r.site.requests("/api/multiplayer/code") == 1 && pending(r.site).size() == 1);
  r.site.delay = false; r.site.flush(); r.sent(2);
  assert(pending(r.site).empty());
}
void limits() {
  Run r; fail(r);
  auto row = pending(r.site).front();
  for (auto& field : row.object) if (field.first == "began") field.second.number -= 8 * 86400000;
  replaceRow(r.site, row);
  Launch retry(r.site); r.sent(); assert(pending(r.site).empty());
  Run capped; capped.site.posts.assign(150, {500, ""});
  capped.start();
  for (int i = 0; i < 64; ++i) capped.site.write(std::to_string(i) + ".slp");
  capped.clock.pass(2000); capped.end(); capped.clock.pass(140000);
  assert(pending(capped.site).size() == 64 && journal(capped.site).size() <= ReplayJournalFile::limit);
  capped.replays.shutdown();
  Launch next(capped.site, "u-other"); capped.site.write("new.slp");
  next.clock.pass(2000); next.replays.receipt(std::string(64, 'c'), next.clock.at);
  capped.site.stands = {{500, ""}}; next.clock.pass(6000);
  auto entries = pending(capped.site);
  assert(entries.size() == 64 && entries.back().str("nameHash") == sha256Hex("new.slp"));
}
void competingReceipts() {
  for (bool sameAccount : {false, true}) {
    Site site;
    Launch a(site), b(site, sameAccount ? "u-fixture" : "u-other");
    site.write("shared.slp");
    a.clock.pass(2000); b.clock.pass(2000);
    a.replays.receipt(std::string(64, 'a'), a.clock.at);
    b.replays.receipt(std::string(64, 'b'), b.clock.at);
    site.delay = sameAccount;
    a.clock.pass(4000);
    b.clock.pass(4000);
    if (sameAccount) {
      // Neither an in-flight receipt nor one that timed out can be rebound.
      assert(pending(site).front().str("receipt") == std::string(64, 'a'));
      site.delay = false;
      site.flush();
    }
    b.clock.pass(6000);
    assert(site.requests("/api/replays/standalone?") == 1 && pending(site).empty());
  }
}
void slowScan() {
  Run r; r.start();
  bool posted = false;
  r.site.afterScan = [&] {
    if (r.site.scans < 5) r.clock.at += 2100;
    r.clock.post([&] { posted = true; });
  };
  r.clock.at += 2000;
  r.clock.turn();
  assert(r.site.scans == 2);
  r.clock.turn();
  assert(posted);
}
void staleScan() {
  Run reader;
  reader.room = {};
  auto& site = reader.site;
  Launch writer(site);
  bool inserted = false;
  site.afterScan = [&] {
    if (inserted) return;
    inserted = true;
    site.write("added.slp");
    writer.replays.receipt(std::string(64, 'a'), writer.clock.at);
    writer.replays.shutdown();
  };
  reader.start();
  // The initial directory snapshot predates this claim. Only a later
  // complete scan may recover it, even if the second lookup found it.
  assert(inserted && pending(site).size() == 1 && !site.requests("/api/replays/standalone?"));
  reader.clock.pass(2000);
  assert(pending(site).empty() && site.requests("/api/replays/standalone?") == 1);
}
void openRematch() {
  Run r; r.start();
  r.replays.matchOver();
  r.room = {"ghijkl", false};
  r.site.write("in-progress.slp");
  r.replays.shutdown();
  assert(pending(r.site).empty());
  Run both; both.start(); both.file("first.slp"); both.replays.matchOver();
  both.room = {"ghijkl", false}; both.site.write("second.slp"); both.replays.shutdown();
  assert(pending(both.site).size() == 1 && pending(both.site).front().str("room") == "abcdef");
  // A receipt is evidence for its file alone.
  Run s; s.room = {}; s.start(); s.file("finished.slp");
  s.replays.receipt(std::string(64, 'b'), s.clock.at); s.clock.pass(2000);
  s.room = {"ghijkl", false}; s.site.write("unfinished.slp");
  s.replays.shutdown();
  auto rows = pending(s.site);
  assert(rows.size() == 1 && rows.front().str("receipt") == std::string(64, 'b'));
}
void firstAfterSignIn() {
  Run r;
  fs::remove(r.site.dir / "Replays");
  r.replays.session("toy", "");
  r.start();
  std::this_thread::sleep_for(std::chrono::milliseconds(5)); // distinct birth time after activation
  fs::create_directory(r.site.dir / "Replays");
  r.file(); r.end(); r.sent();
}
void reusedName() {
  Run r; fail(r);
  Launch next(r.site);
  r.sent(2);
  fs::rename(r.site.dir / "Replays" / "match.slp", r.site.dir / "old");
  r.site.old.clear();
  r.site.write("match.slp", "next");
  next.clock.pass(2000);
  next.replays.receipt(std::string(64, 'b'), next.clock.at);
  next.clock.pass(6000);
  assert(r.site.requests("/api/replays/standalone?") == 1 && r.site.asked.back().body == "next");
}
void failedAttemptWrite() {
  Run r; fail(r);
  r.site.failWrite = true;
  Launch retry(r.site);
  r.sent(); // a recovery cannot POST before its attempt is durable
  r.site.failWrite = false;
  retry.clock.pass(4000);
  { Launch again(r.site); }
  r.sent(2);
  assert(pending(r.site).empty());
}
void interruptedRetries() {
  Run r; fail(r);
  r.site.delay = true;
  for (int i = 0; i < 5; ++i) {
    Launch again(r.site);
    r.site.flush(); r.site.flush();
    again.replays.shutdown(); r.site.flush();
  }
  r.sent(2);
  assert(pending(r.site).front().integer("nextTry", 1, 9007199254740991LL));
}
void guestContention() {
  Run r; r.start(); r.replays.guest(true); r.file();
  auto held = r.site.lock("replay-send-" + key);
  r.end(); r.sent(0);
  held.reset(); r.clock.pass(4000); r.sent();
  assert(journal(r.site).empty());
}
void finalBudget() {
  Run r; r.start(); r.site.write("last.slp"); r.replays.matchOver();
  r.site.afterScan = [&] { r.clock.at += 251; };
  r.replays.shutdown();
  assert(!r.site.reads && pending(r.site).empty());
  Run s; s.start(); s.site.write("last.slp"); s.replays.matchOver();
  s.site.afterScan = [&] { s.clock.at += 150; };
  s.site.afterRead = [&] { s.clock.at += 110; };
  s.replays.shutdown();
  assert(s.site.reads == 1 && pending(s.site).empty());
  Run batch; batch.start(); batch.file("one.slp"); batch.file("two.slp"); batch.file("three.slp");
  batch.replays.matchOver();
  batch.site.afterRead = [&] { batch.clock.at += 130; };
  batch.replays.shutdown();
  assert(batch.site.reads == 2 && pending(batch.site).size() == 1);
  int checks = 0;
  assert(sha256Hex(std::string(200000, 'x'), [&] { return ++checks == 2; }).empty());
  assert(!scanReplayFiles(batch.site.dir.u8string(), "Replays", [] { return true; }).available);
}
void concurrent() {
  Run r; fail(r);
  auto held = r.site.replayJournal(key);
  assert(held.replace && r.site.replayJournal(key).busy);
  Launch first(r.site); r.sent();
  held = {};
  r.site.delay = true;
  first.clock.pass(2000); r.site.flush(); r.sent(2);
  r.site.delay = false;
  Launch second(r.site); r.sent(2);
  // A new file from the other copy must survive the first answer.
  r.site.write("second.slp"); second.clock.pass(2000);
  second.replays.receipt(std::string(64, 'c'), second.clock.at); second.clock.pass(6000);
  assert(pending(r.site).size() == 2);
  r.site.flush(); assert(pending(r.site).size() == 1);
  second.clock.pass(4000);
  assert(r.site.requests("/api/replays/standalone?") == 1 && pending(r.site).empty());
}
}
int main() {
  testUploadFailures();
  testGuestKeys(); testBuildReplay(); excludedTestBuilds();
  testPool(); contentionOnExit(); changedDuringRead(); cooldown(); inaccessiblePending();
  recordRecovery(); drainAndAccount(); rules(); files(); completion(); eligibility(); retries(); replayRooms(); localAndSession(); receipts();
  competingReceipts(); slowScan(); staleScan(); openRematch(); firstAfterSignIn(); reusedName();
  failedAttemptWrite(); interruptedRetries(); guestContention(); finalBudget();
  localOnRetry(); recovery(); legacyJournal(); stale(); responses(); onlyOurRecord(); identity(); limits(); concurrent();
  std::cout << "replays_test: file safety, completion, rooms, retries, conflicts, local copies, sessions, receipt matches and launch recovery passed (offline)\n";
}
