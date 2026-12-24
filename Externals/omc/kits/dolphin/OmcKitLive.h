// Optional adapter for forks already using libcurl. Both peers run one instance per match.
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once
#include "omc/live.h"
#include <atomic>
#include <chrono>
#include <charconv>
#include <string_view>
#include <ctime>
#include <memory>
#include <string>
#include <thread>
#include <curl/curl.h>

namespace OmcKit
{
inline int PostStagingLive(void*, const char* suffix, const uint8_t* bytes, size_t len)
{
  const std::string url = std::string("https://staging.yougame.co/api/omc/live") + suffix;
  CURL* curl = curl_easy_init();
  if (!curl)
    return 0;
  curl_slist* headers = curl_slist_append(nullptr, *suffix ? "Content-Type: application/octet-stream" :
                                                            "Content-Type: application/json");
  const auto discard = +[](char*, size_t size, size_t count, void*) { return size * count; };
  int gap = 409;
  const auto header = +[](char* bytes, size_t size, size_t count, void* out) {
    const size_t n = size * count;
    constexpr std::string_view field = "X-OMC-Live-Next:";
    if (n > field.size() && curl_strnequal(bytes, field.data(), field.size()))
    {
      std::string_view value(bytes + field.size(), n - field.size());
      while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
        value.remove_prefix(1);
      while (!value.empty() && (value.back() == '\r' || value.back() == '\n'))
        value.remove_suffix(1);
      uint32_t seq = 0;
      const auto end = value.data() + value.size();
      const auto parsed = std::from_chars(value.data(), end, seq);
      if (parsed.ec == std::errc{} && parsed.ptr == end)
        *static_cast<int*>(out) = omc_live_gap(seq);
    }
    return n;
  };
  long result = 0;
  if (headers && curl_easy_setopt(curl, CURLOPT_URL, url.c_str()) == CURLE_OK &&
      curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers) == CURLE_OK &&
      curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L) == CURLE_OK &&
      curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 3000L) == CURLE_OK &&
      curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(len)) == CURLE_OK &&
      curl_easy_setopt(curl, CURLOPT_POSTFIELDS, bytes) == CURLE_OK &&
      curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header) == CURLE_OK &&
      curl_easy_setopt(curl, CURLOPT_HEADERDATA, &gap) == CURLE_OK &&
      curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, discard) == CURLE_OK &&
      curl_easy_perform(curl) == CURLE_OK)
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &result);
  curl_slist_free_all(headers);
  curl_easy_cleanup(curl);
  return result == 409 && *suffix ? gap : static_cast<int>(result);
}

class LivePublisher
{
public:
  // Create at OMC_START with both verified policies and all local watch choices.
  LivePublisher(omc_session* session, const omc_live_policy& policy, uint8_t watch_ports,
                int (*safe)(const uint8_t*, size_t),
                omc_live_post post = PostStagingLive, void* ctx = nullptr)
      : live(omc_live_open(session, &policy, watch_ports, safe), omc_live_free)
  {
    if (live && post)
      worker = std::thread([this, post, ctx] { Run(post, ctx); });
  }
  // Call after updates on the session thread. A full queue leaves rows in the session's record.
  void Capture(omc_session* session)
  {
    if (!stopped && !pending.load())
      pending.store(omc_live_capture(live.get(), session));
  }
  void Stop() { stopped = true; }  // On any local opt-out, including mid-match.
  ~LivePublisher()
  {
    Stop();
    if (worker.joinable())
      worker.join();
    omc_live_batch_free(pending.exchange(nullptr));
  }

private:
  void Run(omc_live_post post, void* ctx)
  {
    using namespace std::chrono_literals;
    std::time_t refresh = 0;
    bool ready = false;
    while (!stopped)
    {
      const auto now = std::time(nullptr);
      if (now >= refresh)
      {
        const int status = omc_live_publish(live.get(), now + 60, post, ctx);
        if (status == 400 || status == 404 || status == 409)
          break;
        ready = status == 200;
        refresh = now + (ready ? 20 : 1);
      }
      if (auto* batch = pending.load(); ready && batch && !stopped)
      {
        const int status = omc_live_forward(live.get(), batch, post, ctx);
        if (status == 200)
          omc_live_batch_free(pending.exchange(nullptr));
        else if (status == 202)
          continue;  // resend one missing packet, then check Stop and refresh
        else if (status == 400 || status == 409 || status == 413)
          break;
        else if (status == 404)
          refresh = 0;
      }
      std::this_thread::sleep_for(250ms);
    }
    stopped = true;
    for (int i = 0; i < 3 && omc_live_publish(live.get(), 0, post, ctx) != 200; ++i)
      std::this_thread::sleep_for(250ms);
  }
  std::unique_ptr<omc_live, decltype(&omc_live_free)> live;
  std::atomic<omc_live_batch*> pending{nullptr};
  std::atomic<bool> stopped{false};
  std::thread worker;
};
}  // namespace OmcKit
