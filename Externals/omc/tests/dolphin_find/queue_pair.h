// Real driver pair with an in-memory queue and links.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "OmcKitMenu.h"
#include "OmcProfile.h"
#include "Core/ConfigManager.h"
#include "Core/System.h"
#include "InputCommon/GCPadStatus.h"
#include "VideoCommon/OnScreenDisplay.h"
#include "check.h"
#include "yougame_online.h"
#include <deque>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>

OmcKit::Profile* omc_kit_make_BrawlPPlus();
static OmcKit::Profile* profile;
namespace OmcKit
{
const ProfileEntry omc_kit_profiles[] = {
    {"BrawlPPlus", [] { return profile = omc_kit_make_BrawlPPlus(); }}};
const int omc_kit_profile_count = 1;
}

static int searches, releases;
static bool ready, refusal, account_search;
static std::mutex guard;
static std::deque<std::vector<uint8_t>> packets[2];
static omc_link Link(int side)
{
  static int seats[] = {0, 1};
  return {&seats[side],
          [](void* ctx, const void* data, size_t n) {
            std::lock_guard lock(guard);
            auto bytes = static_cast<const uint8_t*>(data);
            packets[!*static_cast<int*>(ctx)].emplace_back(bytes, bytes + n);
          },
          [](void* ctx, uint8_t* data, uint32_t) -> size_t {
            std::lock_guard lock(guard);
            auto& in = packets[*static_cast<int*>(ctx)];
            if (in.empty())
              return 0;
            const size_t n = in.front().size();
            std::memcpy(data, in.front().data(), n);
            in.pop_front();
            return n;
          },
          [](void* ctx) { if (!*static_cast<int*>(ctx)) ++releases; }};
}

static std::string Ticket(int side)
{
  return "OMC_SECRET=" + std::string(32, '0') + "\nOMC_MACHINE=" + std::to_string(side) + "\n";
}

const yg_match_api* yg_online_match()
{
  static const yg_match_api api{
      [](yg_match_event* out, omc_link* link) -> int {
        if (std::exchange(refusal, false))
        {
          *out = {};
          return YG_MATCH_FAILED;
        }
        if (!std::exchange(ready, false))
          return 0;
        *link = Link(0);
        // The first account ticket withholds the name. On the next one
        // Native has it. Guest tickets keep the older SDK placeholder.
        const auto ticket = Ticket(0) + (account_search && releases ?
            "OMC_PLAYER_NAME=Account A\n" : "OMC_PLAYER_NAME=Player\n");
        CHECK(ticket.size() <= sizeof out->ticket);
        std::memcpy(out->ticket, ticket.data(), ticket.size());
        out->ticket_len = ticket.size();
        return YG_MATCH_READY;
      },
      [](const char* mode, const char* options) {
        CHECK(searches == releases && !std::strcmp(mode, "queue") && std::strstr(options, "unranked"));
#if OMC_KIT_POOL_FIRST
        CHECK(std::strstr(options, "shared") && std::strstr(options, "\"ask_sign_in\":false") &&
              !std::strstr(options, "own_mm"));
        if (account_search)
          CHECK(!std::strstr(options, "player_name") && !std::strstr(options, "guest"));
        else
          CHECK(std::strstr(options, "\"player_name\":\"Example#123\"") &&
                std::strstr(options, "\"guest\":true"));
#endif
        ++searches;
      }};
  return &api;
}
