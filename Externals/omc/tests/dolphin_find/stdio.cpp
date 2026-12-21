// The real kit and stdio client, with a booted Dolphin driver stand-in.
// SPDX-License-Identifier: MIT OR Apache-2.0
#include "OmcKit.h"
#include "OmcKitFind.h"
#include <yougame_online.h>

#include <chrono>
#include <string_view>
#include <thread>

namespace OmcKit
{
bool Watching() { return false; }
bool Attached() { return false; }
void Detach() {}
void Leave() {}
Launch PlayReplay(const std::filesystem::path&) { return Launch::Error; }
Admission QueueAdmission() { return {"toy@0", std::string(64, 'a'), "toy-1"}; }
bool HasDriver() { return true; }
bool InMatch() { return false; }
DriverState State() { return DriverState::Idle; }
std::string StatusLine() { return {}; }
std::string Build() { return "toy"; }
std::string DataDir() { return {}; }
bool JoinCode(const std::string&, std::string*) { return false; }
bool Matched(const void*, size_t, const omc_link*, const Admission*, const std::string&) { return false; }
}  // namespace OmcKit

int main(int argc, char** argv)
{
  using namespace std::chrono_literals;
  static std::string commands;
  OmcKitFind::SetEmbedLine([](const char* line, size_t n) { commands.append(line, n) += '\n'; });
  const bool offline = argc == 2 && std::string_view(argv[1]) == "offline";
  bool started = false;
  auto sent = std::chrono::steady_clock::now();
  const auto until = std::chrono::steady_clock::now() + 36s;
  while (std::chrono::steady_clock::now() < until)
  {
    OmcKitFind::Poll();
    if (!started && yg_ready())
    {
      if (yg_transport_kind() != YG_TRANSPORT_STDIO || !OmcKitFind::Find())
        return 1;
      started = true;
      sent = std::chrono::steady_clock::now();
    }
    if (offline && started && std::chrono::steady_clock::now() - sent >= 1s)
      break;
    if (yg_quit_requested())
      break;
    std::this_thread::sleep_for(10ms);
  }
  const auto* expected = offline ? "embed rect 1 2 375 240\n" :
                                   "embed rect 1 2 375 240\nembed hide\nembed show\nembed quit\n";
  const bool ok = started && commands == expected;
  OmcKitFind::Cancel();
  yg_shutdown();
  return ok ? 0 : 1;
}
