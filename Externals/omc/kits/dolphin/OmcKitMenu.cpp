// The OMC kit for a game's own online menu (OmcKitMenu.h).
// SPDX-License-Identifier: MIT OR Apache-2.0
#include "OmcKitMenu.h"

#include <atomic>
#include <mutex>
#include <string>
#include <utility>

#include "Core/Core.h"
#include "OmcKitEvents.h"
#include "OmcKitSession.h"
#include "VideoCommon/OnScreenDisplay.h"

namespace OmcKitMenu
{
namespace
{
// What the game's menu asked for. MATCH: a match it followed is on; once that is over, Idle again.
enum : int
{
  ASKED_NONE,
  ASKED_SEARCH,
  ASKED_CODE,
  ASKED_MATCH,
};

// Any thread.
std::atomic<int> s_asked{ASKED_NONE};
std::atomic<unsigned> s_gen{0};      // one more on each ask
std::atomic<bool> s_pending{false};  // a Search whose Find hasn't run yet
std::atomic<bool> s_job{false};      // a Look is queued
std::atomic<void (*)()> s_code_entry{nullptr};
// Written by Look on the UI thread, read by State().
std::atomic<unsigned> s_seen{0};  // the s_gen the last Look ran after
std::atomic<bool> s_in_match{false};
std::atomic<bool> s_searching{false};
std::atomic<OmcKit::DriverState> s_driver{OmcKit::DriverState::Idle};
std::mutex s_text_lock;  // cached UI snapshot only, never held across a kit call
std::string s_match_line;
OmcKitFind::Outcome s_outcome;
OmcKit::GroupStatus s_group;
// UI thread only.
bool s_from_search = false;  // the search, or the match on, came from this menu's Search

// Every kit call goes through here, onto the UI thread (Core::QueueHostJob). Its job takes a
// Core::System& in newer Dolphin and nothing in older; a generic lambda fits both. It runs even while
// the core stops, so a queued Look always clears s_job.
template <typename F>
void OnUi(F f)
{
  Core::QueueHostJob([f](auto&&...) { f(); }, true);
}

void Look()
{
  const unsigned gen = s_gen;
  const bool in = OmcKit::InMatch();
  const OmcKit::DriverState driver = OmcKit::State();
  std::string line = in ? OmcKit::StatusLine() : std::string();
  const bool searching = OmcKitFind::Searching() || (!in && OmcKit::detail::PendingResume());
#if OMC_KIT_V4
  auto group = OmcKit::RosterStatus();
#endif
  if (!in && !searching && !s_pending)
    s_from_search = false;  // its search ended, or its match is over
  if (!s_pending)
    s_searching = searching;
  s_in_match = in;
  s_driver = driver;
  {
    std::lock_guard g(s_text_lock);
    s_match_line = std::move(line);
#if OMC_KIT_V4
    s_group = std::move(group);
#endif
    s_outcome = OmcKitFind::LastResult();
  }
  s_seen = gen;
  s_job = false;
}

void Refresh()
{
  if (!s_job.exchange(true))
    OnUi(Look);
}

void Ask(int what)
{
  ++s_gen;
  s_asked = what;
}

// The pool mode as a JSON string's contents.
std::string JsonText(const char* text)
{
  std::string out;
  for (const char* c = text; *c; ++c)
  {
    if (*c == '"' || *c == '\\')
      out += '\\';
    if (static_cast<unsigned char>(*c) >= 0x20)
      out += *c;
  }
  return out;
}
}  // namespace

void Search(const char* pool_mode, bool ranked, unsigned seats)
{
  std::string target = "{\"mode\":\"";
  target += JsonText(pool_mode && *pool_mode ? pool_mode : "unranked");
  target += ranked ? "\",\"ranked\":true}" : "\"}";
  if (seats > 1)
  {
    target.pop_back();
    target += ",\"seats\":" + std::to_string(seats) + "}";
  }
  s_pending = true;
  Ask(ASKED_SEARCH);
  OnUi([target] {
    // On false OmcKitFind has already said why on screen (no library, a match already on).
    const bool ok = OmcKitFind::Find(OmcKitFind::QUEUE, target.c_str());
    if (ok)
      s_from_search = true;
    s_searching = ok;
    s_pending = false;
  });
}

void Poll()
{
  static std::atomic<bool> queued{false};
  if (!queued.exchange(true))
    OnUi([] {
      OmcKitFind::Poll();
      queued = false;
    });
}

void WaitForCode()
{
  Ask(ASKED_CODE);
  OnUi([] {
    if (OmcKit::InMatch())
      return;
    if (s_from_search)  // this menu's own search gives way to the code
    {
      OmcKitFind::Cancel();
      s_from_search = false;
    }
    OmcKitFind::ClearResult();
    if (void (*const open)() = s_code_entry.load())
      open();
    else
      OSD::AddMessage("Enter the other player's code to play (Play by code).",
                      OSD::Duration::VERY_LONG, OSD::Color::YELLOW);
  });
}

void Stop()
{
  Ask(ASKED_NONE);
  OnUi([] {
    // Only what this menu's Search started: a search from elsewhere (the Qt menu) and a match joined
    // by code stay on, since a game's menu sends its cleanup every time it loads.
    if (!s_from_search)
      return;
    // The same cleanup comes as the game moves on to character select: a found match past meeting the
    // other side stays on (a back-out from there is the game's own leave, not this menu's).
    if (OmcKit::InMatch() && OmcKit::State() != OmcKit::DriverState::Meeting)
      return;
    s_from_search = false;
    OmcKitFind::Cancel();
    if (OmcKit::InMatch())
      OmcKit::Leave();
  });
}

Status State()
{
  Status st;
  {
    std::lock_guard guard(OmcKit::detail::event_lock);
    const auto& game = OmcKit::detail::game;
    if (game.phase == Phase::Connected ||
        (s_asked == ASKED_NONE && game.driver == OmcKit::DriverState::Over))
      return game;
  }
  const unsigned gen = s_gen;
  int asked = s_asked;
  if (asked == ASKED_NONE)
    return st;
  Refresh();
  const bool looked = s_seen == gen;  // the cached state is from after this ask
  if (looked)
  {
    std::lock_guard g(s_text_lock);
    st.outcome = s_outcome;
  }
  if (looked && s_in_match)
  {
    s_asked.compare_exchange_strong(asked, ASKED_MATCH);
    st.phase = Phase::Connected;
    st.driver = s_driver;
    std::lock_guard g(s_text_lock);
    st.text = s_match_line;
    st.group = s_group;
    return st;
  }
  if (asked == ASKED_MATCH && looked && s_searching)
    s_asked.compare_exchange_strong(asked, ASKED_SEARCH);
  else if (asked == ASKED_MATCH)  // the match is over
  {
    if (looked)
      s_asked.compare_exchange_strong(asked, ASKED_NONE);
    return st;
  }
  st.phase = Phase::Searching;
  if (looked && !s_pending && !s_searching)
  {
    if (st.outcome.result == OmcKitFind::OMC_MATCH_ENDED)
    {
      s_asked.compare_exchange_strong(asked, ASKED_NONE);
      st.phase = Phase::Idle;
      return st;
    }
    if (!st.outcome.text.empty() && st.outcome.result != OmcKitFind::OMC_CANCELLED)
    {
      st.phase = Phase::Failed;
      st.text = st.outcome.text;
      return st;
    }
    if (asked != ASKED_CODE)  // cancelled, or a match ended between two looks
    {
      s_asked.compare_exchange_strong(asked, ASKED_NONE);
      return {};
    }
  }
  st.text = asked == ASKED_CODE ? "Waiting for the other player" : "Searching for a match";
  return st;
}

void SetCodeEntry(void (*open)())
{
  s_code_entry = open;
}
}  // namespace OmcKitMenu

bool OmcKit::GameSession::Dispatch(DriverState driver, ShowNotice show)
{
  using namespace OmcKitFind;
  const auto result = LastResult();
  if (result.result != OMC_NONE && show)
  {
    // Clear before calling out. The callback may immediately start another Find.
    ClearResult();
    const char* fallback = "Search failed";
    switch (result.result)
    {
    case OMC_PEER_LEFT: fallback = "The other player left"; break;
    case OMC_MATCH_ENDED: fallback = "Match ended"; break;
    case OMC_CANCELLED: fallback = "Search cancelled"; break;
    case OMC_UPDATE_REQUIRED: fallback = "Update required"; break;
    default: break;
    }
    show(result.result, result.text.empty() ? fallback : result.text);
  }
  const auto state = OmcKitFind::State();
  return driver == DriverState::Over && (state == SearchState::Linking || state == SearchState::Playing);
}
