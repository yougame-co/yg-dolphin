// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/CardFingerprint.h"

#include <memory>
#include <vector>

#include "Common/IOFile.h"
#include "Core/Omc/CardFat.h"
#include "omc/brawl_pplus0.h"
#include "omc/fingerprint.h"
#include "omc/hash.h"

namespace Omc
{
std::optional<Fingerprint> CardFingerprint(const std::string& image_path)
{
  // Shared: the running game has the image open for writing.
  File::IOFile image(image_path, "rb", File::SharedAccess::ReadWrite);
  const std::unique_ptr<omc_fp, decltype(&omc_fp_free)> fp(
      omc_fp_new(OMC_BPP0_PROFILE, omc_bpp0_fp_rules), omc_fp_free);
  if (!image.IsOpen() || !fp)
    return std::nullopt;
  bool added = true;
  const bool read = VisitCardFiles(
      image, image.GetSize(), "Project+",
      [](const std::string& path) {
        return omc_fp_classify(omc_bpp0_fp_rules, path.c_str()) == OMC_FP_GAMEPLAY;
      },
      [&](const std::string& path, const std::vector<u8>& bytes) {
        Fingerprint hash;
        omc_sha256(bytes.data(), bytes.size(), hash.data());
        added = omc_fp_add(fp.get(), path.c_str(), hash.data()) == 0 && added;
      });
  Fingerprint print;
  if (!read || !added || omc_fp_final(fp.get(), print.data()) != 0)
    return std::nullopt;
  return print;
}
}  // namespace Omc
