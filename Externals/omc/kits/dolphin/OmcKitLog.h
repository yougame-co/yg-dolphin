// The app retains [omc-kit] diagnostics. Keep dynamic values on one line
// and omit paths, addresses and endpoints, including in opt-in debug logs.
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once

#include <string_view>

namespace OmcKit::detail
{
inline const char* LogText(const char* text)
{
  const std::string_view line(text);
  if (line.find_first_of("/\\@\r\n") != line.npos)
    return "[redacted]";
  // A colon within a word can be a port or part of an IPv6 literal.
  // Keep ordinary labels ("status: ...") and sentence punctuation.
  int dots = 0;
  for (size_t i = 0; i < line.size(); ++i)
  {
    const char c = line[i];
    if (c == ':' && i + 1 < line.size() && line[i + 1] != ' ')
      return "[redacted]";
    if (c == '.' && i && line[i - 1] >= '0' && line[i - 1] <= '9' &&
        i + 1 < line.size() && line[i + 1] >= '0' && line[i + 1] <= '9')
    {
      if (++dots == 3)
        return "[redacted]";
    }
    else if (c < '0' || c > '9')
      dots = 0;
  }
  return text;
}
}  // namespace OmcKit::detail
