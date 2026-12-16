#include "host.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

namespace ygonline {
namespace {
using V = json::Value;

constexpr int64_t TOKEN_MARGIN_MS = 60'000;
constexpr int LINE_MAX_BYTES = 200 * 1024;  // yougame.h YG__LOCAL_LINE_MAX

const Answer OFFLINE = Answer::bad("unreachable", "Couldn't reach YouGame. Check your connection.");
const Answer SIGNED_OUT = Answer::bad("signedOut", "Sign in to YouGame to play online.");
const Answer BUSY = Answer::bad("busy", "YouGame is busy. Try again in a moment.");

std::string encode(const std::string& text) {
  std::string out;
  char hex[4];
  for (const unsigned char c : text) {
    if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '_' || c == '.' || c == '~') {
      out += static_cast<char>(c);
    } else {
      std::snprintf(hex, sizeof hex, "%%%02X", c);
      out += hex;
    }
  }
  return out;
}
std::string form(std::initializer_list<std::pair<const char*, std::string>> fields) {
  std::string out;
  for (const auto& [key, value] : fields) out += (out.empty() ? "" : "&") + std::string(key) + "=" + encode(value);
  return out;
}
V parsed(const std::string& body) {
  auto v = json::parseLoose(body);
  return v && v->type == V::Type::Object ? std::move(*v) : V{};
}
std::string unhex(const std::string& s) {
  std::string out;
  for (size_t i = 0; i + 1 < s.size(); i += 2) {
    const auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    const int high = digit(s[i]), low = digit(s[i + 1]);
    if (high < 0 || low < 0) return {};
    out += static_cast<char>(high << 4 | low);
  }
  return s.size() % 2 ? std::string() : out;
}
std::string text(const V& v, const char* key) { return v.str(key).value_or(""); }

std::string hex(const std::string& bytes) {
  static const char HEX[] = "0123456789abcdef";
  std::string out;
  for (const unsigned char c : bytes) {
    out += HEX[c >> 4];
    out += HEX[c & 15];
  }
  return out;
}
// Match results. Every results log the build knows gets each receipt: YouGame's, the matchmaker's that made the match
// (OMC_SESSION's `results`), and YOUGAME_RESULTS_LOGS. Each (receipt, log) is a small file until that log has it.
const char* const RECEIPTS = "results";  // the queue's folder
const char* const RECEIPTS_LOCK = "results-queue";
constexpr size_t RESULTS_LOGS_MOST = 4;
constexpr size_t RECEIPTS_MOST = 64, RECEIPTS_BYTES_MOST = 2 * 1024 * 1024;
constexpr int64_t RECEIPT_DAYS_MS = 14LL * 24 * 3600 * 1000;
enum { LANDED, REFUSED, LATER };

// http(s) only, no account in it, nothing a header could split on.
bool goodLog(const std::string& url) {
  const size_t scheme = url.rfind("https://", 0) == 0 ? 8 : url.rfind("http://", 0) == 0 ? 7 : 0;
  if (!scheme || url.size() > 512) return false;
  for (const unsigned char c : url)
    if (c <= ' ' || c == 0x7f || c == '#') return false;
  const size_t end = std::min(url.find_first_of("/?", scheme), url.size());
  return end > scheme && url.find('@', scheme) >= end;
}
// The matchmaker's issuer.json names its log's base: the reference matchmaker serves "<base>/results" there and takes
// receipts at "<that>/receipts" (yougame-co/omc matchmaker/mm/server.go issuer, mm/results.go ServeHTTP).
std::string receiptsAt(std::string results) {
  while (!results.empty() && results.back() == '/') results.pop_back();
  const std::string tail = "/receipts";
  return results.size() >= tail.size() && results.compare(results.size() - tail.size(), tail.size(), tail) == 0 ? results : results + tail;
}
// After this many tries that didn't land: 30 s, 2 min, 10 min, an hour, then every 6 hours.
int64_t backoff(int tries) {
  static const int64_t WAIT[] = {30'000, 120'000, 600'000, 3'600'000, 21'600'000};
  return WAIT[std::min(std::max(tries, 1), 5) - 1];
}
int outcome(int status) {
  if (status / 100 == 2) return LANDED;
  // The log read it and said no: sending it again gets the same answer.
  if (status && status < 500 && status != 408 && status != 429) return REFUSED;
  return LATER;
}

// The site's own refusal, in its words.
Answer refusal(const HttpReply& reply, const V& body) {
  if (reply.status == 0) return OFFLINE;
  const std::string error = text(body, "error");
  if (reply.status == 503 && error.empty()) return BUSY;
  return Answer::bad(text(body, "code"), error.empty() ? "Couldn't go online. Try again." : error);
}
}  // namespace

Host::Host(Loop& loop, Platform& platform, bool staging, std::function<void(const std::string&)> say,
           std::string recordsData)
    : loop_(loop), platform_(platform), site_(staging ? "https://staging.yougame.co" : "https://yougame.co"),
      say_(std::move(say)), rooms_(loop, platform, [this](const std::string& object) { push(object); }),
      together_(loop, platform, site_, [this](bool fresh, Answered done) {
        token(fresh, [this, player = player_, done](Answer a) {
          if (player != player_) return done(SIGNED_OUT);
          if (a.ok) a.result = access_;
          done(std::move(a));
        });
      }, [this](const std::string& object) { push(object); }), playerKeys_(loop, platform, site_),
      replays_(loop, platform, site_, [this](bool fresh, std::function<void(std::string)> done) {
        token(fresh, [this, player = player_, done](Answer a) { done(a.ok && player == player_ ? access_ : ""); });
      }, [this] { return rooms_.recordRoom(); }, &playerKeys_),
      recordsData_(std::move(recordsData)),
      replaysOff_(recordsData_.empty() || platform.env("ORCA_BO_MODE") == "1" ||
                  !platform.env("OMC_OUT").empty() || !platform.env("OMC_REPLAY").empty() ||
                  !platform.env("OMC_RECORD").empty() || !platform.env("YG_INPUT").empty() ||
                  platform.env("ORCA_TEST_COMMANDS") == "1" ||
                  !platform.env("YOUGAME_GAME").empty() || platform.env("YOUGAME_STDIO") == "1") {
  anonymousId_ = hex(platform_.random(16));
  // Results an earlier run couldn't send go out once this one is under way.
  loop_.post([this] { receiptsLater(10'000); });
}
Host::~Host() = default;

void Host::end(std::function<void()> done) {
  replays_.shutdown();
  code_ = {};
  rooms_.end();
  together_.end();
  waiting_.clear();
  if (held_) ended_ = std::move(done);
  else if (done) done();
}

void Host::answer(int64_t id, const Answer& a, int retryAfter) {
  Object o;
  o.num("re", id).flag("ok", a.ok);
  if (a.ok) {
    o.raw("result", a.result);
  } else {
    o.str("error", a.error);
    if (!a.code.empty()) o.str("code", a.code);
    if (!a.field.empty()) o.str("field", a.field);
    if (retryAfter > 0) o.num("retryAfter", retryAfter);
    for (const auto& [key, value] : a.more) o.raw(key, value);
  }
  say_("yg " + o.text() + "\n");
}
void Host::push(const std::string& object) { say_("yg {\"push\":" + object + "}\n"); }

void Host::line(const std::string& line) {
  const size_t start = line.find('{');
  if (line.rfind("yg ", 0) != 0 || start == std::string::npos) return;
  const size_t last = line.find_last_not_of("\r\n");
  const V m = parsed(line.substr(start, last + 1 - start));
  const auto id = m.integer("id", 1, 9007199254740991);
  if (!id) {
    // Orca writes these hints as whole lines, outside the request/answer protocol.
    if (!replaysOff_ && !m.get("id")) {
      if (auto state = m.integer("match", 0, 1)) {
        if (*state) replays_.matchStarted();
        else replays_.matchOver();
      } else if (m.get("omr")) {
        replays_.saved(text(m, "omr"), text(m, "sha256"));
      }
    }
    // yougame.h puts the id first: a request nobody can read is still answered.
    if (line.compare(start, 6, "{\"id\":") == 0)
      if (const long long n = std::atoll(line.c_str() + start + 6); n > 0) answer(n, Answer::bad("badRequest", "YouGame couldn't read this."));
    return;
  }
  const std::string type = text(m, "type");
  const auto done = [this, id = *id](const Answer& a) { answer(id, a); };

  if (type.rfind("net", 0) == 0 || type.rfind("direct", 0) == 0) return rooms_.request(type, m, done);
  if (type == "hello") {
    if (slug_.empty()) {
      slug_ = text(m, "game");
      version_ = copyVersion(text(m, "version"));
      load();
    }
    if (slug_.empty()) return done(Answer::bad("badRequest", "Say which game this is."));
    done(Answer::good(hello()));
    // A sign-in kept without its player's name (the site was away just then): asked once more.
    if (!refresh_.empty() && (playerName_.empty() || playerId_.empty()) && !askedName_) {
      askedName_ = true;
      who([this] { if (!playerName_.empty()) push(R"({"type":"netReady"})"); });
    }
    return;
  }
  // Needs no hello and no sign-in: with the app open, the app had the hello (online.cpp, connects).
  if (type == "matchReceipt") {
    const std::string bytes = unhex(text(m, "receipt"));
    return bytes.empty() || bytes.size() > 32768 ? done(Answer::bad("badRequest", "Expected the match's receipt, in hex.")) : matchReceipt(bytes, done);
  }
  if (slug_.empty()) return done(Answer::bad("badRequest", "Say hello first."));
  // Ordered after the finder's final result and saved-file notice. Acknowledge only after capture.
  if (!replaysOff_ && type == "replayDrain") {
    replays_.shutdown();
    return done(Answer::good("{}"));
  }
  if (type == "signIn") return signIn(done);
  if (type == "signOut") return signOut(done);
  if (type == "playerSeat") return playerSeat(m, done);
  if (type == "together") {
    if (refresh_.empty()) return done(SIGNED_OUT);
    return together_.request(slug_, m, done);
  }
  if (type == "gameState") return done(Answer::good("{}"));
  if (type == "mpTicket") {
    if (refresh_.empty()) return done(SIGNED_OUT);
    return ticket(m, 0, false, [this, id = *id](const Answer& a, int retryAfter) { answer(id, a, retryAfter); });
  }
  // yougame.h then opens the feedback page in the browser.
  if (type == "openFeedback") return done(Answer::bad("notAvailable", "Open the YouGame app to use this."));
  done(Answer::bad("notYet", "Open the YouGame app to use this."));
}

// The app's answers and pushes as the game hears them ({"re":N,"ok":true,"result":{...}}, {"push":{...}}).
int Host::leaves(const std::string& said) {
  if (said.find("\"netBroker\"") == std::string::npos) return -1;
  const V m = parsed(said.substr(std::min(said.find('{'), said.size())));
  const V* in = m.get("result");
  if (const V* push = m.get("push")) in = push->get("result");
  const V* broker = in ? in->get("netBroker") : nullptr;
  if (!broker) return -1;
  return broker->integer("own", 1, 1) ? 1 : 0;
}
bool Host::concerns(const std::string& said) {
  for (const char* key : {"\"netBroker\"", "\"ticket\"", "\"netEnd\""})
    if (said.find(key) != std::string::npos) return true;
  return false;
}
void Host::heard(const std::string& said) {
  // A locally linked app owns the hello and the account, even when it delegates the room socket.
  if (!replaysOff_) {
    replaysOff_ = true;
    replays_.stop();
  }
  const V m = parsed(said.substr(std::min(said.find('{'), said.size())));
  const V* in = m.get("result");
  if (const V* push = m.get("push")) {
    if (text(*push, "type") == "netEnd") return rooms_.end();
    in = push->get("result");
  }
  if (!in) return;
  if (const V* broker = in->get("netBroker")) {
    const V* direct = broker->get("direct");
    rooms_.relayOnly(direct && direct->flag("relayOnly") == true);
  }
  if (!text(*in, "ticket").empty()) rooms_.remember(*in);
}

std::string Host::hello() const {
  Object o;
  o.num("v", 1).flag("app", false).flag("signedIn", !refresh_.empty()).num("lineMax", LINE_MAX_BYTES).num("playerSeat", 1).num("matchReceipt", 1);
  Object game;
  game.str("slug", slug_);
  if (!clientId_.empty()) game.str("id", clientId_);
  o.raw("game", game.text());
  if (!refresh_.empty() && !playerName_.empty())
    o.raw("player", Object().str("id", playerId_).str("name", playerName_).text()).flag("nameShared", true);
  else
    o.raw("player", "null");
  if (!refresh_.empty()) o.raw("together", Together::hello());
  return o.raw("netBroker", rooms_.hello()).text();
}

// The sign-in, kept between starts -----------------------------------------------------------------

V Host::kept() { return parsed(platform_.loadSecret(site_ + "/" + slug_)); }
void Host::load() {
  const V v = kept();
  refresh_ = text(v, "refresh");
  clientId_ = text(v, "client");
  playerId_ = text(v, "id");
  playerName_ = text(v, "name");
  if (!replaysOff_) replays_.session(slug_, refresh_.empty() ? "" : playerId_, recordsData_);
}
// Another copy of the game may have refreshed since: the kept token is then the good one, and using the old one would
// end the sign-in for both. False: the other copy signed in as someone else.
bool Host::adopt() {
  const V v = kept();
  const std::string refresh = text(v, "refresh"), id = text(v, "id");
  if (refresh.empty() || refresh == refresh_) return true;
  // A new sign-in is saved before who() identifies it. Never pair that refresh with our old ID.
  if (id.empty() || id != playerId_) return false;
  refresh_ = refresh;
  return true;
}
void Host::save() {
  platform_.saveSecret(site_ + "/" + slug_, Object().str("refresh", refresh_).str("client", clientId_)
                                                .str("id", playerId_).str("name", playerName_).text());
}
void Host::forget() {
  replays_.stop();
  together_.end("account");
  if (text(kept(), "refresh") == refresh_) platform_.saveSecret(site_ + "/" + slug_, "");
  ++player_;
  refresh_.clear();
  access_.clear();
  playerId_.clear();
  playerName_.clear();
}

bool Host::takeTokens(const std::string& body) {
  const V v = parsed(body);
  const std::string access = text(v, "access_token"), refresh = text(v, "refresh_token");
  if (access.empty() || refresh.empty()) return false;
  // Kept before the new access token is used: the old refresh token is spent.
  refresh_ = refresh;
  save();
  access_ = access;
  accessUntil_ = loop_.now() + v.integer("expires_in", 60, 86400).value_or(3600) * 1000 - TOKEN_MARGIN_MS;
  return true;
}

void Host::client(Ready done) {
  if (!clientId_.empty()) return done(Answer::good(""));
  HttpRequest r;
  r.url = site_ + "/oauth/game-client?game=" + encode(slug_);
  platform_.http(r, [this, done](HttpReply reply) {
    const V v = parsed(reply.body);
    clientId_ = reply.status == 200 ? text(v, "client_id") : "";
    if (!clientId_.empty()) return done(Answer::good(""));
    if (reply.status == 0) return done(OFFLINE);
    if (reply.status == 429 || reply.status >= 500) return done(BUSY);
    done(Answer::bad("notAvailable", "This game isn't on YouGame right now."));
  });
}

// Signing in: YouGame's page in the player's browser -------------------------------------------------

void Host::signIn(Answered done) {
  if (!refresh_.empty()) return done(Answer::bad("alreadySignedIn", "You're already signed in to YouGame."));
  if (starting_) return done(Answer::bad("busy", "Your browser is opening."));
  // Asked again while the page waits: the same page, not a second code.
  if (!code_.device.empty() && loop_.now() < code_.until) {
    platform_.openBrowser(code_.page);
    return done(Answer::good(code_.opened));
  }
  starting_ = true;
  client([this, done](const Answer& a) {
    if (a.ok) return startSignIn(done);
    starting_ = false;
    done(a);
  });
}

void Host::startSignIn(Answered done) {
  HttpRequest r;
  r.method = "POST";
  r.url = site_ + "/oauth/device_authorization";
  r.type = "application/x-www-form-urlencoded";
  r.body = form({{"client_id", clientId_}, {"scope", "player"}});
  platform_.http(r, [this, done](HttpReply reply) {
    starting_ = false;
    const V v = parsed(reply.body);
    Code code;
    code.device = text(v, "device_code");
    code.user = text(v, "user_code");
    code.page = text(v, "verification_uri_complete");
    if (reply.status != 200 || code.device.empty() || code.page.rfind(site_ + "/", 0) != 0)
      return done(reply.status == 0 ? OFFLINE : reply.status == 429 || reply.status >= 500 ? BUSY
                  : Answer::bad("signInFailed", "Couldn't start the sign-in. Try again."));
    const int64_t expires = v.integer("expires_in", 30, 3600).value_or(600);
    code.until = loop_.now() + expires * 1000;
    code.interval = v.integer("interval", 1, 120).value_or(5) * 1000;
    code.run = ++runs_;
    const bool opened = platform_.openBrowser(code.page);
    // No browser: the game can show the code, for the player to type on any device.
    code.opened = opened ? R"({"opened":true,"where":"browser"})"
                         : Object().flag("opened", false).str("where", "code")
                               .raw("code", Object().str("user_code", code.user).str("verify_url", text(v, "verification_uri"))
                                                .str("qr_text", code.page).num("expires_in", expires).text()).text();
    code_ = code;
    loop_.after(code_.interval, [this, run = code.run] { if (code_.run == run) poll(); });
    done(Answer::good(code_.opened));
  });
}

void Host::signInOver(const char* type) {
  code_ = {};
  push(Object().str("type", type).text());
}

void Host::poll() {
  if (code_.device.empty()) return;
  if (loop_.now() >= code_.until) return signInOver("signInExpired");
  HttpRequest r;
  r.method = "POST";
  r.url = site_ + "/oauth/token";
  r.type = "application/x-www-form-urlencoded";
  r.body = form({{"grant_type", "urn:ietf:params:oauth:grant-type:device_code"}, {"device_code", code_.device}, {"client_id", clientId_}});
  platform_.http(r, [this, run = code_.run](HttpReply reply) {
    if (code_.run != run || code_.device.empty()) return;
    if (reply.status == 200) {
      if (!takeTokens(reply.body)) return signInOver("signInFailed");
      code_ = {};
      platform_.log("signed in");
      return who([this] {
        push(R"({"type":"signedIn"})");
        push(R"({"type":"netReady"})");  // yougame.h asks hello again: the player's name is in it
      });
    }
    const V v = parsed(reply.body);
    const std::string error = text(v, "error");
    int64_t wait = code_.interval;
    if (reply.status == 400 && error == "slow_down")
      wait = code_.interval = v.integer("interval", 1, 120).value_or(code_.interval / 1000 + 5) * 1000;
    else if (reply.status == 400 && error == "expired_token")
      return signInOver("signInExpired");
    else if (reply.status == 400 && error != "authorization_pending")
      return signInOver("signInFailed");
    else if (reply.status == 401)
      return signInOver("signInFailed");
    else if (reply.retryAfter > 0)
      wait = std::max<int64_t>(wait, reply.retryAfter * 1000LL);
    loop_.after(wait, [this, run] { if (code_.run == run) poll(); });
  });
}

void Host::signOut(Answered done) {
  if (refresh_.empty()) return done(Answer::good("{}"));
  adopt();
  HttpRequest r;
  r.method = "POST";
  r.url = site_ + "/oauth/revoke";
  r.type = "application/x-www-form-urlencoded";
  r.body = form({{"token", refresh_}, {"client_id", clientId_}});
  rooms_.end();
  forget();
  platform_.http(r, [](HttpReply) {});
  done(Answer::good("{}"));
  push(R"({"type":"signedOut"})");
}

// Match results -------------------------------------------------------------------------------------

// The result both players' machines signed, for every results log. Needs no account: the signatures are in it. Each
// log's copy is on disk before the first try, so a blocked or offline log loses nothing; YouGame's first answer goes to
// the game, and the other logs never hold it up.
void Host::matchReceipt(const std::string& bytes, Answered done) {
  const std::string id = sha256Hex(bytes).substr(0, 16), receipt = hex(bytes);
  const int64_t now = loop_.wall();
  std::vector<Receipt> all;
  for (const std::string& url : resultsLogs()) {
    Receipt r;
    r.name = id + "-" + sha256Hex(url).substr(0, 8);
    r.url = url;
    r.hex = receipt;
    r.added = r.next = now;
    keepReceipt(r, true);
    all.push_back(std::move(r));
  }
  loadReceipts();  // the caps hold
  platform_.log("match result: " + std::to_string(all.size()) + " results logs");
  auto open = std::make_shared<std::set<std::string>>();
  for (const Receipt& r : all) open->insert(r.name);
  const std::string yougame = all.front().name;
  // Live has already verified the signatures. Keep the existing results queue independent of recording.
  if (!replaysOff_) replays_.result(bytes);
  for (const Receipt& r : all) {
    sendReceipt(r, [open, name = r.name, yougame, done](int result, int status) {
      if (result != LATER) open->erase(name);
      if (name != yougame) return;
      const int left = static_cast<int>(open->size());
      Answer a;
      if (result == LANDED) {
        Object o;
        o.flag("added", status == 201);
        if (left) o.num("queued", left);
        a = Answer::good(o.text());
      } else {
        a = result == REFUSED ? Answer::bad(status == 400 ? "badRequest" : "notAvailable", "YouGame didn't take this match's result.")
                              : Answer::bad("unavailable", "YouGame can't be reached.");
        if (left) a.more.push_back({"queued", std::to_string(left)});
      }
      done(a);
    });
  }
}

std::vector<std::string> Host::resultsLogs() {
  std::vector<std::string> out{site_ + "/api/results/receipts"};
  const auto add = [&out](const std::string& url) {
    if (out.size() < RESULTS_LOGS_MOST && goodLog(url) && std::find(out.begin(), out.end(), url) == out.end()) out.push_back(url);
  };
  // The open matchmaker client's hand-off, when it made this match.
  if (const std::string path = platform_.env("OMC_SESSION"); !path.empty()) {
    const V session = parsed(platform_.readFile(path, 256 * 1024));
    std::string results = text(session, "results");
    if (const V* issuer = session.get("issuer"); results.empty() && issuer) results = text(*issuer, "results");
    if (goodLog(results)) add(receiptsAt(results));
  }
  // The build's own list: whole receipts URLs, split by commas or spaces.
  const std::string more = platform_.env("YOUGAME_RESULTS_LOGS");
  for (size_t at = 0; at < more.size();) {
    const size_t end = std::min(more.find_first_of(", \t\r\n", at), more.size());
    if (end > at) add(more.substr(at, end - at));
    at = end + 1;
  }
  return out;
}

void Host::sendReceipt(Receipt r, std::function<void(int, int)> done) {
  sending_.insert(r.name);
  HttpRequest q;
  q.method = "POST";
  q.url = r.url;
  q.type = "application/octet-stream";
  q.body = unhex(r.hex);
  q.plain = true;  // a matchmaker's log may be on a private network; no token goes with it
  platform_.http(q, [this, r, done](HttpReply reply) mutable {
    sending_.erase(sending_.find(r.name));
    const int result = outcome(reply.status);
    if (result == LATER) {
      ++r.tries;
      const int64_t wait = std::min<int64_t>(std::max<int64_t>(backoff(r.tries), reply.retryAfter * 1000LL), backoff(5));
      r.next = loop_.wall() + wait;
      keepReceipt(r, false);
      receiptsLater(wait);
    } else {
      dropReceipt(r.name);
      if (result == REFUSED) platform_.log("match result: a results log refused it, " + std::to_string(reply.status));
    }
    if (done) done(result, reply.status);
  });
}

// fresh: a new receipt. Otherwise only one still on disk is written again: another copy of the game may have sent it.
void Host::keepReceipt(const Receipt& r, bool fresh) {
  if (const auto it = unsaved_.find(r.name); it != unsaved_.end()) {
    it->second = r;
    return;
  }
  if (!fresh && platform_.loadQueued(RECEIPTS, r.name).empty()) return;
  const std::string body = Object().str("url", r.url).str("receipt", r.hex).num("added", r.added)
                               .num("tries", r.tries).num("next", r.next).text();
  if (!platform_.saveQueued(RECEIPTS, r.name, body)) unsaved_[r.name] = r;
}
void Host::dropReceipt(const std::string& name) {
  unsaved_.erase(name);
  platform_.dropQueued(RECEIPTS, name);
}

// Everything waiting, oldest first, within the caps: 14 days, 64 receipts, 2 MB. Anything else is let go.
std::vector<Host::Receipt> Host::loadReceipts() {
  struct Kept {
    Receipt r;
    size_t bytes;
    bool disk;
  };
  std::vector<Kept> all;
  const int64_t now = loop_.wall();
  for (const std::string& name : platform_.queued(RECEIPTS)) {
    if (unsaved_.count(name)) continue;
    const std::string body = platform_.loadQueued(RECEIPTS, name);
    const V v = parsed(body);
    Receipt r;
    r.name = name;
    r.url = text(v, "url");
    r.hex = text(v, "receipt");
    r.added = v.integer("added", 1, INT64_MAX).value_or(0);
    r.next = v.integer("next", 0, INT64_MAX).value_or(0);
    r.tries = static_cast<int>(v.integer("tries", 0, 1'000'000).value_or(0));
    const std::string bytes = unhex(r.hex);
    if (!goodLog(r.url) || bytes.empty() || bytes.size() > 32768 || !r.added || now - r.added > RECEIPT_DAYS_MS) {
      if (!sending_.count(name)) platform_.dropQueued(RECEIPTS, name);
      continue;
    }
    all.push_back({std::move(r), body.size(), true});
  }
  for (auto it = unsaved_.begin(); it != unsaved_.end();) {
    if (now - it->second.added > RECEIPT_DAYS_MS) it = unsaved_.erase(it);
    else all.push_back({it++->second, 0, false});
  }
  std::sort(all.begin(), all.end(), [](const Kept& a, const Kept& b) { return a.r.added != b.r.added ? a.r.added > b.r.added : a.r.name < b.r.name; });
  std::vector<Receipt> out;
  size_t bytes = 0, dropped = 0;
  for (Kept& k : all) {
    bytes += k.bytes ? k.bytes : k.r.hex.size() + k.r.url.size();
    if (out.size() < RECEIPTS_MOST && bytes <= RECEIPTS_BYTES_MOST) {
      out.push_back(std::move(k.r));
    } else {
      ++dropped;
      dropReceipt(k.r.name);
    }
  }
  if (dropped) platform_.log("match results: " + std::to_string(dropped) + " over the queue's limits let go");
  std::reverse(out.begin(), out.end());
  return out;
}

// One copy of the game sends what is waiting, one receipt at a time.
void Host::drainReceipts() {
  drainTimer_ = 0;
  if (draining_) return;
  std::shared_ptr<void> held = platform_.lock(RECEIPTS_LOCK);
  if (!held) return receiptsLater(60'000);  // another copy has them
  const int64_t now = loop_.wall();
  auto due = std::make_shared<std::vector<Receipt>>();
  for (Receipt& r : loadReceipts())
    if (r.next <= now && !sending_.count(r.name)) due->push_back(std::move(r));
  if (due->empty()) return planReceipts();
  platform_.log("match results: sending " + std::to_string(due->size()) + " kept for later");
  draining_ = true;
  drainNext(due, 0, std::move(held));
}
void Host::drainNext(std::shared_ptr<std::vector<Receipt>> due, size_t at, std::shared_ptr<void> held) {
  while (at < due->size() && sending_.count((*due)[at].name)) ++at;
  if (at >= due->size()) {
    draining_ = false;
    held.reset();
    return planReceipts();
  }
  sendReceipt((*due)[at], [this, due, at, held](int, int) { drainNext(due, at + 1, held); });
}
// The next try, for the soonest receipt that waits.
void Host::planReceipts() {
  const int64_t now = loop_.wall();
  int64_t soonest = -1;
  for (const Receipt& r : loadReceipts())
    if (!sending_.count(r.name) && (soonest < 0 || r.next < soonest)) soonest = r.next;
  if (soonest >= 0) receiptsLater(std::max<int64_t>(soonest - now, 1000));
}
void Host::receiptsLater(int64_t ms) {
  const int64_t at = loop_.now() + ms;
  if (drainTimer_ && drainAt_ <= at) return;
  if (drainTimer_) loop_.cancel(drainTimer_);
  drainAt_ = at;
  drainTimer_ = loop_.after(ms, [this] { drainReceipts(); });
}

void Host::playerSeat(const V& m, Answered done) {
  if (!PlayerKeys::valid(m)) return done(Answer::bad("badRequest", "Expected a profile and a session public key."));
  const int64_t deadline = loop_.now() + 3000;
  const auto ready = [this, m, done, deadline] {
    // A test build, or a program YouGame doesn't know, plays with the guest key: its results stay off the player's account.
    const bool identified = !m.flag("guest").value_or(false) && !refresh_.empty() &&
                            playerId_.size() > 2 && playerId_.rfind("u-", 0) == 0 && !buildId_.empty();
    const bool own = identified && !testBuild_;
    // A test guest can prove it played this file, but never asks for an account voucher.
    const bool test = identified && testBuild_ && !standIn_ && !replaysOff_;
    const auto scope = test ? sha256Hex(site_ + '\0' + slug_ + '\0' + buildId_ + '\0' +
                                        playerId_.substr(2) + '\0' + text(m, "profile")) : "";
    const std::string account = own ? playerId_.substr(2) : "";  // without its "u-"
    playerKeys_.seat(slug_, m, account, [this, player = player_](std::string body, std::function<void(HttpReply)> reply) {
      token(false, [this, player, body, reply](Answer a) {
        if (!a.ok || player != player_) return reply({});
        auto v = parsed(body);
        Object o;
        o.str("slug", slug_);
        for (const char* f : {"profile", "player", "proof"}) o.str(f, text(v, f));
        o.num("time", v.integer("time", 0, INT64_MAX).value_or(0));
        HttpRequest r;
        r.method = "POST";
        r.url = site_ + "/api/results/voucher";
        r.type = "application/json";
        r.body = o.text();
        r.bearer = access_;
        platform_.http(r, [this, player, reply](HttpReply r) { reply(player == player_ ? r : HttpReply{}); });
      });
    }, [this, own, scope, player = player_, done](Answer answer) {
      if (!scope.empty() && (replaysOff_ || player != player_)) return done(SIGNED_OUT);
      if (!replaysOff_ && player == player_ && (own || !scope.empty()) && answer.ok) {
        replays_.seat(unhex(text(parsed(answer.result), "player")), scope);
        if (own) answer.result.insert(1, R"("accountSeat":true,)");
      }
      done(std::move(answer));
    }, deadline - loop_.now(), scope);
  };
  if (refresh_.empty() || m.flag("guest").value_or(false)) return ready();
  auto asked = std::make_shared<bool>(false);
  const auto once = [asked, ready] { if (!*asked) { *asked = true; ready(); } };
  const auto timer = loop_.after(3000, once);
  build([this, timer, once](const Answer& known) {
    const auto go = [this, timer, once] { loop_.cancel(timer); once(); };
    if (!known.ok || !playerId_.empty()) return go();
    who(go);
  });
}

// The player's name and id, as the site gives them. Signed in stands either way.
void Host::who(std::function<void()> done) {
  token(false, [this, done](const Answer& a) {
    if (!a.ok) return done();
    HttpRequest r;
    r.url = site_ + "/api/multiplayer/code";
    r.bearer = access_;
    platform_.http(r, [this, done, player = player_](HttpReply reply) {
      const V v = parsed(reply.body);
      if (reply.status == 200 && player == player_ && !refresh_.empty() && !text(v, "account").empty()) {
        playerId_ = "u-" + text(v, "account");
        playerName_ = text(v, "name");
        if (!replaysOff_) replays_.session(slug_, playerId_, recordsData_);
        // Not kept while another copy writes: the next start asks again.
        if (const auto held = platform_.lock(site_ + "/" + slug_); held && adopt()) save();
      }
      done();
    });
  });
}

// Good when access_ works now. One refresh at a time.
void Host::token(bool fresh, Ready done) {
  if (refresh_.empty()) return done(SIGNED_OUT);
  if (!fresh && !access_.empty() && loop_.now() < accessUntil_) return done(Answer::good(""));
  waiting_.push_back(std::move(done));
  if (waiting_.size() == 1) refresh(0);
}

void Host::refresh(int waited) {
  client([this, waited](const Answer& a) {
    if (!a.ok) return refreshed(a);
    if (refresh_.empty()) return refreshed(SIGNED_OUT);
    held_ = platform_.lock(site_ + "/" + slug_);
    if (!held_) {  // another copy of the game is refreshing
      if (waited >= 80) return refreshed(BUSY);
      loop_.after(250, [this, waited] { refresh(waited + 1); });
      return;
    }
    if (!adopt()) {
      forget();
      push(R"({"type":"signedOut"})");  // the game learns now, not at its next request
      return refreshed(SIGNED_OUT);
    }
    spend(0);
  });
}
void Host::spend(int tries) {
  if (refresh_.empty()) return refreshed(SIGNED_OUT);
  HttpRequest r;
  r.method = "POST";
  r.url = site_ + "/oauth/token";
  r.type = "application/x-www-form-urlencoded";
  r.body = form({{"grant_type", "refresh_token"}, {"refresh_token", refresh_}, {"client_id", clientId_}});
  platform_.http(r, [this, tries, used = refresh_](HttpReply reply) {
    if (refresh_ != used) return refreshed(refresh_.empty() ? SIGNED_OUT : OFFLINE);  // signed out meanwhile
    if (reply.status == 200) return refreshed(takeTokens(reply.body) ? Answer::good("") : OFFLINE);
    // A lost answer may have spent the token: the site takes it once more within a minute.
    if (reply.status == 0 && tries == 0) {
      loop_.after(1000, [this] { spend(1); });
      return;
    }
    if (reply.status == 400 && text(parsed(reply.body), "error") == "invalid_grant") {
      forget();
      push(R"({"type":"signedOut"})");  // the game learns now, not at its next request
      return refreshed(SIGNED_OUT);
    }
    refreshed(reply.status == 0 ? OFFLINE : reply.status == 401 ? Answer::bad("notAvailable", "This game isn't on YouGame right now.") : BUSY);
  });
}
void Host::refreshed(const Answer& a) {
  held_.reset();
  if (ended_) ended_();
  std::vector<Ready> waiting;
  waiting.swap(waiting_);
  for (const Ready& ready : waiting) ready(a);
}

// Finding a match ----------------------------------------------------------------------------------

// This machine as the site names a build's system (desktop/src/outside-build.ts hostSystem); null on one it has none for.
const char* Host::hostSystem() {
#if defined(_WIN32)
#define YG_OS "windows"
#elif defined(__APPLE__)
#define YG_OS "macos"
#elif defined(__linux__)
#define YG_OS "linux"
#endif
#if defined(__x86_64__) || defined(_M_X64)
#define YG_CPU "x64"
#elif defined(__aarch64__) || defined(_M_ARM64)
#define YG_CPU "arm64"
#endif
#if defined(YG_OS) && defined(YG_CPU)
  return YG_OS "-" YG_CPU;
#else
  return nullptr;
#endif
#undef YG_OS
#undef YG_CPU
}

// The game's version as the site may be told it (outside-build.ts copyVersionOf): trimmed, printable ASCII, 1 to 64.
std::string Host::copyVersion(const std::string& v) {
  const size_t a = v.find_first_not_of(" \t\r\n"), b = v.find_last_not_of(" \t\r\n");
  if (a == std::string::npos) return "";
  std::string t = v.substr(a, b + 1 - a);
  if (t.size() > 64) return "";
  for (unsigned char c : t)
    if (c < 0x20 || c > 0x7e) return "";
  return t;
}

void Host::build(Ready done) {
  if (!buildId_.empty()) return done(Answer::good(""));
  const std::string sha = platform_.programSha256();
  const Answer unknown = Answer::bad("unknown_build", "YouGame doesn't recognise this copy. Get the game from its page, then try again.");
  if (sha.empty()) return done(unknown);
  HttpRequest r;
  r.url = site_ + "/api/native/builds/by-file?slug=" + encode(slug_) + "&sha256=" + sha;
  // As the app's own lookup sends them (desktop/src/outside-build.ts): with the game's version and this machine's
  // system the site can name the listing's build for a copy no build row names, so an older copy hears
  // "update to play online" from the ticket route instead of "doesn't recognise this copy".
  if (!version_.empty()) r.url += "&version=" + encode(version_);
  if (const char* system = hostSystem()) r.url += "&system=" + std::string(system);
  platform_.http(r, [this, done, unknown](HttpReply reply) {
    if (reply.status == 200) {
      const V v = parsed(reply.body);
      buildId_ = text(v, "build_id");
      testBuild_ = v.flag("test_build").value_or(false);
      standIn_ = text(v, "by") == "listing";
      replays_.build(standIn_ ? "" : buildId_);
    }
    if (!buildId_.empty()) return done(Answer::good(""));
    // 410: a newer build took this one's place (the app's build_replaced).
    if (reply.status == 410)
      return done(Answer::bad("build_replaced", "This copy is out of date. Get the newest one from its page to play online."));
    done(reply.status == 0 ? OFFLINE : reply.status == 404 ? unknown : BUSY);
  });
}

void Host::ticket(const V& m, int tries, bool fresh, std::function<void(Answer, int)> done) {
  build([=](const Answer& known) {
    if (!known.ok) return done(known, 0);
    token(fresh, [=](const Answer& ready) {
      if (!ready.ok) return done(ready, 0);
      // The page's own request for a native game (web/src/components/Player.tsx, "mpTicket").
      Object o;
      o.str("slug", slug_).str("native_build", buildId_).str("player_id", anonymousId_).str("name", playerName_.empty() ? "Player" : playerName_);
      o.flag("anonymous", false).str("queue", m.flag("ranked").value_or(false) ? "ranked" : "casual");
      for (const char* key : {"links_flag", "players", "mode", "lobby", "public", "direct", "room"})
        if (const V* value = m.get(key)) o.raw(key, dump(*value));
      if (text(m, "afterMatch") == "stay") o.str("after_match", "stay");
      HttpRequest r;
      r.method = "POST";
      r.url = site_ + "/api/multiplayer/ticket";
      r.type = "application/json";
      r.body = o.text();
      r.bearer = access_;
      platform_.http(r, [=, player = player_](HttpReply reply) {
        if (player != player_) return done(SIGNED_OUT, 0);  // signed out while the site answered
        const V v = parsed(reply.body);
        if (reply.status == 200 && !text(v, "ticket").empty()) {
          Object out;
          for (const char* key : {"url", "ticket", "room", "queue", "rating", "rank", "ice", "server", "world", "playlist", "reason",
                                  "bestOf", "winsRequired", "rulesVersion", "direct", "tourney"})
            if (const V* value = v.get(key)) out.raw(key, dump(*value));
          const V* ticketPlayer = v.get("player");
          out.raw("player", Object().str("id", ticketPlayer ? text(*ticketPlayer, "id") : "").text());
          rooms_.remember(v);
          return done(Answer::good(out.text()), 0);
        }
        // An access token that ended early: one fresh one.
        if (reply.status == 401 && !fresh) return ticket(m, tries, true, done);
        if (reply.status == 503 && text(v, "code") == "busy" && tries < 2) {
          loop_.after(1000 * (tries + 1), [=] { ticket(m, tries + 1, false, done); });
          return;
        }
        Answer why = refusal(reply, v);
        if (reply.status == 401) why = SIGNED_OUT;
        platform_.log("match refused: " + std::to_string(reply.status) + " " + why.code);
        int after = reply.retryAfter;
        for (const char* key : {"retryAfter", "retry_after"})
          if (const auto n = v.integer(key, 1, 86400)) after = static_cast<int>(*n);
        done(why, after);
      });
    });
  });
}
}  // namespace ygonline
