# The OMC Dolphin kit

Start with delay-based play by long code. Rollback can use Dolphin's own savestates
or an existing ring. Find a match also needs the YouGame online library and a listing.
The kit owns the driver, network thread, frame loop and game hooks for the module
in `profiles/` (Brawl P+ today).

Status: 12-08. Integrated from this page alone by an agent that had never seen the kit, into upstream
Dolphin: 14 lines for the core path and 4 for the menu, every file compiled (not linked or played). Played in a fork: Orca on the kit, delay-based, two AGENT TEST copies joined by code and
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
omit both `.receipt` and `.app_pad` and the Find header. Use this helper at file scope.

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
  const OmcKit::Options options{.build = "My Dolphin 1.2", .receipt = OmcKitFind::Receipt,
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

`.receipt` uploads signed receipts from a worker. `.app_pad` substitutes the
app's remapped controller on each assigned port and leaves other pads alone.
A fork calling `yg_init` itself sets `-DOMC_KIT_YG_CLIENT=OFF` and puts
`pads controls` first in `yg_config.caps`. Use `OmcKit::ClientCaps()` to include the kit's
`join` capability and, with `OMC_KIT_V4=ON`, the single token `omc1:0`. With the v4 driver
disabled, omit the token regardless of the engine version.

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
The kit alone times new live frames and never paces resimulation. Menus and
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

**Rollback.** `Attach` alone uses input delay. For rollback replace its call
in `BootOmc` with `return OmcKit::Install(options, ring);`. Without an engine,
use `return ::State::InstallOmc(options);` from [stock_ring.cpp](examples/stock_ring.cpp)
with `Core/State.h`. It uses synchronous, uncompressed whole-machine buffers.
Before enabling it, make the HLE load JIT-safe and wire replay output suppression
as in [Stock Dolphin](../../docs/KIT-STATE-RING.md#stock-dolphin-no-state-ring).
An ordinary x64 JIT load can erase the hook's return code.

Optional: a menu with `OmcKit::HostCode()` / `OmcKitFind::Join(code)`, a status line from
`OmcKit::StatusLine()`, and `OmcKit::SelfTest("1v1")` before queueing.

**Host-set rules in friends matches (Project+).** A match that didn't come from a queue offers mode
`1v1-friends`, then `1v1` (the module's `code_modes`): a join code, and a ticket whose `OMC_MODE` is
`friend`, `room` or `invite` (what the YouGame library writes for Play with a friend, a page room and an
invite) or `private` (a room code). A fork with its own Find writes one of those on its room path. A queue
ticket plays `1v1` as before. When both builds offer it, the
host's own Rules menu plays: stocks 1-99, time 1-99 minutes, damage ratio, item frequency and hazards. A
value the mode doesn't take (a time match, no time limit, handicap) plays as 1v1's, and the host's screen
says so ("Time matches aren't supported online yet; playing 4 stocks"). Against a build that offers only
`1v1`, both play the standard rules and the host is told.

**Find on YouGame**: use the shared `OmcKitFind` below (one `.receipt` in `Attach`, then `Find`/`Poll`,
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

Keep `Find`, `Search`, `Poll`, `State` and `LastResult`. Build with **yougame-native v0.1.10**
(the existing kit minimum). The Find JSON stays
`{"mode":"unranked","pool":"omc-0:pplus","own_mm":"brawlonline"}`.
`own_mm` only routes messages. Two players with the same value can match.

Install the member's [Service](OmcKitPool.h) once before the first search, on the Poll thread.
A single-queue fork such as P+ adds two lines including the header.

```cpp
#include "OmcKitPool.h"
if (!OmcKitPool::Install(service)) return false;
```

A dual-queue fork such as BO uses four lines including the header and two replacements.
The callbacks are `bool StillHere()`, `void Pause()`, `void Resume()` and `void LeaveQueue()`.

```cpp
#include "OmcKitPool.h"
if (!OmcKitPool::Install(service, {StillHere, Pause, Resume, LeaveQueue})) return false;
OmcKitPool::Busy();        // own pairing before pool commit, replaces Cancel
OmcKitPool::DidntStart();  // own go won after commit, replaces Cancel + Leave
```

Put the last two calls at the respective race sites. Pause suspends the fork's own queue.
StillHere must confirm the player is present and free before accepting. Resume keeps the
old wait on release. LeaveQueue drops that queue on pool commit. Keep polling after Busy
or Cancel so a late commit gets a single failed-start reply. The first go wins.

Those counts cover fork wiring with existing queue functions and a member adapter.
**v0.1.10 does not supply that adapter.** Implement it once for the service, using
[the synthetic adapter](../../tests/dolphin_find/pool.cpp) as a runnable example.

1. Select pool searches by mode and return the registered owner, declaration hash, region
   and rating. Return `nullopt` for ordinary Find. Describe each exact listing from verified
   declarations and local block and ping data. Use a common rating scale and include the
   mode, queue and compatible gameplay in the pool key. Keep player data private.
2. Sign with the registered member's Ed25519 signer. Post the kit's bytes unchanged to the
   [reference host](../../matchmaker/poolhost/README.md). Register the fresh alias on first
   publication. Return simultaneous offers and authenticated decisions through Read. Send
   Choose signatures to the proposer. Recover by ID even past expiry. Rooms also needs
   private player grants, signed reads and `SignedExit() == true`.
3. Load and atomically save one reservation per physical seat across restarts. Retry sends
   off the UI thread. Deliver only that claim's verified ticket and link through TakeGo.
   Commit consumes the listing on the host. A cancel withdraws it with a higher sequence.
   Run [the host race](../../kit-mm/README.md#joint-pool) before connecting a new host.

## Find and a menu, shared (OmcKitFind, kits/dolphin-qt)

The kit carries the Find glue and a Qt menu, so a fork writes none of it:

- **`OmcKitFind`** (here, no Qt; compiled by `omc_kit_attach` when the YouGame online library's headers
  are at `OMC_KIT_YOUGAME_DIR`, default `<fork>/Externals/yougame`, as `online/yougame_online.h` or
  flat): `Find(mode, target)` on the library's
  match API, `Poll()` each tick (status on the game's screen), `Cancel()`, and `Receipt` for
  `Options::receipt`.
  Find waits up to 60 seconds for the driver. It sends the driver's `omc_fingerprint` and `omc_engine_release`
  in place of stale options, omitting an unknown release. Without a fingerprint, Find omits both keys
  and HELLO still checks the release. The seat identity uses `omc_profile` and the build-pair record uses `copy_build`.
  Pass `.receipt = OmcKitFind::Receipt` to `Attach`.
- **The two codes a player types.**
  - **The room code** is the short code: 6-12 letters and digits that the YouGame site hands out (Play with a friend, invites, rooms). It joins through the YouGame library and needs a YouGame account and the internet.
  - **The long code** is the omc join code (`OmcKit::HostCode`, 63 characters). It carries the match's secret and the host's own addresses, and the guest connects to those directly over UDP. No server of ours is involved, no rendezvous or relay, and no account. So it works on one network, or wherever the guest can reach the host's own address; it does not get two players in different homes (behind their routers) together. It is also how two builds play each other during testing.
- **`OmcKitQt::AddMenu(menu_bar, main_window)`** (`kits/dolphin-qt`): an Online menu with Find a match,
  Stop searching, Play by code (`HostCode`/`OmcKitFind::Join`; an empty box hosts) and a status line, with its
  own 16 ms poll. Play by code takes both the long omc code and a YouGame room code (the short one on the
  player's screen, joined through the library's `find("room")`), and says why when a code can't join; a
  fork with its own menu calls `OmcKitFind::Join(code, &why)` the same way. An omc-client rendezvous code (`XXXX-XXXX-XXXX` or `ID@rendezvous`; the kit doesn't join those) is refused at once, with what to ask for instead. A room code nobody answers gives up after 60 seconds with the reason; with `$OMC_KIT_LOG` set, each step of a Find or Join and every reason shown is logged on stderr (never the code itself). Join only accepts the room code the site gives players; the kit never shows a player the match API's own room id to paste, and a host shows only the codes the site hands out (or its own omc code). Lines that need the player show in a message box while no game is on screen. It
  returns the menu for the fork's own items (friends, invites: `OmcKitFind::Find("friend", ...)`).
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

On Windows, Dolphin can drop its combined DirectInput keyboard and mouse if
either device fails to open. In an embedded game the kit supplies a keyboard
under the missing `DInput/0/Keyboard Mouse` name. The player's existing bindings
still apply. Only this fallback takes keyboard focus in the foreground player
box. It clears held keys on blur, hide or focus loss. A working native device
and a standalone launch keep their normal input path. No fork changes are needed.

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

For the Windows keyboard regression, configure the fork with
`-DOMC_KIT_TEST_EMBED_FOCUS=ON`, rebuild and unpack a fresh test copy. Run
`python tests/dolphin_find/windows_embed.py path/to/Dolphin.exe path/to/disc --test-focus`
with the test desktop in front. This mode simulates a missing keyboard and mouse
in the test process and posts X only to the adopted game window. It checks
Windows focus, Dolphin's render focus, the core input gate and P1's mapped A
button through press, release, hide, show, blur and refocus. It skips Find.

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
git clone --depth 1 --branch v0.1.10 https://github.com/yougame-co/yougame-native Externals/yougame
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
exercise the real v0.1.10 client against a fake app, including Watch requests.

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

**Drops.** Read `State().outcome` or, on the Find thread, `OmcKitFind::LastResult()`.
An observed proposal or room returning to queue sets `OMC_PEER_LEFT` (`peer_left`)
while the search continues. Consume it with `ClearResult()` on that thread. Native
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

[Share a public OMR after a completed match](../../docs/ARCHIVE.md) with
`Options::archive`. This optional staging integration reuses the evidence worker
and Watch recording. Private matches and modes with sharing off keep only the
result public. Not tested yet.

Use the same hooks as live play, including both SI ports for Project+. Watch runs
offline from a fresh boot. The game can offer its own Replays menu even without
YouGame installed. [watch.cpp](examples/watch.cpp) shows the calls in context.

1. **Choose one data root.** Pass the absolute UTF-8 path to the game's writable
   folder as `Options::data_dir`. For example, set `"args": ["--user", "{data}"]`
   in the app launch spec alongside your normal boot arguments, then use Dolphin's
   `File::GetUserPath(D_USER_IDX)`. Keep the string alive through Attach or Install.
   If using `{data}/User`, pass its parent instead. In a standalone build use the
   active profile folder and call `yg_online_replay_root(data.c_str())` before
   `yg_init` or the first match request (yougame-native v0.1.10). An explicit
   `replays_dir` wins, so keep it aligned or omit it. The kit writes one uniquely
   named `Replays/*.omr` per finished live match alongside its private evidence in
   `Matches/`. No manual copy or upload is needed.
2. **Declare the format.** Ship `yougame-replays.json` beside the executable,
   separate from `yougame-native.json`. A listing's `native_replays` takes precedence.

   ```json
   {"folder":"Replays","match":"*.omr","format":"omr","open":["--omc-replay","{replay}"]}
   ```

3. **Choose a replay before boot.** The app adds two arguments after the normal ones.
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

4. **Boot and finish.** Handle each entry point the same way. These example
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

**Watch from the app while Dolphin is open.** Before the first `OmcKitFind::Poll`
or `AppPad`, opt in with the same data root, this native package's build ID and
SHA-256, its netplay key, the engine release and your offline boot function.

```cpp
OmcKitFind::EnableWatch({data, build_id, sha256, netplay_key, engine_release}, BootOffline);
```

Use the native build ID, never the display label in `Options::build`. Leave
unknown fields empty. If you own the SDK client, assign the return value to
`config.on_replay_request` before `yg_init`. Keep polling on the menu and during
Watch. The kit advertises `replays` in hello and claims only `omr` files at the
idle frontend with emulation stopped and no search or Watch in progress. The ID
and every supplied compatibility field must match. Files above the app's 8 MiB
limit (5 MiB on the local channel to fit the encoded reply) and other unclaimed
requests keep the `--omc-replay` launch path.

The kit loads a temporary file outside `Replays/`, removes it, then calls
`BootOffline` on the polling thread with Watch already selected. Use
`Launch::Watch` for this boot. A read failure leaves the menu open and reports
one message through `SetNotice` (handled by the Qt menu).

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
