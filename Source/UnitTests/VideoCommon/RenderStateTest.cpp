// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>

#include <gtest/gtest.h>

#include "Common/ChunkFile.h"
#include "Common/CommonTypes.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/RenderState.h"
#include "VideoCommon/XFMemory.h"
#include "VideoCommon/XFStateManager.h"

// Orca: on GPUs without D3D11.1 logic ops (older Intel integrated graphics), logic ops are
// approximated with blending. D3D11 refuses a *_COLOR factor in the alpha blend factors, so the
// approximation must only ever put the ALPHA forms there.

static BlendingState LogicOpState(u32 mode, bool alpha_update)
{
  BlendingState state;
  state.color_update = true;
  state.alpha_update = alpha_update;
  state.logic_op_enable = true;
  state.logic_mode = static_cast<LogicOp>(mode);
  return state;
}

static bool IsColorFactor(SrcBlendFactor factor)
{
  return factor == SrcBlendFactor::DstClr || factor == SrcBlendFactor::InvDstClr;
}

static bool IsColorFactor(DstBlendFactor factor)
{
  return factor == DstBlendFactor::SrcClr || factor == DstBlendFactor::InvSrcClr;
}

TEST(OrcaLogicOpApproximation, AlphaFactorsNeverUseColorFactors)
{
  for (u32 mode = 0; mode < 16; ++mode)
  {
    for (const bool alpha_update : {true, false})
    {
      BlendingState state = LogicOpState(mode, alpha_update);
      state.ApproximateLogicOpWithBlending();
      EXPECT_FALSE(state.logic_op_enable) << "mode " << mode;
      EXPECT_FALSE(IsColorFactor(state.src_factor_alpha.Value())) << "mode " << mode;
      EXPECT_FALSE(IsColorFactor(state.dst_factor_alpha.Value())) << "mode " << mode;
    }
  }
}

TEST(OrcaLogicOpApproximation, AlphaFactorsMatchTheColorFactors)
{
  // XOR: InvDstClr / InvSrcClr for color, InvDstAlpha / InvSrcAlpha for alpha.
  BlendingState xor_state = LogicOpState(static_cast<u32>(LogicOp::Xor), true);
  xor_state.ApproximateLogicOpWithBlending();
  EXPECT_TRUE(xor_state.blend_enable);
  EXPECT_EQ(xor_state.src_factor.Value(), SrcBlendFactor::InvDstClr);
  EXPECT_EQ(xor_state.dst_factor.Value(), DstBlendFactor::InvSrcClr);
  EXPECT_EQ(xor_state.src_factor_alpha.Value(), SrcBlendFactor::InvDstAlpha);
  EXPECT_EQ(xor_state.dst_factor_alpha.Value(), DstBlendFactor::InvSrcAlpha);

  // AND: DstClr / Zero becomes DstAlpha / Zero; factors without a color form are kept.
  BlendingState and_state = LogicOpState(static_cast<u32>(LogicOp::And), true);
  and_state.ApproximateLogicOpWithBlending();
  EXPECT_EQ(and_state.src_factor_alpha.Value(), SrcBlendFactor::DstAlpha);
  EXPECT_EQ(and_state.dst_factor_alpha.Value(), DstBlendFactor::Zero);

  // OR_REVERSE keeps its alpha factors as they are.
  BlendingState or_reverse = LogicOpState(static_cast<u32>(LogicOp::OrReverse), true);
  or_reverse.ApproximateLogicOpWithBlending();
  EXPECT_EQ(or_reverse.src_factor_alpha.Value(), SrcBlendFactor::One);
  EXPECT_EQ(or_reverse.dst_factor_alpha.Value(), DstBlendFactor::InvDstAlpha);
}

TEST(OrcaLogicOpApproximation, AlphaNotWrittenKeepsAlphaUntouched)
{
  BlendingState state = LogicOpState(static_cast<u32>(LogicOp::Nand), false);
  state.ApproximateLogicOpWithBlending();
  EXPECT_EQ(state.src_factor_alpha.Value(), SrcBlendFactor::Zero);
  EXPECT_EQ(state.dst_factor_alpha.Value(), DstBlendFactor::One);
}

TEST(OrcaXFState, LoadingRefreshesEveryRangeAndCrossingWritesStartAtZero)
{
  // Save a clean tracker without calling Init(), which clears the global XF memory.
  XFStateManager state{};
  state.ResetPerVertexTransformMatrixChanges();
  state.ResetPerVertexNormalMatrixChanges();
  state.ResetPostTransformMatrixChanges();
  state.ResetLightsChanged();
  state.ResetMaterialChanges();
  std::array<u8, 128> bytes{};
  u8* cursor = bytes.data();
  PointerWrap writer(&cursor, bytes.size(), PointerWrap::Mode::Write);
  state.DoState(writer);
  ASSERT_TRUE(writer.IsWriteMode());
  const auto size = writer.Position();
  cursor = bytes.data();
  PointerWrap reader(&cursor, size, PointerWrap::Mode::Read);
  state.DoState(reader);
  ASSERT_TRUE(reader.Complete());

  using Range = std::array<int, 2>;
  EXPECT_EQ(state.GetPerVertexTransformMatrixChanges(),
            (Range{0, XFMEM_POSMATRICES_END - XFMEM_POSMATRICES}));
  EXPECT_EQ(state.GetPerVertexNormalMatrixChanges(),
            (Range{0, XFMEM_NORMALMATRICES_END - XFMEM_NORMALMATRICES}));
  EXPECT_EQ(state.GetPostTransformMatrixChanges(),
            (Range{0, XFMEM_POSTMATRICES_END - XFMEM_POSTMATRICES}));
  EXPECT_EQ(state.GetLightsChanged(), (Range{0, XFMEM_LIGHTS_END - XFMEM_LIGHTS}));
  EXPECT_EQ(state.GetMaterialChanges(), BitSet32::AllTrue(NUM_XF_COLOR_CHANNELS * 2));

  state.ResetPostTransformMatrixChanges();
  state.ResetLightsChanged();
  state.InvalidateXFRange(XFMEM_POSTMATRICES - 1, XFMEM_POSTMATRICES + 2);
  state.InvalidateXFRange(XFMEM_LIGHTS - 1, XFMEM_LIGHTS + 3);
  EXPECT_EQ(state.GetPostTransformMatrixChanges()[0], 0);
  EXPECT_EQ(state.GetLightsChanged(), (Range{0, 3}));
}
