#include "host.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>

#include "omc_sign.hpp"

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

// The site's own refusal, in its words.
Answer refusal(const HttpReply& reply, const V& body) {
  if (reply.status == 0) return OFFLINE;
  const std::string error = text(body, "error");
  if (reply.status == 503 && error.empty()) return BUSY;
  return Answer::bad(text(body, "code"), error.empty() ? "Couldn't go online. Try again." : error);
}
}  // namespace

Host::Host(Loop& loop, Platform& platform, bool staging, std::function<void(const std::string&)> say, bool appStarted)
    : loop_(loop), platform_(platform), site_(staging ? "https://staging.yougame.co" : "https://yougame.co"),
      say_(std::move(say)), rooms_(loop, platform, [this](const std::string& object) { push(object); }),
      together_(loop, platform, site_, [this](bool fresh, Answered done) {
        token(fresh, [this, player = player_, done](Answer a) {
          if (player != player_) return done(SIGNED_OUT);
          if (a.ok) a.result = access_;
          done(std::move(a));
        });
      }, [this](const std::string& object) { push(object); }), playerKeys_(loop, platform, site_, [this] { return wallClock ? wallClock() : int64_t(std::time(nullptr)); }),
      replays_(loop, platform, site_, [this](bool fresh, std::function<void(std::string)> done) {
        token(fresh, [this, player = player_, done](Answer a) { done(a.ok && player == player_ ? access_ : ""); });
      }, [this] { return rooms_.recordRoom(); }, &playerKeys_), appStarted_(appStarted) {
  replays_.importResult = [this](const std::string& bytes) { return queueReceipt(bytes); };
  receiptsLater(10000); // resume interrupted submissions, even without sign-in
  static const char HEX[] = "0123456789abcdef";
  for (const unsigned char c : platform_.random(16)) {
    anonymousId_ += HEX[c >> 4];
    anonymousId_ += HEX[c & 15];
  }
}
Host::~Host() { *alive_ = false; }

// A retired Host may be destroyed after end's refresh finishes. Other late answers/timers
// must release their captures without touching it (as Rooms and PlayerKeys already do).
void Host::http(HttpRequest request, std::function<void(HttpReply)> done) {
  platform_.http(std::move(request), [alive = alive_, done = std::move(done)](HttpReply reply) {
    if (*alive) done(std::move(reply));
  });
}
uint64_t Host::after(int64_t ms, Loop::Task task) {
  return loop_.after(ms, [alive = alive_, task = std::move(task)] { if (*alive) task(); });
}

void Host::end(std::function<void()> done) {
  flushReceipts(2000); // leave time for replay capture and teardown within the 3 s close
  replays_.shutdown();
  code_ = {};
  rooms_.end();
  together_.end();
  waiting_.clear();
  // A submitted refresh may already have spent the saved token. Keep its
  // answer even when the only caller was a cancelled replay (close has a 3 s timer).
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
    // yougame.h puts the id first: a request nobody can read is still answered.
    if (line.compare(start, 6, "{\"id\":") == 0)
      if (const long long n = std::atoll(line.c_str() + start + 6); n > 0) answer(n, Answer::bad("badRequest", "YouGame couldn't read this."));
    return;
  }
  const std::string type = text(m, "type");
  const auto done = [this, id = *id](const Answer& a) { answer(id, a); };

  if (type.rfind("net", 0) == 0 || type.rfind("direct", 0) == 0) return rooms_.request(type, m, done);
  // The app presents failures. Standalone, acknowledge locally. A drain reply is a FIFO
  // barrier for earlier notices on this loop; end() still owns final journal capture.
  if (type == "matchFailed" || type == "replayDrain") return done(Answer::good("{}"));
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
    if (bytes.empty() || bytes.size() > 32768) return done(Answer::bad("badRequest", "Expected the match's receipt, in hex."));
    const bool current = m.flag("ended").value_or(false) && !playerId_.empty();
    // Capture a signed final result before starting HTTP. A close can arrive
    // before the log replies. Older, opaque receipts still need its id.
    const bool needsId = current && !replays_.result(bytes);
    return matchReceipt(bytes, [this, id = *id](Answer a, int wait) { answer(id, a, wait); },
                        needsId ? loop_.now() : 0, player_, m.flag("file")==true);
  }
  if (slug_.empty()) return done(Answer::bad("badRequest", "Say hello first."));
  if (type == "signIn") return signIn(done);
  if (type == "signOut") return signOut(done);
  if (type == "playerSeat") return playerSeat(m, done);
  if (type == "together") {
    if (refresh_.empty()) return done(SIGNED_OUT);
    return together_.request(slug_, m, done);
  }
  if (type == "gameState") return done(Answer::good("{}"));
  // A guest search of a shared pool, no YouGame account (POST /api/omc/queue): Match::find in guest mode.
  if (type == "omcQueue") { replays_.guest(true); return omcQueue(m, done); }
  if (type == "mpTicket") {
    replays_.guest(false);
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
  replays_.session(slug_, appStarted_ || refresh_.empty() ? "" : playerId_, [this] { drainReceipts(); });
}
// Another copy of the game may have refreshed since: the kept token is then the good one, and using the old one would
// end the sign-in for both. False: the other copy signed in as someone else.
bool Host::adopt() {
  const V v = kept();
  const std::string refresh = text(v, "refresh"), id = text(v, "id");
  if (refresh.empty() || refresh == refresh_) return true;
  if (!playerId_.empty() && id != playerId_) return false;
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
  http(r, [this, done](HttpReply reply) {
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
  http(r, [this, done](HttpReply reply) {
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
    // The code goes with every answer, as the desktop app's does: a browser that "opened" may never
    // show (no screen, over ssh, Linux without a desktop), and the player can type it on any device.
    code.opened = Object().flag("opened", opened).str("where", opened ? "browser" : "code")
                      .raw("code", Object().str("user_code", code.user).str("verify_url", text(v, "verification_uri"))
                                       .str("qr_text", code.page).num("expires_in", expires).text()).text();
    code_ = code;
    after(code_.interval, [this, run = code.run] { if (code_.run == run) poll(); });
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
  http(r, [this, run = code_.run](HttpReply reply) {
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
    after(wait, [this, run] { if (code_.run == run) poll(); });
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
  http(r, [](HttpReply) {});
  done(Answer::good("{}"));
  push(R"({"type":"signedOut"})");
}

void Host::playerSeat(const V& m, Answered done) {
  if (!PlayerKeys::valid(m)) return done(Answer::bad("badRequest", "Expected a profile and a session public key."));
  const int64_t deadline = loop_.now() + 3000;
  const auto ready = [this, m, done, deadline] {
    // A test build, or a program YouGame doesn't know, plays with the guest key: its results stay off the player's account.
    // A guest search's seat is the guest key its queue request was delegated by.
    const bool own = !m.flag("guest").value_or(false) && !refresh_.empty() && !playerId_.empty() && !buildId_.empty() && !testBuild_;
    // Bind a test guest to this sign-in and build before it delegates the match. Explicit
    // guest searches still need the exact guest key that signed their queue request.
    const bool test = testBuild_ && !standIn_ && !appStarted_ && !m.flag("guest").value_or(false) &&
                      !refresh_.empty() && !playerId_.empty() && !buildId_.empty();
    const auto scope = test ? sha256Hex(site_ + '\0' + slug_ + '\0' + buildId_ + '\0' +
                                        playerId_.substr(2) + '\0' + text(m, "profile")) : "";
    replays_.guest(!own && !test, scope);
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
        http(r, [this, player, reply](HttpReply r) { reply(player == player_ ? r : HttpReply{}); });
      });
    }, done, deadline - loop_.now(), scope);
  };
  if (refresh_.empty() || m.flag("guest").value_or(false)) return ready();
  auto asked = std::make_shared<bool>(false);
  const auto once = [asked, ready] { if (!*asked) { *asked = true; ready(); } };
  const auto timer = after(3000, once);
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
    http(r, [this, done, player = player_](HttpReply reply) {
      const V v = parsed(reply.body);
      if (reply.status == 200 && player == player_ && !refresh_.empty() && !text(v, "account").empty()) {
        playerId_ = "u-" + text(v, "account");
        playerName_ = text(v, "name");
        if (!appStarted_) replays_.session(slug_, playerId_);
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
      after(250, [this, waited] { refresh(waited + 1); });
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
  http(r, [this, tries, used = refresh_](HttpReply reply) {
    if (refresh_ != used) return refreshed(refresh_.empty() ? SIGNED_OUT : OFFLINE);  // signed out meanwhile
    if (reply.status == 200) return refreshed(takeTokens(reply.body) ? Answer::good("") : OFFLINE);
    // A lost answer may have spent the token: the site takes it once more within a minute.
    if (reply.status == 0 && tries == 0) {
      after(1000, [this] { spend(1); });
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
  // A stand-in is asked again at every search: once this copy's own upload finishes (or its version is listed), the
  // site names its real build, and its test branch's or version's pool with it. A failed re-ask keeps the stand-in.
  if (!buildId_.empty() && !standIn_) return done(Answer::good(""));
  const std::string sha = platform_.programSha256();
  programSha_ = sha;
  const Answer unknown = Answer::bad("unknown_build", "YouGame doesn't recognise this copy. Get the game from its page, then try again.");
  if (sha.empty()) return done(unknown);
  HttpRequest r;
  r.url = site_ + "/api/native/builds/by-file?slug=" + encode(slug_) + "&sha256=" + sha;
  // As the app's own lookup sends them (desktop/src/outside-build.ts): with the game's version and this machine's
  // system the site can name the listing's build for a copy no build row names, so an older copy hears
  // "update to play online" from the ticket route instead of "doesn't recognise this copy".
  if (!version_.empty()) r.url += "&version=" + encode(version_);
  if (const char* system = hostSystem()) r.url += "&system=" + std::string(system);
  http(r, [this, done, unknown](HttpReply reply) {
    if (reply.status == 200) {
      const V v = parsed(reply.body);
      if (!text(v, "build_id").empty()) {
        buildId_ = text(v, "build_id");
        testBuild_ = v.flag("test_build").value_or(false);
        standIn_ = text(v, "by") == "listing";
        replays_.build(standIn_ ? "" : buildId_); // a stand-in is the listing's build, not the one that recorded
      }
    }
    if (!buildId_.empty()) return done(Answer::good(""));
    // 410: a newer build took this one's place (the app's build_replaced).
    if (reply.status == 410)
      return done(Answer::bad("build_replaced", "This copy is out of date. Get the newest one from its page to play online."));
    done(reply.status == 0 ? OFFLINE : reply.status == 404 ? unknown : BUSY);
  });
}

void Host::ticket(const V& m, int tries, bool fresh, std::function<void(Answer, int)> done) {
  build([this, m, tries, fresh, done](const Answer& known) {
    if (!known.ok) return done(known, 0);
    token(fresh, [this, m, tries, fresh, done](const Answer& ready) {
      if (!ready.ok) return done(ready, 0);
      // The page's own request for a native game (web/src/components/Player.tsx, "mpTicket").
      Object o;
      o.str("slug", slug_).str("native_build", buildId_).str("player_id", anonymousId_).str("name", playerName_.empty() ? "Player" : playerName_);
      o.flag("anonymous", false).str("queue", m.flag("ranked").value_or(false) ? "ranked" : "casual");
      for (const char* key : {"links_flag", "players", "mode", "lobby", "public", "direct", "room"})
        if (const V* value = m.get(key)) o.raw(key, dump(*value));
      if (text(m, "afterMatch") == "stay") o.str("after_match", "stay");
      // This copy's omc name tag (Match::find puts it on the request): the site finds the copy's replay-equivalence
      // group by it when the build posted no playback result of its own. Only a 64 lower-case hex tag goes on.
      if (const std::string tag = text(m, "omc_fingerprint");
          tag.size() == 64 && tag.find_first_not_of("0123456789abcdef") == std::string::npos)
        o.str("omc_fingerprint", tag);
      // The Ed25519 public key a queue Find's session will sign this match's receipt with (Match::find makes it before
      // the ticket): the site signs it into the go so the receipt links to this seat. Only 64 lower-case hex goes on.
      if (const std::string key = text(m, "omc_session");
          key.size() == 64 && key.find_first_not_of("0123456789abcdef") == std::string::npos)
        o.str("omc_session", key);
      // The game's own matchmaker (Match::find puts it on the request; crossplay MATCHMAKER-PROTOCOL.md own_mm): the site
      // signs it, and rooms never pairs two seats with the same one. Only 1-32 of a-z 0-9 - goes on.
      if (const std::string om = text(m, "own_mm");
          !om.empty() && om.size() <= 32 && om.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") == std::string::npos)
        o.str("own_mm", om);
      // The game's own version, as the app's ticket sends it (desktop local-channel.ts copy_version): a copy the site
      // stood a listed build in for plays in its own version's pool (web lib/native-online-current.ts), never the
      // listed build's.
      if (!version_.empty()) o.str("copy_version", version_);
      // For the pool's build-pair record only, never matching (web lib/pool-build-pairs.ts): the program this seat
      // runs, and the name and version the game's omc HELLO gives (Match::find puts it on the request).
      if (programSha_.size() == 64) o.str("copy_sha256", programSha_);
      if (const std::string name = text(m, "copy_build"); !name.empty() && name.size() <= 256) o.str("copy_build", name);
      // The site stood the live build in for this copy (by-file `by: "listing"`): it pools the copy by its own version.
      if (standIn_) o.str("copy_by", "listing");
      if (agentTest) o.flag("omc_agent_test", true);  // an agent test seat, signed in or a guest: production refuses it (not agent_test: the online suites' queue-apart mark)
      HttpRequest r;
      r.method = "POST";
      r.url = site_ + "/api/multiplayer/ticket";
      r.type = "application/json";
      r.body = o.text();
      r.bearer = access_;
      http(r, [this, m, tries, fresh, done, requestPlayer = player_](HttpReply reply) {
        if (requestPlayer != player_) return done(SIGNED_OUT, 0);  // signed out while the site answered
        const V v = parsed(reply.body);
        if (reply.status == 200 && !text(v, "ticket").empty()) {
          Object out;
          for (const char* key : {"url", "ticket", "room", "queue", "rating", "rank", "ice", "server", "world", "playlist", "reason",
                                  "bestOf", "winsRequired", "rulesVersion", "direct", "tourney"})
            if (const V* value = v.get(key)) out.raw(key, dump(*value));
          const V* player = v.get("player");
          out.raw("player", Object().str("id", player ? text(*player, "id") : "").text());
          rooms_.remember(v);
          return done(Answer::good(out.text()), 0);
        }
        // An access token that ended early: one fresh one.
        if (reply.status == 401 && !fresh) return ticket(m, tries, true, done);
        if (reply.status == 503 && text(v, "code") == "busy" && tries < 2) {
          after(1000 * (tries + 1), [this, m, tries, done] { ticket(m, tries + 1, false, done); });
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

// A guest's search of a shared pool (crossplay MATCHMAKER-PROTOCOL.md section 3; web app/api/omc/queue/route.ts): the
// queue Find's session key (omc_seed, Match::findKey) signs the request, the guest player key delegates the seat, and
// the answer's socket opens exactly as written with its upgrade signed by the same key (Rooms::guest). No account.
struct Host::OmcAsk {
  std::string mode, channel, name, build, om, fingerprint, profile, pub;
  V seat;  // {profile, session}: what PlayerKeys delegates
};
void Host::omcQueue(const V& m, Answered done) {
  std::string hexSeed = text(m, "omc_seed"), seed = unhex(hexSeed);
  auto session = std::make_shared<const OmcSession>(seed);
  crypto_wipe(hexSeed.data(), hexSeed.size());
  crypto_wipe(seed.data(), seed.size());
  const std::string fingerprint = unhex(text(m, "omc_fingerprint")), profile = text(m, "profile");
  if (!session->ok()) return done(Answer::bad("badRequest", "Expected the search's session key."));
  if (fingerprint.size() != 32) return done(Answer::bad("badRequest", "A guest search needs the game's omc_fingerprint (32 bytes, hex)."));
  const std::string pub = session->publicKey();
  std::string pubHex;
  for (const unsigned char c : pub) pubHex += "0123456789abcdef"[c >> 4], pubHex += "0123456789abcdef"[c & 15];
  const V seatAsk = parsed(Object().str("profile", profile).str("session", pubHex).text());
  if (!PlayerKeys::valid(seatAsk)) return done(Answer::bad("badRequest", "A guest search needs the game's profile: printable ASCII, 1 to 63 characters."));
  // Only the fields the body needs, never `m` itself (its omc_seed).
  auto ask = std::make_shared<OmcAsk>();
  ask->mode = text(m, "mode").empty() ? "unranked" : text(m, "mode");
  ask->channel = text(m, "channel"), ask->name = text(m, "name"), ask->build = text(m, "copy_build"), ask->om = text(m, "own_mm");
  ask->fingerprint = fingerprint, ask->profile = profile, ask->pub = pub, ask->seat = seatAsk;
  omcSeat(session, ask, false, done);
}
// The seat's delegation (notAfter by the site's clock once a refusal named it) and the body, then the post. `again`: this
// is the one re-sign after a 401 "clock".
void Host::omcSeat(std::shared_ptr<const OmcSession> session, std::shared_ptr<const OmcAsk> ask, bool again, Answered done) {
  playerKeys_.seat(slug_, ask->seat, "", [](std::string, std::function<void(HttpReply)> reply) { reply({}); },
                   [this, session, ask, again, done, player = player_](Answer seat) {
    if (player != player_) return done(Answer::bad("cancelled", "The search ended."));
    const std::string &mode = ask->mode, &channel = ask->channel, &name = ask->name, &build = ask->build, &om = ask->om,
                      &fingerprint = ask->fingerprint, &profile = ask->profile, &pub = ask->pub;
    if (!seat.ok) return done(seat);
    const V s = parsed(seat.result);
    const std::string key = unhex(text(s, "player")), delegation = unhex(text(s, "delegation"));
    const auto notAfter = s.integer("notAfter", 1, 9007199254740991LL);
    if (key.size() != 32 || delegation.size() != 64 || !notAfter) return done(Answer::bad("unavailable", "Couldn't make a player key."));
    Object pool;
    pool.str("profile", profile).str("fingerprint", omcBase64(fingerprint)).str("mode", mode);
    if (!channel.empty()) pool.str("channel", channel);
    if (!name.empty()) pool.str("name", name);
    Object seatOut;
    seatOut.str("player", omcBase64(key)).num("notAfter", *notAfter).str("delegation", omcBase64(delegation));
    Object identity;
    identity.str("session", omcBase64(pub)).raw("seats", "[" + seatOut.text() + "]");
    Object body;
    body.str("game", slug_).raw("pool", pool.text()).raw("identities", "[" + identity.text() + "]");
    if (!build.empty() && build.size() <= 256) body.str("build", build);
    // The game's own matchmaker (crossplay MATCHMAKER-PROTOCOL.md own_mm), signed into the ticket as `om`.
    if (!om.empty() && om.size() <= 32 && om.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") == std::string::npos)
      body.str("own_mm", om);
    // An agent's test copy (web lib/agent-test-mark.ts): production answers it and seats nothing. Its run's pool tag goes
    // in the user agent (agent_test.hpp onlineUserAgent), which the route reads on staging.
    if (agentTest) body.flag("omc_agent_test", true);
    omcPost(session, ask, body.text(), again, done);
  });
}
void Host::omcPost(std::shared_ptr<const OmcSession> session, std::shared_ptr<const OmcAsk> ask, std::string body, bool again, Answered done) {
  const auto clock = wallClock ? wallClock : [] { return int64_t(std::time(nullptr)); };
  auto& platform = platform_;
  const auto skew = omcSkew_;
  // Every request and socket upgrade: the time by the site's clock as last heard, and a new nonce (18 bytes, base64url).
  const auto sign = [session, skew, clock, &platform](const std::string& url, const std::string& bytes) {
    std::string random = platform.random(18);
    if (random.size() != 18) return Headers{};
    const auto nonce = omcBase64(random, true);
    crypto_wipe(random.data(), random.size());
    return session->headers(url, bytes, clock() + *skew, nonce);
  };
  HttpRequest r;
  r.method = "POST";
  r.url = site_ + "/api/omc/queue";
  r.type = "application/json";
  r.body = body;
  r.headers = sign(r.url, body);
  http(r, [this, session, ask, again, done, clock, skew, sign, player = player_](HttpReply reply) {
    if (player != player_) return done(Answer::bad("cancelled", "The search ended."));
    const V v = parsed(reply.body);
    if (reply.status == 200) {
      const std::string socket = text(v, "socket");
      const std::string ticket = rooms_.guest(socket, [sign, skew, clock](const std::string& url, std::optional<int64_t> server) {
        if (server) *skew = *server - clock();
        return sign(url, "");
      });
      if (ticket.empty()) return done(Answer::bad("badAnswer", "YouGame's queue answered a socket this game can't open."));
      Object out;
      out.str("ticket", ticket).str("queue", text(v, "queue")).str("mode", text(v, "mode"));
      const V* p = v.get("player");
      out.raw("player", Object().str("id", p ? text(*p, "id") : "").str("name", p ? text(*p, "name") : "").text());
      return done(Answer::good(out.text()));
    }
    // The site's clock disagrees with this one: signed once more by the site's, the delegation's notAfter included (a
    // clock over 12 hours off would otherwise send one already expired, or too far ahead).
    if (reply.status == 401 && text(v, "code") == "clock" && !again)
      if (const auto time = v.integer("time", 1, 999999999999LL)) {
        *skew = *time - clock();
        playerKeys_.siteClock(*time);
        return omcSeat(session, ask, true, done);
      }
    Answer why = refusal(reply, v);
    if (why.code.empty()) why.code = reply.status == 429 ? "rate" : "refused";
    platform_.log("guest queue refused: " + std::to_string(reply.status) + " " + why.code);
    done(why);
  });
}
}  // namespace ygonline
