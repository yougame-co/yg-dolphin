// Fake wall clock, journal transactions and HTTP only.
#include "host_fixture.hpp"
#include <cassert>
#include <iostream>
using namespace ygonline;

namespace {
const std::string endpoint = "https://staging.yougame.co/api/results/receipts";
struct ReceiptSite : Site {
  bool writable = true, blocked = false, busySlot = false;
  int busyIndex = 0;
  std::function<void(HttpReply)> pending;
  std::shared_ptr<void> lock(const std::string& name) override {
    return blocked ? nullptr : Site::lock(name);
  }
  ReplayJournalFile replayJournal(const std::string& key) override {
    if (key == sha256Hex("yougame-receipts/https://staging.yougame.co") && busyIndex > 0) {
      --busyIndex;
      return {{}, {}, true};
    }
    if (busySlot && receiptFiles.count(key) && receiptFiles.at(key).front() != '[') return {{}, {}, true};
    return writable ? Site::replayJournal(key) : ReplayJournalFile{};
  }
  void http(HttpRequest r, std::function<void(HttpReply)> done) override {
    assert(r.method == "POST" && r.type == "application/octet-stream" && r.headers.empty() && r.bearer.empty());
    assert(r.url == endpoint);
    asked.push_back(r);
    if (slow) pending = std::move(done); else done(replies[r.url]);
  }
};
std::string request(const std::string& hex) {
  return "yg " + Object().num("id", 1).str("type", "matchReceipt").str("receipt", hex).text();
}
void ignore(const std::string&) {}
}
int main() {
  Clock clock;
  ReceiptSite site;
  site.replies[endpoint] = {201};
  std::string said;
  {
    Host host(clock, site, true, [&](const std::string& s) { said += s; });
    host.line(request("00ff41")); // no hello or sign-in
    assert(site.asked.size() == 1 && site.asked[0].body == std::string("\0\xff\x41", 3));
    assert(said.find("\"added\":true") != std::string::npos && site.receiptFiles.empty());
    site.replies[endpoint] = {503, "", 90};
    host.line(request("ff00"));
    clock.pass(31000);
    assert(site.asked.size() == 2 && site.receiptFiles.size() == 2);
  }
  site.replies[endpoint] = {200};
  {
    Host host(clock, site, false, ignore); // separate production and staging journals
    clock.pass(61000);
    assert(site.asked.size() == 2);
  }
  {
    site.blocked = true;
    Host host(clock, site, true, ignore);
    clock.pass(11000);
    assert(site.asked.size() == 2);
    site.blocked = false;
    clock.pass(60000);
    assert(site.asked.size() == 3 && site.asked.back().body == std::string("\xff\0", 2));
    assert(site.receiptFiles.empty());
  }
  {
    ReceiptSite p;
    p.slow = true;
    { Host host(clock, p, true, ignore); host.line(request("ab")); }
    assert(p.receiptFiles.size() == 2); // shutdown before the HTTP callback
    p.pending = {}; // the old process releases its delivery lock on exit
    p.slow = false; p.replies[endpoint] = {200};
    Host restarted(clock, p, true, ignore); clock.pass(12000);
    assert(p.asked.size() == 2 && p.asked.back().body == std::string("\xab", 1) && p.receiptFiles.empty());
  }
  {
    ReceiptSite p; p.writable = false; p.replies[endpoint] = {408};
    Host host(clock, p, true, ignore); host.line(request("01"));
    p.replies[endpoint] = {201}; clock.pass(31000);
    assert(p.asked.size() == 2 && p.receiptFiles.empty());
  }
  {
    ReceiptSite p; p.replies[endpoint] = {503};
    Host host(clock, p, true, ignore);
    host.line(request("01"));
    p.busySlot = true;
    clock.pass(31000);
    assert(p.asked.size() == 1 && p.receiptFiles.size() == 2);
    p.busySlot = false;
    p.replies[endpoint] = {200};
    clock.pass(60000);
    assert(p.asked.size() == 2 && p.receiptFiles.empty());
  }
  {
    ReceiptSite p; p.replies[endpoint] = {503};
    Host host(clock, p, true, ignore);
    host.line(request("01"));
    for (auto& [key, data] : p.receiptFiles) if (data.front() != '[') data.back() ^= 1;
    clock.pass(31000);
    assert(p.asked.size() == 1 && p.receiptFiles.empty()); // a damaged payload never goes on the wire
  }
  {
    ReceiptSite p; p.replies[endpoint] = {429};
    { Host host(clock, p, true, ignore);
      for (int i = 0; i < 70; ++i) host.line(request(std::to_string(10+i) + std::string(65534, 'a')));
      assert(p.receiptFiles.size() == 65); // 64 payloads plus index
      size_t total = 0;
      for (const auto& [key, data] : p.receiptFiles) if (data.size() >= 32768) total += data.size();
      assert(total == 2 * 1024 * 1024);
    }
    const auto before = p.asked.size();
    clock.at += 15LL * 86400000;
    Host restarted(clock, p, true, ignore); clock.pass(11000);
    assert(p.asked.size() == before && p.receiptFiles.empty());
  }
  {
    // A brief collision is retried before the first POST.
    ReceiptSite p; p.slow = true; p.busyIndex = 1;
    Host host(clock, p, true, ignore); host.line(request("ab"));
    assert(p.receiptFiles.size() == 2 && p.asked.size() == 1);
  }
  {
    // Longer contention outlives the initial wait, then clears during shutdown.
    ReceiptSite p; p.busyIndex = 100;
    {
      Host host(clock, p, true, ignore); host.line(request("ab"));
      assert(p.receiptFiles.empty() && p.busyIndex < 100);
      p.busyIndex = 2;
      host.end();
      assert(p.receiptFiles.size() == 2);
    }
    p.replies[endpoint] = {201};
    Host restarted(clock, p, true, ignore); clock.pass(11000);
    assert(p.asked.size() == 1 && p.asked.back().body == "\xab" && p.receiptFiles.empty());
  }
  {
    // Two hosts sharing the site lock, including a second explicit submission.
    ReceiptSite p; p.slow = true;
    Host first(clock, p, true, ignore), second(clock, p, true, ignore);
    first.line(request("aa"));
    second.line(request("aa"));
    clock.pass(11000);
    assert(p.asked.size() == 1 && p.pending && p.lock("results-queue") == nullptr);
    auto answer = std::move(p.pending); answer({201}); answer = {};
    clock.pass(61000);
    assert(p.asked.size() == 1 && p.receiptFiles.empty());
  }
  std::cout << "offline receipt delivery passed\n";
}
