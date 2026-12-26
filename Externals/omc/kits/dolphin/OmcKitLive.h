// Sends a running match's confirmed inputs to people watching (docs/LIVE.md). For forks already using
// libcurl. Both peers run one per match. Nothing here waits for the network on the calling thread.
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once
#include "OmcKitLivePermit.h"
#include "omc/hash.h"
#include "omc/live.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#ifndef OMC_KIT_LIVE_NO_CURL
#include <curl/curl.h>
#endif

// Parentheses around min and max: curl.h can bring in windows.h with its macros.
namespace OmcKit
{
// A live collection's address, as the match's own server names it: https, a host name and a plain path.
// No user, query or fragment. Anything else sends nothing.
inline bool LiveBase(std::string_view base)
{
  constexpr std::string_view scheme = "https://";
  if (base.size() > 200 || base.substr(0, scheme.size()) != scheme)
    return false;
  base.remove_prefix(scheme.size());
  const auto slash = (std::min)(base.find('/'), base.size());
  const auto letter = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
  };
  const auto host = base.substr(0, slash);
  return !host.empty() && letter(host.front()) && letter(host.back()) &&
         std::all_of(host.begin(), host.end(),
                     [&](char c) { return letter(c) || c == '.' || c == '-' || c == ':'; }) &&
         base.find("..") == base.npos &&
         std::all_of(base.begin() + slash, base.end(), [&](char c) {
           return letter(c) || c == '/' || c == '.' || c == '-' || c == '_' || c == '~';
         });
}

inline void LiveDeclare(omc_live_policy& policy, std::string_view kind, std::string_view profile)
{
  const std::string text = "[\"" + std::string(kind) + "\",\"" + std::string(profile) + "\"]";
  omc_sha256(text.data(), text.size(), policy.declarations[0]);
  std::memcpy(policy.declarations[1], policy.declarations[0], sizeof policy.declarations[1]);
}

// The one policy both players of a cup match use, so that their signed listings are the same bytes. The
// cup's server allowed watching for both. It finds the cup through the match's ticket, not from here.
inline omc_live_policy LiveCupPolicy(std::string_view profile)
{
  omc_live_policy policy{};
  policy.minor = 4;
  policy.audience = OMC_LIVE_PUBLIC;
  policy.publisher = 0;
  LiveDeclare(policy, "omc-cup-live-1", profile);
  return policy;
}

// A friend watches a match that isn't public. The room picked this seat to send it, and only this seat signs.
inline omc_live_policy LiveFriendPolicy(std::string_view profile, uint8_t publisher)
{
  omc_live_policy policy{};
  policy.minor = 4;
  policy.audience = OMC_LIVE_PRIVATE;
  policy.publisher = publisher;
  LiveDeclare(policy, "omc-friend-live-1", profile);
  return policy;
}

// What a transport shares with the sender. Used by one worker at a time.
struct LiveTarget
{
  std::string base;
  const std::atomic<bool>* cancel = nullptr;  // the program is closing: give up at once
  const std::atomic<bool>* stop = nullptr;    // this match ended without a result
  const LivePermit* permit = nullptr;         // null: nobody else decides about it
  std::time_t clock = 0;                      // the server's clock minus this computer's
  uint32_t rate = 0;                          // for LiveBody: bytes a second, 0 for no limit
  void* handle = nullptr;                     // the transport's own, kept between posts
  void (*close)(void*) = nullptr;
  LiveTarget() = default;
  LiveTarget(const LiveTarget&) = delete;
  LiveTarget& operator=(const LiveTarget&) = delete;
  ~LiveTarget()
  {
    if (handle && close)
      close(handle);
  }
};

// The body of one post in small pieces, at a small fixed rate. The match's packets use the same line and
// can't pass what is already on it: at 1 Mbit/s a piece holds one up for 10 ms, a whole batch for 130.
// All feeds of the program share the rate, so the end of one game never doubles it for the next.
// A transport of your own should send this way too.
class LiveBody
{
public:
  static constexpr size_t PIECE = 1200;
  static constexpr size_t GIVE_UP = ~size_t{0};
  LiveBody(const uint8_t* data, size_t size, uint32_t bytes_a_second, const std::atomic<bool>* closing,
           const std::atomic<bool>* stopped = nullptr, const LivePermit* allowed = nullptr)
      : bytes(data), len(size), rate(bytes_a_second), cancel(closing), stop(stopped), permit(allowed)
  {
  }
  // The next piece into `out`, once the line is free for it. 0 at the end, GIVE_UP when the program closes,
  // the match broke off or the permission ran out.
  size_t Next(char* out, size_t room)
  {
    const size_t n = (std::min)({room, len - at, rate ? PIECE : len});
    while (n && rate)
    {
      if ((cancel && cancel->load()) || (stop && stop->load()) || (permit && !permit->Open()))
        return GIVE_UP;
      std::chrono::steady_clock::duration left;
      {
        auto& line = Line();
        std::lock_guard lock(line.mutex);
        const auto now = std::chrono::steady_clock::now();
        left = line.free - now;
        if (left <= left.zero())
        {
          // A late wake-up may be made good by one piece, never more.
          const std::chrono::microseconds takes(int64_t{1000000} * static_cast<int64_t>(n) / rate);
          line.free = (std::max)(line.free + takes, now);
          break;
        }
      }
      std::this_thread::sleep_for((std::min)(left, std::chrono::steady_clock::duration(std::chrono::milliseconds(50))));
    }
    std::memcpy(out, bytes + at, n);
    at += n;
    return n;
  }
  void Rewind() { at = 0; }

private:
  struct Shared
  {
    std::mutex mutex;
    std::chrono::steady_clock::time_point free{};
  };
  // Never destroyed: a worker may outlive the program's static objects.
  static Shared& Line()
  {
    static Shared* const line = new Shared;
    return *line;
  }
  const uint8_t* bytes;
  size_t len, at = 0;
  uint32_t rate;
  const std::atomic<bool>* cancel;
  const std::atomic<bool>* stop;
  const LivePermit* permit;
};

#ifndef OMC_KIT_LIVE_NO_CURL
// Use PostLive. Only the tests name another protocol, for a server without a certificate.
inline int PostLiveOver(const char* protocol, LiveTarget& target, const char* suffix, const uint8_t* bytes,
                        size_t len)
{
  // One handle for the whole match: a batch a second reuses its connection.
  if (!target.handle)
  {
    target.handle = curl_easy_init();
    target.close = [](void* handle) { curl_easy_cleanup(static_cast<CURL*>(handle)); };
  }
  CURL* const curl = static_cast<CURL*>(target.handle);
  if (!curl)
    return 0;
  curl_easy_reset(curl);
  struct Reply
  {
    int gap = 409;
    std::time_t date = -1;
  } reply;
  const auto discard = +[](char*, size_t size, size_t count, void*) { return size * count; };
  const auto header = +[](char* line, size_t size, size_t count, void* out) {
    const size_t n = size * count;
    auto& found = *static_cast<Reply*>(out);
    const auto value = [&](std::string_view field) {
      std::string_view text;
      if (n > field.size() && curl_strnequal(line, field.data(), field.size()))
        text = {line + field.size(), n - field.size()};
      while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
        text.remove_prefix(1);
      while (!text.empty() && (text.back() == '\r' || text.back() == '\n'))
        text.remove_suffix(1);
      return text;
    };
    if (const auto next = value("X-OMC-Live-Next:"); !next.empty())
    {
      uint32_t seq = 0;
      const auto parsed = std::from_chars(next.data(), next.data() + next.size(), seq);
      if (parsed.ec == std::errc{} && parsed.ptr == next.data() + next.size())
        found.gap = omc_live_gap(seq);
    }
    if (const auto date = value("Date:"); !date.empty() && date.size() < 128)
    {
      char buffer[128]{};
      std::memcpy(buffer, date.data(), date.size());
      found.date = curl_getdate(buffer, nullptr);
    }
    return n;
  };
  const auto closing = +[](void* data, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
    const auto& request = *static_cast<const LiveTarget*>(data);
    return (request.cancel && request.cancel->load()) || (request.stop && request.stop->load()) ||
           (request.permit && !request.permit->Open());
  };
  // On this worker's own thread, so waiting here holds up nothing else.
  LiveBody body(bytes, len, target.rate, target.cancel, target.stop, target.permit);
  const auto piece = +[](char* out, size_t size, size_t count, void* from) -> size_t {
    const size_t n = static_cast<LiveBody*>(from)->Next(out, size * count);
    return n == LiveBody::GIVE_UP ? CURL_READFUNC_ABORT : n;
  };
  // curl sends again from the start when a kept connection turns out to be gone.
  const auto rewind = +[](void* from, curl_off_t offset, int origin) -> int {
    if (offset || origin != SEEK_SET)
      return CURL_SEEKFUNC_CANTSEEK;
    static_cast<LiveBody*>(from)->Rewind();
    return CURL_SEEKFUNC_OK;
  };
  // Twice its own time: another game's feed may be using the line as well.
  const long paced = target.rate ? static_cast<long>(uint64_t{2000} * len / target.rate) : 0;
  const std::string url = target.base.substr(0, target.base.find_last_not_of('/') + 1) + suffix;
  curl_slist* headers = curl_slist_append(nullptr, *suffix ? "Content-Type: application/octet-stream" :
                                                            "Content-Type: application/json");
  if (curl_slist* const more = curl_slist_append(headers, "Expect:"))  // no extra round trip before the body
    headers = more;
  long result = 0;
#if LIBCURL_VERSION_NUM >= 0x075500
  const CURLcode only = curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, protocol);
#else
  const CURLcode only = curl_easy_setopt(curl, CURLOPT_PROTOCOLS,
                                          static_cast<long>(std::strcmp(protocol, "https") ? CURLPROTO_HTTP : CURLPROTO_HTTPS));
#endif
#ifdef CURLSSLOPT_NO_REVOKE
  // As Dolphin's own requests on Windows: the certificate is checked, an offline revocation list isn't fatal.
  curl_easy_setopt(curl, CURLOPT_SSL_OPTIONS, static_cast<long>(CURLSSLOPT_NO_REVOKE));
#endif
  if (headers && only == CURLE_OK && curl_easy_setopt(curl, CURLOPT_URL, url.c_str()) == CURLE_OK &&
      curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers) == CURLE_OK &&
      curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L) == CURLE_OK &&
      curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L) == CURLE_OK &&  // only the address that was checked
      curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 3000L + paced) == CURLE_OK &&
      curl_easy_setopt(curl, CURLOPT_POST, 1L) == CURLE_OK &&
      curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(len)) == CURLE_OK &&
      curl_easy_setopt(curl, CURLOPT_READFUNCTION, piece) == CURLE_OK &&
      curl_easy_setopt(curl, CURLOPT_READDATA, &body) == CURLE_OK &&
      curl_easy_setopt(curl, CURLOPT_SEEKFUNCTION, rewind) == CURLE_OK &&
      curl_easy_setopt(curl, CURLOPT_SEEKDATA, &body) == CURLE_OK &&
      curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header) == CURLE_OK &&
      curl_easy_setopt(curl, CURLOPT_HEADERDATA, &reply) == CURLE_OK &&
      curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, discard) == CURLE_OK &&
      curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L) == CURLE_OK &&
      curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, closing) == CURLE_OK &&
      curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &target) == CURLE_OK &&
      curl_easy_perform(curl) == CURLE_OK)
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &result);
  curl_slist_free_all(headers);
  if (reply.date != -1)
    target.clock = reply.date - std::time(nullptr);
  return result == 409 && *suffix ? reply.gap : static_cast<int>(result);
}

inline int PostLive(void* ctx, const char* suffix, const uint8_t* bytes, size_t len)
{
  auto& target = *static_cast<LiveTarget*>(ctx);
  return LiveBase(target.base) ? PostLiveOver("https", target, suffix, bytes, len) : 0;
}
#endif

// How often. Only the tests change it.
struct LivePace
{
  std::chrono::milliseconds every{1000};      // one batch of inputs
  std::chrono::milliseconds renew{20000};     // the 60 second listing
  std::chrono::milliseconds retry{1000};      // while the other side hasn't signed, and the first wait after a failure
  std::chrono::milliseconds eager{30000};     // after this long without the other side, ask only as often as renew
  std::chrono::milliseconds linger{5000};     // from the last input until the listing closes
  std::chrono::milliseconds finish_by{60000}; // the most Finish gets to send what is left
  std::chrono::milliseconds poll{100};
  // Bytes a second, a fifth of a 1 Mbit/s upload. A match makes 8 KB a second, so this still catches up after
  // an outage, or for a relay that lost its copy. Also after the match: the next one may already be running.
  uint32_t rate = 24000;  // 0 for no limit
};

class LivePublisher
{
public:
  // At OMC_START, with what omc_live_open or omc_live_open_proof returned (taken over, may be null) and the
  // address from the match's server. No address, or not https: nothing is ever sent.
#ifndef OMC_KIT_LIVE_NO_CURL
  LivePublisher(omc_live* live, std::string base) : LivePublisher(live, std::move(base), PostLive) {}
#endif
  // A transport gets ctx, or the LiveTarget without one. With a permit it sends only while that is open. When
  // the time runs out it pauses: no inputs, no renewal and no withdrawal. Once open again it goes on there.
  LivePublisher(omc_live* live, std::string base, omc_live_post post, void* ctx = nullptr, LivePace pace = {},
                std::shared_ptr<const LivePermit> permit = {})
  {
    std::unique_ptr<omc_live, decltype(&omc_live_free)> owned(live, omc_live_free);
    if (!owned || !post || !LiveBase(base))
      return;
    auto made = std::make_shared<Feed>();
    made->live = std::move(owned);
    made->target.base = std::move(base);
    made->target.cancel = &Workers().cancel;
    made->target.stop = &made->stop;
    made->permit = std::move(permit);
    made->target.permit = made->permit.get();
    made->post = post;
    made->ctx = ctx ? ctx : &made->target;
    made->pace = pace;
    made->target.rate = pace.rate;
    made->sends = omc_live_sends(made->live.get());
    made->born = Workers().withdrawn;
    // The thread owns its share of the feed. Nobody joins it: see Drain.
    Workers().running.fetch_add(1);
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
    try
    {
      std::thread(Run, made).detach();
    }
    catch (...)
    {
      Workers().running.fetch_sub(1);
      return;
    }
#else
    std::thread(Run, made).detach();
#endif
    feed = std::move(made);
  }
  LivePublisher(const LivePublisher&) = delete;
  LivePublisher& operator=(const LivePublisher&) = delete;
  // Without Finish this is Stop. Never waits.
  ~LivePublisher()
  {
    if (!finished)
      Stop();
  }

  // After every session update, on the session's thread. Copies a second of inputs at a time to memory.
  // Whatever the network does, the rows stay in the match's record until there is room for them.
  void Capture(const omc_record* record)
  {
    if (!Sending() || Paused(*feed) || feed->slot.load(std::memory_order_acquire))
      return;
    const auto now = std::chrono::steady_clock::now();
    if (now < due)
      return;
    omc_live_batch* const batch = omc_live_capture_record(feed->live.get(), record);
    if (!batch)
      return;
    // The start and a backlog go out without a pause.
    const uint32_t rows = omc_live_batch_rows(batch);
    due = rows && rows < BACKLOG ? now + feed->pace.every : now;
    feed->slot.store(batch, std::memory_order_release);
  }
  void Capture(omc_session* session) { Capture(omc_session_record(session)); }

  // At the match's result, once, before anything replaces its record. Copies the inputs still to go; the
  // worker delivers them, gives viewers a moment and closes the listing. A listing needs both signatures,
  // and the other side can't see when the rest is out: it keeps renewing for finish_by, or until it's closed.
  void Finish(const omc_record* record)
  {
    if (finished || !feed)
      return;
    // A feed that never opened has nobody to finish it for.
    if (Sending() && feed->open && !Paused(*feed))
      while (feed->n_rest < feed->rest.size() &&
             (feed->rest[feed->n_rest] = omc_live_capture_record(feed->live.get(), record)))
        ++feed->n_rest;
    finished = true;
    feed->deadline = Clock::now() + feed->pace.finish_by;
    feed->finish.store(true, std::memory_order_release);
  }
  void Finish(omc_session* session) { Finish(omc_session_record(session)); }

  // The match broke off, or a player here no longer wants to be watched: closes the listing for everyone.
  void Stop()
  {
    if (feed)
      feed->stop = true;
  }

  // A player here turned watching off or left the tournament: closes every feed of this program for everyone,
  // also one whose match is over and whose publisher is gone. Matches that start later are not affected.
  static void StopAll() { Workers().withdrawn.fetch_add(1); }

  // Before the program ends: waits until every feed is done, at most this long, then breaks off the rest.
  // True when all were done in time. 7 s is enough for a good connection. A side that doesn't send isn't
  // waited for after its match. Its last signature gives the other one up to a minute for the end.
  static bool Drain(std::chrono::milliseconds most)
  {
    auto& workers = Workers();
    workers.closing = true;
    const auto wait = [&](std::chrono::milliseconds time) {
      const auto until = std::chrono::steady_clock::now() + time;
      while (workers.running.load() && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      return !workers.running.load();
    };
    if (wait(most))
    {
      workers.closing = false;
      return true;
    }
    workers.cancel = true;
    wait(std::chrono::milliseconds(1500));
    return false;
  }

private:
  using Clock = std::chrono::steady_clock;
  static constexpr uint32_t BACKLOG = 90;  // a second is 60, a full batch 127

  struct Feed
  {
    std::unique_ptr<omc_live, decltype(&omc_live_free)> live{nullptr, omc_live_free};
    std::shared_ptr<const LivePermit> permit;
    LiveTarget target;
    omc_live_post post = nullptr;
    void* ctx = nullptr;
    LivePace pace;
    size_t posted = 0;  // bytes, by the worker
    bool sends = false;
    uint32_t born = 0;  // Count::withdrawn at its start
    std::atomic<omc_live_batch*> slot{nullptr};
    std::atomic<bool> open{false}, stop{false}, finish{false}, ended{false};
    // Written once by Finish before `finish` is set. More than finish_by lets through.
    std::array<omc_live_batch*, 136> rest{};
    size_t n_rest = 0;
    Clock::time_point deadline{};
    ~Feed()
    {
      omc_live_batch_free(slot.load());
      for (auto* batch : rest)
        omc_live_batch_free(batch);
    }
  };
  struct Count
  {
    std::atomic<int> running{0};
    std::atomic<bool> closing{false}, cancel{false};
    std::atomic<uint32_t> withdrawn{0};  // how often StopAll was called
  };
  // Never destroyed: a worker may outlive the program's static objects.
  static Count& Workers()
  {
    static Count* const count = new Count;
    return *count;
  }

  static bool Withdrawn(const Feed& f)
  {
    return f.born != Workers().withdrawn || (f.permit && f.permit->Withdrawn());
  }
  static bool Stopped(const Feed& f) { return f.stop || Withdrawn(f); }
  static bool Paused(const Feed& f) { return f.permit && !f.permit->Withdrawn() && !f.permit->Open(); }
  bool Sending() const { return feed && feed->sends && !finished && !Stopped(*feed) && !feed->ended; }

  static void Run(std::shared_ptr<Feed> feed)
  {
    // Without permission nothing goes out any more, not even the end of a match. The listing runs out.
    const bool close = Send(*feed) && (!Paused(*feed) || Withdrawn(*feed));
    feed->ended = true;
    feed->target.stop = nullptr;  // A stop cancels uploads, never the withdrawal itself.
    feed->target.permit = nullptr;
    // Close it for viewers now. If this never arrives, the listing runs out within 60 s.
    for (int i = 0; close && i < 3 && !Workers().cancel; ++i)
    {
      if (omc_live_publish(feed->live.get(), 0, feed->post, feed->ctx) == 200)
        break;
      std::this_thread::sleep_for(feed->pace.poll);
    }
    feed.reset();
    Workers().running.fetch_sub(1);
  }

  static int Post(void* feed, const char* suffix, const uint8_t* bytes, size_t len)
  {
    auto& f = *static_cast<Feed*>(feed);
    f.posted += len;
    return f.post(f.ctx, suffix, bytes, len);
  }

  // True when the listing should be closed, false to leave it alone.
  static bool Send(Feed& f)
  {
    const auto start = Clock::now();
    auto renew = start, send = start, until = (Clock::time_point::max)(), last = until;
    const auto wait = [&](int& failures) { return f.pace.retry * (1 << (std::min)(failures++, 3)); };
    int unheard = 0, unsent = 0;
    size_t next = 0;
    bool corrected = false;
    while (!Stopped(f) && !Workers().cancel)
    {
      const auto now = Clock::now();
      const bool finish = f.finish.load(std::memory_order_acquire);
      if (Paused(f))
      {
        if (finish)
          return false;
        renew = send = now;
        unheard = unsent = 0;
        std::this_thread::sleep_for(f.pace.poll);
        continue;
      }
      if (finish && until == (Clock::time_point::max)())
        until = f.deadline;
      // The other side's end may still be on its way, so this one never closes the listing here.
      if (finish && !f.sends && (now >= until || Workers().closing))
        return false;
      if (now >= until || (finish && f.sends && !f.open && !f.n_rest))
        return true;
      if (now >= renew)
      {
        const std::time_t clock = f.target.clock;
        const int status = omc_live_publish(
            f.live.get(), static_cast<uint64_t>(std::time(nullptr) + clock + 60), f.post, f.ctx);
        // A computer whose clock is wrong signs a time the server refuses. Use the server's, once.
        if (status == 400 && !corrected && std::abs(static_cast<long long>(f.target.clock - clock)) > 5)
        {
          corrected = true;
          continue;
        }
        if (status == 400 || status == 404 || status == 409)
          return false;  // refused, closed, or the two sides don't say the same
        f.open = status == 200 || (status != 202 && f.open);
        if (status == 200 || status == 202)
          unheard = 0;
        renew = Clock::now() + (status == 200 ? f.pace.renew :
                                status != 202 ? wait(unheard) :
                                now - start < f.pace.eager ? f.pace.retry : f.pace.renew);
      }
      // A withdrawal can arrive while the listing request is in flight.
      if (Stopped(f) || Workers().cancel)
        return true;
      if (f.finish.load(std::memory_order_acquire) && Clock::now() >= f.deadline)
        return f.sends;
      omc_live_batch* const waiting = f.slot.load(std::memory_order_acquire);
      omc_live_batch* const batch = waiting ? waiting : finish && next < f.n_rest ? f.rest[next] : nullptr;
      if (batch && f.open && now >= send)
      {
        f.posted = 0;
        const auto began = Clock::now();
        const int status = omc_live_forward(f.live.get(), batch, Post, &f);
        // Whatever the answer: the bytes were on the line. Holds a transport without LiveBody as well.
        send = began;
        if (f.pace.rate)
          send += std::chrono::milliseconds(static_cast<int64_t>(f.posted) * 1000 / f.pace.rate);
        if (status == 200)
        {
          unsent = 0;
          if (waiting)
          {
            omc_live_batch_free(waiting);
            f.slot.store(nullptr, std::memory_order_release);
          }
          else
            ++next;  // freed with the feed
          continue;
        }
        if (status == 202)
          continue;  // one missing packet was sent again
        if (status == 400 || status == 409 || status == 413)
          return true;
        if (status == 404)
          renew = Clock::now();  // the listing ran out
        send = (std::max)(send, Clock::now() + wait(unsent));
      }
      if (finish && f.sends && !batch)
      {
        if (last == (Clock::time_point::max)())
          last = now + f.pace.linger;
        if (now >= last)
          return true;
      }
      Clock::duration pause = f.pace.poll;
      if (batch && f.open)
        pause = std::clamp<Clock::duration>(send - Clock::now(), std::chrono::milliseconds(1), pause);
      std::this_thread::sleep_for(pause);
    }
    return true;
  }

  std::shared_ptr<Feed> feed;
  Clock::time_point due{};
  bool finished = false;
};
}  // namespace OmcKit
