# The OMC Dolphin kit

Start with delay-based play by long code. Rollback can use Dolphin's own savestates
or an existing ring. Find a match also needs the YouGame online library and a listing.
The kit owns the driver, network thread, frame loop and game hooks for the module
in `profiles/` (Brawl P+ today).

As of 12-08, integrating the kit into upstream Dolphin using this page took 14 lines for the
core path and 4 for the menu. Every file compiled. Linking and play remain untested on upstream
Dolphin. In Orca, two AGENT TEST copies using delay-based play joined by code and
played to the results screen, records EQUAL (53 checkpoints, libomc e8c8793). Orca's rollback port
(yougame-co/orca `claude/omc-orca-on-kit`, `Rollback/OmcPort.cpp`) is written and not yet played. The
older Dolphin API (before 2023) compiles in principle and is untested.

## The fork's lines

All of it. Paths are the fork's; `Externals/omc` is a copy (or submodule) of libomc.

**1. CMake** (Source/Core/Core/CMakeLists.txt, after the `core` target):

```cmake
add_subdirectory(${CMAKE_SOURCE_DIR}/Externals/omc ${CMAKE_BINARY_DIR}/omc)
include(${CMAKE_SOURCE_DIR}/Externals/omc/kits/dolphin/OmcKit.cmake)
omc_kit_attach(core)
```

**2. HLE table** (Source/Core/Core/HLE/HLE.cpp): include the kit and add its slots at the end of
`os_patches` (the table's size grows by the kit's slots; give the entry that was last a trailing comma),
and install the game's hooks as the last line of `PatchFixedFunctions`, after every patch of the fork's
own:

```cpp
#include "OmcKit.h"
// os_patches grows by the kit's slots (N = the table's own size: 23 upstream, 24 in Orca):
constexpr std::array<Hook, N + OMC_KIT_START_SLOTS + OMC_KIT_REPLACE_SLOTS> os_patches{{
// ... last line inside os_patches:
    OMC_KIT_HLE_TABLE,
// ... last line of PatchFixedFunctions(Core::System& system), after the fork's own Patch calls:
  if (OmcKit::Attached())
    OmcKit::PatchHooks(system);
```

**Frame boundary.** For P+ the kit installs the HLE start hook at `0x80017504`
itself. Add no VI tick or second frame callback. An existing hook there runs
after the kit. A `FrameBoundary()` call inside that chained hook is ignored.
Only a profile with no boundary address needs an independent CPU hook calling
`OmcKit::FrameBoundary()` once per frame. Keep patching after fork patches on
each re-patch, including launcher handoff to RSBE01. Port 0's CPU-thread pad
read also detects a changed game ID if Dolphin skips the re-patch.

**3. Boot** (Source/Core/Core/Core.cpp). For play by code without YouGame,
omit `.app_pad` and the Find header. Use this helper at file scope.

```cpp
#include "OmcKit.h"

bool BootOmc()
{
  const OmcKit::Options options{.build = "My Dolphin 1.2", .engine_release = "2026.12"};
  return OmcKit::Attach(options);
}
```

In both helpers replace the example `2026.12` with the netcode release shared by
your peers. If unknown, use `""` on both test builds. An unknown release matches
only another unknown. With YouGame, use this version instead.

```cpp
#include "OmcKit.h"
#include "OmcKitFind.h"

bool BootOmc()
{
  const OmcKit::Options options{.build = "My Dolphin 1.2",
                                .app_pad = OmcKitFind::AppPad, .engine_release = "2026.12"};
  return OmcKit::Attach(options);
}
```

Call `BootOmc()` once per boot on `EmuThread` after core initialization and before
`CBoot::BootUp`. Skip OMC in Dolphin NetPlay and RetroAchievements hardcore mode
where state loads are forbidden. On false, leave OMC disabled for that boot.
In the outer `EmuThread` scope use `Common::ScopeGuard omc_guard{[] { OmcKit::Detach(); }};`
(from `Common/ScopeGuard.h`) so early returns and normal stop both detach after CPU
hooks stop and before video and hardware teardown. Detach joins the poller and
ends any active ring. Keep callbacks and receipt context alive until it returns.

**Fresh Wii profiles on YouGame.** If the game needs a starter save to get past a
first-run prompt, package the release's flat save files, including `banner.bin`,
in `Sys/NetplaySave/title/00010000/<eight hex digits>/data/`. Use the disc title's
low word for the directory name. Omit console settings and title metadata. Do not
ship a player's save. A direct launch bypasses any setup in a separate launcher.
On Play and Watch the kit stages that data in Dolphin's selected session NAND
before boot and renames it into an absent or empty save directory. Existing
nonempty saves stay intact. Check both modes with a new user folder, no input
and no save already bundled under `User/Wii`.

Find sends signed receipts to YouGame automatically. `.app_pad` substitutes the
app's remapped controller on each assigned port and leaves other pads alone.
The default client passes the kit's capabilities to `yg_init`. If your fork calls
`yg_init` itself, set `-DOMC_KIT_YG_CLIENT=OFF` and include this in your setup
before calling `yg_init(&config)`:

```cpp
config.caps = OmcKit::ClientCaps();
```

This advertises `pads`, `controls`, `join` and, with `OMC_KIT_V4=ON`, `omc1:0`.
The kit pins YouGame Native v0.1.24 for explicit OMC1 in declared `omc-1:` pools
and the hosted private-room adapter. Its standalone broker forwards the
allowed private OMC1 ticket fields. It also keeps the engine release on
joint-pool ticket renewals. For an account whose name was missing at hello,
Native can use the app's later player update or the name on the match ticket.
It respects the player's choice to keep their name private.
OMC0 Find seat proofs require v0.1.16 or newer. Versions before
v0.1.14 drop the entire capabilities list on `omc1:0`.
On stdio, `yg_init` queues hello and then a separate caps signal without waiting
for a reply. That signal lets the Windows app send `embed quit` on Stop. Replay
capabilities in hello alone do not. Include any extra names in the same
space-separated `config.caps` string. The app reads only the first caps signal.

For a committed group, pass the v4 config and per-peer callbacks to `MatchedV4`. Use
`Search(mode, ranked, seats)` for multiple local seats. The menu's `Status.group` is a
value snapshot. Profiles read previews by peer ID and receive all committed picks in
`SetupGroup`. Only remote ports are leased while a roster is active. The P+ adapter can
read result rows for four ports and group teammates by total stocks, then lower total
damage. Its existing game rules and two-fighter L1 remain singles-specific.

**Live frame timing.** By default Dolphin keeps its limiter. To opt in, bypass
throttle sleep, presentation waits, CatchUp, TimeTrim and adaptive speed while
`OmcKit::OwnsPacing()`. In Project+ add `|| OmcKit::OwnsPacing()` to
`CoreTimingManager::IsSpeedUnlimited()` for both CPU and presentation.
Then set `.honours_pacing = true` after `.engine_release` in either options table.
The kit alone times new live frames and never paces resimulation. At 60 Hz
it recovers up to 16 ms of lateness in steps of at most 2 ms per frame.
Explicit sync adjustments take priority and network holds reset the clock. Menus and
offline playback keep Dolphin timing. A restore still needs a fresh Dolphin
throttle reference. Keep CoreTiming's read-time reset or supply `.reset_pacing`
if the fork lacks one.

**4. Pads.** Include `OmcKit.h` in `Core/HW/SI/SI_DeviceGCController.cpp`.
In `CSIDevice_GCController::HandleMoviePadStatus`, shared by standard controllers
and the adapter, insert this right after `SetPolledDevice()`.

```cpp
  if (OmcKit::Pad(device_number, pad_status))
    return;
```

Place this before fork overrides. `pad_status` is already a pointer. True means
use the kit's menu pad unchanged. Gameplay pads go through guest memory.
Hooking `Pad::GetStatus` alone misses the GameCube adapter. If a boot can skip
OMC, guard both SI calls with `OmcKit::Attached()` so app pads stay out too.

For P+ character select, include `OmcKitSeat.h` and call `OmcKit::SeatPorts();`
first in SI's `UpdateDevices`. During search and play it supplies a Standard
Controller on port 2 if set to None or an empty adapter slot. It preserves
connected pads and restores the prior setting after three idle seconds.
Without Dolphin's CurrentRun layer, configure port 2 as Standard Controller.
In online singles the host picks as P1 and the guest as P2. Both use their
first physical controller. The kit previews the opponent on the other panel.
Local play and Watch keep their original controller order.

**Rollback.** `Attach` alone uses input delay. For rollback replace its call
in `BootOmc` with `return OmcKit::Install(options, ring);`. Without an engine,
use `return ::State::InstallOmc(options);` from [stock_ring.cpp](examples/stock_ring.cpp)
with `Core/State.h`. It uses synchronous, uncompressed whole-machine buffers.
Before enabling it, make the HLE load JIT-safe and wire replay output suppression
as in [Stock Dolphin](../../docs/KIT-STATE-RING.md#stock-dolphin-no-state-ring).
An ordinary x64 JIT load can erase the hook's return code.

Optional: a menu with `OmcKit::HostCode()` / `OmcKitFind::Join(code)`, a status line from
`OmcKit::StatusLine()`, and `OmcKit::SelfTest("1v1")` before queueing.

**Project+ shared queue.** The kit applies the [cross-play pause rule](../../docs/INTEGRATE.md#brawl-p-cross-play-pause-rule)
when both builds offer it or the opponent is Brawl Online. Brawl Online handles it in its
Unranked plugin. Private rooms keep their existing pause behavior even in `1v1`.

**Host-set rules in friends matches (Project+).** A match that didn't come from a queue offers mode
`1v1-friends`, then `1v1` (the module's `code_modes`): a join code, and a ticket whose `OMC_MODE` is
`friend`, `room` or `invite` (what the YouGame library writes for Play with a friend, a page room and an
invite) or `private` (a room code). A fork with its own Find writes one of those on its room path. A queue
ticket plays `1v1` as before. When both builds offer it, the
host's own Rules menu plays: stocks 1-99, time 1-99 minutes, damage ratio, item frequency and hazards. A
value the mode doesn't take (a time match, no time limit, handicap) plays as 1v1's, and the host's screen
says so ("Time matches aren't supported online yet; playing 4 stocks"). Against a build that offers only
`1v1`, both play the standard rules and the host is told.

**Find on YouGame**: use the shared `OmcKitFind` below (`Find`/`Poll`,
or the Qt menu that calls them). A fork that keeps its own Find hands the match over with
`OmcKit::Matched(bytes, len, &link)` once `OmcKit::HasDriver()` is true; the link is the kit's from that
call (never call its `done` after it; on false it already ran). A launcher that sets `OMC_*` works without
either, but only omc-client does that today: the YouGame desktop app passes no `OMC_*` to native games.

## Two seats on one machine

1. Build your rollback-enabled Project+ NoGUI target with `-DOMC_KIT_TWO_SEAT=ON`
   for this test. Prepare two working user folders, `seatA` and `seatB`, with matching
   settings and saves. Set ports 1 and 2 to Standard Controller, single core, Null
   video and No Audio Output. Keep the port 0 pad hook for the launcher handoff.
2. Give each seat its **own identical SD copy**. In each `Config/Dolphin.ini` set
   `[General]` `WiiSDCardPath` to its own absolute path. Under `[Core]` set
   `WiiSDCard=True`, `WiiSDCardAllowWrites=False` and `WiiSDCardEnableFolderSync=False`.
   On Windows this fork opens the image for update even with writes disabled.
   One seat crashed before play with a shared image. Separate copies fixed it.
3. From the OMC root, substitute your NoGUI executable and launcher paths and run

   ```sh
   python tools/two_seats.py --rtt 60 --jitter 8 --run DolphinNoGUI launcher.dol seatA seatB
   ```

   The runner starts each copy with `--platform headless --user <folder> -e <launcher>`.
   It pairs host and guest through a [loopback netsim](../../docs/HARNESS.md#two-seat-netsim)
   using a fresh local ticket. No account or code entry is needed. Add `--dry-run` to
   inspect the commands, or change `60` to `120` for the second run.

**PASS** requires both final journals under `<user>/Online/Matches/<id>/{host,guest}/match.log`
to show `reason=result`, `frame0=equal`, `checks_equal=121`, `checks_total=121`,
`first_mismatch=-1` and `rollbacks` above zero. Run `omc diff <host/match.omr> <guest/match.omr>`
on the records beside them and look for `EQUAL`.

## Joint pool

### OMC1 for Brawl Online and Project+

Keep the existing `Poll()` loop, SI seat hook, rollback port and
`OMC_KIT_V4=ON` (default). Ship YouGame Native v0.1.24 and declare your modes
in `yougame-native.json` beside the executable. Include `OmcKitFind.h`.

**One line per fork** enables YouGame OMC1. With the kit-owned stdio client,
call it on the UI thread after Watch setup and before the first `Poll()`.
A true result before hello arms the pin for the launch invite. If your fork
owns `yg_init`, call it in the app's ready callback before forwarding invites.

```cpp
if (!OmcKitFind::EnableOmc1()) return false;
```

The kit selects the compiled Ed25519 results key for the app hello's exact
`siteUrl` (`https://staging.yougame.co` or `https://yougame.co`). Missing or
unknown origins cannot enable a group pool. No peer, mode or manifest supplies
the key. On signer rotation, refresh the kit pins from each site's
`/.well-known/omc/issuer.json` and rebuild. For a custom service use
`EnableOmc1(issuer, public_key.data())` with its trusted hostname and 32 raw
public bytes instead.

The kit forwards `inviteMode` on hello and push, including an invite held
across boot. For a manual room join use `return OmcKitFind::JoinRoom(room, "2v2");`.
For a queue that serves Doubles use the following in its handler.

```cpp
return OmcKitFind::Find(OmcKitFind::QUEUE, R"({"mode":"2v2"})");
```

On the joint-pool estimates below, automatic invites bring BO L2 from 89
to **90 lines** and P+ from 95 to **96**. One manual action brings those
estimates to **91** and **97**. These count integration calls only, assuming
the header and handlers are already present. BO uses its ordinary VS panels
outside the two-player PPOM matchmaking lock. P+ uses the same panels directly.

* Keep singles in their own `omc-0:` pool. `omc1:0` advertises wire major 1,
  maximum minor 0. It does not select a mode. For Doubles declare `2v2`,
  four players, one seat per computer and a matching `omc-1:` pool. The
  driver admits only the signed lineup. Peer 0 is P1 and each peer owns
  its matching port. The signed roster assigns two ports to team 0 and
  two to team 1 in any order. Team attack is enabled.
  `ffa` supports three or four players. Explicit two-peer `1v1` uses the
  singles input and checkpoint format.
* YouGame Native v0.1.24 verifies the hosted private Doubles grant and
  hands the kit a v4 commit with three peer links. The site must admit
  the build to the room. Keep the broker running until the room replies
  to the receipt. A service implementing `OmcKitPool::Service` can also
  return `Go.group` and `Go.links` for its exact held offer. The built-in
  v1 member adapter below only negotiates pairs.
* Every peer submits its complete signed receipt via the configured
  receipt hook or Find. A disconnect voids the match for everyone.
  A group admission never arms the two-peer shared replay uploader.

For offline interoperability, configure `tests/dolphin_find` with
`-DOMC_TEST_ORCA=/path/to/orca` at Orca 0.9.69 (`13262dfc84`, including
`Externals/omc`). Build and run `ctest -R kit_mesh`. The mixed tests link
Orca's separate session, team rules, checkpoint and receipt code. Synthetic
frames replace the emulator. The all-kit test also runs without Orca.

### Joint pool v1 member transport

**Joining from a game still needs Luis's decision on member signing.**
[The app's poolMember relay](https://github.com/yougame-co/YouGame/pull/6082)
checks an allowlist and forwards requests with a caller-supplied `Member` and
`Signature`. The listing owner registers via an authenticated POST to `/members`
outside the relay. Neither the app nor YouGame Native v0.1.24 provides a member
signer. Never ship a member signing key or a trusted key directory in the game.

`OmcKitPool::InstallYouGame(dual)` checks for the app, the optional v1 pool table,
the relay and a host-provided member. It returns **false today**. Keep using
ordinary Find on false, including on older apps. The `HostMember` hook in
[the adapter](OmcKitPoolYouGame.cpp) is reserved for an approved provider that
binds the game's manifest and profile to a registered member. No new signing
protocol is assumed.

### P+ and other single-queue games

After the app hello on the Poll thread, before the first Find and with a user
data directory available, try the default member once. This is **two lines**
including the header, projecting P+ from 93 to **95**. Keep the existing
`Find()` and `Poll()`. The stock Qt Find action uses the unranked queue.

```cpp
#include "OmcKitPoolYouGame.h"
OmcKitPool::InstallYouGame();
```

### BO and other games with a server queue

Pass the game's waiting generation on its timer, or zero when cancelled,
disabled or detached. Keep the existing Find poller. The same wiring supports
both orders. The timer needs no member argument, SDK table lookup or fallback
branch.
BO's existing `SharedSearch(g)` must check and claim generation `g` under
the same lock as the server handoff. Use a guarded pointer in retained callbacks.

```cpp
#include <QPointer>
#include "OmcKitPool.h"
auto* pool = OmcKitQt::AddMenu(m_menu_bar, this)->addAction(tr("Include YouGame players in Unranked"));
const auto key = QStringLiteral("online/sharedPool");
pool->setCheckable(true);
pool->setChecked(Settings::GetQSettings().value(key, true).toBool());
connect(pool, &QAction::toggled, this, [key](bool on) { Settings::GetQSettings().setValue(key, on); });
auto* race = new QTimer(this);
connect(race, &QTimer::timeout, this, [toggle = QPointer<QAction>(pool)] {
  if (OmcKit::GameSession::Service()) return;
  const auto waiting = [toggle] {
    return toggle && toggle->isChecked() && OmcKit::Attached() ? Online::Client::SharedSearch() : u64{};
  };
  const auto gen = waiting();
  if (gen && OmcKit::GameSession::Dispatch(OmcKit::State(), OmcKit::PPOM::ShowNotice)) return;
  OmcKitPool::Search(gen, [waiting](u64 g) { return waiting() == g; },
      [](u64 g) { return Online::Client::SharedSearch(g) == g; },
      R"({"mode":"unranked","pool":"omc-0:pplus","own_mm":"brawlonline","ask_sign_in":false})");
});
race->start(16);
```

Budget **about 89 BO L2 lines** against her-058, counting conservatively from
the 97ad18130 integration. Allow 44 for wiring, 22 for the existing
`SharedSearch` declaration and implementation, 20 above for the toggle,
timer and callbacks, and 3 for drop handling. This is a projection for a
fork adopting the recipe. The kit change alone leaves the fork untouched.

**Shared public Unranked.** Both orders try an eligible registered member
first. For ordinary two-player OMC0 matchmaking, a standalone game can play
without the YouGame app or a YouGame account. Package Native with the game
and supply the listing in `YOUGAME_GAME_SLUG` or `yougame-native.json`.
The driver supplies its profile, fingerprint, engine release and build.
Direct Find, ranked, friend, room, cup and group searches keep their existing
paths. A game launched over stdio always uses the app's broker.

The kit waits up to five seconds for a pending hello or account. An account
with a broker wins, including a saved Native sign-in. A signed-out standalone
player uses Native's guest queue. When the app knows the player is signed in
but still has no broker after five seconds, the guest search vetoes replay
sharing for the local seat. The same veto applies if the account loses its
broker before a retry. It lasts for this search until the same source confirms
sign-out. A signed-out hello from Native's built-in host cannot clear the app's
veto. Results and receipts still work. A game profile
can supply a display name for HELLO and the guest queue. Native sends it as
the name in the signed queue request. The site can label it for cross-play
while HELLO keeps the game's plain display name. Brawl Online uses its
signed-in display name. Before admission each new attempt reads the current
name. A missing name prompts sign-in. If the game assigned Guest or Player,
the site supplies its fallback and HELLO uses “Opponent”. If the game name
changes after admission, the kit stops at the next retry or driver handoff
and asks the player to search again. Names do not identify accounts.

Once admitted, the guest flag, name and sharing choice stay with the search
across queue loss, a failed start or a void. A later sign-in takes effect on
the next search. Opening the tray after Native has already attached to its
built-in host needs a game restart for discovery.

**Before admission.** The game's own wait continues. On the first temporary
refusal the player sees “Still looking for players. Retrying YouGame...”
Admission clears the notice. Before trying again the kit checks that the same
wait is still active and chooses the current route. Cancel or a win by the
game's server retires the retry.

* For both accounts and guests, a positive wait through 86,400 seconds
  (`retry_after` or `retryAfter`) takes priority over every code below. Even a
  change of route waits until that time. A guest rate limit also applies to
  the next guest search.
* With no wait, the first `notHere` retries after two seconds even if an
  earlier request was busy. Further attempts follow the usual schedule
  of about 5, 10, 20 and then 30 seconds, with 25%
  jitter. Busy, paused, offline, timeout, transient and app-not-ready responses
  start at five seconds. Rate limits without a wait use 60–75 seconds to
  stagger players sharing an address.
* An unrecognized refusal retries after 30 seconds and leaves the game's
  own connection error visible until a known temporary response or admission.
  The structured status code takes priority over a code in the error text.
  Logs use only recognized reasons and label everything else `other`.

These codes stop the shared attempt when no wait is supplied.

| Reason | Codes |
| --- | --- |
| Sign-in, account or session | `signed_out`, `signedOut`, `sign_in`, `ranked_signed_out`, `accountChanged`, `app_closed`, `search_replaced`, `replaced`, `forbidden`, `agent_wall` |
| Request or pool | `notYet`, `badRequest`, `bad_request`, `bad_options`, `bad_lobby`, `no_game`, `no_pool`, `pool_ambiguous`, `no_slug` |
| Local access | `no_broker`, `library_old`, `library_missing` |
| Build or version | `update_required`, `version_differs`, `orca_outdated`, `unknown_build`, `old_build`, `build_replaced`, `native_build_bad`, `native_build_unknown`, `test_build`, `test_build_mode` |
| Mode or availability | `native_mode_unknown`, `native_mode_lobby`, `native_mode_players`, `branch_net`, `branch_offline`, `game_unavailable`, `multiplayer_off`, `native_offline`, `platform_unavailable` |

A missing broker or an outdated library leaves the game's own connection
error visible even during a retry wait. A new connection or hello can restore
access. A final ticket refusal needs a new search.

The kit writes `[omc-kit] shared request route=guest player_name=yes` on
each attempt and `[omc-kit] shared handoff route=account player_name=yes`
when giving a match to the driver. Both lines go to stderr and Brawl Online's
NETPLAY log. Routes are `account`, `guest` and `private_guest` (replay sharing
vetoed). The request flag describes the game's display name in the guest
target, so an account request normally says `no`. The handoff flag checks
the actual local driver field and says `no` for a missing name, `Player` or
`Guest`. Neither line contains a name. Refusals use
`[omc-kit] shared search: notHere` with the relevant reason code.

When a game's own server becomes unreachable, it can keep its current
Unranked wait alive until shared matchmaking answers. See the
[BO match-state reader](examples/bo_session.md) for the connection error
and generation checks. A ban or ticket refusal always reaches the game.

**Default order (`OMC_KIT_POOL_FIRST=OFF`).** The game's server wait survives
proposals, retries and HELLO. Only a connected driver asks the second callback
to take the generation. Ordinary Rooms matchmaking excludes pairs with equal
`own_mm` values. The signed member pool uses that field only for routing.

**YouGame first (`-DOMC_KIT_POOL_FIRST=ON`).** The kit omits `own_mm` on
every shared Find attempt so two copies of the same game can pair. A registered
member takes the generation at publication. Ordinary Find takes it on the
first `queued: true` status, after site acceptance and socket open. Older
libraries have no admission bit. Their initial `queue` event precedes the
request, so the kit waits for a proposal or placement. After a successful
take the game retires its wait and stays in Searching through HELLO. Use
`GameSession::Release()` or Cancel to stop the search. Reconnects stay on
YouGame. A terminal error ends the search.

In either order a lost take withdraws the listing or cancels Find. Losing a
pairing releases the link and reports `didnt-start` once, including the signed
release for a committed member seat.

### Registered matchmakers

If your queue really can pause, the original `{StillHere, Pause, Resume, LeaveQueue}`
still pauses before a choice, resumes on release and leaves on commit. Supply both
pause and resume or omit both. Keep polling after Busy or Cancel. A raced commit or
a late loss after go sends one failed start for that seat. `DidntStart()` remains
available for explicit pre-play failures.

The explicit `InstallYouGame(member, dual)` remains available to a trusted
matchmaker with an [existing configuration](OmcKitPoolYouGame.h). It needs
YouGame Native's `yg_online_pool()` v1 and `online/yougame_pool.hpp`.
The [two-client fixture](../../tests/dolphin_find/pool_yougame.cpp) simulates
a capable host with synthetic members.

1. Set the listing slug, service name, declaration digest, pool, mode, region and rating.
   Only matching casual searches enter this pool. Rooms staging accepts two computers
   with one local player each. Signed-in and app tickets use the default channel.
   Set `guest` for the standalone open queue. Use `owner_post` and `owner_result` only
   for provisioning from a trusted owner's session. A game uses a registered member.
2. Supply the trusted results `issuer`, member public key directory and registered
   Ed25519 signer. Keep the member secret out of the build. All callbacks run on Poll
   and must return without waiting for the network. Return verified declarations,
   local blocks and ping measurements through `describe`. The kit applies both sides'
   requirements and ranks simultaneous offers using the local profile's preferences.
3. Route `send` and `receive` over the member's authenticated private exchange. Forward
   proposals and held notices to the other owner, choices and decline reasons to the
   proposer. `connect` returns the agreed private connection secret and a live link
   for the exact roster and binary ticket once ready. The kit checks the issuer,
   local seat and unanimous votes, confirms start, and attaches the ticket to the
   driver's identity for the signed receipt.
4. Use one private local journal per physical seat. The kit atomically replaces it
   before yes and before handoff. It contains the local session, delegation and
   optional voucher. Keep it out of logs, uploads and shared saves. Reinstall with
   the same configuration on restart. Poll until the outstanding claim resolves,
   including after a cancel or failed start. A missing SDK cannot resume a saved
   reservation, so installation fails in that case.

Configure [the offline tests](../../tests/dolphin_find/CMakeLists.txt) with
`-DOMC_TEST_YOUGAME=/path/to/yougame-native` and build `test_stdio`. Run
`ctest -R pool_native --output-on-failure` from the build directory with Node 22+.
To include the [Go reference host](../../matchmaker/poolhost/README.md), build
`go test -c -o /path/to/poolhost ./poolhost` from `matchmaker` and set
`KIT_POOL_TEST=/path/to/poolhost` for CTest. The fixture adds the Rooms ticket
and start/exit replies around the reference host's signed claim and vote protocol.
The separate [kit-mm races](../../kit-mm/README.md#joint-pool) drive HTTP directly.
For other transports, [Install(Service&, DualSearch)](OmcKitPool.h) remains available.

## Find and a menu, shared (OmcKitFind, kits/dolphin-qt)

The kit carries the Find glue and a Qt menu, so a fork writes none of it:

- **`OmcKitFind`** (here, no Qt; compiled by `omc_kit_attach` when the YouGame online library's headers
  are at `OMC_KIT_YOUGAME_DIR`, default `<fork>/Externals/yougame`, as `online/yougame_online.h` or
  flat): `Find(mode, target)` on the library's
  match API, `Poll()` each tick (status on the game's screen) and `Cancel()`.
  Find waits up to 60 seconds for the driver. It sends the driver's `omc_fingerprint` and `omc_engine_release`
  in place of stale options. It sends each known value independently, even when the other is missing.
  HELLO still checks the release. The seat identity uses `omc_profile` and the build-pair record uses `copy_build`.
  For OMC0 singles, YouGame Native uses the gameplay fingerprint and delegated seat
  to prove acceptance of the queue proposal. No fork code is needed. The driver
  decodes `OMC_SIGNED_TICKET` from the launch text into HELLO identity field 7.
  When both seats offer identical bytes, the signed match part binds their SHA-256
  digest and the receipt includes the ticket. Play continues without a ticket
  if proof is unavailable or the ticket exceeds 1024 bytes.
- **Signed results.** Find sends each queue, joint pool, friend, room or invite result
  directly to the library through `OmcKitFind::Receipt`. Neither a second upload from the
  opponent nor a configured receipt directory is needed. A fork's `Options::receipt` and
  context take precedence. Direct `Matched` calls and long UDP codes have no default
  uploader. Watch produces no receipt. Public replay sharing has separate rules below.
- **The two codes a player types.**
  - **The room code** is the short code: 6-12 letters and digits that the YouGame site hands out (Play with a friend, invites, rooms). It joins through the YouGame library and needs the internet.
  With a library that has `YG_MATCH_GUEST_ROOM`, a player who is signed out can type a signed-in friend's private 1v1
  code and join as a guest, under the game's own player name. A signed-in player joins with their account, and a
  refused account never becomes a guest. The kit waits up to five seconds for the account answer. If the room
  needs an account, the kit asks once more without the guest options, so the library opens its browser sign-in as
  before. While another copy of the game holds the saved sign-in, the join ends with the library's "busy" line, never
  a guest seat. The match counts as a friend's: no new search after it, and no queue pause rule. Any other refusal shows a line chosen by its code, or the site's own text for other codes. A room from the
  app (`JoinRoom`) and an older library need a YouGame account. `OmcKitFind::GuestRoomCodes()` says whether this
  build's library allows the guest join.
  - **The long code** is the omc join code (`OmcKit::HostCode`, 63 characters). It carries the match's secret and the host's own addresses, and the guest connects to those directly over UDP. No server of ours is involved, no rendezvous or relay, and no account. So it works on one network, or wherever the guest can reach the host's own address; it does not get two players in different homes (behind their routers) together. It is also how two builds play each other during testing.
- **`OmcKitQt::AddMenu(menu_bar, main_window)`** (`kits/dolphin-qt`): an Online menu with Find a match,
  Stop searching, Play by code (`HostCode`/`OmcKitFind::Join`; an empty box hosts) and a status line, with its
  own 16 ms poll. Play by code takes both the long omc code and a YouGame room code (the short one on the
  player's screen, joined through the library's `find("room")`), and says why when a code can't join; a
  fork with its own menu calls `OmcKitFind::Join(code, &why)` the same way. An omc-client rendezvous code (`XXXX-XXXX-XXXX` or `ID@rendezvous`; the kit doesn't join those) is refused at once, with what to ask for instead. A room code nobody answers gives up after 60 seconds with the reason; with `$OMC_KIT_LOG` set, each step of a Find or Join and every reason shown is logged on stderr (never the code itself). Join only accepts the room code the site gives players; the kit never shows a player the match API's own room id to paste, and a host shows only the codes the site hands out (or its own omc code). Lines that need the player show in a message box while no game is on screen. It
  returns the menu for the fork's own items (friends, invites: `OmcKitFind::Find("friend", ...)`).
- **Find and Join logs.** Set `OMC_KIT_LOG=1` and capture stderr. Each on-screen Find or Join
  notice writes one `[omc-kit] notice: <text>` line at either display priority. For example,
  `[omc-kit] notice: The other player left. Searching again...` records a retry. Text that can
  contain private details, such as a friend's name or a sign-in code, appears as `[redacted]`.
- **Find as the app's game.** When the app starts the game (`YOUGAME_STDIO=1`), Find adds `slug` (the
  app's `YOUGAME_GAME`) and `staging` (from the hello's `siteUrl`) to the library's options, unless the
  game named them. The kit's stdio client relays the app's reply to the online library.
  Find reuses that first hello. Look for one hello followed by `mpTicket`, with no second
  hello or browser sign-in. A successful hello alone does not mean the build can play online.
- **Rooms from the YouGame app.** When the app starts the game, the kit's client advertises the `join`
  cap and joins the friend's room the app hands over: `room` in the app's hello (Play with a friend, an
  accepted invite, a friend's lobby) or a `join` push while the game runs, taken as the app gives it. This is the same path as
  typing that room code, so the match offers `1v1-friends` first. A search in progress gives way, and a
  match in progress refuses. The log says `find: app: a friend's room (hello|push)` then `find: join: a
  room from the app`, never the room itself. A fork that runs its own client (`-DOMC_KIT_YG_CLIENT=OFF`)
  puts `join` in its caps and calls `OmcKitFind::JoinRoom(room)` from its hello and push handlers.

In `MainWindow`'s constructor after `ConnectMenuBar()` add the menu once.
It already polls every 16 ms.

```cpp
#include "OmcKitQt.h"
OmcKitQt::AddMenu(m_menu_bar, this);
```

In the frontend CMake file after `add_executable` use that target's name
(`project-plus-dolphin` for Project+ v3.2.1b, `dolphin-emu` upstream).

```cmake
include(${CMAKE_SOURCE_DIR}/Externals/omc/kits/dolphin-qt/OmcKitQt.cmake)
omc_kit_attach_qt(project-plus-dolphin)
```

With `YOUGAME_EMBED=1`, `AddMenu` renders in the main window and keeps its caption equal to `embed.title` in the `yougame-native.json` beside the executable.
The app positions the game through the same stdio client as Find. The game list and bars
stay hidden. Right-click the game for the Online menu. With `OMC_KIT_YG_CLIENT=OFF`,
forward your client's `on_line` to `OmcKitQt::EmbedLine(line, length)` on the UI thread.
Keep a single reader on stdin.

With the default kit-owned client, the Qt timer also handles Stop from the
app, including during Find or Watch. It cancels any search, leaves the driver
and stops the core before exiting Qt. A non-Qt frontend can check
`OmcKitFind::QuitRequested()` after `Poll()` and call `ShutdownClient()` after
core shutdown. If your fork owns its SDK client, handle quit on the session
thread before stopping the core or closing the link. Call `OmcKit::Leave()`
even during HELLO and character select. With a raw OMC0 session call
`omc_leave(session, "quit")` while its send callback still works. Reporting
the match over to the app alone leaves the other player waiting for a timeout.

On Stop or an app-launched Watch exit, the Qt kit keeps the saved main and
render window positions from before the launch. When Dolphin loads its user
configuration, the kit resets sizes below 640×480 and off-screen placements
to the fork's defaults. It checks `mainwindow/geometry` and
`renderwidget/geometry` in `Qt.ini` and the `[Display]` render rectangle in
`Dolphin.ini`. Valid positions on secondary monitors are kept.

On Windows, Dolphin can lose its combined DirectInput keyboard and mouse when
either device fails to open. The device can also register without reading keys.
In an embedded game the kit combines focused Qt key events with any native
input under one `DInput/0/Keyboard Mouse` device. Existing bindings and mouse
controls still apply. When the render widget joins the main window, the kit
refreshes Dolphin's cached render mode and accepts keys on the native children
as well as the main window. Blur, hide and focus loss clear held Qt keys.
Standalone launches keep Dolphin's normal input path.

To check the real stdio relay offline, configure the Dolphin tests with
`-DOMC_TEST_YOUGAME=/path/to/yougame-native` (CMake 3.25+, Python 3). The fake app
answers the game hello once and expects a ticket and seat request interleaved with
window commands. The SDK accepts both `yougame` and `internet` brokers since v0.1.8.
The missing-broker test checks that Find never invents an online grant.

For a local Windows check, unpack the trusted Project+ package into a fresh folder.
In a desktop session run `python tests/dolphin_find/windows_embed.py path/to/Dolphin.exe path/to/disc`.
This starts a muted copy, adopts its Qt window, checks the picture and size before opening
the right-click menu, and clicks Find. The fake app models a community proposal
with no online parent. It stops at the ticket request and saves `game.bmp` locally.
Use `--no-broker` with an old `internet` package to reproduce the missing request.
On a dedicated Windows test desktop, add `--composited` to model a parent with
no redirection bitmap. This check counts colors at visible points belonging to
the renderer above a solid backing window. It discards the samples and writes
no image. A hidden or covered renderer cannot pass this check. Add `--test-offset`
to displace the native render stack and check its placement after a new player rect.

For a Stop regression check use a fresh, disposable copy of the trusted package.
Run `python tests/dolphin_find/windows_embed.py path/to/Dolphin.exe path/to/disc --sandbox-stop path/to/yougame-sandbox.exe`.
The Windows launcher applies the writable-copy grants and adopts the game into
the test window. The test requires a separate caps signal, a booted game and
a clean launcher exit within two seconds of `embed quit`. It leaves stdin open,
revokes the test profile's disc access and removes the profile on exit.

For the Windows keyboard regression, configure the fork with
`-DOMC_KIT_TEST_EMBED_FOCUS=ON`, rebuild and unpack a fresh test copy. Run
`python tests/dolphin_find/windows_embed.py path/to/Dolphin.exe path/to/disc --test-focus`
with the test desktop in front. This mode simulates a missing keyboard and mouse
in the test process and posts X and extended Up and Right to the adopted game
window. It also moves focus to the render child and checks X there. Repeat
on a fresh copy with `--test-focus-native` to require the native combined device
while delivering test keys only through window messages. Both checks cover
Windows focus, Dolphin's render focus, the core input gate,
P1's mapped A button and sustained main-stick movement, including diagonals.
It skips Find. Both modes require a clean exit within two seconds of Stop.

### Standalone launches and the YouGame tray app

For a game the player can start directly, build the kit with YouGame Native
and the default `OMC_KIT_YG_CLIENT=ON`. Pass the listing slug (the part after
`/g/`) and the channel when configuring Dolphin. For example, a staging build uses

```sh
cmake -S . -B build -DYOUGAME_GAME_SLUG=my-game -DYOUGAME_STAGING=ON
```

Use `-DYOUGAME_STAGING=OFF` for production (the default). The SDK honors a
`YOUGAME_STAGING=1` environment override. It selects only the corresponding
YouGame app and site. A missing or invalid slug skips the tray connection.
Valid slugs contain 1–80 lowercase ASCII letters, digits or hyphens.

Ship the configured executable and matching online library together
(`yougame_online.dll` beside `Dolphin.exe` on Windows). Keep the card's existing
`yougame-native.json` launch spec unchanged. The app rejects `slug` and `staging`
in that spec. No additional file is needed.

Keep calling `OmcKitFind::Poll()` and register Watch before the first poll to
advertise replays in the local hello. The SDK looks for the tray app on a
worker thread and falls back to the in-process host if it is absent. Play
continues while it connects. An app launch with `YOUGAME_STDIO=1` always
uses the existing stdio client, including its separate capabilities line.

### Find a match prerequisites

The menu builds without YouGame. With no online headers, `omc_kit_attach`
selects `OmcKitFindNone.cpp`. Omit `SLUG` and use the first boot helper.
Find reports unavailable. Play by code works with the long direct UDP code
on a reachable host. Short room codes need YouGame.

**Choose the Find grant for the build you are shipping.** Put the following in
the packaged `yougame-native.json` beside the executable.

- The listing's own builds and the owner's team test builds are served as listing
  builds. When granted, `"net": "internet"` gives them both the YouGame broker and
  their own internet access. Use `"net": "yougame"` for the broker alone.
- For an outside developer's proposal, declare `"net": "yougame"` for Find. The
  app limits these builds to the broker. If the listing has no online parent for
  this platform and architecture, `"internet"` alone cannot obtain that grant.
  Outside hosts require a separate `online.hosts` grant.
- Add `"direct": true` to request peer-to-peer links. The proposal's own-spec
  fallback is relay-only. Check the build card and the app's hello for `netBroker`
  and use direct links only when the app offers `netBroker.direct`.

For live Find, use the listing's actual YouGame slug and the separate online
library. If either is missing, start with long codes. Before configuring,
put `yougame-native` at `Externals/yougame` or set `OMC_KIT_YOUGAME_DIR` to
its root. Linux and macOS also need libcurl headers.

```sh
git clone --depth 1 --branch v0.1.24 https://github.com/yougame-co/yougame-native Externals/yougame
```

Use the YouGame boot helper. Replace the menu-only CMake call with this one.
Configure with `-DYOUGAME_LISTING_SLUG=<published listing slug>`. P+'s module
profile is `brawl-pplus@0` across listings.

```cmake
omc_kit_attach_qt(project-plus-dolphin SLUG "${YOUGAME_LISTING_SLUG}" PROFILE brawl-pplus@0)
```

`SLUG` builds and copies `yougame_online` and generates a standalone library configuration named `yougame-native.json`.
For an app upload, package the version 1 launch manifest beside the executable with
the network fields above, the boot arguments and the game’s modes. The standalone
configuration contains library-only fields such as `slug` and `omc_profile`.
To run inside the Windows app, add `EMBED_TITLE "Project+ Dolphin"` alongside `SLUG`.
The helper derives the window class from Qt 6. Omit `EMBED_TITLE` for a separate window.
In a Windows embed, Qt lays out the window without a frame. The kit switches an
OpenGL selection to Direct3D 11 for that launch because the app's composited
window may have no surface for a child OpenGL context. Separate launches and
the player's saved backend setting are unchanged.
If you already package both, omit `SLUG` and supply the headers to the core.
Find prompts for sign-in if needed and waits up to 60 seconds for a game driver.

Set `.engine_release` to the same netcode release on compatible forks, independent
of `.build`. YouGame groups tickets by compatibility version and ignores the
release. HELLO rejects unequal releases even by code.
When a release cannot complete HELLO with the previous one, bump `netplay_key`
in the shipped `yougame-native.json`. The Qt helper has no key argument. Add
the key during packaging or ship your own JSON.

To test Find, all four ring adapters and the boundary with mocks, run from the OMC root.
Add `-DOMC_TEST_YOUGAME=/path/to/yougame-native` to the configure command to
exercise the real v0.1.24 client against a fake app and an offline guest
queue. Configure once per `OMC_KIT_POOL_FIRST` setting. The guest tests check
the identity and fingerprint on ACCEPT, both HUD names, agreement, receipts
and the replay declaration in both seat positions. The Watch test checks that
the app receives `pads`, `controls`, `join` and `omc1:0` before it answers hello.
It checks `replays` both at startup and when Watch registers after the client starts.

```sh
cmake -S tests/dolphin_find -B build-find
cmake --build build-find --config Release -j4
ctest --test-dir build-find -C Release --output-on-failure
```

## A game's own online menu (OmcKitMenu)

For a game whose online menu lives inside the game image, rather than in the emulator's menu bar: the
game draws its own search button, status text and back-out, and the fork reads what the game asks (an
HLE hook, a mailbox in guest memory) and answers in the game's own format. Any Dolphin game with such a
menu fits; the fork maps its buttons to four calls and keeps only that mapping:

| The game's menu | The call |
| --- | --- |
| Search (a pool mode, ranked or not) | `OmcKitMenu::Search("unranked")`, `Search("ranked", true)` |
| With Friends, or any "enter a code" | `OmcKitMenu::WaitForCode()` |
| Stop searching, back out, its cleanup | `OmcKitMenu::Stop()` |
| Its status text, each frame | `OmcKitMenu::State()`: `{phase, driver, text}` |

- **`Search(pool_mode, ranked)`** runs `OmcKitFind::Find` on the library's queue with
  `{"mode": pool_mode, "ranked": ranked}`.
- **`WaitForCode()`**: the match comes from a code entered elsewhere. It shows Searching until a match is
  on, and opens the kit's Play by code box: `OmcKitQt::AddMenu` registers it through
  `OmcKitMenu::SetCodeEntry`, a fork with its own code box passes that instead, and with neither a line
  on screen says to enter the code. `OmcKitQt::PlayByCode()` is also exported for a fork's own button.
- **`Stop()`** cancels this menu's search, and leaves the match only when this menu's own `Search` found
  it and it is still meeting the other side (`DriverState::Meeting`). A match joined by code, a search
  started from the menu bar, and a found match past meeting (character select on) are left alone,
  because game menus send their cleanup every time they load.
- For ordinary profiles **`State()`** is Idle until `Search` or `WaitForCode` asks, so a match joined another way doesn't
  show. Then Searching, Connected while a match is on (`driver` is `OmcKit::State()`, the driver's
  idle, meeting, choosing, loading, playing or over: a game shows "connecting" for Meeting without
  parsing `StatusLine()`), Idle again once that match is over, or Failed when the search ended without
  one (`text` says which). Keep showing that text for a required update. The kit owns queue retries
  and the watchdog. See [Dolphin search and picks](../../docs/INTEGRATE.md#dolphin-search-and-picks).

**Game-owned setup.** A profile with `game_owned = true` also gets matches started by
the fork's Find timer. After HELLO, `State()` reports Connected with `host` and `peer`.
The profile reads the game's lock in Picks and puts a validated value in `menu_setup`
during Load. Read the copy in `State().setup` to start the game's own transition.
For BO, compile the existing BrawlPPlus module with `OMC_KIT_BRAWL_ONLINE=1`.
Expose the winning Unranked game-one lock via `Gprb::Session::GetLocalLock()` and pass
the resulting `Gprb::Session::Lobby` to the existing SESSION writer. PPOM drives
selection and VS. The normal brawl-pplus@0 barrier and rollback follow.

**Private matches.** A game-owned profile can set `kit_private_setup = true`
and use `GameOwnsSetup()` to choose its setup path. Find marks a friend, room
or invite before handing over the ticket. Short room codes take that same path.
Long direct codes also use private selection, without the YouGame uploader.
The game cannot claim a private setup through `GameSession`.

BO uses Back, Up, A, A to open offline Versus. At character select the player
takes over. Normal P+ picks, stage selection, load and start apply. The peers
offer `1v1-friends` first (the host's Rules menu), then `1v1` (standard rules).
Both use private selection. Leaving returns setup to BO's Unranked lock and
lobby on the same boot. No additional fork lines are needed.

**Optional session adapter.** [Complete PPOM example](examples/bo_session.md).
For a game with its own screens, include `OmcKitSession.h` and use
`OmcKit::GameSession` with the profile's existing Picks and Load callbacks.

1. On handoff, call `Claim()` inside the game's ownership gate before retiring its
   native search. It succeeds once for a live game-owned connection after HELLO.
2. Drive the game's screen from `Read()`, an optional cached status. Only read
   the local lock in Picks when `Active()`. Pass the typed copy of `setup` from
   Load to the game's session writer. `Owned()` stays true through the terminal
   snapshot so the game can close its screen. `Dropped(status)` excludes orderly ends.
3. Call `Release()` on cleanup and shutdown. All calls above are CPU-safe.
   On the UI timer call `Service()` before another handoff. While it returns true
   the game still owns the match. Otherwise it has drained any outstanding leave.
4. On that timer, while following a Find, call `Dispatch(driver, show_notice)`.
   It consumes each observed Find result once and passes its kind and display
   text to the callback, with a short fallback for missing text. Return from
   the timer tick when it returns true so Poll can publish a pending link end.
   Keep polling Find as usual.

For a scoped rollback install, `OmcKitBoot.h` supplies
`OmcKit::Boot guard(allowed, options, ring);`. It detaches only a successful
install. `TaggedRing` binds a frames-back rollback manager, and `PatchOnExit`
chains HLE patches even through early returns. Forks using Install or Attach
directly need no changes.

At the Brawl start barrier the game loop stays at frame one. A live OMC0
guest services pending stage loads through the game's file manager and video
retraces, then previews the agreed controller layout before READY. The preview
never counts a held button or supplies a gameplay input. The kit keeps pumping
the driver through retraces until GO.

With `honours_pacing`, the guest estimates when the host sent GO from its
receive time and half the round trip (capped at six frames). It bypasses the
fork's throttle when over half a frame late during the countdown. Every frame
still runs with the agreed pads. At the first gameplay boundary it samples
and sends before starting the rollback ring and switching FIFO mode. Normal
gameplay pacing starts with a fresh deadline.

To exercise both seats against Orca offline, configure `tests/dolphin_find`
with `-DOMC_TEST_ORCA_OMC0=/path/to/Source/Core/Core/Omc/OMC0` from Orca
0.9.71 or later, build `test_start` and run `ctest -R '^start_'`. The test
uses synthetic RAM and a virtual link. No game or network service is needed.

If the fork exposes `system.GetFifo().SetRollbackSessionDeterminism(bool)`,
the kit calls it on the CPU thread for both singles and OMC1. It passes
`true` after starting the rollback ring, before the first gameplay save or
input, and `false` when the ring ends, including on detach. Leave this to
the kit in your port callbacks. Watch and delay-only boots skip the switch.
The FIFO still applies the player's GPU determinism setting.

**Two-seat test runs.** Set `ORCA_TEST_COMMANDS=1` and the same
`ORCA_TEST_END_AT_FRAME` on both seats (absolute game frame, at least 120 for P+).
A missing or different offer disables the cutoff. A confirmed test end logs
the summary to stderr and `match.log`, saves the signed receipt and replay
locally, skips reporting and replay sharing, acknowledges the peer for one
second and exits successfully. Use Orca 0.9.80 or later for mixed diagnostics.
0.9.79 understands the cutoff but still reports from its seat.

**Drops.** Read `State().outcome` or, on the Find thread, `OmcKitFind::LastResult()`.
An observed proposal or room returning to queue sets `OMC_PEER_LEFT` (`peer_left`)
while the search continues. Before setup, a peer quit, loss of contact or timeout
waiting for the other player's pick returns a queue search to `Searching` once
per lost pairing. A link loss or void during loading or play also restarts the
search once if neither side has reached a result. The CPU ends rollback first.
For Brawl, the profile drives the usual quit and waits for character select
before Find releases the old ticket and searches. The notice reads “The match
ended with no result. Searching again...”, or “The other player left the match.
Searching again...” when they quit. In Brawl, who quit goes by the pads both
sides ran on, never by whose game closed first, and so does the new search: the one
who stayed searches again, the one who quit never does. A game that claimed the match
keeps its claim and can cancel with `GameSession::Release()` while waiting for the next
peer. Until then it must not start a search of its own (`GameSession::Owned()`).
Local quits, Stop, engine or input-format refusals and results (even one-sided)
never restart the search. The native path releases the old ticket and submits
the same options again. The joint pool keeps its own wait and exits a played
match normally before relisting. Codes, rooms and invites never start a public
search. Consume the notice with `ClearResult()` on that thread. Native
reports snapshots, so a pairing lost entirely between polls is invisible and a retry
doesn't identify which side failed. Cancellation and failure have separate codes.
`OMC_MATCH_ENDED` carries a display line and a reason such as `unreachable` (no
packet), `timeout` (lost contact) or `ended`. Matchmade sessions wait 60 s for first contact,
including ticket links. Find can hold a link while the other game boots or loads.
Manual codes wait indefinitely. See [WIRE](../../docs/WIRE.md).

**Threading.** Along with the CPU-safe session calls above, in-game menu logic can use `OmcKitMenu::Search`,
`WaitForCode`, `Stop` and `State`. These queue UI jobs or read a cached snapshot.
Without a UI timer, call `OmcKitMenu::Poll()` at the boundary. Keep Find controls,
`OmcKit::InMatch`, `OmcKit::State` and `StatusLine` on the UI thread. The poller can hold
the driver lock while waiting for the CPU, so these calls can deadlock a game hook.

The prescribed CPU integration calls still belong at their sites above. Use
`Attached` and `PatchHooks` during patching, the HLE slots or independent
`FrameBoundary` for frames, `Pad` and `SeatPorts` in SI, and `OwnsPacing` in
timing hooks. Save and restore run synchronously on the CPU thread.

The fork's lines, in the hook that reads the game's menu (CPU thread), on top of `Attach` and the Qt menu
above:

```cpp
#include "OmcKitMenu.h"
// The game asked to search, to play by code, or backed out:
OmcKitMenu::Search(ranked ? "ranked" : "unranked", ranked);
OmcKitMenu::WaitForCode();
OmcKitMenu::Stop();
// Each frame the game reads its status:
const OmcKitMenu::Status st = OmcKitMenu::State();  // write st.phase and st.text in the game's format
```

Once `State()` is Connected the kit plays the match as it does from the menu bar: the module's hooks
take the setup. What stays the fork's is the game-specific part: where its menu's requests and status
live in memory, its mode numbers, and the setup its own screen needs to go into the match. Not played
yet: no match has run through `OmcKitMenu`.

## How it works

- `PatchHooks` picks the module for the running game (`Plays`), makes the driver from its `Configure`,
  and puts its hooks in the kit's HLE slots (Dolphin's JIT doesn't tell a hook its address, so each
  address gets its own slot: 12 that run before an instruction, 4 that replace one). Replace hooks go
  in only once the game's code is loaded.
- At the module's frame boundary the kit asks the module where the game is: in its menus (the driver
  keeps meeting and picking), holding at the start (held until both sides are ready, then the
  countdown runs on the module's pads), or at a match frame (the kit feeds the plan: it waits for the
  other side's input in delay mode, or saves, loads and resimulates through the fork's RollbackPort).
- The driver's callbacks (picks, setup, load, barrier, start, hash, over) are the module's, run on the
  CPU thread. One lock covers every driver call; the network thread only polls.

## Adding a game

A module is one class in `profiles/<Name>.cpp`, implementing `OmcProfile.h`, ending with
`OMC_KIT_PROFILE(<Name>)` at global scope. It talks to the emulator only through `Guest` (memory),
`Cpu` (registers at a hook) and `Kit`. Modules that port GPL code are GPL-2.0-or-later, like the forks
they compile into; the kit itself is MIT OR Apache-2.0. Shared GPL helpers that are not modules live in
`gpl/` (the Wii SD card reader and gameplay fingerprint, from Orca), which `omc_kit_attach` adds when
the fork has `Common/IOFile.h` and then defines `OMC_KIT_CARD=1`.

## Watch a saved match

### Shared replays: auto-publish, no fork lines

A match Find admits through YouGame's queue or the joint pool publishes its
[public OMR](../../docs/ARCHIVE.md) with no fork lines (staging only, Not tested
yet with live players):

- When `Options::archive` is unset, the kit builds the policy itself from the
  admission: this profile, the match's mode (the profile's own queue mode, else
  the ticket's), minor 4, public audience, sharing on. Its own declaration is the
  SHA-256 of `["omc-kit-queue-declaration-1","<profile>","<mode>"]`. Find sends
  it in [HELLO field 6](../../docs/ARCHIVE.md#queue-seat-declarations) and uses
  the other seat's digest in host, guest order. Older kits use the same queue
  declaration for both seats.
- The setup must pass the same validator as Watch: `WatchBuild::safe_setup`, or the
  built-in `brawl-pplus@0` check (P+ and Brawl Online). Anything else publishes
  only the result.
- The kit hands its signed vote and the public file to YouGame Native's
  `yg_online_archive_vote` (v0.1.13 or newer). The library confirms the receipt,
  trades votes and sends the file only once both peers signed, retrying on its
  own. An older library publishes nothing and the kit logs one line.
- Check `Matches/<match>/<seat>/match.log` under the game's data root for the
  HELLO verdict, compared and equal checkpoint counts, end reason and built-in
  archive outcome. `PENDING (queued)` means Native accepted the handoff. Only
  the replay service can confirm that both votes arrived and the file is live.
- Friends, rooms, invites, codes and a fork's own `OmcKit::Matched` never publish.
  Either peer vetoes by not signing (an older kit, a fork archive with sharing
  off). YouGame publishes only for a listing whose declared mode allows it
  (`shareReplay` omitted or true), else the result alone.
- A fork that sets `Options::archive` keeps full control, as before. An archive
  built against the older header (size `OMC_ARCHIVE_SIZE_V1`) still uses `post`.

Use the same hooks as live play, including both SI ports for Project+. Watch runs
offline from a fresh boot. The game can offer its own Replays menu even without
YouGame installed. [watch.cpp](examples/watch.cpp) shows the calls in context.

1. **Use one data root.** Set `"args": ["--user", "{data}"]` or use `{data}/User`
   alongside the normal launcher arguments. The kit derives the root from Dolphin's
   user folder and sets it in yougame-native before starting the client or
   requesting a match. Standalone Dolphin keeps `Online/` under the active user
   folder. BO uses that folder itself. No Qt path variable or Core setter is needed.
   For a custom root pass the same absolute UTF-8 path in `Options::data_dir` and
   `EnableWatch` before the first Poll or AppPad. An explicit
   `replays_dir` wins, so keep it aligned or omit it. The kit writes one uniquely
   named `Replays/*.omr` per finished live match alongside its private evidence in
   `Matches/`. No manual copy or upload is needed.
2. **Declare the format.** Ship `yougame-replays.json` beside the executable,
   separate from `yougame-native.json`. A listing's `native_replays` takes precedence.

   ```json
   {"folder":"Replays","match":"*.omr","format":"omr","open":["--omc-replay","{replay}"]}
   ```

3. **Qt forks with a scoped [Boot](OmcKitBoot.h).** With existing launcher and
   connection functions this takes about five integration lines. The P+ live
   example needs no changes (100 fork lines, delta 0). BO can keep
   `BootBrawlOnline` and remove its extra replay-root setup (about 16 lines).

   ```cpp
   #include "OmcKit.h"  // Main.cpp
   if (!OmcKit::ParseWatchArgs(argc, argv)) return 1;  // before Qt
   if (OmcKit::Watching() && !boot) return 1;          // after normal Dolphin argument parsing
   OmcKitQt::InstallWatch(this, [this] { BootOffline(); }, {DropConnections, "omc-0-pplus"});
   if (OmcKit::Watching() && !omc_guard.installed) return;  // EmuThread, after Boot
   ```

   Install once in MainWindow before AddMenu. The constructor boots the normal
   launcher for a command-line replay. For an idle request, `BootOffline` starts
   the same game synchronously and can return early on failure. Drop retained room
   connections in `DropConnections`. The remaining Hooks fields are the netplay key
   and engine release. Omit unknown fields. The kit owns the timer, idle callback,
   offline Attach, completion, stop and cleanup. Keep fork-specific clients and
   competing input hooks out of Watch. BO also needs its own `Watching()` guards
   on the two mailbox callbacks, room boot wait and shared-search timer. Those
   guards and any new launcher code are separate from the five integration lines.

   **Keep the mod's normal boot path for both Watch entry points.** For Project+
   this means the Netplay Launcher DOL with the same SD card and the player's
   disc as `DefaultISO`. Booting the ISO directly skips the mod. The Qt callback
   handles idle requests and app-launched shared replays. For file playback,
   `ParseWatchArgs` removes only `--omc-replay <file>`. Dolphin gets the
   original `-e`/`--exec` or positional game paths and all other arguments
   in order. No extra fork code is needed to boot the launcher. Both Watch
   paths reject save states (`-s`/`--save_state`) and movies (`-m`/`--movie`).

   If a fork redirects startup, declare its route to offline Versus in the game
   profile. For example, the [BO profile](profiles/BrawlOnline.h) backs out of
   Online and selects Group → Brawl. The shared replay script then drives both
   controllers through character and stage select and applies the recorded setup.

4. **Other frontends.** The app adds two arguments after the normal ones.
   Call the parser with UTF-8 arguments before Qt, Dolphin or online startup.
   It removes the pair, keeps paths with spaces intact and loads a checked snapshot.
   For a game menu, display `row.filename()` for each path and pass the selected
   path back unchanged. Stop and detach any previous emulation first.

   ```cpp
   auto launch = OmcKit::PrepareWatch(argc, argv);       // app or ordinary startup
   // Alternatively, from the game's Replays menu:
   auto rows = OmcKit::ListReplays(data);               // excludes YouGame Opened/
   if (selected < rows.size()) launch = OmcKit::PlayReplay(rows[selected]);
   ```

5. **Manual boot and finish.** Handle each entry point the same way. These example
   callbacks stand for your existing error display, boot, and shutdown functions.
   Pass this boot's launch choice to the boot helper. A normal `PrepareWatch`
   (no replay flag) or a live `Install` clears any unattached selection. If a
   replay boot fails or is abandoned, call `Detach()` even before Attach.
   On Normal keep your existing startup. On Watch skip your own online client,
   Find menu, recording, movie and competing pad hooks. Boot the linked launcher
   normally including the kit's HLE, Pad and SeatPorts hooks. Use the same
   `game_dir` and `engine_release` as live play. Keep a frontend timer running
   during loading and playback. Stop the timer on completion before requesting
   shutdown, then call `Detach()` as in step 3 of the boot instructions.

   ```cpp
   if (launch == OmcKit::Launch::Error) return ShowError(OmcKit::WatchStatus().reason);
   if (launch == OmcKit::Launch::Watch) return BootOffline();
   // In BootOmc, before the usual Install:
   if (launch == OmcKit::Launch::Watch) return OmcKit::Attach(options);
   // In the frontend timer:
   if (auto s = OmcKit::WatchStatus(); s.Done()) {
     StopTimer();
     ShowMessage(s.reason);
     RequestStop();
   }
   ```

**Watch from the app while Dolphin is open.** At startup, opt in with the same
data root, this native package's build ID and
SHA-256, its netplay key, the engine release and your offline boot function.

```cpp
OmcKitFind::EnableWatch({data, build_id, sha256, netplay_key, engine_release}, BootOffline);
```

Qt's `InstallWatch` already does this. After `ParseWatchArgs`, early polls and pad
reads defer client startup until registration or one second after the first
request, whichever comes first. The next request starts the client. A registered
client sends `replays` in hello and in its first caps line. Registering later
sends a single replay-only caps line immediately. Older apps ignore that update,
so keep the Qt calls in the order above. A custom data root still needs to be
set before the first native session.

Leave the build ID and SHA empty to read
`YOUGAME_BUILD_ID` and `YOUGAME_BUILD_SHA256` from the app. Missing values fall
back to the app's hello (`build.id`, `build.sha256`, or the corresponding flat
camelCase or snake_case fields). An explicit value wins. A replay offer cannot
supply the running identity. Without a build ID the kit claims nothing.
If you own the SDK client, assign the return value to
`config.on_replay_request` before `yg_init`. Keep polling on the menu and during
Watch. The kit claims only `omr` files at the
idle frontend with emulation stopped and no search or Watch in progress. The ID
and every supplied compatibility field must match. Files above the app's 8 MiB
limit (5 MiB on the local channel to fit the encoded reply) and other unclaimed
requests keep the `--omc-replay` launch path.

The kit selects the returned bytes in memory, then calls
`BootOffline` on the polling thread with Watch already selected. Use
`Launch::Watch` for this boot. A read failure leaves the menu open and reports
one message through `SetNotice` (handled by the Qt menu).

**Watch a shared replay.** When Watch starts a new copy, the app sets
`YOUGAME_WATCH_SHARED=shared:<32 lowercase hex digits>` for that launch only
and pre-claims the ID on that copy's connection. Keep the usual launcher
arguments. `ParseWatchArgs` moves the game paths out of Dolphin's arguments
into `OmcKit::WatchTargets()` to prevent automatic boot. `Watching()` stays
false until verification, so the startup guard above lets the window open.
A word after an unfamiliar option stays with that option. Use `-e` or
`--` before an ambiguous game path. A malformed ID leaves startup alone.

After `InstallWatch` registers the offline launcher and the client starts,
`Poll` calls `WatchShared` once. The kit's stdio client sends the preclaimed
read alongside hello. Waiting for the page to answer hello can outlast the
app's three-second claim. Only a verified reply selects Watch and calls the
same offline launcher used for idle requests. A callback that chooses among
games can read the saved UTF-8 `-e` paths with `OmcKit::WatchTargets()`.

**While Watch opens.** Only a new app-launched Qt copy keeps “Opening replay…”
over Dolphin's boot and menu navigation. A native child follows the render
surface without changing its geometry or visibility. It stays up through
Stage Select and the countdown, even if the driver already reports playing.
The first recorded frame sets the timestamp for revealing a fresh image.
Older forks without video events reveal the game on that frame. Stop,
a failed or abandoned launch and a 90-second upper bound also clear the cover.

**When Watch ends.** For a new Qt game launched with `YOUGAME_WATCH_SHARED`
or `--omc-replay`, the kit stops emulation and shows “Replay finished” or
the playback error for about three seconds. It then shuts down the client
and exits with code 0, returning the player to Watch again in the app.
Stop still works immediately. A replay selected from the game's own menu
or accepted by an already running copy returns to the game frontend.

If a shared replay fails verification before boot, the kit discards the
paths and ignores fallback offers for that launch. Qt keeps a plain notice
in place of the game list. Close the window
and choose Watch again to retry. The kit writes one `[omc-kit] WatchShared
failed` line to stderr naming the failed check, without replay or player data.
Ordinary idle copies can still take offers.

For a game's own list, after `EnableWatch`, pass the selected entry's
`shared:<32 lowercase hex digits>` ID to `OmcKitFind::WatchShared(id)`. True
means the read was queued. Keep polling. App offers with a shared ID use the
same verifier. A bare `build=shared` file cannot be opened from disk because
it lacks the evidence.

Before boot the kit checks the requested match, public sharing policy, engine
release, file digest, voucher-free complete receipt and both session signatures
with `omc_archive_verify`. The verifier checks the canonical projection,
including setup, inputs, result and checkpoint order. For profiles other than
`brawl-pplus@0`, supply `WatchBuild::safe_setup` to recognize the profile, mode
and safe setup encoding. A missing or invalid proof leaves the menu open with
“Couldn't verify this shared replay.” Playback still compares every recorded
checkpoint with the running simulation.

The pinned YouGame Native v0.1.24 returns the evidence from
[YouGame #6090](https://github.com/yougame-co/YouGame/pull/6090) and reads the
OMR0 `HEAD`, length and payload at byte offsets 4, 8 and 12 as written by
[the recorder](../../src/record.c) (fixed in YouGame #6097). The
[offline fixture](../../tests/dolphin_find/fake_watch.py) supplies the evidence
from two local drivers.

`WatchStatus()` returns `phase`, the game's `frame`, the number of matching
`checkpoints` and a plain `reason`. The phases are Idle, Loading, Playing,
Complete, Error and Cancelled. `Leave()` cancels. After `Detach()` select another
replay or start a normal game. Dolphin keeps its own pause and speed controls.
There is no seeking.

Watch needs a matching profile, mode, nonzero gameplay fingerprint, engine release,
setup and controller layout. An unknown release matches only another unknown.
The profile drives the menus, applies the recorded start at the barrier and plays
all recorded pads. Watch compares the starting state before input, each recorded
checkpoint, and the final frame, state and input hash when the file has a result.
The first mismatch ends playback. Watch creates no recording or receipt. Reserve
`OMC_REPLAY` and `OMC_OUT` for the conformance harness below.

## The playback check

`omc kit <adapter> --playback <folder> --build <name>` replays a folder of recordings on this build and
writes `playback.json` ([docs/PLAYBACK.md](../../docs/PLAYBACK.md)). Put it at
`<data_dir>/Playback/playback.json` and `SelfTest` reports when it didn't pass.
