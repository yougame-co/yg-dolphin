// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <vector>

#include "Core/Orca/Session/Session.h"

// Which of the Dolphin netplay datagrams queued for the room relay go out in this flush, and on
// which path (YouGameRoom's FlushNetplay). Transport policy only: nothing here touches the game.
namespace Orca::Net
{
enum class RelayPath : unsigned char
{
  Stay,
  Normal,
  Bulk,
};

struct RelayBudget
{
  bool normal_due = false;
  bool bulk_due = false;
  // The seat a live bulk grant carries (-1: none). Its datagrams take only the bulk path.
  int bulk_seat = -1;
  double normal_tokens = 0;
  double bulk_tokens = 0;
  // Text one room message may carry on each path.
  size_t normal_message = 0;
  size_t bulk_message = 0;
  // Grant bytes left; each bulk message keeps 1024 of it for its JSON.
  size_t bulk_left = 0;
  // Seats with a big backlog (a joiner's state): on the normal path they take what the other seats
  // leave, so the players' pads never wait behind megabytes of someone else's state.
  std::array<bool, MAX_SEATS> behind{};
};

// Per seat, datagrams leave in queue order and a seat stops at its first datagram that doesn't fit
// (ENet keeps each seat's order; across seats order does not matter). Spends the budget's tokens.
// `seat_of(entry)` and `text_of(entry)` read an entry's recipient seat and its text size.
template <class Queue, class SeatOf, class TextOf>
std::vector<RelayPath> PickRelay(const Queue& queue, SeatOf seat_of, TextOf text_of,
                                 RelayBudget& budget)
{
  std::vector<RelayPath> picks(queue.size(), RelayPath::Stay);
  size_t text = 0, bulk_text = 0;
  std::array<bool, MAX_SEATS> stopped{};
  bool bulk_stopped = !budget.bulk_due || budget.bulk_seat < 0;
  // Pass 0: seats not behind, and the bulk path. Pass 1: what the normal path has left, to the
  // seats that are behind.
  for (int pass = 0; pass < 2; ++pass)
  {
    size_t i = 0;
    for (const auto& entry : queue)
    {
      const size_t index = i++;
      if (picks[index] != RelayPath::Stay)
        continue;
      const int seat = seat_of(entry);
      const size_t size = text_of(entry);
      if (seat < 0 || seat >= MAX_SEATS)
        continue;
      if (seat == budget.bulk_seat)
      {
        if (pass != 0 || bulk_stopped)
          continue;
        if (bulk_text + size > budget.bulk_message || size > budget.bulk_tokens ||
            bulk_text + size + 1024 > budget.bulk_left)
        {
          bulk_stopped = true;
          continue;
        }
        bulk_text += size + 16;
        budget.bulk_tokens -= static_cast<double>(size);
        picks[index] = RelayPath::Bulk;
        continue;
      }
      if (!budget.normal_due || stopped[seat] || budget.behind[seat] != (pass == 1))
        continue;
      if (text + size > budget.normal_message || size > budget.normal_tokens)
      {
        stopped[seat] = true;
        continue;
      }
      text += size + 16;
      budget.normal_tokens -= static_cast<double>(size);
      picks[index] = RelayPath::Normal;
    }
  }
  return picks;
}

// What one seat may have queued for the relay. A live grant's seat, and the seat a grant just
// ended for while its backlog drains, keep the bulk queue: dropping a state transfer's queue to
// the usual size the moment a grant ends drops most of what ENet resends, and the joiner waits for
// the next grant instead of receiving the rest at the usual rate.
inline size_t RelayQueueCap(int seat, int bulk_seat, int keep_seat, size_t usual, size_t bulk)
{
  return seat >= 0 && (seat == bulk_seat || seat == keep_seat) ? bulk : usual;
}
// A seat that is behind (RelayBudget::behind) and gets nothing on the normal path for longer than
// `limit` seconds is starving: other seats' traffic is taking the whole budget. Call it after each
// flush the normal path was due; it returns each starving seat once per stretch, for one log line.
struct RelayStarve
{
  RelayStarve() { since.fill(-1); }
  std::array<double, MAX_SEATS> since{};  // -1: not starving
  std::array<bool, MAX_SEATS> said{};
};

inline std::vector<int> WatchStarved(RelayStarve& watch, const std::array<bool, MAX_SEATS>& behind,
                                     const std::array<bool, MAX_SEATS>& sent, int bulk_seat,
                                     double now, double limit)
{
  std::vector<int> starving;
  for (int seat = 0; seat < MAX_SEATS; ++seat)
  {
    if (!behind[seat] || sent[seat] || seat == bulk_seat)
    {
      watch.since[seat] = -1;
      watch.said[seat] = false;
      continue;
    }
    if (watch.since[seat] < 0)
      watch.since[seat] = now;
    else if (!watch.said[seat] && now - watch.since[seat] > limit)
    {
      watch.said[seat] = true;
      starving.push_back(seat);
    }
  }
  return starving;
}
}  // namespace Orca::Net
