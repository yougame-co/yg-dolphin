// An agent test seat (YOUGAME_AGENT_TEST=1 in its environment) plays on staging only: agents never play online on
// production (YouGame rule, 11-25). Real players never have the variable, so nothing changes for them.
#pragma once
#include <memory>
#include <string>
#include <utility>

#include "platform.hpp"

namespace ygonline {
inline std::string onlineHost(const std::string& url) {
  const auto from = url.find("://");
  const auto start = from == std::string::npos ? 0 : from + 3;
  std::string host = url.substr(start, url.find_first_of(":/?#", start) - start);
  for (auto& c : host) c = char(c >= 'A' && c <= 'Z' ? c + 32 : c);
  return host;
}
inline bool youGameHost(const std::string& host) {
  const std::string zone = ".yougame.co";
  return host == "yougame.co" || (host.size() > zone.size() && !host.compare(host.size() - zone.size(), zone.size(), zone));
}

// YouGame's production hosts: yougame.co and its subdomains, except staging's (staging., rooms-staging., <id>-stg.),
// and any host named yougame.<domain> (the production app's fallback address is one).
inline bool productionYouGame(const std::string& url) {
  const auto host = onlineHost(url);
  if (!host.compare(0, 8, "yougame.")) return true;
  if (!youGameHost(host)) return false;
  const std::string label = host.substr(0, host.find('.'));
  const bool staging = label.find("staging") != std::string::npos ||
                       (label.size() > 4 && !label.compare(label.size() - 4, 4, "-stg"));
  return !staging;
}

// The HTTP user agent. Agents' test runs (YOUGAME_TEST_LABEL set) carry the app's own test mark, so the site queues them
// apart from players; with YOUGAME_TEST_POOL=<tag> too, staging pairs them only with seats of the same tag (web
// lib/test-pool.ts), so several runs search at once. A tag that isn't 1 to 40 letters, digits, `-` or `_` adds nothing.
inline std::string onlineUserAgent(const char* label, const char* pool) {
  std::string ua = "YouGameOnline/1";
  if (!label || !*label) return ua;
  ua += " YouGameAgentTest/1";
  const std::string tag = pool ? pool : "";
  bool ok = !tag.empty() && tag.size() <= 40;
  for (const char c : tag) ok = ok && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_');
  if (ok) ua += " YouGameTestPool/" + tag;
  return ua;
}

// The agent wrappers intercept network calls only. Forward everything else to the same platform.
class AgentPlatform : public Platform {
public:
  explicit AgentPlatform(std::unique_ptr<Platform> inner) : p_(std::move(inner)) {}
  bool openBrowser(const std::string& url) override { return p_->openBrowser(url); }
  std::string random(size_t n) override { return p_->random(n); }
  std::string loadSecret(const std::string& name) override { return p_->loadSecret(name); }
  void saveSecret(const std::string& name, const std::string& value) override { p_->saveSecret(name, value); }
  std::shared_ptr<void> lock(const std::string& name) override { return p_->lock(name); }
  std::string nativeConfig() override { return p_->nativeConfig(); }
  std::string replayDataDir(const std::string& d) override { return p_->replayDataDir(d); }
  ReplayScan scanReplays(const std::string& d, const std::string& f, const ReplayExpired& expired) override { return p_->scanReplays(d, f, expired); }
  bool readReplay(const std::string& d, const std::string& f, const ReplayFile& s, std::string& b, const ReplayExpired& expired) override { return p_->readReplay(d, f, s, b, expired); }
  bool removeReplay(const std::string& d, const std::string& f, const ReplayFile& s) override { return p_->removeReplay(d, f, s); }
  ReplayJournalFile replayJournal(const std::string& key) override { return p_->replayJournal(key); }
  ReplayJournalFile replayWatch(const std::string& key) override { return p_->replayWatch(key); }
  std::string programSha256() override { return p_->programSha256(); }
  bool startLinks(Handles* g, Handles* e, std::function<void(std::string)> line) override { return p_->startLinks(g, e, std::move(line)); }
  void links(const std::string& command) override { p_->links(command); }
  void log(const std::string& text) override { p_->log(text); }
  std::vector<std::string> listFiles(const std::string& dir, const std::string& suffix) override { return p_->listFiles(dir, suffix); }
  std::string readFile(const std::string& path, size_t max) override { return p_->readFile(path, max); }
  bool removeFile(const std::string& path) override { return p_->removeFile(path); }

protected:
  std::shared_ptr<Platform> p_; // delayed requests keep only a weak reference
};

// Wraps the computer's platform for an agent test seat: a request or socket to production fails as offline (status 0,
// a failed close) without being made, and the log says why once.
class StagingOnly : public AgentPlatform {
public:
  using AgentPlatform::AgentPlatform;
  void http(HttpRequest r, std::function<void(HttpReply)> done) override {
    if (!refused(r.url)) return p_->http(std::move(r), std::move(done));
    done({});
  }
  std::unique_ptr<Ws> connect(const std::string& url, size_t max, WsHandlers on) override {
    if (!refused(url)) return p_->connect(url, max, std::move(on));
    if (on.close) on.close(1006, "agent test seat must use staging", true);
    return nullptr;
  }
  std::unique_ptr<Ws> connectWith(const std::string& url, size_t max, WsHandlers on, const Headers& headers) override {
    if (!refused(url)) return p_->connectWith(url, max, std::move(on), headers);
    if (on.close) on.close(1006, "agent test seat must use staging", true);
    return nullptr;
  }
  bool openBrowser(const std::string& url) override { return !refused(url) && p_->openBrowser(url); }

private:
  bool refused(const std::string& url) {
    if (!productionYouGame(url)) return false;
    if (!said_) said_ = true, p_->log("YouGame online: agent test seat must use staging");
    return true;
  }
  bool said_ = false;
};
}  // namespace ygonline
