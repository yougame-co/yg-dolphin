// SPDX-License-Identifier: MIT OR Apache-2.0
// Archive::Publish uses the fixture's in-memory transport. Never reach the network.
#pragma once
#include <cstdlib>
#include <map>
namespace Common
{
struct HttpRequest
{
  using Headers = std::map<std::string, std::string>;
  enum class AllowedReturnCodes { All };
  explicit HttpRequest(std::chrono::seconds) { std::abort(); }
  int GetLastResponseCode() { std::abort(); }
  std::optional<std::vector<u8>> Get(const std::string&, Headers, AllowedReturnCodes) { std::abort(); }
  std::optional<std::vector<u8>> Post(const std::string&, std::span<const u8>, Headers, AllowedReturnCodes)
  {
    std::abort();
  }
};
}
