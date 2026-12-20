#pragma once
#include <chrono>
#include <cstdio>
#include <string>
struct MockClock
{
  using time_point = std::chrono::steady_clock::time_point;
  static inline time_point time{};
  static time_point now() { return time; }
};
inline int cancels;
inline std::string status_json;
enum
{
  YG_MATCH_STATUS = 1, YG_MATCH_FAILED, YG_MATCH_READY
};
enum
{
  YG_PAD_A, YG_PAD_B, YG_PAD_DOWN, YG_PAD_LB, YG_PAD_LEFT, YG_PAD_RB, YG_PAD_RIGHT,
  YG_PAD_START, YG_PAD_UP, YG_PAD_X, YG_PAD_Y, YG_PAD_SEATS = 4
};
struct yg_pad
{
  int buttons, lx, ly, rx, ry, rt, lt;
};
inline int yg_pads_latest(int, yg_pad*, void*) { return 0; }
struct yg_match_event
{
  char phase[64], text[64], ticket[64];
  size_t ticket_len;
};
struct yg_match_api
{
  int (*next)(yg_match_event*, omc_link*);
  void (*find)(const char*, const char*);
  void cancel() const { ++cancels; }
  int status(char* out, size_t cap) const { return std::snprintf(out, cap, "%s", status_json.c_str()); }
  void receipt(const uint8_t*, size_t) const {}
};
const yg_match_api* yg_online_match();

// These tests have no app. The optional stdio tests use the real yougame.h.
struct yg_result
{
  int ok;
  const char* result_json;
};
enum { YG_TRANSPORT_LOCAL };
inline int yg_transport_kind() { return YG_TRANSPORT_LOCAL; }
inline long yg_json_string(const char*, const char*, char* out, size_t) { *out = 0; return -1; }
inline long yg_json_raw(const char*, const char*, char*, size_t) { return -1; }
inline int yg_json_number(const char*, const char*, double*) { return 0; }
inline long long yg_replay_claim(const char*) { return 0; }
inline long long yg_replay_read(const char*, void (*)(void*, const yg_result*), void*) { return 0; }
