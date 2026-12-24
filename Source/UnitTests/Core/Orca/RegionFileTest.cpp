// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <sstream>
#include <string>

#include <gtest/gtest.h>

#include "Common/CommonPaths.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/ScopeGuard.h"
#include "Core/Config/MainSettings.h"
#include "Core/ConfigManager.h"
#include "Core/Core.h"
#include "Core/HLE/HLE.h"
#include "Core/HW/Memmap.h"
#include "Core/MemTools.h"
#include "Core/Orca/Games/Brawl/BrawlGame.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/UX/UX.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/RegionFile.h"
#include "Core/Rollback/RerunHide.h"
#include "Core/Rollback/SessionPort.h"
#include "Core/System.h"

namespace
{
// Outside ASSERT_EXIT: MSVC refuses #ifdef inside a macro's arguments.
void ForceSessionRerunHide()
{
#ifdef _WIN32
  _putenv_s("ORCA_SESSION", "1");
  _putenv_s("YG_RERUN_HIDE", "1");
#else
  setenv("ORCA_SESSION", "1", 1);
  setenv("YG_RERUN_HIDE", "1", 1);
#endif
}
}  // namespace

TEST(OrcaSessionPortDeathTest, ClassicRerunsKeepDrawingWhenForced)
{
  ASSERT_EXIT(
      {
        ForceSessionRerunHide();
        Rollback::RingPort port(Core::System::GetInstance(), 2);
        port.SetRerunFollows(true);
        std::_Exit(Rollback::RerunHide::RerunFollows() ? 1 : 0);
      },
      ::testing::ExitedWithCode(0), "");
}

namespace
{
using Rollback::RegionFile::Resolve;
using Ranges = Rollback::RegionRing::Ranges;

std::string Read(const std::string& path)
{
  std::string text;
  const auto root = std::filesystem::path(__FILE__).parent_path() / "../../../../";
  EXPECT_TRUE(File::ReadFileToString((root / path).string(), text)) << path;
  std::erase(text, '\r');
  return text;
}

// A sparse, zero-filled image. No emulation, game or full RAM dump needed.
struct Image
{
  std::map<u32, u8> bytes;

  void Word(u32 address, u32 value)
  {
    for (u32 i = 0; i < 4; ++i)
      bytes[address + i] = static_cast<u8>(value >> (24 - i * 8));
  }

  bool operator()(u32 address, void* out, u32 size) const
  {
    for (u32 i = 0; i < size; ++i)
    {
      const auto it = bytes.find(address + i);
      static_cast<u8*>(out)[i] = it == bytes.end() ? 0 : it->second;
    }
    return true;
  }
};

constexpr const char* FIXTURE = "Source/UnitTests/Core/Orca/Rollback/gp-v29-f1159";
constexpr const char* SET = "Data/Sys/Orca/Rollback/brawl-gp-v29.json";

Image Fixture()
{
  Image image;
  std::istringstream data(Read(std::string(FIXTURE) + ".memory"));
  std::string line;
  while (std::getline(data, line))
  {
    if (line.empty() || line.front() == '#')
      continue;
    std::istringstream row(line);
    u32 address, value;
    if (!(row >> std::hex >> address))
    {
      ADD_FAILURE() << line;
      break;
    }
    while (row >> value)
    {
      image.Word(address, value);
      address += 4;
    }
  }
  return image;
}

TEST(OrcaRegionFile, GoldenRunsAndLabels)
{
  EXPECT_FALSE(Rollback::RegionFile::Validate(Read(SET)));
  std::string error, dump;
  const auto result = Resolve(Fixture(), Read(SET), &error, &dump);
  ASSERT_TRUE(result) << error;
  const auto golden = Read(std::string(FIXTURE) + ".runs");
  EXPECT_EQ(dump, golden);

  auto changed = Read(SET);
  const auto label = changed.find("libc rand next");
  ASSERT_NE(label, std::string::npos);
  changed[label] = 'L';
  ASSERT_TRUE(Resolve(Fixture(), changed, &error, &dump)) << error;
  EXPECT_TRUE(dump.starts_with("# brawl-gp-v29 at start-barrier:"));
  EXPECT_NE(dump.find("Libc rand next"), std::string::npos);

  Ranges runs, excludes;
  std::istringstream input(golden);
  std::string line;
  while (std::getline(input, line))
  {
    if (line.starts_with('#'))
      continue;
    std::istringstream row(line);
    std::string kind;
    u32 address, size;
    ASSERT_TRUE(row >> kind >> std::hex >> address >> size);
    (kind == "run" ? runs : excludes).emplace_back(address, size);
  }
  std::sort(excludes.begin(), excludes.end());
  EXPECT_EQ(result->set, runs);
  EXPECT_EQ(result->exclude, excludes);
  EXPECT_EQ(result->set.size(), 123u);
  EXPECT_EQ(result->exclude.size(), 4u);
  u64 bytes = 0;
  for (const auto& run : result->set)
    bytes += run.second;
  EXPECT_EQ(bytes, 59955232u);
}

TEST(OrcaRegionFile, Nw4rTableValidatesAllSites)
{
  const auto json = Read(SET);
  const auto result = Resolve(Fixture(), json);
  ASSERT_TRUE(result && result->nw4r);
  using Table = Orca::Audio::Nw4rTable;
  const auto& sites = result->nw4r->sites;
  const auto change = [&](std::string_view key, std::string_view field, std::string_view value) {
    auto doc = json;
    const auto at = doc.find("0x", doc.find(field, doc.find(key)));
    return doc.replace(at, doc.find('"', at) - at, value);
  };
  const auto moved = Resolve(Fixture(), change("waveAlloc", "address", "0x80002000"));
  ASSERT_TRUE(moved && moved->nw4r);
  EXPECT_EQ(moved->nw4r->sites[Table::Wave].address, 0x80002000u);
  EXPECT_EQ(moved->nw4r->sites[Table::Stop], sites[Table::Stop]);
  EXPECT_FALSE(Resolve(Fixture(), change("seqAlloc", "address", "0x80002001")));
  EXPECT_FALSE(Resolve(Fixture(), change("stop", "address", "0xffffffff")));
  EXPECT_FALSE(Resolve(Fixture(), change("streamAlloc", "word", "0x60000000")));
  auto duplicate = change("waveAlloc", "address", "0x80002000");
  const auto at = duplicate.find("0x", duplicate.find("seqAlloc"));
  duplicate.replace(at, 10, "0x80002000");
  EXPECT_FALSE(Resolve(Fixture(), duplicate));
}

void CheckSoundHooks(Core::System& system, const Orca::Audio::Nw4rTable& table)
{
  auto& memory = system.GetMemory();
  namespace Hooks = Orca::Audio::Nw4rHooks;
  for (const auto& site : table.sites)
    memory.Write_U32(site.word, site.address);
  const auto& last = table.sites.back();
  memory.Write_U32(0, last.address);
  EXPECT_FALSE(Hooks::Install(system, table));
  for (const auto& site : table.sites)
    EXPECT_EQ(HLE::GetHookByAddress(site.address), 0u);
  memory.Write_U32(last.word, last.address);
  ASSERT_TRUE(Hooks::Install(system, table));
  for (size_t i = 0; i < table.sites.size(); ++i)
  {
    const auto index = HLE::GetHookByAddress(table.sites[i].address);
    EXPECT_EQ(HLE::GetHookNameByIndex(index), table.HOOKS[i]);
    EXPECT_EQ(HLE::GetHookTypeByIndex(index),
              i == table.Attach ? HLE::HookType::Start : HLE::HookType::Replace);
  }
  // Simulate a pool object in the wave manager. First start, re-attach via a new handle,
  // then correct the pass again without that sound. The stop must return to the loop
  // top with its registers intact and leave the repurposed handle alone.
  constexpr u32 player = 0x80004000, sound = 0x80005000, vtable = 0x80006000;
  constexpr u32 handle = 0x80007000, other = handle + 4, loop = 0x80008000;
  const u32 stop = table.sites[table.Stop].address;
  memory.Write_U32(sound + 0xb8, player + 0x88 + 8);
  memory.Write_U32(player + 0x88 + 8, sound + 0xb8);
  memory.Write_U32(7, sound + 0x78);
  memory.Write_U32(vtable, sound);
  memory.Write_U32(stop, vtable + 0x18);
  memory.Write_U32(handle, sound + 8);
  memory.Write_U32(sound, handle);
  const bool already_cpu = Core::IsCPUThread();
  Core::DeclareAsCPUThread();
  Common::ScopeGuard cpu([&] {
    if (!already_cpu)
      Core::UndeclareAsCPUThread();
  });
  const Core::CPUThreadGuard guard(system);
  auto& ppc = system.GetPPCState();
  Rollback::RegionRing::Cpu saved;
  saved.Save(ppc);
  const auto pc = ppc.pc, npc = ppc.npc;
  ppc.gpr[27] = player;
  ppc.gpr[28] = handle;
  ppc.gpr[8] = ppc.gpr[29] = 7;
  Hooks::BeginPass(1);
  Hooks::Wave(guard);
  ppc.gpr[24] = sound;
  Hooks::Attach(guard);
  Hooks::EndPass();
  Hooks::BeginPass(1);
  ppc.gpr[24] = 0;
  ppc.gpr[28] = other;
  Hooks::Wave(guard);
  EXPECT_EQ(ppc.npc, table.sites[table.Attach].address);
  EXPECT_EQ(ppc.gpr[24], sound);
  EXPECT_EQ(memory.Read_U32(handle), 0u);
  Hooks::Attach(guard);
  Hooks::EndPass();
  EXPECT_FALSE(Hooks::RunStops(system, loop));
  memory.Write_U32(other, sound + 8);
  memory.Write_U32(42, other);
  Hooks::BeginPass(1);
  Hooks::EndPass();
  ppc.gpr[3] = 99;
  LR(ppc) = 1234;
  EXPECT_TRUE(Hooks::RunStops(system, loop));
  EXPECT_EQ(ppc.npc, stop);
  EXPECT_EQ(ppc.gpr[3], sound);
  EXPECT_EQ(ppc.gpr[4], 3u);
  EXPECT_EQ(LR(ppc), loop);
  EXPECT_EQ(memory.Read_U32(sound + 8), 0u);
  EXPECT_EQ(memory.Read_U32(other), 42u);
  EXPECT_FALSE(Hooks::RunStops(system, loop));
  EXPECT_EQ(ppc.gpr[3], 99u);
  EXPECT_EQ(LR(ppc), 1234u);
  saved.Restore(ppc);
  ppc.pc = pc;
  ppc.npc = npc;
  Hooks::Uninstall(system);
  for (const auto& site : table.sites)
    EXPECT_EQ(HLE::GetHookByAddress(site.address), 0u);
}

TEST(OrcaRegionFile, ActiveProfileAndPackagedFile)
{
  // Exercise the live reader on an isolated Wii memory map without booting a game.
  const auto previous = File::GetUserPath(D_USER_IDX);
  const auto temp = File::CreateTempDir();
  ASSERT_FALSE(temp.empty());
  File::SetUserPath(D_USER_IDX, temp + DIR_SEP);
  Config::Init();
  SConfig::Init();
  Config::SetCurrent(Config::MAIN_CPU_THREAD, false);
  auto& system = Core::System::GetInstance();
  system.Initialize();
  const bool old_wii = system.IsWii();
  system.SetIsWii(true);
  auto& memory = system.GetMemory();
  memory.Init();
  Common::ScopeGuard cleanup([&] {
    Orca::UX::SelectModule(nullptr);
    Orca::SetActiveProfile(std::nullopt);
    memory.Shutdown();
    system.SetIsWii(old_wii);
    SConfig::Shutdown();
    Config::Shutdown();
    File::SetUserPath(D_USER_IDX, previous);
    File::DeleteDirRecursively(temp);
  });
  const Image image = Fixture();
  for (const auto& [address, value] : image.bytes)
    memory.CopyToEmu(address, &value, 1);
  std::string error;
  auto profile = Orca::LoadProfile("PPLUS321", std::nullopt, &error);
  ASSERT_TRUE(profile) << error;
  Orca::SetActiveProfile(profile);
  Orca::UX::SelectModule(Orca::ActiveProfile());
  const auto result = Rollback::RegionFile::ResolveActive(system, &error);
  ASSERT_TRUE(result) << error;
  auto expected = Resolve(image, Read(SET));
  ASSERT_TRUE(expected);
  expected->set.emplace_back(0x8059c668, 8);  // Adjacent serial and task counters merge.
  std::sort(expected->set.begin(), expected->set.end());
  EXPECT_EQ(result, expected);
  ASSERT_TRUE(result->nw4r);
  CheckSoundHooks(system, *result->nw4r);
  const auto manifest = Orca::UX::BrawlGame::Identify(&*profile);
  Orca::UX::SelectModule(nullptr);
  Orca::SetActiveProfile(std::nullopt);
  // Exercise the session port at the full seven-frame prediction window. The gameplay
  // word rolls back, the guest clock keeps moving and the schedule skips the burst once.
  if (EMM::IsExceptionHandlerSupported())
  {
    EMM::InstallExceptionHandler();
    Common::ScopeGuard uninstall([] { EMM::UninstallExceptionHandler(); });
    auto& timing = system.GetCoreTiming();
    const auto before = timing.GetThrottleReference();
    const auto ticks = timing.GetGlobals().global_timer;
    Common::ScopeGuard reset([&] {
      timing.GetGlobals().global_timer = ticks;
      timing.SetThrottleReference(before);
    });
    Rollback::RingPort port(system, 7);
    EXPECT_FALSE(port.RegionMode());
    constexpr u32 mailbox = 0x80494e00;
    port.TryBeginRegionMode(*profile, manifest.rollback_regions, {{mailbox, 4}});
    ASSERT_TRUE(port.RegionMode());
    EXPECT_EQ(Rollback::RingPort::Active(), &port);
    constexpr u32 serial = 0x8059c668, counter = 0x8059c66c;
    for (int frame = 0; frame <= 7; ++frame)
    {
      memory.Write_U32(300 + frame, serial);
      memory.Write_U32(100 + frame, counter);
      memory.Write_U32(200 + frame, mailbox);
      ASSERT_TRUE(port.Save(frame));
      ASSERT_TRUE(port.Save(frame));  // Stalled boundary.
    }
    // Live omc corrects a single predicted frame before saving the next one.
    memory.Write_U32(999, counter);
    ASSERT_TRUE(port.HasRegionFrame(7));
    ASSERT_TRUE(port.Load(7));
    EXPECT_EQ(memory.Read_U32(counter), 107u);
    port.SetResimulating(true);
    timing.GetGlobals().global_timer += 10;
    port.SetResimulating(false);
    timing.GetGlobals().global_timer += 42;
    ASSERT_TRUE(port.Load(0));
    EXPECT_EQ(memory.Read_U32(serial), 300u);
    EXPECT_EQ(memory.Read_U32(counter), 100u);
    EXPECT_EQ(memory.Read_U32(mailbox), 207u);
    EXPECT_EQ(timing.GetGlobals().global_timer, ticks + 52);
    port.SetResimulating(true);
    timing.GetGlobals().global_timer += 123;
    port.SetResimulating(false);
    port.SetResimulating(false);
    EXPECT_EQ(timing.GetThrottleReference().first, before.first + 133);
    port.DropRegionTrackingForTest();
    EXPECT_FALSE(port.Save(8));
    EXPECT_FALSE(port.HasRegionFrame(0));
  }
  EXPECT_EQ(Rollback::RingPort::Active(), nullptr);
  profile->frame_hook.reset();
  Orca::SetActiveProfile(profile);
  Orca::UX::SelectModule(Orca::ActiveProfile());
  EXPECT_FALSE(Rollback::RegionFile::ResolveActive(system, &error));
  EXPECT_NE(error.find("profile"), std::string::npos);
  Rollback::RingPort fallback(system, 7);
  fallback.TryBeginRegionMode(*profile, manifest.rollback_regions);
  EXPECT_FALSE(fallback.RegionMode());
  EXPECT_EQ(Rollback::RingPort::Active(), &fallback);
}

TEST(OrcaRegionFile, OnlyDeclaredBuiltins)
{
  Orca::Profile profile;
  profile.game_id = "RSBE01";
  profile.revision = 2;
  using Orca::UX::BrawlGame::Identify;
  EXPECT_EQ(Identify(&profile).rollback_regions, "brawl-gp-v29");
  profile.launcher_hash = "launcher";
  profile.disc = profile.game_id;
  profile.game_id = "PPLUS321";
  EXPECT_EQ(Identify(&profile).rollback_regions, "brawl-gp-v29-pplus");
  profile.game_id = "other";
  EXPECT_TRUE(Identify(&profile).rollback_regions.empty());
  EXPECT_TRUE(Identify(nullptr).rollback_regions.empty());
}

TEST(OrcaRegionFile, InvalidStructuresNeverReturnPartialResults)
{
  const auto json = Read(SET);
  const auto check = [&](u32 address, u32 word, const char* reason) {
    auto image = Fixture();
    image.Word(address, word);
    std::string error;
    EXPECT_FALSE(Resolve(image, json, &error)) << std::hex << address;
    EXPECT_NE(error.find(reason), std::string::npos) << error;
  };
  check(0x80017504, 0, "boundary");
  check(0x80494968, 0xffffffff, "table");
  check(0x80494978, 0x80010040, "table");  // duplicate selected name
  check(0x800030c8, 0, "modules");
  check(0x80020004, 0x80020000, "modules");  // cycle
  check(0x8002000c, 65, "modules");
  check(0x80020010, 0xfffffffc, "modules");
  check(0x805a01d0, 0xfffffffc, "pointer");
  check(0x800402d0, 0x817ffff0, "pointer");
  check(0x9033d840, 65537, "pointer");
  check(0x90de5d24, 0x1000001, "pointer");
  EXPECT_FALSE(Resolve({}, json));
  const auto image = Fixture();
  const auto truncated = [&](u32 address, void* out, u32 size) {
    return address != 0x9033d840 && image(address, out, size);
  };
  EXPECT_FALSE(Resolve(truncated, json));
}

constexpr std::string_view SAMPLE = R"({
  "format":1, "id":"sample", "game":{"disc":"ABC123","revision":0},
  "boundary":{"address":"0x80000000","word":"0x0"}, "resolveAt":"start-barrier",
  "include":[
    {"table":{"at":"0x90000000","count":2,"first":0,"stride":12,"nameAt":8,"startAt":4,
              "sizeAt":0,"nameBytes":4,"match":"all","names":["A"],"removeNames":["B"]}},
    {"range":["0x80000120","0x20"]},
    {"range":["0x80000110","0x10"]},
    {"pointer":{"base":"0x90000080","path":[4,8],"size":16}}
  ],
  "remove":[["0x80000124","0xc"],["0x80000128","0xc"]],
  "exclude":[["0x8000013c","0x4"],["0x80000138","0x4"],["0x8000013a","0x3"]]
})";

TEST(OrcaRegionFile, CustomLayoutAndGlobalHoles)
{
  Image image;
  image.Word(0x90000000, 0x10);
  image.Word(0x90000004, 0x80000100);
  image.Word(0x90000008, 0x90000040);
  image.Word(0x9000000c, 0x10);
  image.Word(0x90000010, 0x80000108);
  image.Word(0x90000014, 0x90000042);
  image.Word(0x90000040, 0x41004200);
  image.Word(0x90000080, 0x900000a0);
  image.Word(0x900000a4, 0x900000b0);
  image.Word(0x900000b8, 0x80000140);
  std::string error;
  const auto result = Resolve(image, SAMPLE, &error);
  ASSERT_TRUE(result) << error;
  EXPECT_EQ(result->set, (Ranges{{0x80000100, 8}, {0x80000118, 12}, {0x80000134, 28}}));
  EXPECT_EQ(result->exclude, (Ranges{{0x80000138, 8}}));
  EXPECT_FALSE(result->nw4r);
  image.Word(0x9000000c, 0);
  EXPECT_FALSE(Resolve(image, SAMPLE, &error));
  EXPECT_NE(error.find("table"), std::string::npos);
}

TEST(OrcaRegionFile, RejectInvalidDeclarations)
{
  EXPECT_FALSE(Rollback::RegionFile::Validate(SAMPLE));
  const auto check = [](std::string_view old, std::string_view replacement, const char* reason) {
    std::string json(SAMPLE);
    ASSERT_NE(json.find(old), std::string::npos);
    json.replace(json.find(old), old.size(), replacement);
    const auto error = Rollback::RegionFile::Validate(json);
    ASSERT_TRUE(error);
    EXPECT_NE(error->find(reason), std::string::npos) << *error;
  };
  check("format", "unknown", "unknown key");
  check("\"format\":1", "\"format\":1,\"format\":1", "duplicate");
  check("\"format\":1", "\"format\":2", "format");
  check("\"count\":2", "\"count\":65535", "count");
  check("\"stride\":12", "\"stride\":8", "table");
  check("\"B\"", "\"A\"", "table");
  check("\"0x80000124\"", "\"0x817ffffa\"", "remove");
  check("0x80000138", "0xFFFFFFFF", "exclude");
  check("0x80000138", "0x8000013z", "exclude");
  check("0x80000138", "0x180000138", "exclude");
  check("0x90000080", "0x93ffffff", "pointer");
  check("\"size\":16", "\"offset\":16", "pointer");
  check("\"table\":", "\"range\":[\"0x80000000\",\"0x4\"],\"table\":", "one resolver");
  check("\"table\":", "\"pointer\":{\"base\":\"0x90000000\",\"path\":[],\"size\":4,"
                       "\"array\":{\"count\":1,\"baseAt\":0,\"sizeAt\":4,\"stride\":8,"
                       "\"maxSize\":8}}},{\"table\":", "pointer");
}
}  // namespace
