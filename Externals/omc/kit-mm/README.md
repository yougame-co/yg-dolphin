# kit-mm: matchmaker conformance kit

Checks that a matchmaker follows the open matchmaker protocol (crossplay `MATCHMAKER-PROTOCOL.md`, sections 2, 3 and 5;
from draft 6 the section below, "Wire the kit speaks", is the protocol's normative wire). It queues throwaway guest computers (fresh player and session keys, no account) on a private `channel`, plays
the game's side of the protocol, and prints one PASS / FAIL / WARN / SKIP / ERROR line per check, a table and a JSON file.

Node 22 or later, no dependencies.

```sh
node kit-mm/bin/kit-mm.mjs --matchmaker https://mm.example.org [--channel test-xyz] [--json report.json]
node kit-mm/bin/kit-mm.mjs --list          # the checks
node kit-mm/bin/kit-mm.mjs --target yougame --matchmaker https://staging.yougame.co --game <listing> --mode unranked   # YOUGAME.md
node kit-mm/test/selftest.mjs              # the kit against its fake, 20 broken variants and the YouGame flavor (~2 min)
node kit-mm/fake/fakemm.mjs --port 7400 [--break timer,...]   # the fake on its own
```

Exit 0 only when every FAIL-level check passes. `--only rule2,auth` runs a subset; `--offer` and `--hold` (seconds) set how
long a pairing may take and how long the kit waits before saying one did not happen (5 and 4 by default). A full run
takes about a minute against a matchmaker that answers at once.

Use `--seats 2+1+1 --mode ffa` to run the issuer, acceptance and signed ticket checks for a
particular OMC1 setup. Each number counts the local seats of one computer. The sum is the
mode's player count. The offline vectors cover 1+1, 2+1, 2+2, 2+1+1 and 1+1+1+1.

Each check uses its own channel suffix and its own random fingerprint, so checks never meet each other's players.

`--target yougame` speaks YouGame's queue instead (its signed `POST /api/omc/queue`, the listing's declaration, sockets
opened by URL); every difference is in `lib/yougame.mjs`. On any target, checks that need something issuer.json's
`honours` says the matchmaker does not do report SKIP with that reason. See
[YOUGAME.md](YOUGAME.md).

## Checks

| Check                        | Level       | What                                                                                                                                                                  |
| ---------------------------- | ----------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `issuer`                     | FAIL        | issuer.json lists `{id, key}` hex keys                                                                                                                                |
| `match.basic`                | FAIL        | rule 5: a pair is proposed; nobody gets `go` while one has not accepted; then both get `go`                                                                           |
| `proposal.names-nobody`      | FAIL        | the proposal holds neither opponent's key nor queue id nor any address                                                                                                |
| `go.ticket`                  | FAIL        | ticket signature checks under an issuer.json key; names this matchmaker, this pool, and exactly the players who queued, on two machines                               |
| `go.secret`                  | FAIL        | 10+ bytes, the same for both computers, different in the next match (as is the ticket id)                                                                             |
| `rule1.no-timer`             | FAIL        | a lone pair whose `prefer` does not hold is offered within `--offer`                                                                                                  |
| `rule2.require-both-sides`   | FAIL        | a `require` attribute on either side blocks the pairing, with the strict side waiting longer and with the loose side waiting longer; an unaffected pair still matches |
| `rule2.maxgap-stricter`      | FAIL / WARN | the smaller `maxGap` of the two applies, both ways round. FAIL-level only if issuer.json says `honours.rating_hint: true`: guests have no rating except `rating_hint` |
| `rule3.lone-pair`            | FAIL        | a `prefer` attribute that does not hold still matches a lone pair                                                                                                     |
| `rule3.prefer-ranks`         | FAIL        | the longest waiter (kept ahead by pause) gets its preferred partner, not the first to arrive                                                                          |
| `rule4.pool-first`           | FAIL        | a different profile, fingerprint, mode or channel never meet; the same pool does                                                                                      |
| `rule5.decline`              | FAIL        | on decline the other gets `cancelled`, nobody gets `go`, and the other is matched again                                                                               |
| `rule5.timeout`              | FAIL        | when one never accepts, the accepter gets `cancelled`, no `go`, and is matched again                                                                                  |
| `rule5.wait-kept`            | FAIL        | after a fall-through the other is still ahead of a player who queued after it                                                                                         |
| `auth.replay`                | FAIL        | the same signed queue request sent twice: the second is refused                                                                                                       |
| `auth.wrong-url`             | FAIL        | a request signed for another matchmaker's URL is refused                                                                                                              |
| `auth.stale-time`            | FAIL        | a request timed 10 minutes ago is refused                                                                                                                             |
| `auth.skew-answer`           | FAIL        | that refusal carries the matchmaker's time, and a retry with it goes through                                                                                          |
| `auth.other-key`             | FAIL        | a queue entry for an identity whose session key did not sign the request is refused                                                                                   |
| `auth.socket-other`          | FAIL        | another computer's socket cannot be opened with your key                                                                                                              |
| `auth.act-as-other`          | FAIL        | `cancel` and `accept` naming another computer's queue are not honoured                                                                                                |
| `pause.resume`               | FAIL        | no proposal while paused, entry kept; proposed after resume                                                                                                           |
| `didnt-start.returns-others` | FAIL        | after `didnt-start`, the other is matched again                                                                                                                       |
| `reconnect.keeps-place`      | WARN        | a socket reopened 2 s after it dropped still has its queue entry                                                                                                      |
| `reconnect.replays-proposal` | WARN        | a proposal made while the socket was down arrives on reconnect, and the match goes ahead                                                                              |
| `reconnect.replays-go`       | WARN        | a `go` sent while the socket was down arrives on reconnect, with the same ticket                                                                                      |

## Wire the kit speaks

This is the protocol's wire from draft 6 on. All of the game's side lives in `lib/client.mjs`.

- **Signed requests.** Headers `OMC-Key` (session public key), `OMC-Time` (Unix seconds), `OMC-Nonce` (16 bytes),
  `OMC-Signature`, all base64. The session key signs `"omc request1"` ‖ the full URL (UTF-8) ‖ a zero byte ‖ time u64 ‖
  nonce ‖ SHA-256(body). A time refusal answers JSON `{"error": "time", "time": <server Unix seconds>}` (or an `OMC-Time`
  header); a game also accepts the HTTP `Date` header as the server's time when neither is there.
- **Socket.** A plain WebSocket upgrade to `socket`, no headers (browsers can't set them). The game's **first frame** is
  `{"type": "auth", "key", "time", "nonce", "sig"}`, the same signature as a request, over the socket URL with an empty
  body, by the queue entry's own session key. The matchmaker closes the socket with **4003** if the first frame is not a
  good auth. Messages are JSON text frames with a `type`.
- **Registering a declaration.** `POST <mm>/declarations` with the declaration JSON, signed; answers
  `{"declaration": "<SHA-256 hex of the body>"}`. The queue request names that hash.
- **Queue.** `POST <mm>/queue` with `{pool: {profile, fingerprint (hex), mode, channel}, declaration, computers:
[{identity (base64, IDENTITY.md HELLO field 16 layout)}], party: [{computer, seats}], settings: {attributes: {...}},
connect, rating_hint: [{by, rating}]}`. Answers `{queue, socket}`.
- **From the matchmaker:** `waiting {queue, since?}`, `proposal {proposal, mode, stands (s) | expires}`,
  `go {proposal, ticket (base64), host, machine, secret (base64), connect: [...]}`, `cancelled {proposal?, reason}`.
- **From the game:** `accept {proposal}`, `decline {proposal}`, `pause`, `resume`, `cancel`,
  `didnt-start {proposal, ticket?: base64 ticket id}`.
- **Decline and didnt-start end the sender's search:** the sender leaves that queue (YouGame closes its socket then);
  the others get `cancelled` and search on with their waiting time. The kit still sends `cancel` after either; it is
  harmless.
- **issuer.json:** `{matchmaker, keys: [{id, key}] (hex), results, honours: {prefer, attributes, rating_hint}}`. The
  ticket's field 1 must equal the host (with or without port) of the matchmaker or issuer URL.

The ticket reader and writer are checked byte for byte against `vectors/receipts.txt` (`test/vectors.test.mjs`).

## The fake matchmaker

`fake/fakemm.mjs` is about 800 lines: rules 1 to 5, signed requests, first-frame socket auth, signed tickets, pause,
didnt-start, a 60 s reconnect window with replay, and (`flavor: "yougame"`) YouGame's signed queue and sockets for
the adapter. `BREAKS` in that file lists the 20 faults it can be started with; the self-test runs the
kit against each and checks that the check aimed at it turns red (FAIL, or WARN for the reconnect one) and that the
kit's exit code follows. It is a test double, not a matchmaker to run for players.

## Joint pool

`--target pool` runs `pool.race2` and `pool.race4` on a disposable pool-proof-1 host.
Each check publishes fresh aliases, drops a vote, duplicates messages, races two overlapping
claims, loses the commit reply and recovers past expiry. It checks each signature, exactly
one durable commit, release of every failed hold and the losing seat's original wait.
A failed check exits 1. The Node 22 self-test also needs Go from `matchmaker/go.mod`.

```sh
node kit-mm/test/pool.mjs
node kit-mm/bin/kit-mm.mjs --target pool --matchmaker http://127.0.0.1:7400 --pool-fixture ./fixture.mjs
```

Registration is outside the proof wire. On a host with pre-registration, supply a local
ES module exporting `async register({url, n, owners, keys})`. Register the alias-to-member
map and the member-to-base64-public-key map on an isolated test line. Return the base URL
if it changed. An optional `restart({url, n, owners, keys, point})` restarts **your own
disposable fixture** with the same storage at `held`, `voting` and `committed`. Optional
`close()` cleans up each size. Without a restart hook the report says so. The
[self-test fixture](test/pool-fixture.mjs) kills only its own loopback Go children.
`go test ./poolhost` in `matchmaker` also tests both sides of the atomic rename.

For Rooms staging use one declared mode of the appropriate size per invocation. Run the
following for two seats, then use the four-seat mode and `--only pool.race4`.

```sh
node kit-mm/bin/kit-mm.mjs --target pool --matchmaker https://rooms-staging.yougame.co/pool \
  --game LISTING --pool-name POOL --mode MODE --only pool.race2 --pool-fixture ./owner.mjs
```

Here `register({url, n, registrations})` uses the listing owner's existing authenticated
client to POST each supplied signed public registration to `url` and checks for HTTP 200.
Keep credentials out of the command, report and repository. The kit obtains delegated
guest grants on a random private channel and signs choices, reads, votes and exits.
Never restart shared staging. The loopback self-test covers process kills.
