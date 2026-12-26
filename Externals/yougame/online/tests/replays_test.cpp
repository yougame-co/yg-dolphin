// Offline: the real folder/handle operations, fake site and rooms, and a deterministic loop clock.
#include "replays.hpp"
#include "host.hpp"
#include "match.hpp"
#include "agent_test.hpp"
#include "../third_party/monocypher/monocypher-ed25519.h"
#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <system_error>
#include <thread>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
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
  int64_t wall() const override { return 1800000000000LL + at; }
  void pass(int64_t ms) { for (turn(); ms > 0; ms -= 1000) { at += std::min<int64_t>(ms, 1000); turn(); } }
};
struct Site : Platform {
  fs::path dir;
  std::string config = "{}", declaration = R"({"native_replays":{"folder":"Replays","match":"*.slp","format":"slp","live":true}})";
  std::vector<HttpRequest> asked;
  std::vector<std::string> logs;
  std::deque<HttpReply> tickets, posts, stands, declarations;
  fs::path journalDir;
  int blockedReads = 0, blockedRemoves = 0;
  std::map<std::string, std::string> secrets;
  bool noBirth = false, delay = false;
  std::set<std::string> old;
  std::vector<std::function<void()>> pending;
  int reads = 0, removes = 0, scans = 0;
  bool failWrite = false, inaccessible = false;
  std::string requiredResult;
  bool testBuild = false;
  bool logged = false, rejectLog = false;
  int retryAfter = 0;
  std::function<void()> afterScan, afterRead;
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
      if (testBuild && r.url.find("/api/native/builds/by-file?") != std::string::npos)
        return done({200, R"({"build_id":"test-1","test_build":true})"});
      if (r.url.find("/oauth/game-client?") != std::string::npos) return done(pop(declarations, {200, declaration, 0}));
      if (r.url.find("/api/multiplayer/code") != std::string::npos) return done({200, R"({"account":"fixture","name":"Fixture"})"});
      if (r.url.find("/oauth/token") != std::string::npos) return done({200, R"({"access_token":"fixture-access","refresh_token":"fixture-refresh","expires_in":3600})", 0});
      if (r.url.find("/api/multiplayer/ticket") != std::string::npos)
        return done(pop(tickets, {200, R"({"url":"wss://rooms-staging.yougame.co/path","record":"/record/abcdef","ticket":"fixture-ticket"})", 0}));
      if (r.url.find("/record/") != std::string::npos) return done(pop(posts, {200, R"({"ok":true,"kept":true})", 0}));
      if (r.url.find("/api/replays/standalone?") != std::string::npos) {
        if (!requiredResult.empty() && !logged) return done({404, R"({"code":"no_receipt"})"});
        return done(pop(stands, {200, R"({"ok":true,"stored":1})", 0}));
      }
      if (r.url.find("/api/results/receipts") != std::string::npos) {
        if (rejectLog) return done({503, "", retryAfter});
        if (!requiredResult.empty()) { assert(r.body == requiredResult); logged = true; }
        return done({201, R"({"n":1,"id":")" + std::string(64, 'e') + R"(","added":true})", 0});
      }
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
  std::string programSha256() override { return testBuild ? std::string(64, 'a') : ""; }
  std::string replayDataDir(const std::string& o) override { return replayRoot(dir.u8string(), "", o); }
  ReplayScan scanReplays(const std::string& d, const std::string& f, const ReplayExpired& expired) override {
    ++scans; auto s = scanReplayFiles(d, f, expired);
    for (auto& st : s.files) {
      if (old.count(st.name)) st.birth = 1000000000000LL;
      else if (noBirth) st.birth = 0;
    }
    if (inaccessible) {
      for (const auto& st : s.files) s.inaccessible.push_back(st.name);
      s.files.clear();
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
    if (blockedRemoves > 0) { --blockedRemoves; return false; }
    return removeReplayFile(d, f, s);
  }
  ReplayJournalFile replayJournal(const std::string& key) override {
    auto file = openReplayJournal(((journalDir.empty() ? dir : journalDir) / ".yougame-online").u8string(), key);
    if (failWrite && file.replace) file.replace = [lock = file.replace](const std::string&) { return false; };
    return file;
  }
  bool startLinks(Handles*, Handles*, std::function<void(std::string)>) override { return false; }
  void links(const std::string&) override {}
  void log(const std::string& s) override { logs.push_back(s); }
};
struct Run {
  Clock clock;
  Site site;
  RecordRoom room{"abcdef", false};
  Replays replays;
  Run() : replays(clock, site, "https://staging.yougame.co",
    [](bool, std::function<void(std::string)> done) { done("fixture-access"); }, [this] { return room; }) {}
  void start() { replays.session("toy", "u-fixture"); }
  void file(const std::string& name = "match.slp") { site.write(name); clock.pass(2000); }
  void end() { replays.matchOver(); clock.pass(4000); }
  void sent(int n = 1) { assert(site.requests("/record/") == n); }
};
void rules() {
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
  const auto original = scanReplayFiles(s.dir.u8string(), "Replays").files.at(0);
  fs::create_directory(s.dir / "Replays" / "folder.slp");
  std::error_code ec;
  fs::create_symlink(s.dir / "Replays" / "one.slp", s.dir / "Replays" / "link.slp", ec);
  if (ec) std::cerr << "SKIP replay file symlink check: " << ec.message() << '\n';
  fs::create_hard_link(s.dir / "Replays" / "one.slp", s.dir / "Replays" / "hard.slp");
  const auto hard = scanReplayFiles(s.dir.u8string(), "Replays");
  // F_GETPATH can resolve an open hard link to its other name. A scan may
  // omit that alias. Neither name may pass a read or removal, even when
  // the watcher still has the original single-link metadata.
  assert(hard.available && !hard.files.empty());
  for (const auto& file : hard.files)
    assert(!file.plain && file.id == original.id && (file.name == "one.slp" || file.name == "hard.slp"));
  for (const auto* name : {"one.slp", "hard.slp"}) {
    auto candidate = original;
    candidate.name = name;
    std::string rejected;
    assert(!readReplayFile(s.dir.u8string(), "Replays", candidate, rejected));
    assert(!removeReplayFile(s.dir.u8string(), "Replays", candidate));
  }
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
  s.write("../Real/offline.slp");
  const auto absent = scanReplayFiles(s.dir.u8string(), "Real/Online");
  assert(!absent.refused && !absent.available && absent.files.empty());
  ReplayFile parent = scanReplayFiles(s.dir.u8string(), "Real").files.at(0);
  assert(!readReplayFile(s.dir.u8string(), "Real/Online", parent, bytes));
  assert(!removeReplayFile(s.dir.u8string(), "Real/Online", parent) && fs::exists(s.dir / "Real" / "offline.slp"));
}
void profileRoot() {
  for (bool configured : {false, true}) {
    Run r;
    r.site.declaration = "{}";
    r.site.replayBase = (r.site.dir / "active profile").u8string();
    const auto base = configured ? "configured" : "active profile";
    Object config;
    config.raw("replays", R"({"folder":"Online/Matches","match":"*.omr","format":"omr","live":false})");
    if (configured) config.str("replays_dir", "configured");
    r.site.config = config.text();
    const auto folder = r.site.dir / base / "Online" / "Matches";
    fs::create_directories(folder);
    r.start();
    std::ofstream(folder / "unrelated.bin") << "not a replay";
    std::ofstream(folder / "round.omr") << "finished record";
    r.clock.pass(2000); r.sent(0);
    r.end(); r.sent();
    assert(r.site.asked.back().body == "finished record");
    assert(r.site.asked.back().headers.front().second == "round.omr");
  }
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
  many.clock.pass(2000); many.replays.matchOver(); many.clock.pass(140000); many.sent(66);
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
  Clock clock; Site site; site.secrets["https://staging.yougame.co/toy"] = R"({"refresh":"fixture-refresh","client":"fixture-client","id":"u-fixture","name":"Fixture"})";
  Host app(clock, site, true, [](const std::string&) {}, true);
  app.line(R"(yg {"id":1,"type":"hello","game":"toy"})"); assert(site.asked.empty());
  Host host(clock, site, true, [](const std::string&) {});
  host.line(R"(yg {"id":1,"type":"hello","game":"toy"})"); assert(site.requests("/oauth/game-client?") == 1);
  host.appStarted(); const int scans = site.scans; clock.pass(10000); assert(site.scans == scans);
  Clock integratedClock; Site integratedSite;
  integratedSite.secrets = site.secrets;
  Host integrated(integratedClock, integratedSite, true, [](const std::string&) {});
  integrated.line(R"(yg {"id":1,"type":"hello","game":"toy"})");
  const auto token = b64(R"({"p":"fixture","g":"game","m":"default","q":"casual","k":2,"exp":2000000000,"c":"abcdef"})") + ".fixture";
  integrated.heard("yg " + Object().raw("result", Object().str("url", "wss://rooms-staging.yougame.co").str("ticket", token).text()).text());
  integrated.line("yg " + Object().num("id", 2).str("type", "netOpen").str("ticket", token).text());
  integratedClock.pass(2000); integratedSite.write("match.slp"); integratedClock.pass(2000);
  integrated.matchOver(); integrated.line(R"(yg {"id":3,"type":"netClose","conn":1})"); integratedClock.pass(4000);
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
  Clock clock; Site site; site.secrets["https://staging.yougame.co/toy"] = R"({"refresh":"fixture-refresh","client":"fixture-client","id":"u-fixture","name":"Fixture"})";
  Host host(clock, site, true, [](const std::string&) {});
  host.line(R"(yg {"id":1,"type":"hello","game":"toy"})"); clock.pass(2000); site.write("match.slp"); clock.pass(2000);
  // A leftover receipt from an earlier run (no "ended") is logged but claims nothing.
  host.line(R"(yg {"id":2,"type":"matchReceipt","receipt":"abcd"})"); clock.pass(6000);
  assert(site.requests("/api/results/receipts") == 1 && site.requests("/api/replays/standalone?") == 0);
  host.line(R"(yg {"id":3,"type":"matchReceipt","receipt":"abcd","ended":true})"); clock.pass(6000);
  assert(site.requests("/api/results/receipts") == 2 && site.requests("/api/replays/standalone?slug=toy&receipt=" + std::string(64, 'e')) == 1);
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
    replays.session("toy", account);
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
  const auto variable = [](const char* name, const char* text) {
#ifdef _WIN32
    assert(_putenv_s(name, text) == 0);
#else
    assert((*text ? setenv(name, text, 1) : unsetenv(name)) == 0);
#endif
  };
  variable("YOUGAME_TEST_LABEL", "");
  variable("YOUGAME_TEST_FAIL_REPLAY_UPLOADS", "2");
  Run plain; upload(plain);
  assert(plain.site.requests(path) == 1 && pending(plain.site).empty());

  variable("YOUGAME_TEST_LABEL", "replay-retry");
  Run room;
  room.start(); room.file(); room.end(); room.sent();
  assert(room.site.requests("/api/multiplayer/ticket") == 1);

  Run r;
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
  variable("YOUGAME_TEST_FAIL_REPLAY_UPLOADS", "");
  variable("YOUGAME_TEST_LABEL", "");
}
void fail(Run& r) {
  r.site.posts = {{0, "", 0}};
  r.replays.build("old-build");
  r.start(); r.file(); r.end(); r.sent();
  r.replays.shutdown();
  r.site.old.insert("match.slp");
  assert(pending(r.site).size() == 1);
}
std::string field(char tag, const std::string& bytes) {
  std::string out(1, tag);
  for (int shift = 24; shift >= 0; shift -= 8) out += char(bytes.size() >> shift);
  return out + bytes;
}
void testBuildReplay() {
  Clock clock; Site site;
  site.testBuild = true;
  site.secrets["https://staging.yougame.co/toy"] = R"({"refresh":"fixture-refresh","client":"fixture-client","id":"u-fixture","name":"Fixture"})";
  const auto body = field(1, "match") + field(2, "result");
  const auto hello = R"(yg {"id":1,"type":"hello","game":"toy"})";
  const auto seat = "yg " + Object().num("id", 2).str("type", "playerSeat")
      .str("profile", "toy@0").str("session", std::string(64, '1')).text();
  std::string player;
  {
    std::string answer;
    Host host(clock, site, true, [&](const std::string& line) { answer = line; });
    host.line(hello); clock.pass(2000); host.line(seat);
    auto reply = value(answer.substr(3));
    const auto* result = reply.get("result");
    assert(result && result->flag("testReplaySeat") == true && !result->get("voucher") && !result->get("accountSeat"));
    player = result->str("player").value_or("");
    assert(player.size() == 64 && !site.requests("/api/results/voucher"));
    assert(host.replayResult(body));
    host.line(seat.substr(0, seat.size() - 1) + R"(,"guest":true})");
    assert(answer.find("testReplaySeat") == std::string::npos);
    site.write("test.slp"); // the previous match's late file still needs its proof
    host.end(); // restart before the upload, without another seat request
    assert(pending(site).size() == 1);
  }
  {
    Host host(clock, site, true, [](const std::string&) {});
    host.line(hello); clock.pass(10000);
    assert(site.requests("/api/replays/standalone?") == 1 && !site.requests("/api/results/voucher"));
    assert(pending(site).empty());
    for (const auto& r : site.asked) {
      if (r.url.find("/api/replays/standalone?") == std::string::npos) continue;
      assert(!r.bearer.empty() && r.body == "replay-bytes");
      assert(r.url.find("receipt=" + sha256Hex(body) + "&build=test-1") != std::string::npos);
      std::string proof;
      for (const auto& h : r.headers) if (h.first == "x-yougame-test-replay") proof = h.second;
      assert(proof.size() == 128);
      const auto decode = [](const std::string& hex, uint8_t* out) {
        for (size_t i = 0; i < hex.size(); i += 2) *out++ = uint8_t(std::stoi(hex.substr(i, 2), nullptr, 16));
      };
      uint8_t signature[64], pub[32];
      decode(proof, signature); decode(player, pub);
      const std::string sep(1, '\0');
      const auto scope = sha256Hex("https://staging.yougame.co" + sep + "toy" + sep + "test-1" + sep + "fixture" + sep + "toy@0");
      const auto message = "yougame test replay1" + sep + scope + sep + sha256Hex(body) + sep + sha256Hex(r.body) + sep + "test.slp";
      assert(crypto_ed25519_check(signature, pub, reinterpret_cast<const uint8_t*>(message.data()), message.size()) == 0);
    }
    host.end();
  }
}
void signedMatches() {
  const auto part = field(9, "round") + field(10, std::string(34, 'p'));
  const auto body = field(1, part) + field(2, "result");
  const auto bytes = body + field(16, "voucher");
  for (bool room : {false, true}) {
    Run a, b, c;
    if (!room) a.room = b.room = c.room = {};
    b.site.journalDir = c.site.journalDir = a.site.dir;
    a.start(); b.start(); c.start();
    a.file(); b.file("other.slp"); c.file("third.slp");
    a.site.delay = true;
    assert(a.replays.result(bytes));
    assert(b.replays.result(field(1, part) + field(2, "other result")));
    a.end(); b.end();
    const auto rows = pending(a.site);
    assert(rows.size() == 1 && rows.front().str("matchHash") == sha256Hex(part));
    if (!room) assert(rows.front().str("receipt") == sha256Hex(body));
    const auto endpoint = room ? "/record/" : "/api/replays/standalone?";
    a.site.delay = false; a.site.flush();
    assert(a.site.requests(endpoint) == 1 && pending(a.site).empty());
    assert(c.replays.result(bytes));
    c.end();
    assert(!b.site.requests(endpoint) && !c.site.requests(endpoint));
    assert(journal(a.site).find("voucher") == std::string::npos);
  }
  Run many; many.room = {}; many.start();
  for (int i = 1; i <= 66; ++i) {
    many.file(std::to_string(i) + ".slp");
    assert(many.replays.result(field(1, std::to_string(i)) + field(2, "result")));
    many.clock.pass(4000);
    assert(many.site.requests("/api/replays/standalone?") == i);
  }
  assert(value(journal(many.site)).get("entries")->array.size() == 64);
  assert(journal(many.site).size() <= ReplayJournalFile::limit);
}
void legacyResult() {
  Clock clock; Site site;
  site.secrets["https://staging.yougame.co/toy"] = R"({"refresh":"fixture","client":"fixture","id":"u-fixture","name":"Fixture"})";
  const auto old = sha256Hex("results/" + key + sha256Hex("u-fixture"));
  const auto slot = sha256Hex(old + "/0");
  site.requiredResult = field(1, "match") + field(2, "result");
  // A previous version may have left the same signed bytes in both journals.
  assert(site.replayJournal(slot).replace(site.requiredResult));
  assert(site.replayJournal(old).replace(sha256Hex(site.requiredResult)));
  Host host(clock, site, true, [](const std::string&) {});
  host.replayResult(site.requiredResult);
  host.line(R"(yg {"id":1,"type":"hello","game":"toy"})");
  clock.pass(65000);
  assert(site.logged && site.requests("/api/results/receipts") == 1);
  assert(site.replayJournal(old).text.empty() && site.replayJournal(slot).text.empty());
  host.end();
}
void signedRetry() {
  for (int seconds : {0, 90}) {
    Clock clock; Site site;
    site.secrets["https://staging.yougame.co/toy"] = R"({"refresh":"fixture","client":"fixture","id":"u-fixture","name":"Fixture"})";
    Host host(clock, site, true, [](const std::string&) {});
    host.line(R"(yg {"id":1,"type":"hello","game":"toy"})");
    site.requiredResult = field(1, "match") + field(2, "result");
    site.rejectLog = true; site.retryAfter = seconds;
    assert(host.replayResult(site.requiredResult));
    host.line("yg " + Object().num("id", 2).str("type", "matchReceipt")
        .str("receipt", matchHex(site.requiredResult)).flag("ended", true).text());
    site.rejectLog = false;
    const int delay = seconds ? seconds : 30;
    clock.pass(delay * 1000 - 1000);
    assert(!site.logged && site.requests("/api/results/receipts") == 1);
    clock.pass(1000);
    assert(site.logged && site.requests("/api/results/receipts") == 2);
    clock.pass(65000);
    assert(site.requests("/api/results/receipts") == 2);
    host.end();
  }
}
void immediateQuit() {
  const auto body = field(1, "match") + field(2, "result");
  // Host requests without the private driver callback. The results log
  // accepts checkpoints too, but only the final result can claim the file.
  {
    Clock clock; Site site;
    site.secrets["https://staging.yougame.co/toy"] = R"({"refresh":"old-fixture","client":"fixture-client","id":"u-fixture","name":"Fixture"})";
    Host host(clock, site, true, [](const std::string&) {});
    host.line(R"(yg {"id":1,"type":"hello","game":"toy"})");
    site.write("last.slp");
    auto submit = [&](const std::string& bytes) {
      host.line("yg " + Object().num("id", 2).str("type", "matchReceipt")
        .str("receipt", matchHex(bytes)).flag("ended", true).text());
    };
    submit(field(1, "match") + field(7, "checkpoint"));
    clock.pass(8000);
    assert(!site.requests("/api/replays/standalone?") && pending(site).empty());
    site.delay = true;
    submit(body);
    host.end();
    assert(pending(site).size() == 1 && pending(site).front().str("receipt") == sha256Hex(body));
  }
  for (bool delivered : {false, true}) {
    Clock clock; Site site;
    site.secrets["https://staging.yougame.co/toy"] = R"({"refresh":"old-fixture","client":"fixture-client","id":"u-fixture","name":"Fixture"})";
    Host host(clock, site, true, [](const std::string&) {});
    host.line(R"(yg {"id":1,"type":"hello","game":"toy"})");
    site.write("last.slp");
    site.delay = true;
    Match match(clock, site, {}, [&](const std::string& line) {
      if (delivered) host.line(line);
      return true;
    });
    match.onResult = [&](const std::string& bytes) { host.replayResult(bytes); };
    site.requiredResult = body + field(16, "voucher");
    match.receipt(site.requiredResult);
    host.end(); // no tick, scan or result reply since the game wrote the file
    const auto rows = pending(site);
    assert(rows.size() == 1 && rows.front().str("receipt") == sha256Hex(body));
    assert(!site.requests("/api/replays/standalone?"));
    site.pending.clear(); // simulate process exit, including any outstanding HTTP
    site.delay = false;
    assert(!site.logged);
    if (!delivered) {
      // Even a second exit after a failed delivery must leave the signed bytes on disk.
      site.rejectLog = true;
      {
        Host failed(clock, site, true, [](const std::string&) {});
        failed.line(R"(yg {"id":1,"type":"hello","game":"toy"})");
        failed.end();
      }
      assert(!site.logged && pending(site).size() == 1);
      site.rejectLog = false;
    }
    // Retry after the journal's backoff. Only the Host submits signed results.
    clock.at += 31000;
    const auto launch = [&] {
      Host retry(clock, site, true, [](const std::string&) {});
      retry.line(R"(yg {"id":1,"type":"hello","game":"toy"})");
      clock.pass(10000);
      retry.end();
    };
    launch();
    assert(site.logged && pending(site).empty());
    assert(site.requests("/api/replays/standalone?slug=toy&receipt=" + sha256Hex(body)) == (delivered ? 1 : 2));
    const int logged = site.requests("/api/results/receipts");
    launch();
    assert(site.requests("/api/results/receipts") == logged);
  }
}
void delayedWork() {
  Run waiting; waiting.room = {}; waiting.start(); waiting.file();
  waiting.site.stands = {{404, R"({"code":"no_receipt"})"}};
  waiting.replays.receipt(std::string(64, 'b'), waiting.clock.at);
  waiting.clock.pass(4000);
  assert(pending(waiting.site).front().str("state") == "waiting");
  waiting.clock.pass(9000); assert(waiting.site.requests("/api/replays/standalone?") == 1);
  waiting.clock.pass(3000); assert(waiting.site.requests("/api/replays/standalone?") == 2 && pending(waiting.site).empty());
  waiting.replays.receipt(std::string(64, 'd'), waiting.clock.at);
  waiting.file("rematch.slp"); waiting.clock.pass(4000);
  assert(waiting.site.asked.back().headers.front().second == "rematch.slp");
  waiting.clock.pass(120000); assert(waiting.site.requests("/api/replays/standalone?") == 3);
  Run slowed; slowed.site.posts = {{429, "", 180}}; slowed.start(); slowed.file(); slowed.end();
  slowed.clock.pass(100000); slowed.sent(); // Retry-After survives the in-session backoff
  Run decl;
  decl.site.declarations = {{0, ""}, {408, ""}, {503, ""}, {429, "", 20}};
  decl.start(); decl.clock.pass(33000);
  assert(decl.site.requests("/oauth/game-client?") == 4 && !decl.site.scans);
  decl.clock.pass(1000); decl.file(); decl.end(); decl.sent();
  assert(decl.site.requests("/oauth/game-client?") == 5);
  Run off; off.site.config = R"({"replays":{"folder":"Replays","format":"slp"}})";
  off.site.declarations = {{503, ""}, {200, R"({"native_replays":null})"}};
  off.start(); off.file(); off.end(); off.clock.pass(120000); off.sent(0);
  assert(off.site.requests("/oauth/game-client?") == 2 && !off.site.scans);
  Run stop; stop.site.declarations = {{0, ""}};
  stop.start(); stop.replays.stop(); stop.clock.pass(10000);
  assert(stop.site.requests("/oauth/game-client?") == 1);

  Run late; late.room = {}; late.start(); late.file(); late.clock.pass(29999);
  late.site.blockedReads = 4;
  late.replays.receipt(std::string(64, 'c'), late.clock.at);
  late.clock.pass(8000); assert(!late.site.requests("/api/replays/standalone?"));
  late.clock.pass(2000); assert(late.site.requests("/api/replays/standalone?") == 1);
  Run r; fail(r); r.site.blockedReads = 3;
  { Launch retry(r.site); r.sent(2); assert(pending(r.site).empty()); }
  Run locked; fail(locked); locked.site.blockedReads = 20;
  const int reads = locked.site.reads;
  { Launch retry(locked.site); retry.clock.pass(60000); locked.sent(); }
  assert(locked.site.reads == reads + 5 && pending(locked.site).size() == 1);
  locked.site.blockedReads = 0;
  { Launch retry(locked.site); locked.sent(2); }
}
void removeOnly() {
  for (bool change : {false, true}) {
    Run r; r.site.tickets = {noLocal}; r.site.blockedRemoves = 1;
    r.start(); r.file(); r.end(); r.sent();
    assert(pending(r.site).front().str("state") == "remove");
    r.replays.shutdown();
    { Launch wrong(r.site, "u-other"); assert(r.site.removes == 1); }
    const auto path = r.site.dir / "Replays" / "match.slp";
    if (change) {
      const auto modified = fs::last_write_time(path);
      r.site.write("match.slp", "replay-bytez");
      fs::last_write_time(path, modified);
    }
    { Launch retry(r.site); r.sent(); }
    assert(fs::exists(path) == change && pending(r.site).empty());
    assert(r.site.requests("/api/multiplayer/ticket") == 1);
  }
  Run live; live.site.tickets = {noLocal}; live.site.blockedRemoves = 1;
  live.start(); live.file(); live.end(); live.site.blockedReads = 1;
  live.clock.pass(32000); assert(pending(live.site).front().str("state") == "remove");
  live.clock.pass(32000); live.sent();
  assert(pending(live.site).empty() && live.site.removes == 2 && live.site.requests("/api/multiplayer/ticket") == 1);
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
  Run off; fail(off); off.site.tickets = {{403, R"({"code":"record_off"})"}};
  { Launch retry(off.site); off.sent(); assert(pending(off.site).empty()); }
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
void identity() {
  for (const auto* id : {"", "u-other"}) {
    Run r; fail(r);
    auto& saved = r.site.secrets["https://staging.yougame.co/toy"];
    saved = R"({"refresh":"old-fixture","client":"fixture-client","id":"u-fixture","name":"Fixture"})";
    Clock clock;
    Host host(clock, r.site, true, [](const std::string&) {});
    r.site.delay = true;
    host.line(R"(yg {"id":1,"type":"hello","game":"toy"})");
    saved = Object().str("refresh","different-fixture").str("client","fixture-client").str("id",id).text();
    r.site.delay = false; r.site.flush(); clock.pass(70000);
    r.sent();
    assert(!r.site.requests("/oauth/token") && pending(r.site).size() == 1);
    assert(value(saved).str("refresh") == "different-fixture");
  }
  // Shutdown cancels the replay but must keep the answer to a submitted refresh.
  Run closing; fail(closing);
  closing.site.secrets["https://staging.yougame.co/toy"] = R"({"refresh":"old-fixture","client":"fixture-client","id":"u-fixture","name":"Fixture"})";
  Clock ending;
  Host last(ending, closing.site, true, [](const std::string&) {});
  closing.site.delay = true;
  last.line(R"(yg {"id":1,"type":"hello","game":"toy"})");
  closing.site.flush();
  assert(closing.site.requests("/oauth/token") == 1);
  bool ended = false;
  last.end([&] { ended = true; });
  assert(!ended && pending(closing.site).size() == 1);
  closing.site.flush(); closing.sent();
  assert(ended && value(closing.site.secrets.begin()->second).str("refresh") == "fixture-refresh");

  Run r; fail(r);
  // Recover only after who() resolves an otherwise valid sign-in missing its id.
  r.site.secrets["https://staging.yougame.co/toy"] = R"({"refresh":"fixture-refresh","client":"fixture-client"})";
  Clock clock;
  Host host(clock, r.site, true, [](const std::string&) {});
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
    site.delay = false; site.flush();
    b.clock.pass(6000);
    assert(!site.requests("/api/replays/standalone?") && pending(site).empty());
  }
  Run a; a.start(); a.site.tickets = {noLocal};
  {
    Clock other;
    Replays b(other, a.site, "https://staging.yougame.co",
        [](bool, auto done) { done("fixture-access"); }, [] { return RecordRoom{"ghijkl", false}; });
    b.session("toy", "u-fixture");
    a.site.write("other.slp");
    other.pass(2000);
    a.end();
    a.sent(0);
    a.site.write("late.slp"); // even if the second copy exits between scans
  }
  a.end(); a.sent(0);
  assert(a.site.removes == 0 && pending(a.site).empty() && fs::exists(a.site.dir / "Replays" / "other.slp"));
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  a.file("ours.slp"); a.end(); a.sent();
  assert(a.site.asked.back().headers.front().second == "ours.slp" && a.site.removes == 1);
  a.replays.shutdown();
}
void extraResult() {
  Run r; r.room = {}; r.start();
  const auto match = field(1, "A");
  r.file("one.slp"); r.replays.result(match + field(2, "first")); r.clock.pass(4000);
  r.replays.result(match + field(2, "corrected"));
  r.file("two.slp"); r.replays.result(field(1, "B") + field(2, "second")); r.clock.pass(4000);
  assert(r.site.requests("/api/replays/standalone?") == 2);
  assert(r.site.asked.back().headers.front().second == "two.slp");
  assert(r.site.asked.back().url.find(sha256Hex(field(1, "B") + field(2, "second"))) != std::string::npos);
  for (bool outstanding : {false, true}) {
    Run wait; wait.room = {}; wait.start(); wait.file();
    wait.site.stands = {{404, R"({"code":"no_receipt"})"}, {500, ""}};
    wait.replays.result(match + field(2, "first")); wait.clock.pass(4000);
    wait.site.delay = outstanding;
    wait.clock.pass(12000);
    assert(wait.site.requests("/api/replays/standalone?") == 2);
    assert(pending(wait.site).front().str("state") == "waiting");
    const auto changed = match + field(2, "new");
    wait.replays.result(changed);
    wait.clock.pass(4000);
    wait.site.delay = false; wait.site.flush();
    wait.clock.pass(4000);
    assert(wait.site.requests("/api/replays/standalone?") == 3 && pending(wait.site).empty());
    assert(wait.site.asked.back().url.find(sha256Hex(changed)) != std::string::npos);
  }
}
void slowDeclaration() {
  Run r; r.room = {};
  r.site.declarations = {{429, "", 60}};
  r.start(); r.clock.pass(10000);
  r.site.write("finished.slp");
  r.replays.result(field(1, "late") + field(2, "result"));
  r.clock.pass(49000);
  assert(!r.site.scans && !r.site.requests("/api/replays/standalone?"));
  r.clock.pass(5000);
  assert(r.site.requests("/api/replays/standalone?") == 1 && pending(r.site).empty());
}
void contentionOnExit() {
  Run r; r.start(); r.file(); r.replays.matchOver();
  auto held = r.site.replayJournal(key);
  std::thread release([lock = std::move(held)]() mutable {
    std::this_thread::sleep_for(std::chrono::milliseconds(25)); lock = {};
  });
  r.replays.shutdown(); release.join();
  assert(pending(r.site).size() == 1 && !r.site.requests("/record/"));
  Run d; d.site.tickets = {noLocal}; d.start(); d.file();
  d.site.afterRead = [&] { assert(d.site.replayJournal(key).replace); };
  d.end(); d.sent(); assert(d.site.removes == 1);
}
void cooldown() {
  Run r; r.room = {}; r.start();
  r.site.stands = {{429, "", 60}};
  r.file("first.slp"); r.replays.receipt(std::string(64, 'a'), r.clock.at); r.clock.pass(4000);
  r.file("second.slp"); r.replays.receipt(std::string(64, 'b'), r.clock.at); r.clock.pass(4000);
  assert(r.site.requests("/api/replays/standalone?") == 1 && pending(r.site).size() == 2);
  { Launch second(r.site); second.clock.pass(30000); }
  r.clock.pass(50000);
  assert(r.site.requests("/api/replays/standalone?") == 1);
  r.clock.pass(8000);
  assert(r.site.requests("/api/replays/standalone?") >= 2);
}
void inaccessiblePending() {
  Run r; fail(r);
#ifdef _WIN32
  const auto path = r.site.dir / "Replays" / "match.slp";
  HANDLE held = CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  assert(held != INVALID_HANDLE_VALUE);
#endif
  r.site.inaccessible = true;
  { Launch retry(r.site); retry.clock.pass(30000); }
  assert(pending(r.site).size() == 1);
  Launch retry(r.site); r.sent();
#ifdef _WIN32
  CloseHandle(held);
#endif
  r.site.inaccessible = false;
  retry.clock.pass(4000); r.sent(2); assert(pending(r.site).empty());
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
  Site site;
  // Make a durable entry and temporarily hide the file from the
  // reader's first snapshot. It becomes visible after enumeration.
  {
    Launch writer(site);
    site.write("added.slp");
    writer.replays.receipt(std::string(64, 'a'), writer.clock.at);
    writer.replays.shutdown();
  }
  const auto file = site.dir / "Replays" / "added.slp";
  fs::rename(file, site.dir / "away");
  bool inserted = false;
  site.afterScan = [&] {
    if (inserted) return;
    inserted = true;
    fs::rename(site.dir / "away", file);
  };
  Clock clock;
  Replays reader(clock, site, "https://staging.yougame.co",
    [](bool, std::function<void(std::string)> done) { done("fixture-access"); }, [] { return RecordRoom{}; });
  reader.session("toy", "u-fixture");
  // The first scan predates the other writer's capture. Neither discard
  // nor send from that snapshot. A later complete scan can recover it.
  assert(inserted && pending(site).size() == 1 && !site.requests("/api/replays/standalone?"));
  clock.pass(2000);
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
  // A new file from another data root sharing the journal survives
  // the first answer even while the sender lock is held.
  Site other; other.journalDir = r.site.dir;
  Launch writer(other);
  auto busy = other.lock("replay-send-" + key);
  other.write("second.slp"); writer.clock.pass(2000);
  writer.replays.receipt(std::string(64, 'c'), writer.clock.at); writer.clock.pass(6000);
  assert(pending(r.site).size() == 2);
  r.site.flush(); assert(pending(r.site).size() == 1);
  busy.reset(); writer.clock.pass(4000);
  assert(other.requests("/api/replays/standalone?") == 1);
}
}
int main() {
  testUploadFailures();
  testBuildReplay(); signedMatches(); legacyResult(); signedRetry(); immediateQuit(); delayedWork(); removeOnly();
  extraResult(); slowDeclaration(); contentionOnExit(); cooldown(); inaccessiblePending();
  rules(); files(); profileRoot(); completion(); eligibility(); retries(); localAndSession(); receipts();
  competingReceipts(); slowScan(); staleScan(); openRematch(); firstAfterSignIn(); reusedName();
  failedAttemptWrite(); interruptedRetries(); guestContention(); finalBudget();
  localOnRetry(); recovery(); legacyJournal(); stale(); responses(); identity(); limits(); concurrent();
  std::cout << "replays_test: file safety, completion, rooms, retries, conflicts, local copies, sessions, receipt matches and launch recovery passed (offline)\n";
  return 0;
}
