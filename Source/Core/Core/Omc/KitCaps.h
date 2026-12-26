// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string_view>

#include "omc/omc1.h"

namespace Omc
{
inline constexpr bool kMeshRuntime = true;

namespace YouGame::KitCaps
{
// Keep the three existing capability sets. Only the HELLO maximum names a wire minor.
#define OMC_STRINGIFY_IMPL(x) #x
#define OMC_STRINGIFY(x) OMC_STRINGIFY_IMPL(x)
#define OMC_CAP "omc1:" OMC_STRINGIFY(OMC_WIRE_MINOR_V4)
inline constexpr std::string_view Wire = OMC_CAP;
struct Lines
{
  const char* finder;
  const char* bridge;
  const char* embed;
};

constexpr Lines ForRuntime(bool mesh)
{
  // Only the bridge receives controller snapshots. Finder and Embed use the yg-pads relay.
  if (mesh)
    return {R"(yg {"caps":["join","pads","controls","match",")" OMC_CAP R"("]})",
            R"(yg {"caps":["join","match","online",")" OMC_CAP R"(","stable-pads"]})",
            R"(yg {"caps":["view","fullscreen","pads","controls",")" OMC_CAP R"("]})"};
  return {R"(yg {"caps":["join","pads","controls","match"]})",
          R"(yg {"caps":["join","match","online","stable-pads"]})",
          R"(yg {"caps":["view","fullscreen","pads","controls"]})"};
}

inline constexpr auto Finder = ForRuntime(kMeshRuntime).finder;
inline constexpr auto Bridge = ForRuntime(kMeshRuntime).bridge;
inline constexpr auto Embed = ForRuntime(kMeshRuntime).embed;
#undef OMC_CAP
#undef OMC_STRINGIFY
#undef OMC_STRINGIFY_IMPL
}  // namespace YouGame::KitCaps
}  // namespace Omc
