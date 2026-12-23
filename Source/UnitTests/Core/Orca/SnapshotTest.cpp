// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "AudioCommon/NullSoundStream.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/HttpRequest.h"
#include "Common/IOFile.h"
#include "Common/ScopeGuard.h"
#include "Core/Config/MainSettings.h"
#include "Core/ConfigManager.h"
#include "Core/Core.h"
#include "Core/HW/HW.h"
#include "Core/HW/Memmap.h"
#include "Core/Orca/Games/Brawl/BrawlModule.h"
#include "Core/Orca/Games/Brawl/NameTags.h"
#include "Core/Orca/UX/GameFont.h"
#include "Core/Orca/UX/Kit.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Session/Keyframe.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/Session/PadCodec.h"
#include "Core/Orca/Status.h"
#include "Core/Orca/UX/UX.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/OnlineMatch.h"
#include "Core/Rollback/Rollback.h"
#include "Core/Rollback/ReplayStream.h"
#include "Core/System.h"
#include "UICommon/UICommon.h"
#include "VideoBackends/Null/VideoBackend.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/PixelShaderManager.h"
#include "VideoCommon/RenderState.h"
#include "VideoCommon/TMEM.h"
#include "VideoCommon/TextureCacheBase.h"
#include "VideoCommon/VideoConfig.h"
#include "VideoCommon/VideoState.h"

namespace
{
void SetTestEnv(const char* key, const std::string& value)
{
#ifdef _WIN32
  _putenv_s(key, value.c_str());
#else
  if (value.empty())
    unsetenv(key);
  else
    setenv(key, value.c_str(), 1);
#endif
}

void SetSession(const std::string& value)
{
  SetTestEnv("ORCA_SESSION", value);
}

// Real GC device state with null graphics and a temporary user root. No disc, IOS, audio device,
// controller backend, or room server is needed to exercise the local snapshot and boundary paths.
class OrcaSnapshot : public testing::Test
{
protected:
  void SetUp() override
  {
    m_dir = File::CreateTempDir();
    ASSERT_FALSE(m_dir.empty());
    m_session = Orca::GetEnv("ORCA_SESSION");
    SetSession("0");
    UICommon::SetUserDirectory(m_dir);
    Config::Init();
    SConfig::Init();
    Orca::Profile profile;
    profile.game_id = "GALE01";
    Config::AddLayer(Orca::GenerateConfigLoader(profile));
    Config::Set(Config::LayerType::Netplay, Config::MAIN_CPU_CORE, PowerPC::CPUCore::Interpreter);
    Core::DeclareAsCPUThread();
    m_cpu_thread = true;
    m_system.Initialize();
    m_wii = m_system.IsWii();
    m_system.SetIsWii(false);
    ASSERT_EQ(m_system.GetIOS(), nullptr);
    m_system.SetSoundStream(std::make_unique<NullSound>());
    HW::Init(m_system, Orca::SessionSram());
    m_hw = true;
    g_video_backend = &m_backend;
    m_backend.InitBackendInfo({});
    g_Config.Refresh();
    ASSERT_TRUE(m_backend.Initialize({}));
    m_video = true;
    m_out = std::tmpfile();
    ASSERT_NE(m_out, nullptr);
    Orca::Status::SetOutput(m_out);
  }

  void TearDown() override
  {
    Core::NotifyStateChanged(Core::State::Uninitialized);
    Orca::Status::SetOutput(nullptr);
    Orca::Status::SetAppCaps("");
    Orca::SetActiveProfile(std::nullopt);
    Orca::Engine::SetModule(nullptr);
    if (m_out)
      std::fclose(m_out);
    if (m_video)
      m_backend.Shutdown();
    g_video_backend = nullptr;
    if (m_hw)
      HW::Shutdown(m_system);
    m_system.SetSoundStream(nullptr);
    m_system.SetIsWii(m_wii);
    if (m_cpu_thread)
      Core::UndeclareAsCPUThread();
    SConfig::Shutdown();
    Config::Shutdown();
    SetSession(m_session);
    File::DeleteDirRecursively(m_dir);
  }

  std::string Lines()
  {
    std::rewind(m_out);
    char buffer[512];
    std::string lines;
    while (std::fgets(buffer, sizeof(buffer), m_out))
      lines += buffer;
    return lines;
  }

  void Boot(Orca::Profile profile)
  {
    SetSession("1");
    Orca::SetActiveProfile(std::move(profile));
    Orca::Engine::SetModule(&Orca::UX::Builtin());
    Orca::Status::SetAppCaps("join leave host direct");
  }

  // `own_game`: Leave keeps (or restores) this player's own game and Orca plays on; otherwise
  // it cancels the join and Orca stops as the app's "quit" does. Either way a later quit is clean.
  void LeaveDuring(Rollback::OnlineMatch::JoinStage stage, const std::string& code,
                   bool own_game, bool pair = false)
  {
    using namespace std::chrono_literals;
    const auto url = Orca::GetEnv("ORCA_TEST_ROOM_SERVER");
    if (url.empty())
      GTEST_SKIP() << "run through Tools/orca/room-fix-tests.py";
    ASSERT_TRUE(url.starts_with("http://127.0.0.1:"));
    const auto site = Orca::GetEnv("ORCA_SITE");
    const auto game = Orca::GetEnv("ORCA_TEST_DEV_GAME");
    const Common::ScopeGuard cleanup([&] {
      Orca::Online::Shutdown();
      SetTestEnv("ORCA_SITE", site);
      SetTestEnv("ORCA_TEST_DEV_GAME", game);
    });
    SetTestEnv("ORCA_SITE", url);
    SetTestEnv("ORCA_TEST_DEV_GAME", "room-fixture");
    Orca::Profile profile;
    profile.game_id = "RSBE01";
    profile.revision = 2;
    Boot(profile);
    Common::HttpRequest http(2s);
    const std::string roster = pair ? "" : R"("peers":3,"doubles":true,)";
    ASSERT_TRUE(http.Post(url + "/configure/" + code,
                          "{" + roster + R"("direct":true,"compatibility":")" +
                              Orca::Online::CompatibilityKey() + R"("})"));
    Orca::Online::StartRoom(code, true);
    const auto deadline = std::chrono::steady_clock::now() + 6s;
    while (!Orca::Online::InRoom() && std::chrono::steady_clock::now() < deadline)
      std::this_thread::sleep_for(5ms);
    ASSERT_TRUE(Orca::Online::InRoom());
    const int exit_before = Orca::Status::ExitCode();
    const auto result = Rollback::OnlineMatch::PumpDropInLeaveForTest(stage);
    ASSERT_TRUE(result.prepared);
    EXPECT_TRUE(result.consumed);
    EXPECT_EQ(result.own_game, own_game);
    EXPECT_EQ(result.stopped, !own_game);
    EXPECT_EQ(result.stopping, !own_game);
    EXPECT_TRUE(result.redraw_cancelled);
    EXPECT_TRUE(result.transfer_cancelled);
    EXPECT_TRUE(result.cleaned_up);
    EXPECT_FALSE(Orca::Status::IsStopping());
    if (exit_before == 0)
      EXPECT_EQ(Orca::Status::ExitCode(), 0);
    EXPECT_FALSE(Orca::Online::RoomsLeaving());
    EXPECT_FALSE(Orca::Online::InRoom());
    const auto lines = Lines();
    EXPECT_NE(lines.find("orca state left\n"), std::string::npos);
    EXPECT_EQ(lines.find("orca state playing"), std::string::npos);
    EXPECT_EQ(lines.find("orca error"), std::string::npos);
  }

  Core::System& m_system = Core::System::GetInstance();
  Null::VideoBackend m_backend;
  std::string m_dir, m_session;
  std::FILE* m_out = nullptr;
  bool m_wii = false, m_hw = false, m_video = false, m_cpu_thread = false;
};
}  // namespace

TEST(OrcaVideoPin, JoinStateRetainsPublishedCaptureUntilMaterialized)
{
  auto devices = std::make_shared<Rollback::DeviceSnapshot>();
  devices->state.reset(1);
  devices->state[0] = 42;
  devices->state_size = 1;
  devices->video = std::make_shared<VideoPin>();
  Rollback::MachineImage image;
  image.layout.synthetic = true;
  image.pin = devices;
  EXPECT_FALSE(devices->video->Load());

  auto capture = std::make_shared<std::vector<u8>>(3, 7);
  devices->video->Store(capture);
  EXPECT_EQ(devices->video->Load(), capture);
  capture.reset();
  ASSERT_TRUE(image.Materialize());
  EXPECT_EQ(image.video, std::vector<u8>(3, 7));
  EXPECT_EQ(image.state, std::vector<u8>{42});
  EXPECT_FALSE(image.pin);
}

// A 3-4 machine friends room, unseated guest. Still downloading: nothing was swapped, so Leave
// cancels the transfer, leaves the room and the player keeps playing their own game.
TEST_F(OrcaSnapshot, LeaveDuringDownloadKeepsOwnGameThenQuits)
{
  LeaveDuring(Rollback::OnlineMatch::JoinStage::Download, "leavedl", true);
}

// Rebuilding the friend's game: the pre-join snapshot is still held, so Leave restores it.
TEST_F(OrcaSnapshot, LeaveDuringRebuildRestoresOwnGameThenQuits)
{
  LeaveDuring(Rollback::OnlineMatch::JoinStage::Rebuild, "leaverebuild", true);
}

// Catching up: the player's own game is gone and no plug is scheduled. Leave stops Orca cleanly.
TEST_F(OrcaSnapshot, LeaveDuringChaseThenQuit)
{
  LeaveDuring(Rollback::OnlineMatch::JoinStage::Chase, "leavechase", false);
}

TEST_F(OrcaSnapshot, LeaveDuringHistoryWaitThenQuit)
{
  LeaveDuring(Rollback::OnlineMatch::JoinStage::WaitingForHistory, "leavewait", false);
}

TEST_F(OrcaSnapshot, TwoPlayerLeaveDuringRebuildStillRestoresLocalGame)
{
  LeaveDuring(Rollback::OnlineMatch::JoinStage::Rebuild, "leavepair", true, true);
}

TEST_F(OrcaSnapshot, GameCubeCaptureRestoreAndKeyframeLoadWithoutIos)
{
  auto& memory = m_system.GetMemory();
  auto& cpu = m_system.GetPPCState();
  ASSERT_NE(memory.GetRAM(), nullptr);
  ASSERT_EQ(memory.GetEXRAM(), nullptr);
  memory.GetRAM()[123] = 42;
  memory.GetL1Cache()[456] = 17;
  cpu.gpr[3] = 0x12345678;
  Rollback::MachineImage origin;
  ASSERT_TRUE(Rollback::SnapshotRing::Capture(m_system, &origin, true));
  ASSERT_FALSE(origin.state.empty());
  EXPECT_TRUE(origin.mem2.empty());
  const u64 hash = Rollback::RamChecksum(origin.mem1, origin.mem2);
  Rollback::SnapshotRing ring(3);
  ring.Save(m_system, 100);
  memory.GetRAM()[123] = 9;
  memory.GetL1Cache()[456] = 8;
  cpu.gpr[3] = 7;
  ASSERT_TRUE(ring.Load(m_system, 100));
  EXPECT_EQ(memory.GetRAM()[123], 42);
  EXPECT_EQ(memory.GetL1Cache()[456], 17);
  EXPECT_EQ(cpu.gpr[3], 0x12345678u);

  // The wire keyframe contains a replay; rebuilding starts from this process's own GC image.
  Orca::Net::ReplayArchive replay;
  replay.first_frame = 100;
  replay.origin_hash = hash;
  replay.frames.resize(2);
  const auto ports = std::make_shared<const std::vector<Orca::Events::PortInfo>>(
      std::vector<Orca::Events::PortInfo>{{0, "host", false, {}, {}}});
  for (auto& record : replay.frames)
  {
    record.ports = ports;
    record.pads = Rollback::OnlineMatch::CanonicalBootPads();
  }
  replay.boundary.ports = ports;
  replay.boundary.pads = Rollback::OnlineMatch::CanonicalBootPads();
  const auto wire = Orca::Net::PackKeyframe(102, replay);
  ASSERT_FALSE(wire.empty());
  int frame = -1;
  Orca::Net::ReplayArchive loaded;
  ASSERT_TRUE(Orca::Net::UnpackKeyframe(wire, &frame, &loaded));
  EXPECT_EQ(frame, 102);
  EXPECT_EQ(loaded.first_frame, 100);
  EXPECT_EQ(loaded.origin_hash, hash);
  memory.GetRAM()[123] = 0;
  cpu.gpr[3] = 0;
  ASSERT_TRUE(ring.LoadMachineImage(m_system, std::move(origin), loaded.first_frame));
  EXPECT_EQ(memory.GetRAM()[123], 42);
  EXPECT_EQ(cpu.gpr[3], 0x12345678u);
  EXPECT_EQ(ring.RamChecksum(100), hash);
  EXPECT_EQ(m_system.GetIOS(), nullptr);
  ring.Reset(m_system);
}

namespace
{
using namespace Orca::UX;

class OrcaFighterTag : public OrcaSnapshot
{
protected:
  static constexpr u32 ADDRESS = 0x10000;

  static std::vector<u8> Plate(std::string_view name)
  {
    std::vector<u8> data(0x500, 0xcc);
    data.insert(data.end(), {0x1a, 0, 0x17, 0, 0, 0, 0, 0, 100, 0, 20, 0x18, 0, 0x30, 0x18, 0,
                             3, 0x0d, 40, 40, 0x0f, 0xff, 0, 5, 1, 0x0c, 0xff, 0xff, 0xff, 0xff, 2, 2});
    data.insert(data.end(), name.begin(), name.end());
    data.push_back(1);
    data.resize(0x540, 0xcc);
    return data;
  }

  void SetUp() override
  {
    ASSERT_NO_FATAL_FAILURE(OrcaSnapshot::SetUp());
    SetSession("1");
    // Four distinguishable glyphs stand in for the player's disc font.
    font.width = 4;
    font.height = 1;
    font.cell_height = 1;
    font.levels.emplace_back(16, 0);
    for (int i = 0; i < 4; ++i)
    {
      font.glyphs["DIBO"[i]] = {i / 4.f, 0, (i + 1) / 4.f, 1, 0, 1, 1};
      font.levels[0][i * 4 + 3] = static_cast<u8>(50 * (i + 1));
    }
    Kit::UseFontsForTests(nullptr, &font);
    data = m_system.GetMemory().GetSpanForAddress(ADDRESS);
    std::ranges::copy(Plate("DI"), data.begin());
    bpmem.tex.AllRegisters.fill(0);
    bpmem.tex.AllRegisters[8] = 99u | (19u << 10);
    bpmem.tex.AllRegisters[12] = (3u << 15) | (3u << 18);
    bpmem.tex.AllRegisters[20] = ADDRESS >> 5;
    TMEM::ConfigurationChanged(TexUnitAddress(0, TexUnitAddress::Register::SETIMAGE1),
                               bpmem.tex.AllRegisters[12]);
  }

  void TearDown() override
  {
    Kit::UseFontsForTests(nullptr, nullptr);
    OrcaSnapshot::TearDown();
  }

  u64 Checksum()
  {
    auto& memory = m_system.GetMemory();
    return Rollback::RamChecksum({memory.GetRAM(), memory.GetRamSize()}, {});
  }

  GameFont::Atlas font;
  std::span<u8> data;
};
}  // namespace

TEST_F(OrcaFighterTag, FirstGameplayLoadAfterRestoreUsesTheRestoredMessage)
{
  EXPECT_EQ(FighterTagText(Plate("WAVES")), "WAVES");
  EXPECT_TRUE(FighterTagText(Plate("TOOLONG")).empty());
  auto invalid = Plate("BO");
  invalid[0x508] = 0;
  EXPECT_TRUE(FighterTagText(invalid).empty());
  EXPECT_TRUE(FighterTagText(std::span(invalid).first(0x4e0)).empty());

  // Even a matching message cannot enable recovery during ordinary play.
  const auto before = Checksum();
  const auto* ordinary = g_texture_cache->Load(0);
  ASSERT_TRUE(ordinary);
  EXPECT_FALSE(ordinary->is_custom_tex);
  g_texture_cache->NoteSkippedPlate(ADDRESS);
  g_texture_cache->RefreshFighterTags(false);
  const auto* host = g_texture_cache->Load(0);
  ASSERT_TRUE(host && host->is_custom_tex);
  ASSERT_TRUE(TMEM::IsCached(0));
  const auto di = host->hash;
  Rollback::MachineImage state;
  ASSERT_TRUE(Rollback::SnapshotRing::Capture(m_system, &state, true));
  std::ranges::copy(Plate("BO"), data.begin());
  g_texture_cache->RefreshFighterTags(false);
  const auto* stale = g_texture_cache->Load(0);
  ASSERT_TRUE(stale && stale->is_custom_tex);
  ASSERT_NE(stale->hash, di);
  Rollback::SnapshotRing ring(1);
  ASSERT_TRUE(ring.LoadMachineImage(m_system, std::move(state), 100));
  // No register write or TMEM invalidation between the restore and this gameplay lookup.
  const auto* restored = g_texture_cache->Load(0);
  ASSERT_TRUE(restored && restored->is_custom_tex);
  EXPECT_EQ(restored->hash, di);
  EXPECT_EQ(restored, g_texture_cache->Load(0));
  EXPECT_EQ(Checksum(), before);
  EXPECT_EQ(FighterTagText(data), "DI");
  const auto pixels = Kit::FighterTagPixels("DI", Kit::FighterTagFontVersion());
  ASSERT_EQ(pixels.size(), 100u * 20 * 4);
  EXPECT_EQ(pixels[0], 50);
  EXPECT_EQ(pixels[20 * 4], 100);
  EXPECT_EQ(pixels[40 * 4], 0);
  ring.Reset(m_system);
}

TEST_F(OrcaFighterTag, RecoveryUsesPublishedPortTeamAndFont)
{
  auto& memory = m_system.GetMemory();
  memory.Write_U32(0x80001000, 0x5a00e0);
  memory.Write_U32(0x80002000, 0x1008);
  g_texture_cache->RefreshFighterTags(true);
  const auto* first = g_texture_cache->Load(0);
  ASSERT_TRUE(first && first->is_custom_tex);
  const auto original = first->hash;
  // A live change is invisible to video until the CPU publishes the next frame's copy.
  data[0x520] = 'B';
  TMEM::InvalidateAll();
  EXPECT_EQ(g_texture_cache->Load(0), first);
  data[0x520] = 'D';
  memory.Write_U8(1, 0x2098 + 0x0b);
  g_texture_cache->RefreshFighterTags(false);
  const auto* team = g_texture_cache->Load(0);
  ASSERT_TRUE(team);
  const auto team_key = team->hash;
  EXPECT_NE(original, team_key);
  memory.Write_U8(1, 0x2098 + 0x5c + 0x18);
  g_texture_cache->RefreshFighterTags(false);
  const auto* port = g_texture_cache->Load(0);
  ASSERT_TRUE(port);
  const auto port_key = port->hash;
  EXPECT_NE(port_key, team_key);
  font.levels[0][3] = 17;
  Kit::UseFontsForTests(nullptr, &font);
  const auto* replaced = g_texture_cache->Load(0);
  ASSERT_TRUE(replaced && replaced->is_custom_tex);
  EXPECT_NE(replaced->hash, port_key);
}

TEST_F(OrcaFighterTag, AdjacentMessageCannotEvictARealCopy)
{
  const bool support = g_backend_info.bSupportsCopyToVram;
  const bool disabled = g_ActiveConfig.bDisableCopyToVRAM;
  g_backend_info.bSupportsCopyToVram = true;
  g_ActiveConfig.bDisableCopyToVRAM = false;
  Common::ScopeGuard finish([&] {
    VideoCommon_SetSkipRender(false);
    g_backend_info.bSupportsCopyToVram = support;
    g_ActiveConfig.bDisableCopyToVRAM = disabled;
  });
  const auto copy = [] {
    g_texture_cache->CopyRenderTargetToTexture(
        ADDRESS, EFBCopyFormat::R4, 200, 40, 416, false, MathUtil::Rectangle<int>{0, 0, 200, 40},
        true, true, 1.f, 1.f, false, false, {0, 0, 0, 64, 0, 0, 0});
  };
  const auto load = [&] {
    return g_texture_cache->GetTexture(0, TextureInfo(0, data, {}, ADDRESS, TextureFormat::I4,
                                                      TLUTFormat::IA8, 100, 20, false, {}, {}, {}));
  };
  VideoCommon_SetSkipRender(true);
  copy();
  VideoCommon_SetSkipRender(false);
  const auto missing = load();
  ASSERT_TRUE(missing && missing->is_custom_tex);
  copy();
  const auto real = load();
  ASSERT_TRUE(real && real->IsEfbCopy());
  EXPECT_TRUE(missing->invalidated);
  EXPECT_FALSE(real->is_custom_tex);
  data[0x508] = 0;
  g_texture_cache->RefreshFighterTags(false);
  EXPECT_EQ(load(), real);
  for (int frame = 1; frame <= 130; ++frame)
    g_texture_cache->Cleanup(frame);
  EXPECT_EQ(load(), real);
  data[0x508] = 100;
  g_texture_cache->RefreshFighterTags(true);
  EXPECT_EQ(load(), real);
  EXPECT_FALSE(real->invalidated);
}

TEST_F(OrcaFighterTag, MissingFontReusesOneBlankAndRetriesTheBoundStageOnPublication)
{
  const auto before = Checksum();
  Kit::UseFontsForTests(nullptr, nullptr);
  g_texture_cache->RefreshFighterTags(true);
  const auto check_binds = [&](bool ready) {
    // The very first bind after publication still has the previous TMEM flags.
    const auto* entry = g_texture_cache->Load(0);
    ASSERT_TRUE(entry);
    EXPECT_EQ(entry->is_custom_tex, ready);
    const auto id = entry->id;
    std::array<SamplerState, 8> samplers{};
    samplers[0] = TextureCacheBase::GetSamplerState(0, 1.f, entry->UsesCustomLod(), false);
    g_texture_cache->BindTextures(BitSet32{0}, samplers);
    EXPECT_EQ(samplers[0].tm1.max_lod.Value(), 0u);
    EXPECT_EQ(m_system.GetPixelShaderManager().constants.pack2[0][3], samplers[0].tm1.hex);
    for (int i = 1; i <= 120; ++i)
    {
      TMEM::InvalidateAll();
      const auto* rebound = g_texture_cache->Load(0);
      ASSERT_TRUE(rebound);
      EXPECT_EQ(rebound->id, id);
      g_texture_cache->Cleanup(i + (ready ? 120 : 0));
    }
    EXPECT_TRUE(TMEM::IsCached(0));
    EXPECT_EQ(Checksum(), before);
  };
  check_binds(false);
  Kit::UseFontsForTests(nullptr, &font);
  check_binds(true);
}

TEST_F(OrcaSnapshot, BoundarySwitchesRuleBeforeTheFirstKeyframeHook)
{
  Orca::Profile profile;
  profile.game_id = "RSBE01";
  profile.revision = 2;
  profile.mod.emplace();
  profile.mod->manifest.builtin = Orca::Mod::Builtin::BrawlRev2;
  profile.mod->manifest.first_keyframe_frame = 3;
  profile.mod->manifest.origin = Orca::Mod::OriginDecl{3, {}, 30};
  Boot(profile);
  GCPadStatus pressed;
  pressed.button = PAD_BUTTON_A;
  for (int boundary = 0; boundary <= 4; ++boundary)
  {
    Rollback::OnlineMatch::OnBoundary(m_system,
        [&](int) { return Orca::Net::EncodePad(pressed); },
        [&](int frame, bool, const auto&, bool) {
          EXPECT_EQ(frame, boundary);
          // These checks run before the module hook has refreshed any guard verdict.
          EXPECT_EQ(Orca::Mod::GuardsFailed(), frame >= 3);
          EXPECT_EQ(Orca::Mod::GuardsDecided(), frame >= 3);
        });
    const auto pad = Rollback::RawInputOverride(0);
    ASSERT_TRUE(pad);
    EXPECT_EQ(pad->button, boundary >= 3 ? PAD_BUTTON_A : 0);
  }
  EXPECT_TRUE(Orca::Status::Cap("join"));
  EXPECT_EQ(Lines().find("no_origin"), std::string::npos);
}

TEST_F(OrcaSnapshot, LegacyMenuDeadlineDoesNotPrintAPackReport)
{
  Orca::Profile profile;
  profile.game_id = "RSBE01";
  profile.revision = 2;
  Boot(profile);
  for (int boundary = 0; boundary <= Rollback::OnlineMatch::ORIGIN_DEADLINE; ++boundary)
    Rollback::OnlineMatch::OnBoundary(m_system, [](int) { return Orca::Net::Pad{}; },
                                    [](int, bool, const auto&, bool) {});
  EXPECT_FALSE(Orca::Status::Cap("join"));
  EXPECT_EQ(Lines().find("no_origin"), std::string::npos);
  EXPECT_EQ(Lines().find("This pack's game"), std::string::npos);
  EXPECT_EQ(Orca::Status::ExitCode(), 0);
}

TEST_F(OrcaSnapshot, LabeledReplaySkipsHashesWithAndWithoutViewNames)
{
  SetSession("1");
  m_system.GetPPCState().msr.DR = 0;
  const std::string source_before = Orca::GetEnv("ORCA_REPLAY_SOURCE");
  const std::string names_before = Orca::GetEnv("ORCA_REPLAY_NAMES");
  const auto set = [](const char* key, const std::string& value) {
#ifdef _WIN32
    _putenv_s(key, value.c_str());
#else
    if (value.empty())
      unsetenv(key);
    else
      setenv(key, value.c_str(), 1);
#endif
  };
  const Common::ScopeGuard restore([&] {
    set("ORCA_REPLAY_SOURCE", source_before);
    set("ORCA_REPLAY_NAMES", names_before);
  });
  auto& ram = m_system.GetMemory();
  const std::vector<u8> origin(ram.GetRAM(), ram.GetRAM() + ram.GetRamSize());
  const u64 origin_hash = Rollback::RamChecksum(origin, {});
  const Core::CPUThreadGuard guard(m_system);
  Orca::UX::GuardMemory memory(guard);
  ASSERT_TRUE(memory.Valid(0x1000));
  std::string shown;
  const Rollback::OnlineMatch::FrameHook hook = [&](int frame, bool, const auto& ports, bool) {
    shown = ports.empty() ? "" : ports.at(0).name;
    for (size_t i = 0; i <= shown.size(); ++i)
      memory.Write8(0x1000 + static_cast<u32>(i),
                                   i < shown.size() ? static_cast<u8>(shown[i]) : 0);
    // Model game-owned copies/glyph data beyond the name writer's destination.
    memory.Write8(0x3000, shown.empty() ? 0 : static_cast<u8>(shown.back()));
    memory.Write32(0x2000, static_cast<u32>(frame));
  };
  Orca::Net::ReplayArchive replay;
  replay.first_frame = 0;
  replay.origin_hash = origin_hash;
  auto ports = std::make_shared<const std::vector<Orca::Events::PortInfo>>(
      std::vector<Orca::Events::PortInfo>{{0, "Alice", false}});
  for (int frame = 0; frame < 121; ++frame)
  {
    Orca::Net::ReplayFrame record;
    record.ports = frame < 30 ?
                       std::make_shared<const std::vector<Orca::Events::PortInfo>>() : ports;
    replay.frames.push_back(record);
    hook(frame, false, *record.ports, false);
    if (frame % 60 == 0)
      replay.checksums[frame] = Rollback::RamChecksum({ram.GetRAM(), ram.GetRamSize()}, {});
  }
  EXPECT_EQ(shown, "Alice");
  const std::string base = m_dir + "/own";
  {
    Rollback::ReplayStream::Writer writer(base);
    ASSERT_TRUE(writer.Pump(replay, 121, 121, &replay.checksums));
  }
  const std::string marked = base + "-1.ygr";
  File::IOFile recorded(marked, "rb");
  std::vector<u8> data(recorded.GetSize());
  ASSERT_TRUE(recorded.ReadBytes(data.data(), data.size()));
  Orca::Net::ReplayStreamReader reader;
  std::string error;
  ASSERT_TRUE(reader.Feed(data.data(), data.size(), &error)) << error;
  auto legacy_info = *reader.Info();
  legacy_info.seat_labels = false;
  const auto legacy_data = Orca::Net::PackReplayStream(legacy_info, reader.Archive(), reader.Checksums());
  const std::string legacy = base + "-legacy.ygr";
  File::IOFile legacy_file(legacy, "wb");
  ASSERT_TRUE(legacy_file.WriteBytes(legacy_data.data(), legacy_data.size()));
  legacy_file.Close();
  for (const auto [marked_labels, view_names] :
       {std::pair{true, false}, {true, true}, {false, false}, {false, true}})
  {
    SCOPED_TRACE(marked_labels);
    SCOPED_TRACE(view_names);
    set("ORCA_REPLAY_SOURCE", marked_labels ? marked : legacy);
    set("ORCA_REPLAY_NAMES", view_names ? "0 Viewer%20Name" : "");
    auto player = Rollback::ReplayStream::Player::FromEnv();
    ASSERT_NE(player, nullptr);
    Rollback::ReplayStream::PlayerHost host;
    host.restore_origin = [&] {
      std::copy(origin.begin(), origin.end(), ram.GetRAM());
      return true;
    };
    host.set_catching_up = [](bool) {};
    host.set_pads = [](int, const auto&) {};
    host.stopping = [] { return false; };
    std::string stopped;
    host.stop = [&](const std::string& message) { stopped = message; };
    int running = -1;
    for (int tick = 0; tick < 123 && !player->Over(); ++tick)
      player->Step(m_system, host, &running, origin_hash, 0, hook);
    EXPECT_TRUE(player->Over());
    EXPECT_EQ(stopped, "The replay is over; checksums not compared (labeled recording)");
    EXPECT_EQ(shown, view_names ? "Viewer Name" : "P1");
  }
  const std::string lines = Lines();
  const std::string verdict = "orca replay done ok frames=121 checked=0 mismatched=0";
  EXPECT_NE(lines.find("checksums not compared (labeled recording)"), std::string::npos);
  const size_t first = lines.find(verdict);
  ASSERT_NE(first, std::string::npos) << lines;
  EXPECT_NE(lines.find(verdict, first + verdict.size()), std::string::npos) << lines;
}

TEST_F(OrcaSnapshot, UnlabeledReplayComparesFullRamUnlessViewNamesAreUsed)
{
  SetSession("1");
  const std::string source_before = Orca::GetEnv("ORCA_REPLAY_SOURCE");
  const std::string names_before = Orca::GetEnv("ORCA_REPLAY_NAMES");
  const auto set = [](const char* key, const std::string& value) {
#ifdef _WIN32
    _putenv_s(key, value.c_str());
#else
    if (value.empty())
      unsetenv(key);
    else
      setenv(key, value.c_str(), 1);
#endif
  };
  const Common::ScopeGuard restore([&] {
    set("ORCA_REPLAY_SOURCE", source_before);
    set("ORCA_REPLAY_NAMES", names_before);
  });
  auto& ram = m_system.GetMemory();
  const std::vector<u8> origin(ram.GetRAM(), ram.GetRAM() + ram.GetRamSize());
  const u64 hash = Rollback::RamChecksum(origin, {});
  Orca::Net::ReplayArchive replay;
  replay.first_frame = 0;
  replay.origin_hash = hash;
  replay.frames.resize(2);
  for (auto& frame : replay.frames)
    frame.ports = std::make_shared<const std::vector<Orca::Events::PortInfo>>(
        std::vector<Orca::Events::PortInfo>{{0, "Alice", false}});
  Orca::Net::ReplayStreamInfo info;
  info.compat = Orca::Online::CompatibilityKey();
  info.origin_hash = hash;
  info.first_frame = 0;
  const auto bytes = Orca::Net::PackReplayStream(info, replay, {{1, hash}});
  const std::string path = m_dir + "/unlabeled.ygr";
  File::IOFile file(path, "wb");
  ASSERT_TRUE(file.WriteBytes(bytes.data(), bytes.size()));
  file.Close();
  set("ORCA_REPLAY_SOURCE", path);
  for (int mode = 0; mode < 3; ++mode)
  {
    SCOPED_TRACE(mode);
    set("ORCA_REPLAY_NAMES", mode == 2 ? "0 Viewer" : "");
    auto player = Rollback::ReplayStream::Player::FromEnv();
    Rollback::ReplayStream::PlayerHost host;
    host.restore_origin = [&] {
      std::copy(origin.begin(), origin.end(), ram.GetRAM());
      return true;
    };
    host.set_catching_up = [](bool) {};
    host.set_pads = [](int, const auto&) {};
    host.stopping = [] { return false; };
    host.stop = [](const auto&) {};
    int running = -1;
    for (int tick = 0; tick < 4 && !player->Over(); ++tick)
      player->Step(m_system, host, &running, hash, 0, [&](int, bool, const auto&, bool) {
        if (mode != 0)
          ram.GetRAM()[0x3000] = origin[0x3000] ^ 1;
      });
    EXPECT_TRUE(player->Over());
  }
  const std::string lines = Lines();
  EXPECT_NE(lines.find("done ok frames=2 checked=1 mismatched=0"), std::string::npos) << lines;
  EXPECT_NE(lines.find("done fail frames=2 checked=1 mismatched=1"), std::string::npos) << lines;
  EXPECT_NE(lines.find("done ok frames=2 checked=0 mismatched=0"), std::string::npos) << lines;
  EXPECT_NE(lines.find("checksums not compared (view names)"), std::string::npos) << lines;
}

// A frame counts as held after three video frames of emulated time; no frame started, none held.
TEST(OrcaFrameHold, ThreeVideoFrames)
{
  EXPECT_EQ(Rollback::HoldTicks(60.0, 729'000'000), 36'450'000);
  EXPECT_EQ(Rollback::HoldTicks(0.0, 729'000'000), Rollback::HoldTicks(59.94, 729'000'000));
  EXPECT_FALSE(Rollback::FrameHeld(1'000'000'000));
}
