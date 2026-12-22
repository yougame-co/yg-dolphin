// Signed match results for YouGame, independent of replay uploads.
#include "host.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <thread>

namespace ygonline {
namespace {
// At most 2 MiB of pending payloads, plus one temporary slot during replacement.
constexpr size_t maxWaiting = 64, maxReceipt = 32768;
constexpr int64_t lifetime = 14LL * 86400000;
constexpr int64_t delays[] = {30000, 120000, 600000, 3600000, 21600000};

bool retry(int status) { return !status || status == 408 || status == 429 || status >= 500; }
} // namespace

// Use the same private, atomic transactions as the replay journal. The index
// lock covers slot changes only. Fixed slots bound both payloads and lock files.
// Publish a new slot before its index entry. Check its digest before any POST.
struct Host::ReceiptStore {
  Host& host;
  std::string key;
  ReplayJournalFile index;
  struct Row {
    std::string id;
    int slot, tries;
    int64_t added, next;
    bool file;
  };
  std::vector<Row> rows;
  explicit ReceiptStore(Host& h, int budgetMs = 0) : host(h), key(sha256Hex("yougame-receipts/" + h.site_)),
      index(h.platform_.replayJournal(key)) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(budgetMs);
    while (index.busy && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
      index = h.platform_.replayJournal(key);
    }
    if (!index.replace || index.text.empty()) return;
    const auto list = json::parseLoose(index.text);
    if (!list || list->type != json::Value::Type::Array || list->array.size() > maxWaiting) {
      index.replace = {};
      return;
    }
    std::set<int> used;
    for (const auto& v : list->array) {
      Row r{v.str("id").value_or(""), int(v.integer("slot", 0, maxWaiting).value_or(-1)),
            int(v.integer("tries", 0, 5).value_or(0)), v.integer("added", 1, 9007199254740991LL).value_or(0),
            v.integer("next", 0, 9007199254740991LL).value_or(0), v.flag("file")==true};
      if (r.slot >= 0 && r.id.size() == 64 && r.added && used.insert(r.slot).second)
        rows.push_back(std::move(r));
    }
  }
  ReplayJournalFile slot(int i) { return host.platform_.replayJournal(sha256Hex(key + "/" + std::to_string(i))); }
  bool save() {
    std::string out = "[";
    for (const auto& r : rows) {
      if (out.size() > 1) out += ',';
      out += Object().str("id", r.id).num("slot", r.slot)
        .num("added", r.added).num("next", r.next).num("tries", r.tries).flag("file", r.file).text();
    }
    return index.replace && index.replace(rows.empty() ? "" : out + "]");
  }
  void clearSlot(int i) { if (auto file = slot(i); file.replace) file.replace({}); }
  // Only a digest comes back from disk, never a path to delete. A sweep
  // after restart can collect the file even if another copy made the POST.
  bool delivered(const std::string& id, bool mark = false) {
    auto file = host.platform_.replayJournal(sha256Hex(key + "/delivered-files"));
    auto& recent = host.deliveredFiles_;
    if (std::find(recent.begin(), recent.end(), id) != recent.end()) return true;
    if (file.text.size() % 64 == 0 && file.text.size() <= 64 * maxWaiting) {
      for (size_t i = 0; i < file.text.size(); i += 64)
        if (file.text.compare(i, 64, id) == 0) return true;
    } else file.text.clear();
    if (!mark) return false;
    if (recent.size() >= maxWaiting) recent.erase(recent.begin());
    recent.push_back(id);
    if (file.text.size() >= 64 * maxWaiting) file.text.erase(0, 64);
    return file.replace && file.replace(file.text + id);
  }
  bool keep(Receipt& r, bool fresh) {
    if (!index.replace) return false;
    for (auto& row : rows) if (row.id == r.id) {
      // Repeated driver notices and file sweeps must inherit the original deadline.
      if (row.tries && (!r.tries || row.next >= r.next)) { r.next = row.next; r.tries = row.tries; }
      r.file = r.file || row.file;
      if (fresh && row.tries == r.tries && (!r.tries || row.next == r.next) && row.file == r.file) return true;
      row.next = r.next;
      row.tries = r.tries;
      row.file = r.file;
      return save();
    }
    if (!fresh) return true; // another copy has already finished this one
    std::array<bool, maxWaiting+1> occupied{};
    for (const auto& row : rows) occupied[row.slot] = true;
    const int pos = int(std::find(occupied.begin(), occupied.end(), false) - occupied.begin());
    auto file = slot(pos);
    if (!file.replace || !file.replace(r.bytes)) return false;
    rows.push_back({r.id, pos, r.tries, r.added, r.next, r.file});
    if (rows.size() <= maxWaiting) return save();
    const int oldest = rows.front().slot;
    rows.erase(rows.begin());
    if (!save()) return false;
    clearSlot(oldest);
    host.platform_.log("YouGame: result queue full, discarded the oldest delivery.");
    return true;
  }
  bool retain(Receipt& r, bool fresh) {
    auto& memory = host.unsaved_;
    if (auto it = memory.find(r.id); it != memory.end() && fresh) {
      const bool file = r.file;
      r = it->second;
      r.file |= file;
    }
    if (keep(r, fresh || memory.count(r.id))) {
      memory.erase(r.id);
      return true;
    }
    if (!memory.count(r.id) && memory.size() >= maxWaiting) {
      memory.erase(std::min_element(memory.begin(), memory.end(), [](const auto& a, const auto& b) {
        return a.second.added < b.second.added;
      }));
      host.platform_.log("YouGame: result queue unavailable and memory full, discarded the oldest delivery.");
    }
    memory[r.id] = r;
    return false;
  }
  void remove(const std::string& id) {
    auto it = std::find_if(rows.begin(), rows.end(), [&](const Row& row) { return row.id == id; });
    if (it == rows.end()) return;
    const int pos = it->slot;
    rows.erase(it);
    if (save()) clearSlot(pos);
  }
  std::optional<Receipt> read(const Row& r) {
    auto file = slot(r.slot);
    if (!file.replace) return std::nullopt; // another process or a temporary I/O error
    if (file.text.empty() || file.text.size() > maxReceipt || sha256Hex(file.text) != r.id) return Receipt{};
    return Receipt{r.id, std::move(file.text), r.added, r.next, r.tries, r.file};
  }
};

void Host::flushReceipts(int budgetMs) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(budgetMs);
  while (!unsaved_.empty()) {
    {
      ReceiptStore store(*this);
      if (!store.index.busy) {
        auto r = unsaved_.begin()->second;
        if (!store.retain(r, true)) break;
        if (std::chrono::steady_clock::now() >= deadline) break;
        continue;
      }
    }
    if (std::chrono::steady_clock::now() >= deadline) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}

bool Host::queueReceipt(const std::string& bytes) {
  const auto now = loop_.wall();
  Receipt r{sha256Hex(bytes), bytes, now, now, 0};
  const bool saved = ReceiptStore(*this, 10).retain(r, true);
  receiptsLater(1);
  return saved;
}

bool Host::replayResult(const std::string& bytes) {
  // A final driver notice may precede (or outlive) its SDK request.
  if (bytes.empty() || bytes.size() > maxReceipt) return false;
  queueReceipt(bytes);
  return replays_.result(bytes);
}

void Host::matchReceipt(const std::string& bytes, std::function<void(Answer, int)> done,
                        int64_t ended, int64_t player, bool file) {
  const auto now = loop_.wall();
  Receipt r{sha256Hex(bytes), bytes, now, now, 0, file};
  auto held = platform_.lock("results-queue");
  bool busy, delivered;
  {
    ReceiptStore store(*this, 10);
    busy = store.index.busy;
    delivered = file && store.delivered(r.id);
    if (!delivered) store.retain(r, true);
    else { store.remove(r.id); unsaved_.erase(r.id); }
  }
  if (delivered) return done(Answer::good(R"({"added":false})"), 0);
  if (!held || busy || sending_.count(r.id) || r.next > now) {
    const auto wait = r.next > now ? r.next - now : 1000;
    receiptsLater(wait);
    return done(Answer::bad(file ? "queued" : "unavailable", "YouGame can't be reached."),
                int(std::min<int64_t>(INT32_MAX, (wait + 999) / 1000)));
  }
  sendReceipt(std::move(r), [this, done, player, ended, file, held](HttpReply reply) {
    if (retry(reply.status)) return done(Answer::bad(file ? "queued" : "unavailable", "YouGame can't be reached."), reply.retryAfter);
    if (reply.status / 100 != 2)
      return done(Answer::bad(reply.status == 400 ? "badRequest" : "notAvailable", "YouGame didn't take this match's result."), 0);
    if (ended && player == player_) if (auto body = json::parseLoose(reply.body))
      replays_.receipt(body->str("id").value_or(""), ended);
    done(Answer::good(Object().flag("added", reply.status == 201).text()), 0);
  });
}

void Host::sendReceipt(Receipt r, std::function<void(HttpReply)> done) {
  sending_.insert(r.id);
  HttpRequest q;
  q.method = "POST";
  q.url = site_ + "/api/results/receipts";
  q.type = "application/octet-stream";
  q.body = r.bytes;
  http(std::move(q), [this, r = std::move(r), done](HttpReply reply) mutable {
    sending_.erase(sending_.find(r.id));
    const bool later = retry(reply.status);
    {
      ReceiptStore store(*this, 10);
      if (later) {
        r.tries = std::min(5, r.tries + 1);
        const auto wait = std::max<int64_t>(1000LL * reply.retryAfter, delays[r.tries-1]);
        reply.retryAfter = int(wait / 1000);
        r.next = loop_.wall() + wait;
        store.retain(r, false);
        receiptsLater(wait);
      } else {
        if (r.file && reply.status / 100 == 2) store.delivered(r.id, true);
        store.remove(r.id);
        unsaved_.erase(r.id);
      }
    }
    if (!later && reply.status / 100 != 2)
      platform_.log("YouGame: the results log refused the match result (" + std::to_string(reply.status) + ").");
    done(std::move(reply));
  });
}

void Host::receiptsLater(int64_t delay) {
  const auto at = loop_.now() + delay;
  if (drainTimer_ && drainAt_ <= at) return;
  if (drainTimer_) loop_.cancel(drainTimer_);
  drainAt_ = at;
  drainTimer_ = after(delay, [this] { drainTimer_ = 0; drainReceipts(); });
}
void Host::drainReceipts() {
  if (draining_) return;
  flushReceipts(0);
  auto held = platform_.lock("results-queue");
  if (!held) return receiptsLater(60000);
  const auto now = loop_.wall();
  Receipt due;
  int64_t wait = -1;
  const auto ready = [&](const std::string& id, int64_t next) {
    if (sending_.count(id)) return false;
    if (next <= now) return true;
    if (wait < 0 || next-now < wait) wait = next-now;
    return false;
  };
  {
    ReceiptStore store(*this);
    if (store.index.busy) return receiptsLater(1000);
    std::vector<std::string> drop;
    for (const auto& row : store.rows) {
      if (now-row.added > lifetime) drop.push_back(row.id);
      else if (due.id.empty() && !unsaved_.count(row.id) && ready(row.id, row.next)) {
        if (auto item = store.read(row)) {
          if (item->id.empty()) drop.push_back(row.id);
          else due = std::move(*item);
        } else if (wait < 0 || wait > 60000) wait = 60000;
      }
    }
    for (const auto& id : drop) store.remove(id);
    if (!drop.empty()) platform_.log("YouGame: discarded " + std::to_string(drop.size()) + " expired or invalid result deliveries.");
  }
  for (auto it = unsaved_.begin(); it != unsaved_.end();) {
    const auto& r = it->second;
    if (now-r.added > lifetime) it = unsaved_.erase(it);
    else {
      if (due.id.empty() && ready(r.id, r.next)) due = r;
      ++it;
    }
  }
  if (due.id.empty()) {
    if (wait >= 0) receiptsLater(std::min(wait, delays[4]));
    return;
  }
  platform_.log("YouGame: retrying a queued match result.");
  draining_ = true;
  sendReceipt(std::move(due), [this, held](HttpReply) {
    draining_ = false;
    receiptsLater(1); // release the cross-process lock and yield to the game between submissions
  });
}
} // namespace ygonline
