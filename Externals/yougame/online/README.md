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
- Everything else the app does (the in-game menu, friends, invites, recording, ...) is refused with `notYet`.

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
