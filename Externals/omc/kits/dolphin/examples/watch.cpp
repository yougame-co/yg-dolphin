// Saved matches in a fork that already calls Attach/Install, PatchHooks, Pad and Detach.
// SPDX-License-Identifier: MIT OR Apache-2.0
#include "OmcKit.h"

namespace ReplayExample
{
// Start-up, before Qt/Dolphin consumes its arguments. On Error show WatchStatus().reason
// and stop. On Watch boot the linked game with the same user directory and gameplay files.
OmcKit::Launch Parse(int& argc, char** argv)
{
  return OmcKit::PrepareWatch(argc, argv);
}

// The game's Replays menu, with the core stopped. Keep these paths behind the rows.
// Pass the same absolute directory as Options::data_dir (the parent of Replays).
auto Rows(const std::filesystem::path& data)
{
  return OmcKit::ListReplays(data);
}

OmcKit::Launch Select(const std::filesystem::path& row)
{
  return OmcKit::PlayReplay(row);  // handle exactly like Parse
}

// Pass this boot's launch choice, even if an earlier replay boot was abandoned.
// Skip online services, auto-recording and competing pad hooks on Watch.
bool Boot(OmcKit::Launch launch, const OmcKit::Options& options, const OmcKit::StateRing& ring)
{
  if (launch == OmcKit::Launch::Watch)
    return OmcKit::Attach(options);
  return launch == OmcKit::Launch::Normal && OmcKit::Install(options, ring);
}

// On a frontend timer, once per boot. The callback shows the result and requests
// normal emulation shutdown. The existing teardown calls Detach after the CPU stops.
void Tick(void (*finish)(const OmcKit::WatchProgress&))
{
  if (auto status = OmcKit::WatchStatus(); status.Done())
    finish(status);
}
}  // namespace ReplayExample
