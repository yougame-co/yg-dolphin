#include "player_key.hpp"
#include <algorithm>
#include <ctime>
#include "../third_party/monocypher/monocypher-ed25519.h"

namespace ygonline {
namespace {
std::string hex(const uint8_t* p, size_t n) {
  static const char h[] = "0123456789abcdef";
  std::string out;
  for (size_t i = 0; i < n; ++i) { out += h[p[i] >> 4]; out += h[p[i] & 15]; }
  return out;
}
bool unhex(const std::string& s, uint8_t* p, size_t n) {
  if (s.size() != n * 2) return false;
  auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
  for (size_t i = 0; i < n; ++i) {
    int a = digit(s[i * 2]), b = digit(s[i * 2 + 1]);
    if (a < 0 || b < 0) return false;
    p[i] = static_cast<uint8_t>(a * 16 + b);
  }
  return true;
}
void wipe(std::string& s) { if (!s.empty()) crypto_wipe(s.data(), s.size()); }
}

struct PlayerKeys::Key {
  uint8_t secret[64]{}, publicKey[32]{};
  std::string voucher;
  int64_t until = 0;
  ~Key() { crypto_wipe(secret, sizeof secret); }
  std::string sign(const std::string& message) const {
    uint8_t signature[64];
    crypto_ed25519_sign(signature, secret, reinterpret_cast<const uint8_t*>(message.data()), message.size());
    return hex(signature, sizeof signature);
  }
};
PlayerKeys::PlayerKeys(Loop& loop, Platform& platform, std::string site, std::function<int64_t()> now)
    : loop_(loop), platform_(platform), site_(std::move(site)), now_(now ? std::move(now) : [] { return std::time(nullptr); }) {}
PlayerKeys::~PlayerKeys() { *alive_ = false; }

bool PlayerKeys::valid(const json::Value& m) {
  const std::string profile = m.str("profile").value_or(""), session = m.str("session").value_or("");
  uint8_t publicKey[32];
  return !profile.empty() && profile.size() <= 63 && std::all_of(profile.begin(), profile.end(), [](unsigned char c) { return c >= 32 && c <= 126; }) && unhex(session, publicKey, 32);
}

void PlayerKeys::load(const std::string& name, std::function<void(std::shared_ptr<Key>)> done, bool create) {
  if (const auto it = keys_.find(name); it != keys_.end()) return done(it->second);
  std::string lockName = name;
  // Windows reserves backslashes in mutex names. Sharing a lock only serializes two unrelated keys.
  std::replace(lockName.begin(), lockName.end(), '\\', '/');
  auto held = platform_.lock(lockName);
  if (!held) {
    loop_.after(25, [this, alive = alive_, name, done, create] { if (*alive) load(name, done, create); });
    return;
  }
  // Read while holding the lock: a second process must adopt the seed the first just saved.
  std::string kept = platform_.loadSecret(name);
  uint8_t seed[32]{};
  if (!unhex(kept, seed, sizeof seed)) {
    wipe(kept);
    if (!create) { crypto_wipe(seed, sizeof seed); return done(nullptr); }
    std::string random = platform_.random(sizeof seed);
    if (random.size() != sizeof seed) { wipe(random); crypto_wipe(seed, sizeof seed); return done(nullptr); }
    std::copy(random.begin(), random.end(), seed);
    wipe(random);
    kept = hex(seed, sizeof seed);
    platform_.saveSecret(name, kept);
  }
  wipe(kept);
  auto key = std::make_shared<Key>();
  crypto_ed25519_key_pair(key->secret, key->publicKey, seed); // wipes seed
  keys_[name] = key;
  held.reset();
  done(key);
}

// A separate guest key per test scope. Only the replay uploader can ask for this signature.
// Never generate a replacement key on retry: it would not hold the original seat.
void PlayerKeys::testReplay(const std::string& scope, const std::string& receipt, const std::string& digest,
                            const std::string& name, std::function<void(std::string)> done) {
  const auto message = "yougame test replay1" + std::string(1, '\0') + scope + '\0' + receipt + '\0' + digest + '\0' + name;
  load(site_ + "/test-replay/" + scope, [message, done](std::shared_ptr<Key> key) {
    done(key ? key->sign(message) : "");
  }, false);
}

void PlayerKeys::seat(const std::string& slug, const json::Value& m, const std::string& account, Fetch fetch, Answered done,
                      int64_t wait, const std::string& testScope) {
  if (!valid(m) || (!testScope.empty() && !account.empty()))
    return done(Answer::bad("badRequest", "Expected a profile and a session public key."));
  const std::string profile = *m.str("profile"), session = *m.str("session");
  const auto alive = alive_;
  const auto name = testScope.empty() ? site_ + "/player/" + slug + "/" + profile + "/" + (account.empty() ? "guest" : account)
                                      : site_ + "/test-replay/" + testScope;
  load(name, [this, done, profile, session, alive, account, fetch, wait, test = !testScope.empty()](std::shared_ptr<Key> key) {
    if (!key) return done(Answer::bad("unavailable", "Couldn't make a player key."));
    auto finished = std::make_shared<bool>(false);
    const auto finish = [this, alive, finished, session, profile, key, done, test] {
      if (!*alive || *finished) return;
      *finished = true;
      const int64_t notAfter = now() + 12 * 3600;
      uint8_t sessionKey[32];
      unhex(session, sessionKey, sizeof sessionKey);
      std::string message = "omc deleg1" + profile;
      message.append(reinterpret_cast<const char*>(sessionKey), sizeof sessionKey);
      message += '\0';
      for (int i = 7; i >= 0; --i) message += static_cast<char>(notAfter >> (i * 8));
      Object out;
      out.str("player", hex(key->publicKey, sizeof key->publicKey)).num("notAfter", notAfter).str("delegation", key->sign(message));
      if (test) out.flag("testReplaySeat", true);
      else if (key->until > now() + 86400) out.str("voucher", key->voucher);
      done(Answer::good(out.text()));
    };
    if (account.empty() || key->until > now() + 15 * 86400 || wait <= 0) return finish();
    // A voucher that still holds is used now and renewed behind it.
    const auto timer = loop_.after(key->until > now() + 86400 ? 0 : wait, finish);
    voucher(key, profile, account, fetch, false, [this, timer, finish] {
      loop_.cancel(timer);
      finish();
    });
  });
}

void PlayerKeys::voucher(std::shared_ptr<Key> key, const std::string& profile, const std::string& account, Fetch fetch, bool again, std::function<void()> done) {
  const int64_t time = now();
  std::string proof = "yougame voucher1" + site_.substr(site_.find("://") + 3);
  proof += '\0';
  proof += profile + '\0' + account + '\0' + std::to_string(time);
  const std::string player = hex(key->publicKey, sizeof key->publicKey);
  fetch(Object().str("profile", profile).str("player", player).num("time", time).str("proof", key->sign(proof)).text(), [this, key, profile, account, fetch, again, done, alive = alive_](HttpReply r) {
    if (!*alive) return;
    const auto v = json::parseLoose(r.body);
    if (!again && r.status == 400 && v && v->str("code").value_or("") == "clock") {
      if (const auto site = v->integer("time", 1, int64_t{1} << 40)) {
        skew_ += *site - now();
        return voucher(key, profile, account, fetch, true, done);
      }
    }
    if (r.status == 200 && v && v->flag("ok").value_or(false)) {
      const auto signedOne = v->str("voucher");
      const auto until = v->integer("until", now() + 86400, now() + 30 * 86400);
      if (signedOne && !signedOne->empty() && signedOne->size() <= 2048 && signedOne->size() % 2 == 0 &&
          signedOne->find_first_not_of("0123456789abcdefABCDEF") == std::string::npos && until) {
        key->voucher = *signedOne;
        key->until = *until;
      }
    }
    done();
  });
}
}  // namespace ygonline
