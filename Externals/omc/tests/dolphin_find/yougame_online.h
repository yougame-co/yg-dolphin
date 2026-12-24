#pragma once
#include <chrono>
#include <cstdio>
#include <cstring>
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
  char phase[64], text[64], ticket[8192];
  size_t ticket_len;
};
inline int mock_receipts;
inline std::string mock_receipt;
struct yg_match_api
{
  int (*next)(yg_match_event*, omc_link*);
  void (*find)(const char*, const char*);
  int (*enable_omc1)(const char*, const unsigned char*, unsigned char) = nullptr;
  int (*take_omc1)(void*, void*, unsigned char*) = nullptr;
  void cancel() const { ++cancels; }
  int status(char* out, size_t cap) const { return std::snprintf(out, cap, "%s", status_json.c_str()); }
  void receipt(const uint8_t* bytes, size_t n) const
  {
    ++mock_receipts;
    mock_receipt.assign(reinterpret_cast<const char*>(bytes), n);
  }
};
const yg_match_api* yg_online_match();
inline void yg_online_replay_root(const char*) {}
// The library's public replay uploader. Tests choose whether this library has it.
inline bool archive_uploader = true;
inline std::string archive_vote, archive_file;
inline void* yg_online_symbol(const char* name)
{
  static int symbol;
  return archive_uploader && !std::strcmp(name, "yougame_online_archive_vote") ? &symbol : nullptr;
}
inline int yg_online_archive_vote(const void* vote, size_t vote_len, const void* file, size_t len)
{
  if (!archive_uploader)
    return 0;
  archive_vote.assign(static_cast<const char*>(vote), vote_len);
  archive_file.assign(static_cast<const char*>(file), len);
  return 1;
}
inline const char* app_hello = nullptr;
inline const char* yg_hello_json() { return app_hello; }
inline int yg_connected() { return app_hello != nullptr; }

// These tests have no app. The optional stdio tests use the real yougame.h.
struct yg_result
{
  int ok;
  const char* result_json;
};
enum { YG_TRANSPORT_NONE, YG_TRANSPORT_STDIO, YG_TRANSPORT_LOCAL };
#define OMC_KIT_TEST_ONLINE 1
// test_find_old builds against a library from before guests could join a private room.
#if !OMC_TEST_OLD_LIBRARY
#define YG_MATCH_GUEST_ROOM 1
#define YG_MATCH_ACCOUNT_AUTO 1
#endif
inline bool library_current = true;
inline int yg_ready() { return yg_connected(); }
inline int yg_valid_slug(const char* slug) { return slug && *slug; }
inline int yg_online_staging_resolve(int staging) { return staging; }
inline bool yg_online_pool() { return library_current; }
struct MockHost { bool relay = true, heard = true; };
inline MockHost* yg_online_host() { static MockHost host; return &host; }
inline int mock_transport = YG_TRANSPORT_LOCAL;
inline int yg_transport_kind() { return mock_transport; }
// Compact, flat fixture objects only. The SDK tests use its real parser.
inline std::string MockValue(const char* json, const char* path)
{
  std::string input = json ? json : "";
  if (!std::strcmp(path, "netBroker.mode"))
    path = "mode";
  std::string key = std::string("\"") + path + "\":";
  auto begin = input.find(key);
  if (begin == input.npos)
    return {};
  begin += key.size();
  return input.substr(begin, input.find_first_of(",}", begin) - begin);
}
inline long yg_json_string(const char* json, const char* path, char* out, size_t cap)
{
  auto s = MockValue(json, path);
  return s.size() >= 2 && s[0] == '"' ? std::snprintf(out, cap, "%s", s.substr(1, s.size()-2).c_str()) : -1;
}
inline int yg_json_bool(const char* json, const char* path, int* out)
{
  auto s = MockValue(json, path);
  if (out) *out = s == "true";
  return s == "true" || s == "false";
}
inline long yg_json_count(const char* json, const char* path)
{
  if (!json || *path || *json != '{') return -1;
  long n = 0;
  for (; *json; ++json) n += *json == '"' && json[1] == ':';
  return n;
}
inline long yg_json_raw(const char* json, const char* path, char*, size_t)
{
  auto s = MockValue(json, path);
  return s.empty() ? -1 : long(s.size());
}
inline int yg_json_number(const char* json, const char* path, double* out)
{
  auto s = MockValue(json, path);
  if (s.empty() || s.find_first_not_of("0123456789") != s.npos) return 0;
  *out = std::stod(s);
  return 1;
}
inline long long yg_replay_claim(const char*) { return 0; }
inline long long yg_replay_read(const char*, void (*)(void*, const yg_result*), void*) { return 0; }
