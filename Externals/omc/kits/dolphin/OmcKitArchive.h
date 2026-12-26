// Optional staging transport for forks already linking libcurl. The app and
// standalone hosts can supply their own omc_archive::post instead.
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once
#include "omc/archive.h"
#include <chrono>
#include <string>
#include <string_view>
#include <thread>
#include <curl/curl.h>

namespace OmcKit
{
// Called only on the evidence worker. Never follow redirects, forward account
// headers, or send a private file. The receipt uploader may still be in flight.
inline int PostStagingReplay(void*, const char* suffix, const uint8_t* bytes, size_t len,
                             uint8_t peer_sig[64])
{
  const bool vote = std::string(suffix) == "/votes";
  if (*suffix && !vote)
    return 0;
  const std::string url = std::string("https://staging.yougame.co/api/omc/replays") + suffix;
  for (int attempt = 0; attempt < 3; ++attempt)
  {
    if (attempt)
      std::this_thread::sleep_for(std::chrono::milliseconds(attempt == 1 ? 300 : 1200));
    CURL* curl = curl_easy_init();
    if (!curl)
      return 0;
    curl_slist* headers = curl_slist_append(nullptr, "Content-Type: application/octet-stream");
    std::string response;
    const auto receive = +[](char* data, size_t size, size_t n, void* ctx) -> size_t {
      auto& out = *static_cast<std::string*>(ctx);
      if (size != 1 || n > 4096 - out.size())
        return 0;
      out.append(data, n);
      return n;
    };
    long status = 0;
    if (headers && curl_easy_setopt(curl, CURLOPT_URL, url.c_str()) == CURLE_OK &&
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers) == CURLE_OK &&
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L) == CURLE_OK &&
        curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 5000L) == CURLE_OK &&
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(len)) == CURLE_OK &&
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, bytes) == CURLE_OK &&
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, receive) == CURLE_OK &&
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response) == CURLE_OK &&
        curl_easy_perform(curl) == CURLE_OK)
      curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(curl);
    curl_slist_free_all(headers);
    if (vote && status == 200)
    {
      if (response.size() != 128)
        return 0;
      constexpr std::string_view digits = "0123456789abcdef";
      for (size_t i = 0; i < 64; ++i)
      {
        const auto hi = digits.find(response[i * 2]), lo = digits.find(response[i * 2 + 1]);
        if (hi == digits.npos || lo == digits.npos)
          return 0;
        peer_sig[i] = static_cast<uint8_t>(hi * 16 + lo);
      }
    }
    if (status && status != 404 && status < 500)
      return static_cast<int>(status);
  }
  return 0;
}
}  // namespace OmcKit
