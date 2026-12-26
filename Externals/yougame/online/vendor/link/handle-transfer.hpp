// Transaction shared by the app broker and portable tests. Target process objects are retained
// by the caller; rollback is only legal before any handle values have been published to a game.
#pragma once
#include <array>
namespace yglink {
template<class Handle, class Duplicate, class Revoke>
bool transfer_handles(const std::array<Handle, 3>& source,
                      std::array<std::array<Handle, 3>, 2>& targets,
                      Duplicate duplicate, Revoke revoke) {
  for (int target = 0; target < 2; ++target) {
    for (int object = 0; object < 3; ++object) {
      if (!duplicate(target, object, source[object], &targets[target][object])) {
        for (int t = 0; t < 2; ++t)
          for (Handle& h : targets[t]) if (h) { revoke(t, h); h = {}; }
        return false;
      }
    }
  }
  return true;
}
}
