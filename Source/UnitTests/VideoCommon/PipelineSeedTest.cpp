// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include "VideoCommon/PipelineSeed.h"

namespace VideoCommon
{
namespace
{
// Geometry and two pixel stages from a Windows v9 recording. The cache compares whole
// native keys, including unused stages, padding and the native num_values byte offset.
TEST(PipelineSeed, MatchesNativeDrawKey)
{
  PipelineSeedRecord record{};
  record.vertex_decl.stride = 28;
  record.vs_uid.GetUidData()->numTexGens = 2;
  record.geometry = 0x32;
  record.pixel_bytes = 60;
  record.pixel_flags = {0x80, 0x20, 1, 0, 0x82, 1};
  record.stages[0] = {0x8ffff, 0x4008fa70, 0, 0xfff9000, 0};
  record.stages[1] = {0x8fffa, 0x4908f070, 7, 0x390e4, 0};
  record.rasterization = 25;
  record.depth = 13;
  record.blending = 0x6589;

  SerializedGXPipelineUid uid;
  ASSERT_TRUE(record.Decode(&uid));
  EXPECT_EQ(uid.vertex_decl, record.vertex_decl);
  EXPECT_EQ(uid.vs_uid, record.vs_uid);
  EXPECT_EQ(+uid.rasterization_state_bits, 25u);
  EXPECT_EQ(+uid.depth_state_bits, 13u);
  EXPECT_EQ(+uid.blending_state_bits, 0x6589u);

  GeometryShaderUid geometry;
  geometry.GetUidData()->numTexGens = 2;
  geometry.GetUidData()->primitive_type = 3;
  EXPECT_EQ(uid.gs_uid, geometry);

  PixelShaderUid pixel;
  auto* ps = pixel.GetUidData();
  ps->num_values = offsetof(pixel_shader_uid_data, stagehash) + 2 * sizeof(ps->stagehash[0]);
  ps->Pretest = AlphaTestResult::Pass;
  ps->genMode_numtexgens = 2;
  ps->genMode_numtevstages = 1;
  ps->fog_fsel = FogType::Linear;
  ps->ztest = EmulatedZ::ForcedEarly;
  ps->stagehash[0].cc = 0x8ffff;
  ps->stagehash[0].ac = 0x8fa70;
  ps->stagehash[0].tevksel_kc = static_cast<KonstSel>(31);
  ps->stagehash[0].tevksel_ka = static_cast<KonstSel>(31);
  ps->stagehash[1].cc = 0x8fffa;
  ps->stagehash[1].ac = 0x8f070;
  ps->stagehash[1].tevorders_texmap = 1;
  ps->stagehash[1].tevorders_texcoord = 1;
  ps->stagehash[1].tevorders_colorchan = RasColorChan::Zero;
  ps->stagehash[1].ras_swap_g = ColorChannel::Green;
  ps->stagehash[1].ras_swap_b = ColorChannel::Blue;
  ps->stagehash[1].ras_swap_a = ColorChannel::Alpha;
  for (int i = 0; i < 2; ++i)
  {
    ps->stagehash[i].tevorders_enable = 1;
    ps->stagehash[i].tex_swap_g = ColorChannel::Green;
    ps->stagehash[i].tex_swap_b = ColorChannel::Blue;
    ps->stagehash[i].tex_swap_a = ColorChannel::Alpha;
  }
  EXPECT_EQ(uid.ps_uid, pixel);
}

TEST(PipelineSeed, RejectsInconsistentLengthsAndTexgens)
{
  PipelineSeedRecord record{};
  SerializedGXPipelineUid uid;
  record.pixel_bytes = 60;  // two stages, but flags say one
  EXPECT_FALSE(record.Decode(&uid));
  record.pixel_bytes = 40;
  ASSERT_TRUE(record.Decode(&uid));
  record.geometry = 1;
  EXPECT_FALSE(record.Decode(&uid));
}
}  // namespace
}  // namespace VideoCommon
