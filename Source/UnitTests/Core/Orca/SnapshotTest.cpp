// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "AudioCommon/NullSoundStream.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/ScopeGuard.h"
#include "Core/Config/MainSettings.h"
#include "Core/ConfigManager.h"
#include "Core/Core.h"
#include "Core/HW/HW.h"
#include "Core/HW/Memmap.h"
#include "Core/MemTools.h"
#include "Core/Orca/Games/Brawl/BrawlModule.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Session/Keyframe.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/Session/PadCodec.h"
#include "Core/Orca/Status.h"
#include "Core/Orca/UX/UX.h"
#include "Core/PowerPC/JitCommon/JitCache.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/Cow.h"
#include "Core/Rollback/OnlineMatch.h"
#include "Core/Rollback/Rollback.h"
#include "Core/Rollback/ReplayStream.h"
#include "Core/System.h"
#include "UICommon/UICommon.h"
#include "VideoBackends/Null/VideoBackend.h"
#include "VideoCommon/VideoConfig.h"

#include "../StubJit.h"

// After StubJit.h: gtest's TEST macro would break the x64 emitter's TEST.
#include <gtest/gtest.h>  // NOLINT

namespace
{
void SetSession(const std::string& value)
{
#ifdef _WIN32
  _putenv_s("ORCA_SESSION", value.c_str());
#else
  if (value.empty())
    unsetenv("ORCA_SESSION");
  else
    setenv("ORCA_SESSION", value.c_str(), 1);
#endif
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

  Core::System& m_system = Core::System::GetInstance();
  Null::VideoBackend m_backend;
  std::string m_dir, m_session;
  std::FILE* m_out = nullptr;
  bool m_wii = false, m_hw = false, m_video = false, m_cpu_thread = false;
};

// Guest code runs from MEM1 at 0x80000000 behind instruction BAT 0, as games set it up. A rollback
// load flushes each restored 4 KB block at physical | 0x80000000, so the tests' code needs the
// same mapping.
constexpr u32 EA = 0x80000000;

// A stub JIT with a real block cache (StubJit.h) as the system's JIT for one test, with MSR.IR on
// and IBAT 0 mapping 0x80000000 to physical 0 for 256 MB.
class InstalledStubJit
{
public:
  explicit InstalledStubJit(Core::System& system) : m_system(system)
  {
    auto& ppc = system.GetPPCState();
    m_msr = ppc.msr.Hex;
    m_pc = ppc.pc;
    m_ibat = {ppc.spr[SPR_IBAT0U], ppc.spr[SPR_IBAT0L]};
    // BEPI 0x80000000, a 256 MB block, valid in supervisor and user mode; BRPN 0, read/write.
    ppc.spr[SPR_IBAT0U] = 0x80001FFF;
    ppc.spr[SPR_IBAT0L] = 0x00000002;
    ppc.msr.IR = 1;
    ppc.msr.PR = 0;
    system.GetMMU().IBATUpdated();
    auto jit = std::make_unique<StubJitWithCache>(system);
    m_jit = jit.get();
    system.GetJitInterface().SetJit(std::move(jit));
  }
  ~InstalledStubJit()
  {
    m_system.GetJitInterface().SetJit(nullptr);
    auto& ppc = m_system.GetPPCState();
    ppc.spr[SPR_IBAT0U] = m_ibat.first;
    ppc.spr[SPR_IBAT0L] = m_ibat.second;
    m_system.GetMMU().IBATUpdated();
    ppc.msr.Hex = m_msr;
    ppc.pc = m_pc;
  }
  InstalledStubJit(const InstalledStubJit&) = delete;
  InstalledStubJit& operator=(const InstalledStubJit&) = delete;

  StubJitWithCache* operator->() const { return m_jit; }

private:
  Core::System& m_system;
  StubJitWithCache* m_jit = nullptr;
  u32 m_msr = 0, m_pc = 0;
  std::pair<u32, u32> m_ibat;
};
}  // namespace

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

// The JIT keep decision (Rollback.h DecideJitKeep) over a real block cache: a 4 KB block of RAM
// with code in its first two lines and data after them.
TEST_F(OrcaSnapshot, JitKeepDecidesFromLossesAndChangedLines)
{
  using Rollback::Cow::LineMask;
  InstalledStubJit jit(m_system);
  JitInterface& jit_interface = m_system.GetJitInterface();
  constexpr u32 PAGE = 0x8000;
  jit->AddBlock(EA | PAGE, {{PAGE, PAGE + 0x40}});
  const std::vector<u8> saved(LineMask::BLOCK, 0x60);
  u64 saved_losses = JitBaseBlockCache::LossCount();
  const auto decide = [&](const std::vector<u8>& live) {
    std::vector<Rollback::RestoredBlock> restored;
    // A neighbouring block that changed with no code in it never matters.
    LineMask neighbour;
    neighbour.bits = {~u64{0}, ~u64{0}};
    restored.push_back({PAGE + LineMask::BLOCK, neighbour});
    if (const LineMask lines = Rollback::Cow::DifferingLines(live.data(), saved.data());
        lines.Any())
    {
      restored.push_back({PAGE, lines});
    }
    return Rollback::DecideJitKeep(
        saved_losses, JitBaseBlockCache::LossCount(), restored,
        [&](u32 address, u32 length) { return jit_interface.HasCodeAt(address, length); });
  };

  // Data changed in a 4 KB block that holds code: keep.
  std::vector<u8> data_only = saved;
  data_only[0x40] ^= 1;
  data_only[0xFFF] ^= 1;
  EXPECT_TRUE(decide(data_only).Keep());
  // Also with blocks compiled since the save from words that did not change.
  jit->AddBlock(EA | (PAGE + 0x100), {{PAGE + 0x100, PAGE + 0x120}});
  EXPECT_TRUE(decide(data_only).Keep());

  // A code word changed: fall back.
  std::vector<u8> code = data_only;
  code[0x3C] ^= 1;
  Rollback::JitKeepVerdict verdict = decide(code);
  EXPECT_TRUE(verdict.code_changed);
  EXPECT_FALSE(verdict.losses_moved);
  EXPECT_FALSE(verdict.Keep());
  // A block compiled since the save, over a line that changed: fall back.
  jit->AddBlock(EA | (PAGE + 0xFF0), {{PAGE + 0xFF0, PAGE + 0x1000}});
  verdict = decide(data_only);
  EXPECT_TRUE(verdict.code_changed);
  EXPECT_FALSE(verdict.Keep());
  data_only[0xFFF] ^= 1;
  EXPECT_TRUE(decide(data_only).Keep());

  // A fact learned since the save: fall back, though only data changed.
  m_system.GetPPCState().pc = EA | (PAGE + 0x20);
  jit_interface.CompileExceptionCheck(JitInterface::ExceptionType::PairedQuantize);
  verdict = decide(data_only);
  EXPECT_TRUE(verdict.losses_moved);
  EXPECT_FALSE(verdict.code_changed);
  EXPECT_FALSE(verdict.Keep());

  // The code space cleared since the save: fall back.
  jit->AddBlock(EA | PAGE, {{PAGE, PAGE + 0x40}});
  saved_losses = JitBaseBlockCache::LossCount();
  EXPECT_TRUE(decide(data_only).Keep());
  jit->Cache().Clear();
  verdict = decide(data_only);
  EXPECT_TRUE(verdict.losses_moved);
  EXPECT_FALSE(verdict.Keep());

  // Nothing restored and nothing lost: keep.
  saved_losses = JitBaseBlockCache::LossCount();
  EXPECT_TRUE(Rollback::DecideJitKeep(saved_losses, saved_losses, {}, [](u32, u32) {
                return true;
              }).Keep());
}

// The gate in a real copy-on-write ring load, with the stub JIT's block at 0x80008000.
TEST_F(OrcaSnapshot, CopyOnWriteLoadKeepsCodeOnlyWhenTheGateAllows)
{
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  SetSession("1");
  InstalledStubJit jit(m_system);
  JitInterface& jit_interface = m_system.GetJitInterface();
  Rollback::SnapshotRing ring(4);
  EMM::InstallExceptionHandler();
  const Common::ScopeGuard cleanup([&] {
    ring.Reset(m_system);
    EMM::UninstallExceptionHandler();
    Rollback::SetJitKeepForTests(std::nullopt);
  });
  constexpr u32 CODE = 0x8000;
  u8* const ram = m_system.GetMemory().GetRAM();
  const auto compiled = [&] { return jit_interface.HasCodeAt(CODE, 0x40); };
  const auto compile = [&] {
    if (!compiled())
      jit->AddBlock(EA | CODE, {{CODE, CODE + 0x40}});
  };
  const auto save = [&] {
    compile();
    ring.Save(m_system, 10);
  };
  // Changes a byte at CODE + offset, loads, and checks the load put it back.
  const auto load_after_change = [&](u32 offset) {
    const u8 old = ram[CODE + offset];
    ram[CODE + offset] = static_cast<u8>(old ^ 0x5A);
    const bool loaded = ring.Load(m_system, 10);
    EXPECT_EQ(ram[CODE + offset], old);
    return loaded;
  };

  save();
  ASSERT_TRUE(Rollback::Cow::IsArmedFor(&ring)) << "the ring did not go copy-on-write";
  // Data beside the code changed: kept with the switch on...
  Rollback::SetJitKeepForTests(true);
  ASSERT_TRUE(load_after_change(0x800));
  EXPECT_TRUE(compiled());
  // ...and dropped with it off, as before.
  Rollback::SetJitKeepForTests(false);
  ASSERT_TRUE(load_after_change(0x800));
  EXPECT_FALSE(compiled());

  // That drop lost code, so the snapshot from before it can no longer keep any.
  Rollback::SetJitKeepForTests(true);
  compile();
  ASSERT_TRUE(load_after_change(0x800));
  EXPECT_FALSE(compiled());

  // A code word changed: dropped.
  save();
  ASSERT_TRUE(load_after_change(0x10));
  EXPECT_FALSE(compiled());

  // A fact learned before the save stays with the code...
  auto& ppc = m_system.GetPPCState();
  ppc.pc = EA | (CODE + 0x20);
  jit_interface.CompileExceptionCheck(JitInterface::ExceptionType::PairedQuantize);
  save();
  ASSERT_TRUE(load_after_change(0x800));
  EXPECT_TRUE(compiled());
  EXPECT_TRUE(jit->js.pairedQuantizeAddresses.contains(EA | (CODE + 0x20)));
  // ...and one learned after it drops the code and the restored block's facts.
  ppc.pc = EA | (CODE + 0x24);
  jit_interface.CompileExceptionCheck(JitInterface::ExceptionType::SpeculativeConstants);
  compile();
  ASSERT_TRUE(load_after_change(0x800));
  EXPECT_FALSE(compiled());
  EXPECT_FALSE(jit->js.pairedQuantizeAddresses.contains(EA | (CODE + 0x20)));
  EXPECT_FALSE(jit->js.noSpeculativeConstantsAddresses.contains(EA | (CODE + 0x24)));

  // The code space cleared since the save: dropped.
  save();
  jit->Cache().Clear();
  compile();
  ASSERT_TRUE(load_after_change(0x800));
  EXPECT_FALSE(compiled());
}

// A full-copy load (no session) knows only 4 KB blocks, so it drops their code as before.
TEST_F(OrcaSnapshot, FullCopyLoadDropsCodeEvenWithTheSwitchOn)
{
  InstalledStubJit jit(m_system);
  JitInterface& jit_interface = m_system.GetJitInterface();
  Rollback::SetJitKeepForTests(true);
  const Common::ScopeGuard reset([] { Rollback::SetJitKeepForTests(std::nullopt); });
  constexpr u32 CODE = 0x8000;
  u8* const ram = m_system.GetMemory().GetRAM();
  jit->AddBlock(EA | CODE, {{CODE, CODE + 0x40}});
  Rollback::SnapshotRing ring(3);
  ring.Save(m_system, 5);
  EXPECT_FALSE(Rollback::Cow::IsArmedFor(&ring));
  const u8 old = ram[CODE + 0x800];
  ram[CODE + 0x800] = static_cast<u8>(old ^ 0x5A);
  ASSERT_TRUE(ring.Load(m_system, 5));
  EXPECT_EQ(ram[CODE + 0x800], old);
  EXPECT_FALSE(jit_interface.HasCodeAt(CODE, 0x40));
  ring.Reset(m_system);
}
