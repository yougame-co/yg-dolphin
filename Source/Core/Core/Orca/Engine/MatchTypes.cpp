// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Engine/MatchTypes.h"

#include <fmt/format.h>

namespace Orca::Engine
{
std::string GameResult::DetailJson() const
{
  std::string out =
      fmt::format("{{\"f\":{},\"st\":{},\"c\":[{},{}],\"s\":[{},{}],\"to\":{}", frame, stage,
                  characters[0], characters[1], stocks[0], stocks[1], timeout ? 1 : 0);
  if (players == 4)
    out = fmt::format("{{\"f\":{},\"st\":{},\"c\":[{},{},{},{}],\"s\":[{},{},{},{}],\"to\":{}",
                      frame, stage, characters[0], characters[1], characters[2], characters[3],
                      stocks[0], stocks[1], stocks[2], stocks[3], timeout ? 1 : 0);
  if (from_set_block && players != 4)
  {
    out += fmt::format(",\"k\":{},\"lg\":[{},{}],\"tb\":{}", how, ledge[0], ledge[1],
                       tiebreak ? 1 : 0);
  }
  // A game judged from its scenes ends at F and began at "fs": the span a replay of it plays. It
  // has no set fields (the room refuses a detail of more than 8 keys).
  else if (start >= 0 && frame > start)
  {
    out += fmt::format(",\"fs\":{}", start);
  }
  return out + "}";
}
}  // namespace Orca::Engine
