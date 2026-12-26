# yougame_online: online play in the game's own process

For a game the player starts themselves. The game keeps using `yougame.h` and `yougame_net.h`, and this library makes
its rooms connections and direct links whether the YouGame app is open or not, so the game has one path, not two.
With no app open it also answers the rest itself:

- **Sign in** opens YouGame's existing sign-in page in the player's browser. The sign-in is kept in the operating
  system's credential store, per site and game, and survives a restart.
- **Player identity**: `playerSeat` signs a session delegation with a key kept per site, game, profile and account in the credential store (a separate guest key when signed out). A voucher is optional: at most three seconds waiting for the site, then play without one. Ask once after the player signs in and a match finds it ready; it renews itself.
- **Match results**: `matchReceipt` sends a match's signed result to every results log the build knows, signed in or
  not, and with the app open too: YouGame's, the matchmaker's that made the match (`results` in the `OMC_SESSION`
  file), and any in `YOUGAME_RESULTS_LOGS` (receipts URLs, split by commas or spaces; four logs at most). Each copy is
  kept on disk until its log has it, and retried while the game runs and at its next start.
- **Online play**: the match ticket, the queue and room connection, and direct links (the app's own link code,
  `desktop/native/link`, compiled in).
- **Together**: party and lobby snapshots and live pushes, Ready, presence, party searches, lobby seats and host,
  match call-ups, and party and game chat. Uses the game's sign-in and rooms' game sockets; renews connections before
  the old ones close, and discovers parties made later in the browser. A `sit(true)` joins the party's existing lobby.
- **Replays** follow completed standalone Orca matches for the signed-in player.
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

Use this value for the Orca listing's `native_replays` (or the build's `yougame-replays.json`).

```json
{
  "folder": "Online/Records",
  "match": "*.omr",
  "format": "omr",
  "live": false,
  "open": ["--omc-replay", "{replay}"]
}
```

The app follows the listing for a Play launch. It can open a saved record with the optional
`open` arguments. Orca writes the file at match end, so leave `live` off. The standalone
library asks `/oauth/game-client?game=<slug>` for the folder, pattern and format. It requires
the three values above. For older sites without that field, `yougame-native.json` next to the
program can carry the same object under `replays`. An explicit `native_replays: null` turns
upload off. Both readers reject unknown declaration fields, including `local`.

The finder passes the parent of Dolphin's user directory in its host configuration.
A standalone recording requires sign-in and either an account seat or a test build's
`testReplaySeat`. The latter delegates the match with a separate guest key scoped to
the site, game, build, account and profile. The result remains unrated and the guest
never requests an account voucher. The writer reserves
a UTC `YYYYMMDD-HHMMSS-<room or local>.omr` exclusively, adding `-1` to `-99` before
the extension on collision. Live writes the signed `.omr.receipt` beside it. App Play,
locally linked app sessions, Brawl Online mode, playback and scripted runs never start
a standalone uploader.

The finder hashes the closed record's bytes and queues its notice after the result.
The online loop retries transient declaration failures and checks the folder every two seconds. It requires a match start and end,
a signed result that names the recording seat, and the writer's private filename and
SHA-256 notice after a successful close. The result and notice can arrive in either order
within 30 seconds of the end. The loop checks the sidecar against the submitted result,
and the file against the writer digest, OMR header and end marker. It refuses links,
partial writes, unrelated files and duplicate match claims. Only the OMR goes to the
replay endpoint. No transfer runs on the input or frame path.

- A room replay uses a fresh finished-file ticket for that room, including the original
  build ID when known. The limit is 8 MiB including stream framing. With the player's
  local-copy setting off, a ticket can say `local: false`. Only a successful response with
  `ok: true` and `kept: true` permits removal of that unchanged OMR. A blocked removal
  retries without another upload. The sidecar stays.
- A direct match uses the final receipt ID at `/api/replays/standalone`. The result log
  and replay can retry independently. The site verifies the player's voucher or,
  for a test guest, the seat's signature over the scope, receipt ID, file digest and
  filename in `x-yougame-test-replay`. This route
  has no local-copy instruction, so the file stays. Its limit is 8 MiB less 64 KiB.

Before sending, the library saves a checksummed journal entry under a lock. A later launch
checks the account, site, game, current declaration, folder, filename, file identity, size
and digest. A test guest retry uses the original build and the saved scope hash to
find the same key. The journal holds hashed paths and account IDs,
recording metadata and retry state. It holds no credentials, result bodies or replay bytes.
It uses `YOUGAME_DATA/.yougame-online` when set or the platform's per-user online state
directory. Under the same lock the signed match digest prevents duplicates across
different user folders sharing this journal. Limits are 64 entries, 64 KiB and seven days.
Transient failures, including a delayed receipt, retry during play. Sign-out cancels work.
On normal standalone shutdown the finder drains the final notices through the host and
shuts down the SDK. The emulator waits at most 250 ms. A crash, forced exit or blocked
I/O can prevent the final file from reaching the journal.

Configure this folder with `-DYGONLINE_RECEIPTS_TEST=ON -DYGONLINE_REPLAYS_TEST=ON`.
Build and run `ctest --test-dir <build> --output-on-failure` for both offline suites.
