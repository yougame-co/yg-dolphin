// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstring>
#include <type_traits>

#include "VideoCommon/BPMemory.h"
#include "VideoCommon/GXPipelineTypes.h"

namespace VideoCommon
{
// Only for trusted, shipped PUID v9 recordings. MSVC starts a fresh word when a bit
// field would straddle two words. Clang packs the geometry UID and pixel stages more
// tightly, even with the same UID version. Leave each player's native cache alone.
struct PipelineSeedRecord
{
  PortableVertexDeclaration vertex_decl;
  VertexShaderUid vs_uid;
  u32 geometry;
  u32 pixel_bytes;
  std::array<u8, 16> pixel_flags;
  struct Stage
  {
    u32 color;
    u32 alpha_order;
    u32 channel_indirect;
    u32 swaps_konst;
    u32 padding;
  };
  std::array<Stage, 16> stages;
  LightingUidData lighting;
  u32 rasterization;
  u32 depth;
  u32 blending;

  bool Decode(SerializedGXPipelineUid* uid) const
  {
    static_assert(GX_PIPELINE_UID_VERSION == 9);
    static_assert(sizeof(PortableVertexDeclaration) == 244 && sizeof(VertexShaderUid) == 28);
    static_assert(offsetof(pixel_shader_uid_data, stagehash) >= 17);
    static_assert(sizeof(Stage) == 20);
    *uid = {};
    uid->vertex_decl = vertex_decl;
    uid->vs_uid = vs_uid;
    auto* gs = uid->gs_uid.GetUidData();
    gs->numTexGens = geometry & 15;
    gs->primitive_type = (geometry >> 4) & 3;

    auto* ps = uid->ps_uid.GetUidData();
    // All 102 flag bits after num_values have identical offsets on both ABIs.
    std::memcpy(reinterpret_cast<u8*>(ps) + sizeof(u32), pixel_flags.data(), 13);
    const u32 count = ps->genMode_numtevstages + 1;
    if (geometry > 63 || gs->numTexGens > 8 || ps->genMode_numtexgens != gs->numTexGens ||
        vs_uid.GetUidData()->numTexGens != gs->numTexGens)
      return false;
    // num_values is a byte offset in the native key, not a count of stages.
    if (pixel_bytes == 348)
      ps->num_values = sizeof(*ps);  // pixel lighting
    else if (pixel_bytes == 20 + count * sizeof(Stage))
      ps->num_values = static_cast<u32>(offsetof(pixel_shader_uid_data, stagehash) +
                                        count * sizeof(ps->stagehash[0]));
    else
      return false;
    for (u32 i = 0; i < count; ++i)
    {
      const auto& src = stages[i];
      auto& dst = ps->stagehash[i];
      dst.cc = src.color & 0xffffff;
      dst.ac = src.alpha_order & 0xffffff;
      dst.tevorders_texmap = (src.alpha_order >> 24) & 7;
      dst.tevorders_texcoord = (src.alpha_order >> 27) & 7;
      dst.tevorders_enable = (src.alpha_order >> 30) & 1;
      dst.tevorders_colorchan = static_cast<RasColorChan>(src.channel_indirect & 7);
      dst.tevind = (src.channel_indirect >> 10) & 0x1fffff;
      const u32 swaps = src.swaps_konst;
      dst.ras_swap_r = static_cast<ColorChannel>(swaps & 3);
      dst.ras_swap_g = static_cast<ColorChannel>((swaps >> 2) & 3);
      dst.ras_swap_b = static_cast<ColorChannel>((swaps >> 4) & 3);
      dst.ras_swap_a = static_cast<ColorChannel>((swaps >> 6) & 3);
      dst.tex_swap_r = static_cast<ColorChannel>((swaps >> 10) & 3);
      dst.tex_swap_g = static_cast<ColorChannel>((swaps >> 12) & 3);
      dst.tex_swap_b = static_cast<ColorChannel>((swaps >> 14) & 3);
      dst.tex_swap_a = static_cast<ColorChannel>((swaps >> 16) & 3);
      dst.tevksel_kc = static_cast<KonstSel>((swaps >> 18) & 31);
      dst.tevksel_ka = static_cast<KonstSel>((swaps >> 23) & 31);
    }
    ps->lighting = lighting;
    uid->rasterization_state_bits = rasterization;
    uid->depth_state_bits = depth;
    uid->blending_state_bits = blending;
    return true;
  }
};
static_assert(sizeof(PipelineSeedRecord) == 636 && std::is_trivially_copyable_v<PipelineSeedRecord>);
}  // namespace VideoCommon
