// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <string_view>

#include <gtest/gtest.h>

#include "Common/Config/Layer.h"
#include "Core/Config/GraphicsSettings.h"
#include "Core/Config/MainSettings.h"
#include "Core/Config/SessionSettings.h"
#include "Core/Orca/Netplay.h"
#include "Core/Orca/Profile.h"
#include "Core/SyncIdentifier.h"

using Orca::Netplay::HoldForRejoin;
using namespace std::string_view_literals;

TEST(OrcaNetplay, HoldConnectEvenWhenReturningToTheSameSeat)
{
  // ENet header in network order: sent-time flag, unassigned peer 0xfff, time, CONNECT.
  constexpr auto connect = "\x8f\xff\x00\x01\x82"sv;
  EXPECT_TRUE(HoldForRejoin(false, connect));
  EXPECT_TRUE(HoldForRejoin(true, connect));
}

TEST(OrcaNetplay, EstablishedPlayersCanStillSendInput)
{
  // Same flags, but a session and an assigned peer ID. Only a brand new seat should wait.
  constexpr auto input = "\xbf\xfe\x00\x01\x86"sv;
  EXPECT_FALSE(HoldForRejoin(true, input));
  EXPECT_TRUE(HoldForRejoin(false, input));
  EXPECT_FALSE(HoldForRejoin(true, "\x00\x00"sv));
  EXPECT_FALSE(HoldForRejoin(true, "\xff"sv));
  EXPECT_FALSE(HoldForRejoin(true, {}));
}

TEST(OrcaNetplay, CrossPlaySettingsPreserveHostFloatChoices)
{
  for (const bool enabled : {false, true})
  {
    Config::Layer layer(Config::LayerType::Netplay);
    layer.Set(Config::MAIN_ACCURATE_NANS, false);
    layer.Set(Config::MAIN_ACCURATE_FMADDS, enabled);
    layer.Set(Config::SESSION_USE_FMA, !enabled);
    layer.Set(Config::GFX_HACK_EFB_ACCESS_ENABLE, true);
    layer.Set(Config::GFX_HACK_SKIP_EFB_COPY_TO_RAM, false);
    layer.Set(Config::GFX_HACK_SKIP_XFB_COPY_TO_RAM, false);
    layer.Set(Config::MAIN_DEBUG_JIT_PAIRED_OFF, true);
    Orca::ApplyCrossPlaySettings(&layer, enabled);

    EXPECT_TRUE(layer.Get(Config::MAIN_ACCURATE_NANS));
    EXPECT_EQ(layer.Get(Config::MAIN_ACCURATE_FMADDS), enabled);
    EXPECT_EQ(layer.Get(Config::SESSION_USE_FMA), !enabled);
    EXPECT_FALSE(layer.Get(Config::MAIN_DEBUG_JIT_PAIRED_OFF));
    EXPECT_FALSE(layer.Get(Config::GFX_HACK_EFB_ACCESS_ENABLE));
    EXPECT_TRUE(layer.Get(Config::GFX_HACK_SKIP_EFB_COPY_TO_RAM));
    EXPECT_TRUE(layer.Get(Config::GFX_HACK_SKIP_XFB_COPY_TO_RAM));
    EXPECT_EQ(layer.Get(Config::MAIN_GPU_DETERMINISM_MODE), enabled ? "fake-completion" : "auto");
  }
}

TEST(OrcaNetplay, MacAndWindowsShareTheSourceAndDiscKey)
{
  // Release 1021 displays "cd9c9508cc macOS" or "cd9c9508cc Windows". Both platforms must
  // produce this exact key for a synthetic SMNE01 revision 2 with an all-zero sync digest.
  constexpr auto source = "7a085aaa19d9b77fb03acb13828bc5c37c9734df"sv;
  NetPlay::SyncIdentifier disc;
  disc.game_id = "SMNE01";
  disc.revision = 2;
  const auto key = Orca::Netplay::CompatibilityKey(source, disc);
  EXPECT_EQ(key, "np2:e51ac3225459fb77");
  EXPECT_NE(key, "np1:9ca9d429495516ba");  // macOS
  EXPECT_NE(key, "np1:de636f62fb727d5f");  // Windows
  EXPECT_NE(key, "np1:e51ac3225459fb77");
  EXPECT_NE(key, Orca::Netplay::CompatibilityKey("7a085aaa19d9b77fb03acb13828bc5c37c9734de", disc));
  EXPECT_TRUE(Orca::Netplay::CompatibilityKey("2609.0 (no further info)", disc).empty());
  EXPECT_TRUE(Orca::Netplay::CompatibilityKey("cd9c9508cc macOS", disc).empty());
  EXPECT_TRUE(Orca::Netplay::CompatibilityKey("cd9c9508cc Windows", disc).empty());

  auto changed = disc;
  changed.revision++;
  EXPECT_NE(key, Orca::Netplay::CompatibilityKey(source, changed));
  changed = disc;
  changed.disc_number++;
  EXPECT_NE(key, Orca::Netplay::CompatibilityKey(source, changed));
  changed = disc;
  changed.sync_hash.back() = 1;
  EXPECT_NE(key, Orca::Netplay::CompatibilityKey(source, changed));
}
