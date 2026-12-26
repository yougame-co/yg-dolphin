// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdlib>
#include <ctime>
#include <optional>
#include <string>

#include <gtest/gtest.h>

#include "Common/Timer.h"

namespace
{
// Sets TZ for this process only, and puts it back afterwards.
class ScopedTimeZone
{
public:
  explicit ScopedTimeZone(const char* zone)
  {
    if (const char* old = std::getenv("TZ"))
      m_old = old;
    Set(zone);
  }
  ~ScopedTimeZone() { Set(m_old ? m_old->c_str() : nullptr); }
  ScopedTimeZone(const ScopedTimeZone&) = delete;
  ScopedTimeZone& operator=(const ScopedTimeZone&) = delete;

private:
  static void Set(const char* zone)
  {
#ifdef _WIN32
    _putenv_s("TZ", zone ? zone : "");
    _tzset();
#else
    if (zone)
      setenv("TZ", zone, 1);
    else
      unsetenv("TZ");
    tzset();
#endif
  }
  std::optional<std::string> m_old;
};

// The local clock's offset from UTC in seconds, read between two reads of the UTC clock.
s64 CRuntimeOffset()
{
  const s64 before = static_cast<s64>(std::time(nullptr));
  const s64 local = static_cast<s64>(Common::Timer::GetLocalTimeSinceJan1970FromCRuntime());
  const s64 after = static_cast<s64>(std::time(nullptr));
  EXPECT_LE(after - before, 1);
  return local - before;
}

bool NearOffset(s64 offset, s64 expected)
{
  return offset >= expected - 2 && offset <= expected + 2;
}
}  // namespace

// British Columbia on Pacific time: UTC-8, or UTC-7 in summer.
TEST(OrcaTimer, CRuntimeLocalTimeInPacificTime)
{
  const ScopedTimeZone zone("PST8PDT");
  const s64 offset = CRuntimeOffset();
  EXPECT_TRUE(NearOffset(offset, -8 * 3600) || NearOffset(offset, -7 * 3600)) << offset;
}

// British Columbia on UTC-7 all year, a zone with no daylight time.
TEST(OrcaTimer, CRuntimeLocalTimeOnAFixedOffset)
{
  const ScopedTimeZone zone("MST7");
  const s64 offset = CRuntimeOffset();
  EXPECT_TRUE(NearOffset(offset, -7 * 3600)) << offset;
}

// The fallback agrees with the main path in the machine's own zone, so a PC whose zone MSVC
// can't name gets the same clock it would have had.
TEST(OrcaTimer, FallbackAgreesWithTheMainPath)
{
  const s64 main = static_cast<s64>(Common::Timer::GetLocalTimeSinceJan1970());
  const s64 fallback = static_cast<s64>(Common::Timer::GetLocalTimeSinceJan1970FromCRuntime());
  EXPECT_LE(std::llabs(main - fallback), 2) << main << " vs " << fallback;
}
