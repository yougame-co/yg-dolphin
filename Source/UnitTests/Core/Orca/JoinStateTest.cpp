// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <SFML/Network/Packet.hpp>
#include <lzo/lzo1x.h>

#include "AudioCommon/NullSoundStream.h"
#include "Common/Buffer.h"
#include "Common/ChunkFile.h"
#include "Common/Config/Config.h"
#include "Common/FileSearch.h"
#include "Common/FileUtil.h"
#include "Common/MsgHandler.h"
#include "Core/Config/MainSettings.h"
#include "Core/ConfigManager.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/EXI/EXI.h"
#include "Core/HW/EXI/EXI_Device.h"
#include "Core/HW/EXI/EXI_DeviceIPL.h"
#include "Core/HW/GCMemcard/GCMemcard.h"
#include "Core/HW/HW.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/SI/SI.h"
#include "Core/HW/SI/SI_Device.h"
#include "Core/HW/SystemTimers.h"
#include "Core/NetPlayClient.h"
#include "Core/NetPlayProto.h"
#include "Core/Orca/Netplay.h"
#include "Core/Orca/Profile.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/State.h"
#include "Core/System.h"
#include "Core/WiiRoot.h"
#include "DiscIO/Enums.h"
#include "UICommon/UICommon.h"
#include "VideoBackends/Null/VideoBackend.h"
#include "VideoCommon/VideoConfig.h"

namespace
{
using ExpansionInterface::EXIDeviceType;

constexpr size_t VERSION_AT = sizeof(State::StateHeaderLegacy);
constexpr size_t STRING_AT = VERSION_AT + sizeof(State::StateHeaderVersion);
constexpr u64 MAX_RECEIVED = 512ull << 20;

std::map<std::string, std::string> Files(const std::string& folder)
{
  std::map<std::string, std::string> files;
  const std::span<const std::string_view> any;
  for (const std::string& path : Common::DoFileSearch(folder, any, true))
  {
    if (!File::IsDirectory(path))
      EXPECT_TRUE(File::ReadFileToString(path, files[path]));
  }
  return files;
}

// The player's settings, never read from or written to a file. A Wii puts its network address there
// when it starts (MACUtils.cpp).
class Settings final : public Config::ConfigLayerLoader
{
public:
  Settings() : ConfigLayerLoader(Config::LayerType::Base) {}
  void Load(Config::Layer*) override {}
  void Save(Config::Layer*) override {}
};

// A console with null graphics and its own user folder, as OrcaSnapshot has it. The state files
// here are the ones Orca writes itself. The damaged ones only differ in a size.
class OrcaJoinState : public testing::Test
{
protected:
  void SetUp() override
  {
    m_dir = File::CreateTempDir();
    ASSERT_FALSE(m_dir.empty());
    UICommon::SetUserDirectory(m_dir);
    Config::Init();
    Config::AddLayer(std::make_unique<Settings>());
    SConfig::Init();
    SConfig::GetInstance().m_region = DiscIO::Region::NTSC_U;
    Config::SetCurrent(Config::MAIN_CPU_CORE, PowerPC::CPUCore::Interpreter);
    Core::DeclareAsCPUThread();
    m_system.Initialize();
    m_wii = m_system.IsWii();
    g_video_backend = &m_backend;
    m_backend.InitBackendInfo({});
    g_Config.Refresh();
    ASSERT_TRUE(File::CreateFullPath(m_dir + "/states/"));
    ASSERT_NO_FATAL_FAILURE(Boot());
  }

  void Boot(EXIDeviceType card = EXIDeviceType::None, bool wii = false,
            SerialInterface::SIDevices pad = SerialInterface::SIDEVICE_GC_CONTROLLER)
  {
    Stop();
    Config::SetCurrent(Config::MAIN_SLOT_A, card);
    Config::SetCurrent(Config::MAIN_SLOT_B, EXIDeviceType::None);
    Config::SetCurrent(Config::GetInfoForSIDevice(0), pad);
    m_system.SetIsWii(wii);
    if (wii)
    {
      Core::InitializeWiiRoot(false);
      m_root = true;
    }
    m_system.SetSoundStream(std::make_unique<NullSound>());
    HW::Init(m_system, Orca::SessionSram());
    m_hw = true;
    ASSERT_TRUE(m_backend.Initialize({}));
    m_video = true;
  }

  // As the end of a game. A memory card writes what it still has.
  void Stop()
  {
    if (std::exchange(m_video, false))
      m_backend.Shutdown();
    if (std::exchange(m_hw, false))
      HW::Shutdown(m_system);
    if (std::exchange(m_root, false))
      Core::ShutdownWiiRoot();
    m_system.SetSoundStream(nullptr);
  }

  void TearDown() override
  {
    if (m_alerts)
      Common::RegisterMsgAlertHandler(m_alerts);
    Stop();
    g_video_backend = nullptr;
    m_system.SetIsWii(m_wii);
    Core::UndeclareAsCPUThread();
    SConfig::Shutdown();
    Config::Shutdown();
    File::DeleteDirRecursively(m_dir);
  }

  ExpansionInterface::IEXIDevice* GetCard() const
  {
    return m_system.GetExpansionInterface().GetDevice(ExpansionInterface::Slot::A);
  }

  // A save in the card folder and a card file, and what is in both.
  void MakeSaves(std::map<std::string, std::string>& saves)
  {
    const std::string folder = m_dir + "/GC/USA/Card A/";
    ASSERT_TRUE(File::CreateFullPath(folder));
    Memcard::DEntry entry;
    entry.m_gamecode = {'G', 'A', 'L', 'E'};
    entry.m_makercode = {'0', '1'};
    entry.m_filename = {'a'};
    entry.m_first_block = 5;
    entry.m_block_count = 1;
    ASSERT_TRUE(File::WriteStringToFile(
        folder + "01-GALE-a.gci",
        std::string(reinterpret_cast<const char*>(&entry), sizeof(entry)) +
            std::string(Memcard::BLOCK_SIZE, 's')));
    ASSERT_TRUE(File::WriteStringToFile(
        Config::GetMemcardPath(ExpansionInterface::Slot::A, SConfig::GetInstance().m_region),
        std::string(4 * 1024 * 1024 / 8, 'r')));
    saves = Files(m_dir + "/GC");
    ASSERT_EQ(saves.size(), 2u);
  }

  // A refused file says so in an alert, which fails a test otherwise.
  void AllowAlerts()
  {
    s_alert.clear();
    const auto before = Common::RegisterMsgAlertHandler(
        [](const char*, const char* text, bool, Common::MsgType) {
          s_alert = text;
          return false;
        });
    if (!m_alerts)
      m_alerts = before;
  }

  // Whether the last file was refused with this alert. It names the check that refused it.
  static bool Said(std::string_view text) { return s_alert.find(text) != std::string::npos; }

  std::string Path(const std::string& name) const { return m_dir + "/states/" + name; }

  // A state as the host writes it.
  std::string Save(bool compress)
  {
    const std::string path = Path(compress ? "lz4.sav" : "raw.sav");
    State::SaveAs(m_system, path, compress);
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!State::SavesDone() && std::chrono::steady_clock::now() < until)
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    std::string bytes;
    EXPECT_TRUE(File::ReadFileToString(path, bytes));
    EXPECT_GT(bytes.size(), 100u << 10);
    return bytes;
  }

  bool Headers(const std::string& bytes) const
  {
    EXPECT_TRUE(File::WriteStringToFile(Path("test.sav"), bytes));
    s_alert.clear();
    return State::CheckReceivedHeaders(Path("test.sav"));
  }

  Common::UniqueBuffer<u8> Load(const std::string& bytes, bool received) const
  {
    EXPECT_TRUE(File::WriteStringToFile(Path("test.sav"), bytes));
    s_alert.clear();
    Common::UniqueBuffer<u8> data;
    State::LoadFileStateData(Path("test.sav"), data, received);
    return data;
  }

  Core::System& m_system = Core::System::GetInstance();
  Null::VideoBackend m_backend;
  std::string m_dir;
  static inline std::string s_alert;
  Common::MsgAlertHandler m_alerts = nullptr;
  bool m_wii = false, m_hw = false, m_video = false, m_root = false;
};

// A NetPlay client that never opens a connection. A real one knows its own player before any game
// starts, and controllers ask for it when a state is loaded.
class Client final : public NetPlay::NetPlayClient
{
public:
  Client() : NetPlayClient("127.0.0.1", 9, nullptr, "test", NetPlay::NetTraversalConfig{})
  {
    m_player.pid = 2;
    m_local_player = &m_player;
    m_initial_rtc = 1'700'000'000;
  }

private:
  NetPlay::Player m_player;
};

// While there is one, the engine is online.
class Online
{
public:
  Online()
  {
    Offline("test.ygr");
    m_client = std::make_unique<Client>();
    Offline("");
    NetPlay::NetPlay_Enable(m_client.get());
  }
  ~Online() { NetPlay::NetPlay_Enable(nullptr); }

private:
  static void Offline(const char* replay)
  {
#ifdef _WIN32
    _putenv_s("ORCA_REPLAY_SOURCE", replay);
#else
    if (*replay)
      setenv("ORCA_REPLAY_SOURCE", replay, 1);
    else
      unsetenv("ORCA_REPLAY_SOURCE");
#endif
  }
  std::unique_ptr<Client> m_client;
};

// A state in memory, and where each part of it ends.
struct Parts
{
  explicit Parts(Core::System& system)
  {
    PointerWrap::s_marker_log = &marks;
    State::SaveToBufferForRollback(system, data);
    PointerWrap::s_marker_log = nullptr;
  }
  bool Load(Core::System& system)
  {
    return State::LoadFromBufferForRollback(system, {data.data(), data.size()});
  }
  // The first four bytes after `before` plus `offset`.
  u8* At(std::string_view before, size_t offset)
  {
    for (auto mark = marks.rbegin(); mark != marks.rend(); ++mark)
    {
      if (mark->first == before)
        return data.data() + (mark->second - data.data()) + offset;
    }
    return nullptr;
  }
  // Slot A's device follows five registers and the card's header.
  u8* Card() { return At("GPFifo", 5 * sizeof(u32) + sizeof(Memcard::HeaderData)); }
  // The device in port 1 follows three registers and a flag.
  u8* Pad() { return At("VideoInterface", 3 * sizeof(u32) + 1); }

  Common::UniqueBuffer<u8> data;
  std::vector<std::pair<std::string, const u8*>> marks;
};

s32 Number(const u8* at)
{
  s32 value = 0;
  std::memcpy(&value, at, sizeof(value));
  return value;
}

void Set(u8* at, s32 value)
{
  std::memcpy(at, &value, sizeof(value));
}

template <typename T>
std::string With(std::string bytes, size_t at, T value)
{
  std::memcpy(bytes.data() + at, &value, sizeof(value));
  return bytes;
}

size_t ExtendedAt(const std::string& bytes)
{
  u32 length = 0;
  std::memcpy(&length,
              bytes.data() + VERSION_AT +
                  offsetof(State::StateHeaderVersion, version_string_length),
              sizeof(length));
  return STRING_AT + length;
}

// A state file from before the format of today: one packed block with the version in front.
std::string OldState(u32 named_size, u32 string_length, u32 unpacked)
{
  std::string text(unpacked, 'v');
  const State::StateHeaderVersion version{0xBAADBABE + 100, string_length};
  std::memcpy(text.data(), &version, sizeof(version));
  std::string packed(unpacked + unpacked / 16 + 67, '\0');
  std::vector<u8> work(LZO1X_1_MEM_COMPRESS);
  lzo_uint size = 0;
  EXPECT_EQ(lzo1x_1_compress(reinterpret_cast<const u8*>(text.data()), text.size(),
                             reinterpret_cast<u8*>(packed.data()), &size, work.data()),
            LZO_E_OK);
  State::StateHeaderLegacy legacy{};
  legacy.lzo_size = named_size;
  std::string bytes(reinterpret_cast<const char*>(&legacy), sizeof(legacy));
  const u32 length = static_cast<u32>(size);
  bytes.append(reinterpret_cast<const char*>(&length), sizeof(length));
  bytes.append(packed, 0, size);
  return bytes;
}
}  // namespace

// A stop ends netplay first and the game a moment later. A game that made a save in between asked for
// the time and ended the host's whole program.
TEST_F(OrcaJoinState, GameCanAskForTheTimeWhileItStops)
{
  using ExpansionInterface::CEXIIPL;
  const Online online;
  Core::UpdateWantDeterminism(m_system, true);
  ASSERT_TRUE(Core::WantsDeterminism());
  const u32 before = CEXIIPL::GetEmulatedTime(m_system, CEXIIPL::UNIX_EPOCH);
  EXPECT_GE(before, 1'700'000'000u);
  NetPlay::NetPlay_Disable();
  EXPECT_EQ(CEXIIPL::GetEmulatedTime(m_system, CEXIIPL::UNIX_EPOCH), before);
  Core::UpdateWantDeterminism(m_system, true);
  EXPECT_FALSE(Core::WantsDeterminism());
}

// The whole way of a join: the host's file, packed, sent, unpacked, checked and loaded.
TEST_F(OrcaJoinState, NormalJoinStillWorks)
{
  auto& memory = m_system.GetMemory();
  memory.GetRAM()[123] = 42;
  for (const bool compress : {false, true})
  {
    SCOPED_TRACE(compress ? "packed file" : "plain file");
    const std::string host = Save(compress);
    sf::Packet packet;
    ASSERT_TRUE(Orca::Netplay::PackJoinState(Path(compress ? "lz4.sav" : "raw.sav"), packet));
    const std::string path = Path("orca-join.sav");
    ASSERT_TRUE(Orca::Netplay::UnpackJoinState(packet, path));
    std::string friends;
    ASSERT_TRUE(File::ReadFileToString(path, friends));
    EXPECT_TRUE(friends == host);
    EXPECT_TRUE(State::CheckReceivedHeaders(path));
    Common::UniqueBuffer<u8> data;
    State::LoadFileStateData(path, data, true);
    ASSERT_FALSE(data.empty());
    memory.GetRAM()[123] = 9;
    EXPECT_TRUE(State::LoadFromBufferForRollback(m_system, {data.data(), data.size()}));
    EXPECT_EQ(memory.GetRAM()[123], 42);
  }
  EXPECT_FALSE(Orca::Netplay::JoinStateRefused());
}

TEST_F(OrcaJoinState, WrongSizesInTheHeadersAreRefused)
{
  const std::string good = Save(false);
  ASSERT_TRUE(Headers(good));
  AllowAlerts();
  const size_t length_at = VERSION_AT + offsetof(State::StateHeaderVersion, version_string_length);
  const size_t extended = ExtendedAt(good);
  const size_t size_at = extended + offsetof(State::StateExtendedBaseHeader, uncompressed_size);
  const size_t headers = extended + sizeof(State::StateExtendedBaseHeader);

  const auto refused = [&](const std::string& bytes, const std::string& why) {
    SCOPED_TRACE(why);
    EXPECT_FALSE(Headers(bytes));
    EXPECT_TRUE(Load(bytes, true).empty());
  };
  // The same state with a longer version string.
  const auto grown = [&](u32 length) {
    std::string bytes =
        good.substr(0, STRING_AT) + std::string(length, 'v') + good.substr(extended);
    return With(std::move(bytes), length_at, length);
  };
  EXPECT_TRUE(Headers(grown(1024)));
  EXPECT_FALSE(Load(grown(1024), false).empty());
  refused(grown(1025), "a version string of 1025 that is there");
  EXPECT_TRUE(Load(grown(1025), false).empty()) << "a player's own file";
  for (const u32 length : {1025u, 0x7fffffffu, 0xffffffffu})
  {
    refused(With(good, length_at, length), "version string of " + std::to_string(length));
    EXPECT_TRUE(Load(With(good, length_at, length), false).empty()) << "a player's own file";
  }
  for (const u64 size : {MAX_RECEIVED + 1, u64{1} << 32, ~u64{0}})
    refused(With(good, size_at, size), "data of " + std::to_string(size));
  EXPECT_TRUE(Headers(With(good, size_at, MAX_RECEIVED)));
  EXPECT_TRUE(Load(With(good, size_at, u64{1} << 32), false).empty()) << "a player's own file";
  // A larger state of the player's own stays allowed.
  EXPECT_FALSE(Load(With(good, size_at, MAX_RECEIVED + 1), false).empty());
  refused(With(good, extended, u16{2}), "another header version");
  for (const size_t length : {size_t{0}, VERSION_AT - 1, VERSION_AT, STRING_AT - 1, STRING_AT,
                              extended - 1, extended, headers - 1})
  {
    refused(good.substr(0, length), "ends after " + std::to_string(length));
  }
}

TEST_F(OrcaJoinState, WrongSizesOfABlockAreRefused)
{
  const std::string good = Save(true);
  ASSERT_FALSE(Load(good, true).empty());
  AllowAlerts();
  const size_t extended = ExtendedAt(good);
  const size_t block = extended + sizeof(State::StateExtendedBaseHeader);
  s32 length = 0;
  std::memcpy(&length, good.data() + block, sizeof(length));
  ASSERT_EQ(good.size(), block + sizeof(length) + length);
  const size_t size_at = extended + offsetof(State::StateExtendedBaseHeader, uncompressed_size);
  for (const bool received : {true, false})
  {
    SCOPED_TRACE(received ? "received" : "a player's own file");
    for (const s32 wrong : {-1, 0, length - 1})
      EXPECT_TRUE(Load(With(good, block, wrong), received).empty()) << "block of " << wrong;
    // Refused before memory is reserved for the block.
    for (const s32 wrong : {length + 1, std::numeric_limits<s32>::max()})
    {
      EXPECT_TRUE(Load(With(good, block, wrong), received).empty()) << "block of " << wrong;
      EXPECT_TRUE(Said("State data length corrupted")) << s_alert;
    }
    EXPECT_TRUE(Load(good.substr(0, good.size() - 1), received).empty());
    EXPECT_TRUE(Said("State data length corrupted")) << s_alert;
    EXPECT_TRUE(Load(With(good, size_at, u64{1}), received).empty());
    EXPECT_TRUE(Said("State data length corrupted")) << s_alert;
    EXPECT_TRUE(Load(With(good, size_at, u64{0}), received).empty());
    EXPECT_TRUE(Said("State has no data")) << s_alert;
  }
}

TEST_F(OrcaJoinState, OldFormatIsRefusedBeforeAnythingElseIsRead)
{
  // The normal file but for the one number that names the old format.
  const size_t at = offsetof(State::StateHeaderLegacy, lzo_size);
  const std::string good = Save(false);
  AllowAlerts();
  for (const u32 size : {1u, 4096u, 0xffffffffu})
  {
    EXPECT_FALSE(Headers(With(good, at, size))) << size;
    EXPECT_EQ(s_alert, "");
    EXPECT_TRUE(Load(With(good, at, size), true).empty()) << size;
    EXPECT_EQ(s_alert, "");
  }
  EXPECT_FALSE(Headers(OldState(4096, 5, 4096)));
  EXPECT_EQ(s_alert, "");
}

// A player's own file of that format never loads. It only has to be read without harm.
TEST_F(OrcaJoinState, OwnOldFileWithWrongSizesIsOnlyRefused)
{
  const std::string good = OldState(4096, 5, 4096);
  AllowAlerts();
  const size_t block = sizeof(State::StateHeaderLegacy);
  // Its sizes are right, so only its age is wrong. That isn't an alert.
  EXPECT_TRUE(Load(good, false).empty());
  EXPECT_EQ(s_alert, "");
  EXPECT_TRUE(Load(OldState(0xffffffff, 5, 4096), false).empty());
  EXPECT_EQ(s_alert, "");
  // Less room than the block needs.
  for (const u32 named : {1u, 7u, 8u, 64u, 4095u})
  {
    EXPECT_TRUE(Load(OldState(named, 5, 4096), false).empty()) << named;
    EXPECT_TRUE(Said("decompression failed")) << s_alert;
  }
  // A longer string than the block has.
  for (const u32 length : {4089u, 0xffffffffu})
  {
    EXPECT_TRUE(Load(OldState(4096, length, 4096), false).empty()) << length;
    EXPECT_TRUE(Said("failed to parse decompressed version string")) << s_alert;
  }
  // A block longer than the file or than any block there was.
  for (const u32 length : {0u, 1u, 139267u, 0xffffffffu})
    EXPECT_TRUE(Load(With(good, block, length), false).empty()) << length;
  const std::string much(300000, '\0');
  EXPECT_TRUE(Load(With(good + much, block, 200000u), false).empty());
  EXPECT_EQ(s_alert, "");
}

// What a friend's Orca does with the host's file, with each card and on a Wii.
TEST_F(OrcaJoinState, NormalJoinWorksOnlineWithEachCardAndOnAWii)
{
  struct Case
  {
    const char* name;
    EXIDeviceType card;
    bool wii;
  };
  for (const auto& [name, card, wii] :
       {Case{"no card", EXIDeviceType::None, false},
        Case{"card folder", EXIDeviceType::MemoryCardFolder, false},
        Case{"card file", EXIDeviceType::MemoryCard, false},
        Case{"Wii", EXIDeviceType::None, true},
        Case{"Wii with a card folder", EXIDeviceType::MemoryCardFolder, true}})
  {
    SCOPED_TRACE(name);
    ASSERT_NO_FATAL_FAILURE(Boot(card, wii));
    m_system.GetMemory().GetRAM()[123] = 42;
    Save(false);
    sf::Packet packet;
    ASSERT_TRUE(Orca::Netplay::PackJoinState(Path("raw.sav"), packet));

    ASSERT_NO_FATAL_FAILURE(Boot(card, wii));
    const Online online;
    ASSERT_TRUE(Orca::Netplay::UnpackJoinState(packet, Path("orca-join.sav")));
    ASSERT_TRUE(State::CheckReceivedHeaders(Path("orca-join.sav")));
    Common::UniqueBuffer<u8> data;
    State::LoadFileStateData(Path("orca-join.sav"), data, true);
    ASSERT_FALSE(data.empty());
    EXPECT_TRUE(State::LoadFromBufferForRollback(m_system, {data.data(), data.size()}));
    EXPECT_EQ(m_system.GetMemory().GetRAM()[123], 42);
    // A card folder goes out for a second, unless host and friend started in the same one.
    const EXIDeviceType now = GetCard()->m_device_type;
    EXPECT_TRUE(now == card ||
                (card == EXIDeviceType::MemoryCardFolder && now == EXIDeviceType::None));
  }
}

// For a second after each join the card is out. The next friend may join then.
TEST_F(OrcaJoinState, JoinWhileTheCardIsOutStillWorks)
{
  Parts host(m_system);
  ASSERT_EQ(Number(host.Card()), static_cast<int>(EXIDeviceType::None));
  ASSERT_NO_FATAL_FAILURE(Boot(EXIDeviceType::MemoryCardFolder));
  const Online online;
  EXPECT_TRUE(host.Load(m_system));
}

TEST_F(OrcaJoinState, JoinWithAnotherKindOfControllerStillWorks)
{
  using namespace SerialInterface;
  for (const SIDevices pad : {SIDEVICE_WIIU_ADAPTER, SIDEVICE_GC_TARUKONGA, SIDEVICE_DANCEMAT,
                              SIDEVICE_GC_STEERING, SIDEVICE_NONE})
  {
    SCOPED_TRACE(static_cast<int>(pad));
    ASSERT_NO_FATAL_FAILURE(Boot(EXIDeviceType::None, false, pad));
    Parts host(m_system);
    ASSERT_EQ(static_cast<u32>(Number(host.Pad())), static_cast<u32>(pad));
    ASSERT_NO_FATAL_FAILURE(Boot());
    const Online online;
    EXPECT_TRUE(host.Load(m_system));
  }
}

TEST_F(OrcaJoinState, CardInAStateIsRefusedAndTheSavesStay)
{
  std::map<std::string, std::string> saves;
  ASSERT_NO_FATAL_FAILURE(MakeSaves(saves));

  for (const auto card : {EXIDeviceType::MemoryCardFolder, EXIDeviceType::MemoryCard})
  {
    SCOPED_TRACE(static_cast<int>(card));
    ASSERT_NO_FATAL_FAILURE(Boot(card));
    Parts host(m_system);
    u8* const type = host.Card();
    ASSERT_NE(type, nullptr);
    ASSERT_EQ(Number(type), static_cast<int>(card));
    ASSERT_EQ(type[sizeof(s32)], 0);  // "The card's contents follow."
    const Online online;
    {
      AllowAlerts();
      type[sizeof(s32)] = 1;
      EXPECT_FALSE(host.Load(m_system));
      type[sizeof(s32)] = 0;
      // Another device than this session has. Neither is a card.
      for (const auto other : {EXIDeviceType::MaskROM, EXIDeviceType::Dummy})
      {
        Set(type, static_cast<int>(other));
        EXPECT_FALSE(host.Load(m_system));
        EXPECT_EQ(GetCard()->m_device_type, card);
      }
      // The other kind of card.
      Set(type, static_cast<int>(card == EXIDeviceType::MemoryCard ?
                                     EXIDeviceType::MemoryCardFolder :
                                     EXIDeviceType::MemoryCard));
      EXPECT_FALSE(host.Load(m_system));
      EXPECT_EQ(GetCard()->m_device_type, card);
      // Each was refused at once. An alert would mean that more was read.
      EXPECT_EQ(s_alert, "");
    }
    Set(type, static_cast<int>(card));
    EXPECT_TRUE(host.Load(m_system));
    Stop();
    EXPECT_TRUE(Files(m_dir + "/GC") == saves);
  }
}

// A state with an empty slot can have a card ordered for later, as after each join. Only the card
// of this session may come, with what is in its own files.
TEST_F(OrcaJoinState, OnlyTheOwnCardComesBackAfterAJoin)
{
  std::map<std::string, std::string> saves;
  ASSERT_NO_FATAL_FAILURE(MakeSaves(saves));
  for (const auto card : {EXIDeviceType::MemoryCardFolder, EXIDeviceType::MemoryCard})
  {
    for (const auto ordered :
         {EXIDeviceType::MemoryCardFolder, EXIDeviceType::MemoryCard, EXIDeviceType::MaskROM})
    {
      SCOPED_TRACE(testing::Message() << "card " << static_cast<int>(card) << ", ordered "
                                      << static_cast<int>(ordered));
      ASSERT_NO_FATAL_FAILURE(Boot());
      m_system.GetCoreTiming().ClearPendingEvents();
      m_system.GetExpansionInterface().ChangeDevice(ExpansionInterface::Slot::A, ordered,
                                                    CoreTiming::FromThread::CPU);
      Parts host(m_system);

      ASSERT_NO_FATAL_FAILURE(Boot(card));
      const Online online;
      ASSERT_TRUE(host.Load(m_system));
      EXPECT_EQ(GetCard()->m_device_type, EXIDeviceType::None);
      EXPECT_TRUE(Files(m_dir + "/GC") == saves);
      // A little over a second later.
      m_system.GetPPCState().downcount =
          -static_cast<int>(m_system.GetSystemTimers().GetTicksPerSecond() + 100000);
      m_system.GetCoreTiming().Advance();
      EXPECT_EQ(GetCard()->m_device_type, ordered == card ? card : EXIDeviceType::None);
      Stop();
      EXPECT_TRUE(Files(m_dir + "/GC") == saves);
    }
  }
}

// The settings as NetPlayServer::SetupNetSettings and StartGame fill them.
TEST_F(OrcaJoinState, WhatAHostSendsAtTheStartIsAllowed)
{
  Config::SetCurrent(Config::MAIN_SLOT_A, Config::MAIN_SLOT_A.GetDefaultValue());
  Config::SetCurrent(Config::MAIN_SLOT_B, Config::MAIN_SLOT_B.GetDefaultValue());
  for (const auto region : {DiscIO::Region::NTSC_J, DiscIO::Region::NTSC_U, DiscIO::Region::PAL,
                            DiscIO::Region::NTSC_K, DiscIO::Region::DEV, DiscIO::Region::Unknown})
  {
    for (const auto card : {Config::Get(Config::MAIN_SLOT_A), EXIDeviceType::MemoryCard,
                            EXIDeviceType::Dummy, EXIDeviceType::None})
    {
      NetPlay::NetSettings settings;
      for (const auto slot : ExpansionInterface::SLOTS)
        settings.exi_device[slot] = Config::Get(Config::GetInfoForEXIDevice(slot));
      settings.exi_device[ExpansionInterface::Slot::A] = card;
      settings.exi_device[ExpansionInterface::Slot::SP1] = EXIDeviceType::None;
      settings.save_data_region = Config::GetDirectoryForRegion(Config::ToGameCubeRegion(region));
      const auto before = settings;
      EXPECT_TRUE(Orca::Netplay::CheckHostSettings(settings));
      EXPECT_EQ(settings.save_data_region, before.save_data_region);
      for (const auto slot : ExpansionInterface::SLOTS)
        EXPECT_EQ(settings.exi_device[slot], before.exi_device[slot]);
    }
  }
}

TEST_F(OrcaJoinState, OtherStartSettingsAreRefused)
{
  const auto good = [] {
    NetPlay::NetSettings settings;
    for (const auto slot : ExpansionInterface::SLOTS)
      settings.exi_device[slot] = EXIDeviceType::None;
    settings.save_data_region = "USA";
    return settings;
  };
  auto settings = good();
  ASSERT_TRUE(Orca::Netplay::CheckHostSettings(settings));
  for (const auto slot : ExpansionInterface::SLOTS)
  {
    for (const auto device :
         {EXIDeviceType::Ethernet, EXIDeviceType::EthernetXLink, EXIDeviceType::EthernetTapServer,
          EXIDeviceType::EthernetBuiltIn, EXIDeviceType::EthernetIPC, EXIDeviceType::ModemTapServer,
          EXIDeviceType::Gecko, EXIDeviceType::Baseboard, EXIDeviceType::MaskROM,
          EXIDeviceType::AD16, static_cast<EXIDeviceType>(15), static_cast<EXIDeviceType>(-1)})
    {
      settings = good();
      settings.exi_device[slot] = device;
      EXPECT_FALSE(Orca::Netplay::CheckHostSettings(settings)) << static_cast<int>(device);
      EXPECT_EQ(settings.exi_device[slot], EXIDeviceType::None);
    }
  }
  for (const char* region : {"", "usa", "USA ", "Other"})
  {
    settings = good();
    settings.save_data_region = region;
    EXPECT_FALSE(Orca::Netplay::CheckHostSettings(settings)) << region;
    EXPECT_EQ(settings.save_data_region, "USA");
  }
}

TEST_F(OrcaJoinState, OtherDeviceInAControllerPortIsRefused)
{
  Parts host(m_system);
  u8* const type = host.Pad();
  ASSERT_NE(type, nullptr);
  ASSERT_EQ(static_cast<u32>(Number(type)), u32(SerialInterface::SIDEVICE_GC_CONTROLLER));
  const Online online;
  AllowAlerts();
  for (const auto other :
       {SerialInterface::SIDEVICE_GC_KEYBOARD, SerialInterface::SIDEVICE_AM_BASEBOARD})
  {
    Set(type, static_cast<int>(other));
    EXPECT_FALSE(host.Load(m_system));
    EXPECT_EQ(s_alert, "");
    EXPECT_EQ(m_system.GetSerialInterface().GetDeviceType(0),
              SerialInterface::SIDEVICE_GC_CONTROLLER);
  }
}
