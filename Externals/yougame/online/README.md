# yougame_online: online play in the game's own process

For a game the player starts themselves. The game keeps using `yougame.h` and `yougame_net.h`, and this library makes
its rooms connections and direct links whether the YouGame app is open or not, so the game has one path, not two.
With no app open it also answers the rest itself:

- **Sign in** opens YouGame's existing sign-in page in the player's browser. The sign-in is kept in the operating
  system's credential store, per site and game, and survives a restart.
- **Player identity**: `playerSeat` signs a session delegation with a key kept per site, game, profile and account in the credential store (a separate guest key when signed out). A voucher is optional: at most three seconds waiting for the site, then play without one. Ask once after the player signs in and a match finds it ready; it renews itself.
- **Match results**: `matchReceipt` sends a match's signed result to the public results log, signed in or not.
- **Online play**: the match ticket, the queue and room connection, and direct links (the app's own link code,
  `desktop/native/link`, compiled in).
- **Together**: party and lobby snapshots and live pushes, Ready, presence, party searches, lobby seats and host,
  match call-ups, and party and game chat. Uses the game's sign-in and rooms' game sockets; renews connections before
  the old ones close, and discovers parties made later in the browser. A `sit(true)` joins the party's existing lobby.
- **Replays**: finished replay files go to the match from a signed-in stand-alone run (see below).
- Everything else the app does (the in-game menu, friends, invites, ...) is refused with `notYet`.

With the app open, the app answers everything but the connections: the player needs no browser sign-in, and parties,
invites, voice and the in-game menu work as in any other game. It tells the library when to close the connections (the
player changed, or YouGame stopped the game's online play). An app older than this makes the connections itself, as
does the app for a game started by its Play button.

Windows, macOS and Linux. Whole matches have been played with it on Windows; parties, lobbies and chat are not tested in
a game yet, and neither is any game on macOS or Linux; there, the library's own checks pass (`posix_smoke`, below).

## Add it

1. `node bundle.mjs <game>/third_party/yougame/online` writes a source bundle with everything it builds from.
   `yougame.h` sits in the folder above it.
2. `add_subdirectory(third_party/yougame/online)` and put `yougame_online.dll` next to the game's program.
   - macOS: `libyougame_online.dylib`, next to the program or in the .app's `Contents/Frameworks`, signed with the game.
     Build it for the same processors as the game (`CMAKE_OSX_ARCHITECTURES`).
   - Linux: `libyougame_online.so`. Building needs libcurl's headers; the game itself links `-ldl` on glibc before 2.34.
3. `#include "online/yougame_online.h"` and `config.host = yg_online_host();` before `yg_init`.

Leave the library out and the game works as before: online play then needs the app.

On macOS the sign-in is kept in the keychain, under "YouGame online play". On Linux it is a file only the player can
read, in `$XDG_STATE_HOME/yougame-online` (`~/.local/state` when unset).

Tests that need no Windows and no network: `bash tests/run.sh`. On macOS and Linux, configure with
`-DYGONLINE_POSIX_SMOKE=ON` and run `./posix_smoke` in the build folder: it talks to staging and never touches the keychain.

Together uses the same `yg_call("together", ...)` requests and `on_line` pushes as the app; `yougame.h` needs no change.
Its hello answers the protocol's `{ v, level, ops, kinds, party, lobby }`. Only a level-2 subscriber gets the kinds it
listed, plus `stopped`. `open`, `watch`, `start` and `share` answer `unsupported` on this sign-in. Game chat reads the
site's history cursor after a reconnect and while listening; old lines before the first read stay quiet. Party chat
arrives live, but missed party lines cannot be recovered yet: `GAME_ROUTES` permits only POST for party chat and the
game-pass response supplies no history. No pass or socket URL is logged or stored between connections.

The app's main hello currently has no `together` advertisement to copy. This library exposes the protocol's
`{ v, level, ops, kinds }` descriptor there while signed in; its `together` hello matches the page's answer above.

## Replays

With a nonempty `YOUGAME_TEST_LABEL`, set `YOUGAME_TEST_FAIL_REPLAY_UPLOADS` to 1–9 or 99 to fail that many standalone uploads offline per process. Unset it on relaunch to test recovery.

A signed-in copy started on its own sends finished replay files to its match room. The listing's
`native_replays` comes from `/oauth/game-client?game=<slug>`. For older sites without that field,
`yougame-native.json` may supply the same declaration. An explicit `null` disables it.
Timeouts, 429 and 5xx responses retry with backoff before using any local fallback.

```json
{
  "replays": { "folder": "Replays", "match": "*.slp", "format": "slp", "live": true },
  "replays_dir": "User"
}
```

`folder` is relative to `{data}`, validated exactly as the app's `cleanReplaysOpt`. The library
chooses `{data}` in this order.

1. An explicit `replays_dir`, absolute or relative to the executable.
2. The active profile directory supplied by the game.
3. `YOUGAME_DATA` (the app's per-game data folder), then the executable's folder.

For a portable or launcher-selected profile, call `yg_online_replay_root(path)` before `yg_init`
or the first match request. Pass an absolute UTF-8 path or `NULL` to clear it. This header helper
looks up the optional C export `void yougame_online_replay_root(const char *path)`. It does
nothing on older libraries. Calls during an active session or shutdown are ignored. The override
changes only the replay scan root. The working directory is never a fallback.

The online loop waits two seconds between scans of real folders for regular, single-link files
with matching names. It checks creation time against library startup (one second of clock slack)
or a later sign-in (no slack). Without a creation time it skips files present at the first scan.
After a delayed declaration, creation and last-write times preserve the match window.
A new file can reuse a previous filename. Completion is three seconds
without a write after `match_over` or room closure, sixty seconds otherwise. Each file can use
up to 8 MiB including stream framing. A temporary read failure gets up to five attempts.
There is no per-run recording limit. No live streaming, even with `live: true`.

Generic files do not identify the process that wrote them. Each copy registers its replay data
directory before requesting the recording declaration. If copies overlap in the same directory,
new recordings there stay local, even if one copy exits between scans. When only one copy
remains it takes a new baseline. Previously journaled files can still be recovered. Use a
different data directory per simultaneous copy to record both.

The room is the connected match room, else the last one closed within fifteen minutes. A
finished-file ticket uses the library's sign-in (with `record_build`, the copy's native build id,
when the site named one), then the whole file goes to the answer's rooms host.

A file written with no room waits for its match's receipt (a queue or direct match whose signed
result the library logs at `/api/results/receipts`). Only the receipt of the match that just ended
claims a file (the game's `receipt`, or a receipt file that match left); leftovers from earlier runs
claim nothing. It claims one file: of those there when the match ended, the newest that grew in the
30 s before; else the first to appear within 30 s after. Files over 8 MiB less 64 KiB are skipped. Three seconds after its last
write it goes to `/api/replays/standalone?slug=&receipt=<id>[&build=]` with the library's sign-in;
the seat's voucher normally proves the sender played. A signed-in test build instead uses a
separate guest key for each account, game profile and build. Its `testReplaySeat` flag permits
recording. The key signs the exact receipt and file for upload only, never a voucher request.
The loop derives the final receipt
ID from the signed body without vouchers, so it can journal the file before the results log
answers. The signed result itself goes into a separate private queue for the site, game and
account, with up to 64 slots of 32 KiB each. A successful results-log reply clears the slot.
A later launch retries outstanding results even if the original driver callback never reached
the network. A `no_receipt` reply retries in the same session after ten seconds, then with backoff.
The original watcher can bind a later result for that match even after a temporary error or
a further write. Another result for an already claimed match cannot claim the next file. Receipt uploads always leave the local file
in place. A file no receipt claims within ten minutes of its last write is skipped. App Play
runs (`YOUGAME_GAME` or the stdio app relay) leave recording to the app.

As in the app, the library removes an unchanged local replay only when the game declared
`match_over`, the room ticket says `local: false` and the upload succeeds with `ok: true, kept: true`.
A quiet file or a closed room alone never qualifies. On a later launch the journal must also
confirm the match ended and the file must still match its recorded size and SHA-256. Only the
new ticket and upload response count. Once removal is authorized, the library saves deletion-only
work before trying to remove the file. A blocked deletion retries without another upload or ticket.

Before sending, the loop claims the file under a journal lock and saves the attempt and retry
time. If the write fails the upload waits. A later launch checks the current recording declaration,
account, folder, filename, file identity, size and SHA-256 before asking for a fresh ticket or
using the original receipt id. It skips missing or changed files. An inaccessible file stays pending. A different account leaves
the entry pending. A signed-in test build journals the scope hash needed to find its guest key again.
Explicit guest searches never enter the journal and can only upload in the current run.
Sign-out and shutdown cancel transfers. Orderly close checks the driver's final link and callback
notices before cancellation. File-based receipts remain for the next idle sweep. Final capture
retries a busy journal within one 250 ms budget. The caller waits at most three seconds for the
online worker, including any sign-in refresh. A crash, unavailable declaration, full result queue
or blocked storage can still prevent capture.

The journal is keyed by a hash of site and game in `YOUGAME_DATA/.yougame-online` when set.
Otherwise it uses the user's `yougame-online` state folder (Local AppData on Windows, Application
Support on macOS, XDG state on Linux). Version 2 is checksummed JSON, capped at 64 KiB, 64 files
and seven days. It reads version 1 and hashes account IDs, folders and filenames on write.
It stores no replay bytes or credentials. Completed entries retain the file identity, digest
and start time. When a signed result is available they also retain the account and match hashes.
The journal lock protects both checks so copies sharing a journal can recognize the same
match even with different replay folders or result bytes.
The original build and file start time travel with the retry. Room requests can retry a 429 or
503 twice. Standalone rate limits delay all new and pending uploads sharing the journal.
The first reported temporary failure allows a retry at the next launch. Other in-session retries,
interrupted and repeated attempts back off from one minute, respecting longer server delays.
A finished ticket is available for up to 15 minutes after leaving. A `not_seated` ticket refusal
leaves the file pending for a later launch at least a day away.

Offline checks in `bash tests/run.sh` use real POSIX temp folders and handles and fake site and rooms
answers. The Windows replay path uses pinned Win32 handles and rejects junctions and reparse
points. The replay recovery checks have also run offline against Win32 with MSVC.

## Find a match without game-specific YouGame UI

`yg_online_match()` loads the library from the same executable folder / app Frameworks folder as
`yg_online_host()`, and returns NULL when it or its match entry is absent. It also works without
`yg_init`: the library owns its client, sign-in, queue, room and polling loop. A game already using
`config.host = yg_online_host()` keeps doing so; both clients share the existing Host/Rooms/Links.
The private client uses the header's authenticated app channel, with its own ids. Its requests go to
an open app, or the existing host when no app answers. Its answers and connection pushes do not
reach the game's callbacks. It never takes the game's stdin/stdout channel.

The additional exported C entry is `const yg_match_api *yougame_online_match(int version)`;
versions 1 through 3 are supported, other versions return NULL. `yg_online_match()` asks for
version 3, then 2, then 1. It copies only the older table's prefix. Check for NULL before using
`hold` (absent in versions 1 and 2) or `next` (absent in version 1). The complete C table is:

```c
typedef struct yg_match_api {
  void (*find)(const char *mode, const char *target_json);
  void (*cancel)(void);
  int (*take_match)(void *buf, size_t cap);
  int (*link)(void *out_link_struct_of_4_members);
  int (*status)(char *buf, size_t cap);
  void (*receipt)(const void *bytes, size_t len);
  void (*match_over)(void);
  int (*next)(yg_match_event *ev, void *link_out); /* version 2 */
  void (*hold)(int paused);                       /* version 3 */
} yg_match_api;
```

Entry modes (`YG_MATCH_MODE_QUEUE`, `_FRIEND`, `_ROOM`, `_INVITE` in `yougame_online.h`; any other mode fails at once, with no sign-in, and the log names it): `find("queue", "{}")`; `find("friend", "{\"name\":\"Ada\"}")` (both
players name each other); `find("room", "{\"room\":\"abcdef\"}")`; or
`find("invite", "{}")` for the app's friend picker. The picker requires an app that supports
`mpFriend`; without one, status contains the host's existing refusal. Named-friend matching and
joining a room also work without the app. A signed-out standalone search opens the existing browser
sign-in and resumes automatically. To search silently, pass `"ask_sign_in":false` in the target.
A signed-out refusal then ends the search without opening a browser. With the match API enabled,
the library handles the app's launch room once and explicit `join` pushes even before the first
Find. `cancel()` and `match_over()` both leave the search/room.

A game searching another queue at the same time can call `m->hold(1)` to pause this queue
and keep its place, then `m->hold(0)` to resume. The pause survives a reconnect. After this
queue accepts a proposal, `status` and `next` report `proposed` until it falls through (`queue`)
or the room starts (`room`).

At startup keep the table; the menu calls `find`; every frame polls for a ticket. For example, C++
glue around an existing libomc driver (its own configuration/frame hooks are unchanged):

```cpp
const yg_match_api* m = yg_online_match();
// Find action, or an existing menu row:
if (m) m->find("queue", "{}");
// Existing driver's omc_drv_host.receipt callback, installed when creating it:
// [](void*, const uint8_t* p, size_t n) { if (m) m->receipt(p, n); }
// Each frame, including menus/loading:
char ticket[8192];
omc_link link{};
if (m && m->link(&link))
  omc_drv_link(drv, &link);             // before the ticket; driver owns done()
int n = m ? m->take_match(ticket, sizeof ticket) : 0;
if (n > 0) omc_drv_ticket(drv, ticket, n);
// Cancel action: if (m) m->cancel();
// The driver's match ended: if (m) m->match_over();
```

`take_match` returns the exact byte length, copied once, without a terminating NUL; 0 means pending,
-1 failed (read status), -2 insufficient capacity (ticket retained; status explains). `status`
writes a complete NUL-terminated JSON object: `{"phase":"idle|signing_in|queue|proposed|room|matched",
"text":"player-facing words","error":"when something failed"}`; once matched it also has
`"opponent"`, the room's name for the other player (`""` when the room gave none: show the game's own). It returns the byte length
excluding NUL, or a negative required capacity including NUL. A game can use its existing notice
widget for the text. The library adds no Qt dialog or game-specific menu.
Call `link` before `take_match`; the ticket stays pending until the link has been handed over.

`link` returns 1 and fills the **four members of `omc_link`**, once per match, or returns 0:
`void *ctx; void (*send)(void*, const void*, size_t); size_t (*read)(void*, uint8_t[1200], uint32_t wait_us);
void (*done)(void*)`. Sending never waits; full rings drop a packet. Reading waits at most the given
microseconds. The driver calls `done` exactly once after its last read/send, even if it refuses the
ticket. Context and mapped ring stay valid until then, including after cancellation, another find,
or host shutdown. A new match waits for the previous driver's link to be released. App links use
its ring; standalone links use the existing `links.cpp` engine, for either direct or relay paths.

All table methods are safe from the game's frame/driver thread. Calls copy their arguments and post
work; polling reads mutex-protected snapshots. Network, sign-in, app waits and receipt retries run
on the library's loop. The driver may overlap one sender with one reader, as in BO's link contract.
No game calls `set_join_code`, supplies a port/address, parses rooms JSON or handles queue messages.
Player 0 generates 32 CSPRNG bytes and the room's existing `code`/`got` exchange gives both copies
the same secret. Queue searches use proposals/accept/go, hold the search for the 90-second grace,
and report failed starts before searching again. For up to 20 seconds after a disconnect,
both signed-in and guest seats request fresh tickets for the same room and session. Only the
room's welcome completes a reconnect. The held socket stays until its grace expires, a receipt
arrives, or the driver finishes. A link failure during
that grace, or `match_over` before a receipt, reports `didnt-start`; explicit Cancel does not.

### Version 2: one call while waiting

`next` replaces polling `status`, `link` and `take_match`. Call it every frame (or from a timer) with
the same `yg_match_event`; it returns `ev->kind`:

- `YG_MATCH_NOTHING`: nothing new.
- `YG_MATCH_STATUS`: the phase or text changed. `ev->text` is plain UTF-8 for the game's notice
  widget, as is ("" means nothing to show). No JSON to parse.
- `YG_MATCH_READY`: a match. The link (`*link_out`, an `omc_link`) and the ticket (`ev->ticket`,
  `ev->ticket_len` bytes) are handed over together, once. The next call wipes the ticket.
- `YG_MATCH_FAILED`: the search ended without a match, once per failure; `ev->text` says why.

`ev->phase` (`idle`, `signing_in`, `queue`, `proposed`, `room`, `matched`) and `ev->text` always hold the
current state. The driver's `done()` on the link ends the match here too, so the game needs no
`match_over` (version-1 libraries need it; calling it anyway is harmless). Receipts need no game code
either when the driver writes them as files: libomc's driver without `host.receipt` saves each one
as `<data dir>/Receipts/*.receipt`, and the library uploads and deletes them (right as the match
ends, then while no match is starting). The data dir is `omc_data_dir` in `yougame-native.json`,
else `$OMC_DATA_DIR`; use the same folder as `omc_drv_config.data_dir`. A file YouGame refuses three
times is left where it is.

```c
const yg_match_api *m = yg_online_match();
static yg_match_event ev;
/* Find button: */ if (m) m->find("queue", "{}");
/* Each frame: */
omc_link link;
if (m && m->next && m->next(&ev, &link) == YG_MATCH_READY) {
  omc_drv_link(drv, &link);
  omc_drv_ticket(drv, ev.ticket, ev.ticket_len);
}
show_notice(ev.text);
/* Cancel button: */ if (m) m->cancel();
```

### Configuration and ticket

Read from **`yougame-native.json` beside the executable**, never the working directory:

```json
{
  "slug": "your-game",
  "staging": false,
  "pool": "your-compatible-builds",
  "version": "1.0",
  "omc_profile": "your-game@0",
  "omc_fingerprint": "64 hex characters, when the game has a fingerprint",
  "omc_data_dir": "the driver's data folder (optional; $OMC_DATA_DIR otherwise)",
  "copy_build": "the name and version your omc HELLO gives, e.g. \"Brawl Online v0.2.15\" (optional)"
}
```

`copy_build` (at most 256 characters) and the program's own SHA-256 (the library sends it, or the app when it is open) only label
the seat in the pool's build-pair record; they never decide who plays whom.

A build that declares its online `modes` names each mode's pool inside it
(`"modes": [{ "id": "unranked", "players": 2, "pool": "omc-0:pplus" }]`): a search joins the pool of the
mode it asks for (`mode`, default `unranked`), and the top-level `pool` is only the fallback for a mode
without one. A find target's own `pool` overrides both.
`omc_pool` aliases `pool`; `omc_profile` aliases `profile` (default `slug + "@0"`). Set the profile
to the same value as `omc_drv_config.profile`, e.g. `brawl-pplus@0` for Brawl. Each find's target can
override these keys, plus `seats` (default 1), matchmaking `mode` (default `unranked`) and `ranked`
(default false), alongside its `name`/`room`. Slug, staging and version overrides reconfigure the
shared online session before searching; while the game's host is open, only a staging change rebuilds it.
When the YouGame app launches the game with `YOUGAME_STAGING=1`, staging takes precedence over the game's host argument, find target and configuration file.

Match tickets and friend rooms use the selected mode’s `players` (2–8) from `yougame-native.json`, or 2 without
`modes`. If there’s no `unranked` mode, an omitted `mode` selects the first declaration. The minimum defaults to
the total. A local declaration with `minPlayers` allows a find target to choose `players` from that minimum
through the declared total. Published native modes currently require the exact total. `seats` (default 1) sets
`OMC_SEATS` for this computer, while `seatsPerComputer` sets the lobby’s `maxLocalPlayers` and defaults to `seats`.

To choose the same app channel and feedback site before `yg_init`, include `yougame_online.h` and set
`cfg.staging = yg_online_staging_resolve(-1);`. Keep `yg_config.staging` itself at 0 or 1.

The wrapper looks up the optional C export `int yougame_online_staging(int requested)`. It returns
1 for staging or 0 for production without starting a session, opening a connection or logging.
`YOUGAME_STAGING=1` wins. Otherwise pass 0 or 1 to choose explicitly, or -1 to read `"staging"`
from `yougame-native.json` beside the executable (default 0). If the library or export is missing,
the wrapper still honors the app and explicit requests, but skips the file and defaults to 0.

The compatibility pool goes into the existing ticket's
`lobby.compatibility`; the site still chooses the queue. When a legacy game supplies its slug and
version through its normal hello and the file omits them, those supply the defaults.

One serializer writes `NAME=value\n` ticket bytes for `omc_drv_ticket`: `OMC_SECRET`,
`OMC_MACHINE` (0 hosts, 1 joins), `OMC_TICKET_ID` (room id), `OMC_MODE` (ticket queue, else find
mode), `OMC_SEATS`, `OMC_PLAYER_NAME`, and when present and valid `OMC_FINGERPRINT`, `OMC_IDENTITY` and
(only beside an identity) `OMC_VOUCHER`, the site's voucher for seat 0, and `OMC_EQUIV` when the
site signed an equivalence group for two different builds (comma-separated 64-hex fingerprints,
ascending, at most 24; sent only when exactly valid, since libomc refuses a whole ticket over one bad
`OMC_` line). Needs a current libomc
driver: older drivers cap ticket values at 255 characters and drop the
identity.
With this link it omits `OMC_PEERS`, `OMC_RELAY`, `OMC_RELAY_KEY` and `OMC_UDP_PORT`. It never
changes the process environment. No identity line means the driver uses its guest identity.

`OMC_MODE` is YouGame's queue name, not your game's rules. libomc's driver uses it as the match
mode when the game sets none (`omc_drv_config.mode`), and both copies must agree on it. A game whose
setup only accepts its own mode names (for example `"1v1"`) sets `mode` itself.

The library's log (sign-in, match refusals, receipt uploads, link events; never a token, code,
ticket or address) normally goes to the game's YouGame channel, which a game using only the match
API doesn't read. Set `YOUGAME_ONLINE_LOG=stderr`, or a file path to append to, to see it.

Signing in from a copy run on its own: the status text always carries the sign-in page and code,
even when a browser was asked to open, since a copy with no screen (ssh, headless, Linux without a
desktop) would otherwise wait forever.

Identity uses the **existing launcher's format**, not an in-memory struct: hex of the session seed
(32), player public key (32), expiry (8, big-endian) and delegation (64): 136 bytes / 272 hex digits.
`playerSeat` also fetches its optional voucher; this launch format has no voucher field, so it
cannot carry that voucher into the driver. A refused/late seat does not hold play forever. The raw
signed receipt callback uses `matchReceipt`. It needs no path or sign-in.

### Match results and failures

On the local channel the in-process host accepts a signed receipt without a hello or sign-in.
The driver hands over the final receipt on the same loop turn, even if the SDK never pumps
again. The host journals the original bytes before posting them to YouGame's
`/api/results/receipts` over HTTPS without account credentials.

The host keeps up to 64 pending receipts of at most 32 KiB each for 14 days per site.
A full queue drops the oldest receipt. Timeouts, 408, 429 and server errors retry with
backoff, including after restart. If storage is unavailable, retries last only for this
session. A permanent refusal ends delivery. An interrupted submission may be sent again.

Before an automatic retry the app can receive `matchFailed` with the room, `queued` flag,
`reason` (including `link_no`, `peer_no` or `peer_silent`), text and the last direct close
code in `link` when available. Standalone acknowledges it locally. The host's `replayDrain`
acknowledgment orders earlier notices on the same loop. It does not wait for HTTP completion.

Offline checks: `bash tests/run.sh`, or `YGONLINE_SANITIZE=1 bash tests/run.sh` for address/undefined
behavior sanitizers. They cover both copies, fake app and standalone answers, the actual POSIX ring,
the C entry/loader (including an absent library), and receipt bytes. These are library checks, not
a real two-machine game/app playthrough.

For the Windows offline suites, run these commands from the library directory with MSVC and
the pinned libjuice sources available to CMake.

```text
cmake -S . -B build -DYGONLINE_OFFLINE_TESTS=ON
cmake --build build --config Release --parallel 1
ctest --test-dir build -C Release -j 1 --output-on-failure
```

### Guest search (no YouGame account)

A queue Find with `"guest": true`, in its target (`find("queue", "{\"guest\":true}")`) or in
`yougame-native.json`, searches the shared pool as a guest: no sign-in, no YouGame account, casual play only.
It is off unless the game asks for it; a Find without it is the signed-in search, unchanged. The library:

1. makes the search's session key, and has the guest player key (kept per profile, as for any seat) delegate it
   ("omc deleg1" ‖ profile ‖ session key ‖ seat 0 ‖ notAfter, 12 hours ahead);
2. posts `{ game, pool: { profile, fingerprint, mode, channel?, name? }, identities: [one seat], build?, own_mm? }` to
   `<site>/api/omc/queue`, signed by the session key in `omc-time`, `omc-nonce`, `omc-session` and `omc-sig`
   (a 401 "clock" is signed once more with the site's time);
3. opens the answered `socket` exactly as written, its upgrade signed the same way over that text (rooms' 401 "clock"
   gets the same single re-sign), and plays the queue's proposal, accept and go like any search.

It needs `omc_fingerprint` (the pool is keyed by profile and fingerprint); `pool` (or the mode's pool) goes as the
pool's `name`, and the target may add `channel` (1-32 of a-z 0-9 . _ -) and `own_mm`. Every refusal (`multiplayer_off`,
`matchmaking_paused`, `busy`, `no_game`, `no_pool`, `pool_ambiguous`, a bad signature, offline) makes the Find FAILED with
the site's words, with no retry of the refused request (a search that later loses its queue socket, or a match that
didn't start, searches again with a new request, as any search does). An agent's test copy sends `omc_agent_test`, and its run's
`YOUGAME_TEST_POOL` tag rides the user agent, which staging reads. The session key, signatures, socket and ticket are
never logged or stored. Guest lines go to the library's own in-process host even when the YouGame app started the game.

## Test-only fault switches (agent seats only)

Set `YOUGAME_AGENT_TEST=1` or `YOUGAME_AGENT_COPY=1` before launch. Other seats ignore both switches.

- `OMC_TEST_POOL_FAULT` affects the library's own HTTP and WebSocket connections to `yougame.co` and its
  subdomains. `block` fails immediately. `slow<ms>` delays each request or connection by the given milliseconds
  (1–6 digits, for example `slow3000`). `5xx` returns HTTP 503. `reset` discards replies and drops sockets on open.
  Requests the app carries and other hosts are unaffected.
- `OMC_TEST_DROP_PEER=1` fails both direct and relay setup. `2` keeps the link up and drops traffic in both directions.

Each active switch logs once per session as `OMC_FAULT pool <value> active` or `OMC_FAULT drop-peer <value> active`.
Invalid values log `OMC_FAULT pool ignored` or `OMC_FAULT drop-peer ignored` once without echoing the input.
