// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "gpl/CardFingerprint.h"

#include <memory>
#ifdef _WIN32
#include <share.h>
#include <stdio.h>
#endif
#include <vector>

#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#ifdef _WIN32
#include "Common/StringUtil.h"
#endif
#include "gpl/CardFat.h"
#include "omc/fingerprint.h"
#include "omc/hash.h"

namespace OmcKit::Card
{
std::optional<Fingerprint> CardFingerprint(const std::string& image_path, const char* folder,
                                           const char* profile, const char* rules)
{
  // Shared: the running game has the image open for writing. Orca's IOFile says so with
  // SharedAccess::ReadWrite (OmcKit.cmake detects it); on a tree without it, Windows opens the file
  // itself with _SH_DENYNO (elsewhere nothing locks).
#if defined(OMC_KIT_CARD_RW) && OMC_KIT_CARD_RW
  File::IOFile image(image_path, "rb", File::SharedAccess::ReadWrite);
#elif defined(_WIN32)
  File::IOFile image(_wfsopen(UTF8ToWString(image_path).c_str(), L"rb", _SH_DENYNO));
#else
  File::IOFile image(image_path, "rb");
#endif
  const std::unique_ptr<omc_fp, decltype(&omc_fp_free)> fp(omc_fp_new(profile, rules), omc_fp_free);
  if (!image.IsOpen() || !fp)
    return std::nullopt;
  bool added = true;
  const bool read = VisitCardFiles(
      image, image.GetSize(), folder,
      [rules](const std::string& path) {
        return omc_fp_classify(rules, path.c_str()) == OMC_FP_GAMEPLAY;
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

std::string WiiSdImagePath()
{
  return File::GetUserPath(F_WIISDCARDIMAGE_IDX);
}
}  // namespace OmcKit::Card
