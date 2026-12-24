# Using an existing online character screen

This example uses Brawl Online's PPOM mailbox. Its existing game code already
opens character select, records LOCAL and writes SESSION. Keep those entry
points and the game's own search policy. The kit supplies the connected match,
the validated lobby and one rollback driver.

After `omc_kit_attach(core)`, select the profile and enable the kit's lock gate.

```cmake
target_compile_definitions(core PRIVATE OMC_KIT_BRAWL_ONLINE=1 OMC_KIT_GAME_SESSION=1)
```

In Core.cpp include `profiles/BrawlOnlineBoot.h`. Keep the guard on the
EmuThread stack before BootUp, with video and hardware still alive at scope exit.

```cpp
const auto omc_guard = OmcKit::BootBrawlOnline(
    !NetPlay::IsNetPlayRunning() && !AchievementManager::GetInstance().IsHardcoreModeActive(),
    "BO 0.2.58");
```

Keep the kit's HLE slots, pad interception and pacing check. In PatchFixedFunctions
include the boot header at file scope and put `OmcKit::PatchOnExit omc_hooks{system};`
first. In SI.cpp include `OmcKitSeat.h` and call `OmcKit::SeatPortsIfAttached();`
at the start of UpdateDevices.

Include `profiles/BrawlOnlineSession.h` in the client and bridge. In the client's
handoff, hold its normal locks and check that the requested search is still eligible.
Immediately before retiring the old search, use

```cpp
if (!OmcKit::GameSession::Claim())
  return 0;
```

Treat `OmcKit::GameSession::Owned()` as an existing connection when starting
a search and as a reason to run Cleanup when stopping. Call
`OmcKit::GameSession::Release();` under the cleanup gate and at shutdown.
Leave GetLocalLock unchanged. The profile checks Active before reading it.

```cpp
// GetMatchState, under the client lock, before the native matchmaking branch
if (OmcKit::PPOM::MatchState(ms))
  return ms;

// SyncSession, in place of its one ordinary lobby read
const auto lobby = OmcKit::PPOM::Lobby();
```

For shared Unranked, a client that can distinguish a lost matchmaking server
from a refusal can instead call
`OmcKit::PPOM::MatchState(ms, server_lost, generation)`. Pass the current
nonzero generation only while cross-play is enabled, the kit is attached,
and the game's wait is live. Otherwise pass zero. Set `server_lost` only
for a connection failure before reaching the server or a lost server while
queued. Never set it for a ticket refusal, ban, cancel or failed peer link.

If the server is lost, the reader keeps reporting Matchmaking while the same
shared search is pending, including waits for a busy site. If a DNS failure
arrives before the first UI tick, the reader allows up to 250 ms for that tick.
A terminal refusal or loss of both services lets the original error through.
The game's generation check and take must also accept that same server loss.
The reader never claims a match or calls the game back under its lock.

Other unclaimed reads fall back to the native client. After HELLO the
screen sees both players. Load publishes the validated setup for SESSION.
Both orderly and dropped ends close the screen. Only drops set the HUD flag.

In MainWindow include `profiles/BrawlOnlineNotices.h`. Keep the usual Find
poller. In the game's UI timer, before considering a new search, use

```cpp
if (OmcKit::GameSession::Service())
  return;
```

While following the same search, before deciding whether it has finished, use

```cpp
if (OmcKit::GameSession::Dispatch(OmcKit::State(), OmcKit::PPOM::ShowNotice))
  return;
```

The example routes a lost proposal to the red five-second overlay and a
pre-handoff link end to chat. Cancellation and failure leave the game's search
alone. Another game can pass its own function taking `OmcKitFind::Result` and
`const std::string&`. This adapter neither chooses a queue nor resolves concurrent
invites.
