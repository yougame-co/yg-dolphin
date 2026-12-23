// Project+ input for two_seats.py. One local controller per process, on the CPU thread.
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once

namespace OmcKit::TwoSeats
{
inline const bool enabled = std::getenv("OMC_TWO_SEAT") && std::getenv("OMC_MACHINE");
inline GCPadStatus pad{};

inline bool Read(int port, GCPadStatus* out)
{
  if (port != 0)
    return false;
  *out = pad;
  return true;
}

inline void Step(const Guest& g, int64_t last_ran)
{
  static std::string scene;
  static uint32_t tick = 0;
  static int64_t live = -1;
  static const bool guest = std::string(std::getenv("OMC_MACHINE")) == "1";
  live = std::max(live, last_ran);  // do not rewind the local controller on replay
  GCPadStatus p{};
  if (live >= 120)
  {
    const auto n = live - 120;
    const auto cycle = (n + (guest ? 17 : 0)) % 120;
    const int sign = guest ? -1 : 1;
    if (n < 22)
      p.stickX = uint8_t(128 + sign * 85);
    else if (cycle % 60 < 10)
      p.stickX = uint8_t(128 + sign * (cycle < 60 ? 74 : -74));
    if (cycle % 30 >= 10 && cycle % 30 < 14)
      p.button = PAD_BUTTON_A;
    if (cycle >= 43 && cycle < 46)
      p.button = PAD_BUTTON_X;
    if (cycle >= 87 && cycle < 90)
      p.substickY = 240;
  }
  else
  {
    uint32_t a, b, c;
    std::string next;
    if (g.Ptr(0x805A0060, &a) && g.Ptr(a + 4, &b) && g.Ptr(b, &c))
      next = g.Str(c, 32);
    if (next != scene)
    {
      scene = next;
      tick = 0;
    }
    const auto f = tick++;
    if (scene == "scSelctCharacter")
    {
      if ((f >= 60 && f <= 63) || (f >= 140 && f <= 143))
        p.button = PAD_BUTTON_A;
      if (f >= 90 && f <= 116)
        p.stickY = 255;
      if (f >= 235 && (f - 235) % 55 < 4)
        p.button = PAD_BUTTON_START;
    }
    else if (scene == "scSelStage")
    {
      if (f >= 40 && f <= 44)
        p.stickY = 255;
      if (f >= 60 && (f - 60) % 45 < 4)
        p.button = PAD_BUTTON_A;
    }
    else if (scene != "scMelee" && f >= 30 && (f - 30) % 40 < 3)
      p.button = PAD_BUTTON_A;
  }
  if (p.button == PAD_BUTTON_A)
    p.analogA = 255;
  pad = p;
}
}  // namespace OmcKit::TwoSeats
