#pragma once
#include <string>
#include <string_view>

namespace ygonline {
// Only labelled test runs join a pool. The label itself never goes on the wire.
inline std::string onlineUserAgent(const char* label, const char* pool) {
  std::string ua = "YouGameOnline/1";
  if (!label || !*label) return ua;
  ua += " YouGameAgentTest/1";
  const std::string_view tag = pool ? pool : "";
  if (!tag.empty() && tag.size() <= 40 &&
      tag.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_") == tag.npos)
    ua.append(" YouGameTestPool/").append(tag);
  return ua;
}
} // namespace ygonline
