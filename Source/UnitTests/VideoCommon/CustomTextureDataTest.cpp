// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstddef>
#include <gtest/gtest.h>
#include <string>
#include <vector>

#include "Common/CommonTypes.h"
#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/StringUtil.h"
#include "VideoCommon/Assets/CustomTextureData.h"
#include "VideoCommon/Assets/TextureAssetUtils.h"
#include "VideoCommon/VideoConfig.h"

namespace VideoCommon
{
namespace
{
class CustomTextureDataTest : public testing::Test
{
protected:
  void SetUp() override
  {
    g_backend_info.bSupportsST3CTextures = true;
    m_dir = File::CreateTempDir();
    ASSERT_FALSE(m_dir.empty());
    m_path = m_dir + "/texture.dds";
  }

  void TearDown() override
  {
    g_backend_info.bSupportsST3CTextures = m_saved_s3tc;
    if (!m_dir.empty())
      File::DeleteDirRecursively(m_dir);
  }

  static std::array<u32, 32> RgbHeader(u32 width, u32 height, u32 pitch, u32 mips)
  {
    std::array<u32, 32> header{};
    header[0] = 0x20534444;  // "DDS "
    header[1] = 124;
    header[2] = 0x1007 | 0x8 | 0x80000 | 0x20000;  // Texture, pitch, linear size, mip count
    header[3] = height;
    header[4] = width;
    header[5] = pitch;
    header[7] = mips;
    header[19] = 32;    // DDS_PIXELFORMAT size
    header[20] = 0x40;  // RGB
    header[22] = 24;
    header[23] = 0xff0000;
    header[24] = 0x00ff00;
    header[25] = 0x0000ff;
    header[27] = 0x1000;  // DDSCAPS_TEXTURE

    return header;
  }

  // RGB24 in BGR byte order. The top level may have padding, later levels are packed.
  static bool WriteDDS(const std::string& path, u32 width, u32 height, u32 pitch, u32 mips,
                       size_t bytes)
  {
    const auto header = RgbHeader(width, height, pitch, mips);
    std::string pixels(bytes, '\0');
    for (size_t i = 0; i < bytes; ++i)
      pixels[i] = static_cast<char>(i);
    File::IOFile file(path, "wb");
    return file.WriteArray(header) && file.WriteString(pixels) && file.Close();
  }

  bool WriteDX10(u32 format, bool cube, u32 count, const std::vector<u8>& pixels,
                 u32 side = 12) const
  {
    std::array<u32, 32> header{};
    header[0] = 0x20534444;
    header[1] = 124;
    header[2] = 0x1007 | 0x80000 | 0x20000;  // Texture, linear size, mip count
    header[3] = header[4] = side;
    header[5] = 9 * (format == 71 ? 8 : 16);
    header[7] = 4;
    header[19] = 32;
    header[20] = 4;           // DDPF_FOURCC
    header[21] = 0x30315844;  // "DX10"
    header[27] = 0x401008;
    header[28] = cube ? 0xfe00 : 0;
    const std::array<u32, 5> dx10{format, 3, cube ? 4u : 0u, count, 0};
    File::IOFile file(m_path, "wb");
    return file.WriteArray(header) && file.WriteArray(dx10) &&
           file.WriteBytes(pixels.data(), pixels.size()) && file.Close();
  }

  void ExpectRejected() const
  {
    CustomTextureData texture;
    EXPECT_FALSE(LoadDDSTexture(&texture, m_path));
    EXPECT_TRUE(texture.m_slices.empty());
    CustomTextureData::ArraySlice::Level level;
    EXPECT_FALSE(LoadDDSTexture(&level, m_path, 1));
    EXPECT_TRUE(level.data.empty());
  }

  const bool m_saved_s3tc = g_backend_info.bSupportsST3CTextures;
  std::string m_dir;
  std::string m_path;
};

TEST_F(CustomTextureDataTest, LoadsDX10MipChains)
{
  struct Image
  {
    u32 dxgi;
    AbstractTextureFormat format;
    u32 block_bytes;
    AbstractTextureType type;
    u32 count;
    u32 slices;
  };
  using Type = AbstractTextureType;
  constexpr Image images[] = {
      {71, AbstractTextureFormat::DXT1, 8, Type::Texture_2D, 1, 1},
      {77, AbstractTextureFormat::DXT5, 16, Type::Texture_2D, 1, 1},
      {77, AbstractTextureFormat::DXT5, 16, Type::Texture_2DArray, 3, 3},
      {71, AbstractTextureFormat::DXT1, 8, Type::Texture_CubeMap, 1, 6},
      {71, AbstractTextureFormat::DXT1, 8, Type::Texture_CubeMap, 2, 12},
  };
  constexpr std::array<u32, 4> sides{12, 6, 3, 1};
  constexpr std::array<u32, 4> rows{12, 8, 4, 4};
  constexpr std::array<u32, 4> blocks{9, 4, 1, 1};
  for (const auto& image : images)
  {
    SCOPED_TRACE(testing::Message() << "DXGI " << image.dxgi << " slices " << image.slices);
    std::vector<u8> pixels;
    for (u32 slice = 0; slice < image.slices; ++slice)
    {
      for (u32 mip = 0; mip < blocks.size(); ++mip)
        pixels.insert(pixels.end(), blocks[mip] * image.block_bytes, u8(1 + slice * 4 + mip));
    }
    ASSERT_TRUE(WriteDX10(image.dxgi, image.type == Type::Texture_CubeMap, image.count, pixels));

    for (const bool pack : {false, true})
    {
      SCOPED_TRACE(pack);
      CustomTextureData texture;
      if (pack)
      {
        ASSERT_TRUE(LoadTextureDataFromFile("test", StringToPath(m_path), image.type, &texture));
      }
      else
      {
        ASSERT_TRUE(LoadDDSTexture(&texture, m_path));
      }

      ASSERT_EQ(texture.m_slices.size(), image.slices);
      for (u32 slice = 0; slice < image.slices; ++slice)
      {
        const auto& levels = texture.m_slices[slice].m_levels;
        ASSERT_EQ(levels.size(), sides.size());
        for (u32 mip = 0; mip < levels.size(); ++mip)
        {
          const auto& level = levels[mip];
          EXPECT_EQ(level.format, image.format);
          EXPECT_EQ(level.width, sides[mip]);
          EXPECT_EQ(level.height, sides[mip]);
          EXPECT_EQ(level.row_length, rows[mip]);
          ASSERT_EQ(level.data.size(), blocks[mip] * image.block_bytes);
          for (const u8 byte : level.data)
            ASSERT_EQ(byte, 1 + slice * 4 + mip);
        }
      }
    }
  }
}

TEST_F(CustomTextureDataTest, ChecksRgba8Mip)
{
  // OMC ad515078b1: two RGBA8 pixels with pitch alone or both size flags.
  auto header = RgbHeader(2, 1, 8, 1);
  header[20] = 0x41;
  header[22] = 32;
  header[23] = 0x000000ff;
  header[25] = 0x00ff0000;
  header[26] = 0xff000000;
  const std::array<u8, 8> pixels{0x11, 0x22, 0x33, 0xff, 0x44, 0x55, 0x66, 0xff};
  for (const u32 flags : {0x1007u | 0x8u, 0x1007u | 0x8u | 0x80000u})
  {
    SCOPED_TRACE(flags);
    header[2] = flags;
    File::IOFile file(m_path, "wb");
    ASSERT_TRUE(file.WriteArray(header) && file.WriteArray(pixels) && file.Close());
    CustomTextureData texture;
    ASSERT_TRUE(LoadDDSTexture(&texture, m_path));
    ASSERT_EQ(texture.m_slices.size(), 1u);
    const auto& levels = texture.m_slices[0].m_levels;
    ASSERT_EQ(levels.size(), 1u);
    const auto& level = levels[0];
    EXPECT_EQ(level.format, AbstractTextureFormat::RGBA8);
    EXPECT_EQ(level.width, 2u);
    EXPECT_EQ(level.height, 1u);
    EXPECT_EQ(level.row_length, 2u);
    ASSERT_EQ(level.data.size(), pixels.size());
    for (size_t i = 0; i < pixels.size(); ++i)
      EXPECT_EQ(level.data[i], pixels[i]);

    ASSERT_TRUE(file.Open(m_path, "wb") && file.WriteArray(header) &&
                file.WriteBytes(pixels.data(), pixels.size() - 1) && file.Close());
    ExpectRejected();
  }
}

TEST_F(CustomTextureDataTest, RejectsInvalidLayoutBeforeAllocating)
{
  const auto reject = [&](u32 width, u32 height, u32 pitch, u32 mips, size_t bytes) {
    SCOPED_TRACE(testing::Message() << width << "x" << height << " pitch " << pitch << " mips "
                                    << mips << " bytes " << bytes);
    ASSERT_TRUE(WriteDDS(m_path, width, height, pitch, mips, bytes));
    ExpectRejected();
  };

  reject(2, 2, 9, 1, 17);  // Truncated padded row
  reject(2, 2, 3, 1, 12);  // Too narrow
  reject(2, 2, 7, 1, 14);  // Partial pixel
  reject(2, 2, 0xfffffffc, 1, 12);
  reject(2, 2, 6, 2, 14);  // First level fits, second is one byte short
  reject(2, 2, 6, 3, 18);  // Too many levels even with enough bytes
  reject(0xffffffff, 0xffffffff, 6, 1, 12);
  reject(16384, 16384, 49152, 1, 12);  // Legal dimensions but no room for the image
}

TEST_F(CustomTextureDataTest, RejectsIncompleteOrOverflowingDX10Layouts)
{
  // A 12x12 BC1 chain occupies (9 + 4 + 1 + 1) * 8 = 120 bytes per slice.
  const auto reject = [&](bool cube, u32 count, size_t bytes) {
    SCOPED_TRACE(testing::Message() << "cube " << cube << " count " << count << " bytes " << bytes);
    ASSERT_TRUE(WriteDX10(71, cube, count, std::vector<u8>(bytes)));
    ExpectRejected();
  };
  reject(false, 0, 120);
  reject(false, 0xffffffff, 120);
  reject(true, 0xffffffff, 120);
  reject(true, 0x2aaaaaab, 240);   // Six times the cube count would wrap to two faces in u32.
  reject(false, 0x20000001, 120);  // Count times layer stride would wrap to 120 bytes in u32.
  reject(false, 3, 359);           // Missing the final byte of layer three.
  reject(true, 1, 719);            // Missing the final byte of face six.
  reject(true, 2, 1439);

  // The BC3 top level alone would require 2^32 bytes per layer.
  ASSERT_TRUE(WriteDX10(77, false, 2, std::vector<u8>(240), 65536));
  ExpectRejected();
}

TEST_F(CustomTextureDataTest, RejectsShortHeaders)
{
  for (const u64 size : {3u, 127u, 147u})
  {
    SCOPED_TRACE(size);
    ASSERT_TRUE(WriteDX10(71, false, 1, std::vector<u8>(120)));
    File::IOFile file(m_path, "r+b");
    ASSERT_TRUE(file.Resize(size) && file.Close());
    ExpectRejected();
  }
}

TEST_F(CustomTextureDataTest, LoadsPaddedRgbAndPackedMip)
{
  ASSERT_TRUE(WriteDDS(m_path, 2, 2, 9, 2, 21));
  CustomTextureData texture;
  ASSERT_TRUE(LoadDDSTexture(&texture, m_path));
  ASSERT_EQ(texture.m_slices.size(), 1u);
  const auto& levels = texture.m_slices[0].m_levels;
  ASSERT_EQ(levels.size(), 2u);
  EXPECT_EQ(levels[0].row_length, 3u);
  ASSERT_EQ(levels[0].data.size(), 24u);
  EXPECT_EQ(levels[0].data[12], 11);
  ASSERT_EQ(levels[1].data.size(), 4u);
  EXPECT_EQ(levels[1].data[0], 20);
  EXPECT_EQ(levels[1].data[1], 19);
  EXPECT_EQ(levels[1].data[2], 18);
  EXPECT_EQ(levels[1].data[3], 255);
}

TEST_F(CustomTextureDataTest, LoadsBytePaddedRgbWithPitchOnly)
{
  auto header = RgbHeader(2, 2, 8, 1);
  header[2] = 0x1007 | 0x8;  // DDSD_PITCH only
  const std::array<u8, 16> pixels{3, 2, 10, 3, 2, 11, 0, 0, 3, 2, 20, 3, 2, 21, 0, 0};
  File::IOFile file(m_path, "wb");
  ASSERT_TRUE(file.WriteArray(header) && file.WriteArray(pixels) && file.Close());

  for (const bool pack : {false, true})
  {
    SCOPED_TRACE(pack);
    CustomTextureData texture;
    if (pack)
    {
      ASSERT_TRUE(LoadTextureDataFromFile("test", StringToPath(m_path),
                                          AbstractTextureType::Texture_2D, &texture));
    }
    else
    {
      ASSERT_TRUE(LoadDDSTexture(&texture, m_path));
    }
    ASSERT_EQ(texture.m_slices.size(), 1u);
    const auto& levels = texture.m_slices[0].m_levels;
    ASSERT_EQ(levels.size(), 1u);
    ASSERT_EQ(levels[0].row_length, 2u);
    ASSERT_EQ(levels[0].data.size(), 16u);
    EXPECT_EQ(levels[0].data[8], 20);
    EXPECT_EQ(levels[0].data[9], 2);
    EXPECT_EQ(levels[0].data[10], 3);
    EXPECT_EQ(levels[0].data[11], 255);
    EXPECT_EQ(levels[0].data[12], 21);
  }

  ASSERT_TRUE(file.Open(m_path, "wb") && file.WriteArray(header) &&
              file.WriteBytes(pixels.data(), pixels.size() - 1) && file.Close());
  ExpectRejected();
}

TEST_F(CustomTextureDataTest, ChecksSeparatePackMip)
{
  const auto mip_path = m_dir + "/texture_mip1.dds";
  ASSERT_TRUE(WriteDDS(m_path, 2, 2, 6, 1, 12));
  ASSERT_TRUE(WriteDDS(mip_path, 1, 1, 3, 1, 2));
  CustomTextureData invalid;
  EXPECT_FALSE(LoadTextureDataFromFile("test", StringToPath(m_path), AbstractTextureType::Texture_2D,
                                       &invalid));

  ASSERT_TRUE(WriteDDS(mip_path, 1, 1, 3, 1, 3));
  CustomTextureData valid;
  ASSERT_TRUE(LoadTextureDataFromFile("test", StringToPath(m_path), AbstractTextureType::Texture_2D,
                                      &valid));
  ASSERT_EQ(valid.m_slices.size(), 1u);
  EXPECT_EQ(valid.m_slices[0].m_levels.size(), 2u);
}

constexpr u32 PITCH_FLAGS = 0x1007 | 0x8;  // Required fields and DDSD_PITCH
constexpr u32 BOTH_FLAGS = PITCH_FLAGS | 0x80000;  // Also DDSD_LINEARSIZE

std::array<u32, 34> MakeRgba8DDS(u32 flags)
{
  std::array<u32, 34> dds{};
  // A 2x1 RGBA8 texture with an eight-byte row.
  dds[0] = 0x20534444;    // "DDS "
  dds[1] = 124;           // DDS_HEADER size
  dds[2] = flags;
  dds[3] = 1;             // Height
  dds[4] = 2;             // Width
  dds[5] = 8;             // Bytes per row
  dds[19] = 32;           // DDS_PIXELFORMAT size
  dds[20] = 0x41;         // RGB with alpha
  dds[22] = 32;           // Bits per pixel
  dds[23] = 0x000000ff;
  dds[24] = 0x0000ff00;
  dds[25] = 0x00ff0000;
  dds[26] = 0xff000000;
  dds[27] = 0x1000;  // DDSCAPS_TEXTURE
  dds[32] = 0xff332211;
  dds[33] = 0xff665544;
  return dds;
}

TEST_F(CustomTextureDataTest, LoadsCompleteDDSMip)
{
  // Also exercise the explicit pitch calculation used when both size flags are present.
  for (const u32 flags : {PITCH_FLAGS, BOTH_FLAGS})
  {
    SCOPED_TRACE(flags);
    const auto dds = MakeRgba8DDS(flags);
    ASSERT_TRUE(File::IOFile(m_path, "wb").WriteArray(dds));

    CustomTextureData texture;
    ASSERT_TRUE(LoadDDSTexture(&texture, m_path));
    ASSERT_EQ(texture.m_slices.size(), 1u);
    const auto& levels = texture.m_slices.front().m_levels;
    ASSERT_EQ(levels.size(), 1u);
    const auto& level = levels.front();
    EXPECT_EQ(level.width, 2u);
    EXPECT_EQ(level.height, 1u);
    EXPECT_EQ(level.row_length, 2u);
    ASSERT_EQ(level.data.size(), 8u);
    EXPECT_EQ(level.data[0], 0x11);
    EXPECT_EQ(level.data[4], 0x44);
  }
}

TEST_F(CustomTextureDataTest, RejectsTruncatedDDSMip)
{
  // Both size flags used to make the loader count texels instead of bytes.
  const auto dds = MakeRgba8DDS(BOTH_FLAGS);
  ASSERT_TRUE(File::IOFile(m_path, "wb").WriteBytes(dds.data(), dds.size() * sizeof(u32) - 1));

  CustomTextureData texture;
  EXPECT_FALSE(LoadDDSTexture(&texture, m_path));
}
}  // namespace
}  // namespace VideoCommon
