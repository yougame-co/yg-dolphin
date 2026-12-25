// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>

#include <SFML/Network/TcpListener.hpp>
#include <SFML/Network/TcpSocket.hpp>
#include <gtest/gtest.h>

#include "Common/CommonTypes.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Core/Config/MainSettings.h"
#include "Core/ConfigManager.h"
#include "Core/HW/Memmap.h"
#include "Core/IOS/IOS.h"
#include "Core/IOS/Network/KD/NWC24Config.h"
#include "Core/IOS/Network/KD/NetKDRequest.h"
#include "Core/System.h"
#include "Core/WiiRoot.h"
#include "UICommon/UICommon.h"

namespace
{
using namespace IOS::HLE;

constexpr u32 CHECK_MAIL = 0x0A, SEND_MAIL = 0x0B, DOWNLOAD = 0x0E, REGISTER = 0x10;
constexpr u32 IN = 0x2000, OUT = 0x2100, UNTOUCHED = 0xabababab;

class MemoryConfig final : public Config::ConfigLayerLoader
{
public:
  MemoryConfig() : ConfigLayerLoader(Config::LayerType::Base) {}
  void Load(Config::Layer*) override {}
  void Save(Config::Layer*) override {}
};

std::map<std::string, std::string> Files(const File::FSTEntry& folder)
{
  std::map<std::string, std::string> result;
  for (const auto& entry : folder.children)
  {
    if (entry.isDirectory)
      result.merge(Files(entry));
    else
      File::ReadFileToString(entry.physicalName, result[entry.physicalName]);
  }
  return result;
}

// A Wii with something to download and a number to register. Every address is a port of this test.
class OrcaWiiMessages : public testing::Test
{
protected:
  void SetUp() override
  {
    m_old_user = File::GetUserPath(D_USER_IDX);
    m_root = File::CreateTempDir();
    ASSERT_FALSE(m_root.empty());
    UICommon::SetUserDirectory(m_root);
    Config::Init();
    Config::AddLayer(std::make_unique<MemoryConfig>());
    SConfig::Init();
    m_system.Initialize();
    m_old_wii = m_system.IsWii();
    m_system.SetIsWii(true);
    m_system.GetMemory().Init();
    ASSERT_FALSE(Core::WiiRootIsInitialized());
    Core::InitializeWiiRoot(false);
    m_wii = File::GetUserPath(D_WIIROOT_IDX);
    ASSERT_EQ(m_server.listen(sf::Socket::AnyPort, sf::IpAddress::LocalHost),
              sf::Socket::Status::Done);
    m_server.setBlocking(false);
    PutDownload();
  }

  void TearDown() override
  {
    // First the server, so that a request which should never have been sent ends at once.
    m_server.close();
    m_device.reset();
    m_ios.reset();
    Core::ShutdownWiiRoot();
    m_system.GetMemory().Shutdown();
    m_system.SetIsWii(m_old_wii);
    SConfig::Shutdown();
    Config::Shutdown();
    File::SetUserPath(D_USER_IDX, m_old_user);
    File::DeleteDirRecursively(m_root);
  }

  void Put(const std::string& path, const std::string& data)
  {
    ASSERT_TRUE(File::CreateFullPath(m_wii + path));
    ASSERT_TRUE(File::WriteStringToFile(m_wii + path, data));
  }

  std::string Address() const
  {
    return "http://127.0.0.1:" + std::to_string(m_server.getLocalPort()) + "/";
  }

  // One entry in the console's download list, due since 1970.
  void PutDownload()
  {
    std::string list(128 + 120 * 16 + 120 * 512, '\0');
    list.replace(0, 8, std::string("WcDl\0\0\0\1", 8));
    const std::string title = "RMCE";
    list.replace(128, 4, title);
    const size_t entry = 128 + 120 * 16;
    list[entry + 2] = 3;  // A file for a title.
    list.replace(entry + 8, 4, title);
    list.replace(entry + 12, 4, title);
    list.replace(entry + 180, Address().size(), Address());
    list.replace(entry + 416, 4, "news");
    Put("shared2/wc24/nwc24dl.bin", list);
  }

  // A console with a number of its own, which is made but not registered yet.
  void PutOwnNumber()
  {
    std::string keys(1024, '\0');
    keys.replace(292, 4, "\1\2\3\4");
    Put("keys.bin", keys);
    const std::string path = "shared2/wc24/nwc24msg.cfg";
    {
      IOS::HLE::Kernel kernel;
      NWC24::NWC24Config fresh{kernel.GetFS()};
    }
    std::string config;
    ASSERT_TRUE(File::ReadFileToString(m_wii + path, config));
    for (size_t at = 0; (at = config.find("http", at)) != std::string::npos; at += 128)
      config.replace(at, 128, Address() + std::string(128 - Address().size(), '\0'));
    Put(path, config);
    IOS::HLE::Kernel kernel;
    NWC24::NWC24Config own{kernel.GetFS()};
    own.SetCreationStage(NWC24::NWC24CreationStage::Generated);
    own.SetChecksum(own.CalculateNwc24ConfigChecksum());
    own.WriteConfig();
  }

  void Start()
  {
    // Mario Kart Wii's IOS
    m_ios = std::make_unique<EmulationKernel>(m_system, 0x0000000100000024);
    m_device =
        std::static_pointer_cast<NetKDRequestDevice>(m_ios->GetDeviceByName("/dev/net/kd/request"));
    ASSERT_TRUE(m_device);
  }

  IOCtlRequest Request(u32 what)
  {
    auto& memory = m_system.GetMemory();
    for (u32 i = 0; i < 32; i += 4)
      memory.Write_U32(0, IN + i);
    memory.Write_U32(UNTOUCHED, OUT);
    IOCtlRequest request(m_system, 0x1000);
    request.request = what;
    request.buffer_in = IN;
    request.buffer_in_size = 32;
    request.buffer_out = OUT;
    request.buffer_out_size = 32;
    return request;
  }

  std::optional<IPCReply> Ask(u32 what) { return m_device->IOCtl(Request(what)); }

  bool ServerWasContacted()
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    sf::TcpSocket socket;
    return m_server.accept(socket) != sf::Socket::Status::NotReady;
  }

  void ExpectNoNetwork(u32 what)
  {
    const auto reply = Ask(what);
    ASSERT_TRUE(reply) << "still at work: " << what;
    EXPECT_EQ(reply->return_value, IPC_SUCCESS);
    EXPECT_EQ(static_cast<s32>(m_system.GetMemory().Read_U32(OUT)), NWC24::WC24_ERR_NETWORK);
  }

  Core::System& m_system = Core::System::GetInstance();
  std::unique_ptr<EmulationKernel> m_ios;
  std::shared_ptr<NetKDRequestDevice> m_device;
  sf::TcpListener m_server;
  std::string m_root, m_wii, m_old_user;
  bool m_old_wii = false;
};
}  // namespace

TEST_F(OrcaWiiMessages, SchedulerNeverStarts)
{
  Start();
  EXPECT_FALSE(m_device->SchedulerRuns());
  m_device.reset();
  m_ios.reset();
  // The one setting players have for this service changes nothing.
  Config::SetCurrent(Config::MAIN_WII_WIILINK_ENABLE, true);
  Start();
  EXPECT_FALSE(m_device->SchedulerRuns());
}

TEST_F(OrcaWiiMessages, DownloadIsRefusedAtOnce)
{
  Config::SetCurrent(Config::MAIN_WII_WIILINK_ENABLE, true);
  Start();
  ExpectNoNetwork(DOWNLOAD);
  EXPECT_FALSE(ServerWasContacted());
}

TEST_F(OrcaWiiMessages, MailIsRefusedAtOnce)
{
  PutOwnNumber();
  Start();
  ExpectNoNetwork(CHECK_MAIL);
  ExpectNoNetwork(SEND_MAIL);
  EXPECT_FALSE(ServerWasContacted());
}

TEST_F(OrcaWiiMessages, OwnNumberIsNotRegisteredOnAServer)
{
  PutOwnNumber();
  Start();
  ExpectNoNetwork(REGISTER);
  EXPECT_FALSE(ServerWasContacted());
}

TEST_F(OrcaWiiMessages, NumberMadeAfterTheFirstCheckIsNotRegisteredEither)
{
  Put("title/00000001/00000002/data/setting.txt", std::string(256, '\0'));
  PutOwnNumber();
  Start();
  // The worker's part alone, as if the number was made while the request was waiting.
  const auto reply = m_device->HandleRequestRegisterUserId(Request(REGISTER));
  EXPECT_EQ(reply.return_value, IPC_SUCCESS);
  EXPECT_EQ(static_cast<s32>(m_system.GetMemory().Read_U32(OUT)), NWC24::WC24_ERR_NETWORK);
  EXPECT_FALSE(ServerWasContacted());
}

TEST_F(OrcaWiiMessages, SharedNumberIsStillRegisteredWithoutAServer)
{
  Start();
  EXPECT_FALSE(Ask(REGISTER));
  auto& memory = m_system.GetMemory();
  for (int i = 0; i < 200 && memory.Read_U32(OUT) == UNTOUCHED; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  EXPECT_EQ(static_cast<s32>(memory.Read_U32(OUT)), NWC24::WC24_OK);
  EXPECT_FALSE(ServerWasContacted());
}

TEST_F(OrcaWiiMessages, SavesAndMiisStayAsTheyAre)
{
  Put("title/00010004/524d4345/data/rksys.dat", "a save");
  Put("title/00010004/524d4345/data/wc24dl.vff", "a mailbox of the game");
  Put("shared2/menu/FaceLib/RFL_DB.dat", "miis");
  PutOwnNumber();
  Start();
  const auto before = Files(File::ScanDirectoryTree(m_wii, true));
  ASSERT_GE(before.size(), 5u);
  for (const u32 what : {DOWNLOAD, CHECK_MAIL, SEND_MAIL, REGISTER})
    ExpectNoNetwork(what);
  m_device.reset();
  m_ios.reset();
  EXPECT_EQ(Files(File::ScanDirectoryTree(m_wii, true)), before);
}
