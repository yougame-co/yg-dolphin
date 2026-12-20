# Reference matchmaker

A small matchmaker for the open matchmaker protocol (crossplay `MATCHMAKER-PROTOCOL.md`), its results log, and a
client that queues one computer at one or several matchmakers and hands the match to the game. Go, one dependency
(`github.com/coder/websocket`). It speaks the wire in `kit-mm/README.md` ("Wire the kit speaks") and passes all 26
kit-mm checks.

```sh
cd matchmaker
go test ./...
go build -o omc-mm ./cmd/omc-mm && go build -o omc-client ./cmd/omc-client
./omc-mm -url https://mm.example:7400 -listen :7400 -udp :7401 -dir ./state \
  -tls-cert server.crt -tls-key server.key -probe 203.0.113.9:7401
node ../kit-mm/bin/kit-mm.mjs --matchmaker https://mm.example:7400
```

Use a certificate trusted by the players for the public hostname and each HTTPS alias.
Set `-probe` to the reachable IPv4 address and port when the hostname is a DNS name.
The server requires TLS on the queue and every WebSocket connection, including reconnects.
It refuses plaintext even behind a proxy that sets `X-Forwarded-Proto`. Use TLS to the server
as well. The client requires HTTPS and WSS and refuses signalling redirects.

`-dir` holds `matchmaker.key` (the matchmaker's Ed25519 seed, made on first start, mode 0600, never leaves the machine),
`declarations/*.json` (declarations known at start, by game) and `results.log` (the receipts, one JSON line each).

## Matchmaker (`mm/`, `cmd/omc-mm`)

- `GET /.well-known/omc/issuer.json`: `matchmaker`, `results`, `keys [{id, key}]` (hex; id = first 8 bytes of SHA-256 of
  the key), `honours` (rule 7: rating via `rating_hint`, region, build, attributes; no speed).
- `POST /declarations` (signed): registers a declaration, answers `{declaration: <SHA-256 hex of the body>}`.
- `POST /queue` (signed): the kit's body; answers `{queue, socket, probe: {address, key}}`. One computer per entry; every
  seat's delegation is checked against the signing session key.
- Signed requests: `OMC-Key`, `OMC-Time`, `OMC-Nonce`, `OMC-Signature` over `"omc request1"` ‖ URL ‖ 0 ‖ time u64 ‖
  nonce ‖ SHA-256(body). More than 120 s off: 401 `{error: "time", time}`. A nonce is taken once.
- Socket `/socket/<queue>`: signed upgrade headers, or a first frame `{type: "auth", key, time, nonce, sig}` signed the
  same way over the socket URL with an empty body (close 4003 if missing or bad).
- From the matchmaker: `waiting {queue, since (ms), paused}`, `proposal {proposal, mode, stands (s), expires (ms)}`,
  `go {proposal, ticket, ticket_id, machine, host: 0, secret (16 bytes), connect}` (connect: `direct` entries, plus
  optional `relay` and `turn` entries; clients skip kinds they don't know, docs/MATCHMAKER.md), `cancelled {proposal, reason}` (back
  in the queue, waiting time kept) or `cancelled {queue, reason}` (out of the queue), `seen {address}`, `pass`.
- From the game: `accept`, `decline`, `pause`, `resume`, `cancel`, `didnt-start {ticket (id, base64 or hex) | proposal}`,
  `pass`.
- Rules: 1 no timers (a lineup is proposed the moment one is allowed); 2 every limit of both sides holds (`maxGap`,
  `require` build/region, require-strength attributes); 3 `prefer` and prefer-strength attributes rank, never refuse; the
  longest waiter anchors; 4 the pool is profile, fingerprint, mode, channel and engine release; 5 `go` only when every computer accepted. A
  decliner, a computer that let a proposal lapse, a canceller and the sender of `didnt-start` leave the queue; everyone
  else goes back with their original waiting time. As YouGame's socket does: after `go` the socket stays open 90 s, then
  closes 1000 "matched"; `didnt-start` closes the sender's 1000 "didnt-start".
- A socket can drop for 60 s: the entry stays, and the reopened socket gets `waiting`, a standing proposal, or its `go`.
- Ticket: libomc's layout (`docs/IDENTITY.md`), signed with the matchmaker's key; field 1 is the URL's host; machine 0
  (the longest waiter) hosts; team = machine (or machine mod the mode's teams); 3 hours.
- `connect`: the other machines' addresses as this matchmaker saw them: the UDP probe's source (`seen: "udp"`), private
  addresses from the probe when both computers share one public address (`"private"`), else the HTTPS source address with
  the declared `connect.port` (`"https"`).
- With `-relay ip:port -relay-secret-file f`, every `go` also carries `{kind: "relay", address, key}`, the key
  `mm.RelayKey(secret, ticket id)` (`docs/RELAY.md`). The file is the one `omc-relay -secret-file` reads (text, trimmed).
- UDP probes (`docs/MATCHMAKER.md`, OMCP): answered with `seen`; the socket gets `seen {address}` too.
- A player sets only attributes the game declared; undeclared ones are dropped.

## Results log

`POST /results/receipts` (raw receipt, 32 KB at most), `GET /results/receipts/<id>`, `GET /results/receipts?match=` /
`player=` / `game=&mode=`, `GET /results/log?after=n`. It keeps what IDENTITY-RECEIPT.md section 6 says: one complete
receipt per (match, in time), every distinct one-sided, unfinished and void receipt; reads by match put complete first and
say `disagree`. Receipts are checked in Go (`omcfmt`), byte for byte against `vectors/receipts.txt`.

## Client (`cmd/omc-client`)

```sh
omc-client -mm https://mm-a:7400 -mm https://mm-b:7400 -yougame 'wss://<rooms>/match?ticket=<site ticket>&accept=1' \
  -profile brawl-pplus -fingerprint <hex> -mode 1v1 -run '<game command>'   # or -harness 127.0.0.1:N
```

- Queues at every `-mm` (signed, a fresh session key per run, the player key in `-keys`) and every `-yougame` socket.
- Binds the game's UDP port first (`-udp`, or a free one) and sends the OMCP probe from it until `seen`, so the address
  the matchmaker hands the opponent is the one the game will listen on.
- A proposal from one queue pauses the others and is accepted; one that falls through resumes them; `go` cancels the
  others. A proposal that arrives while another is being accepted is declined.
- YouGame's socket: site-ticket auth instead of the auth frame; `{type: "waiting", waiting}` / `{type: "paused",
paused}`; `go.signedTicket` is the OMC ticket; accept carries `identity` with its sig over `"yougame accept1"` ‖ the
  16-byte proposal id. Mapping in `coord.go` (`normalize`, `closedAs`).
- `-yougame-site https://staging.yougame.co -yougame-game <slug> [-yougame-mode <mode>] [-yougame-pool <name>]`
  queues at YouGame as a guest, with no site ticket: the signed `POST <issuer.json matchmaker>/queue` (headers
  `omc-time`, `omc-nonce`, `omc-session`, `omc-sig` over `"omc queue1"` ‖ url ‖ 0 ‖ time ‖ 0 ‖ nonce ‖ 0 ‖
  SHA-256(body)), then its socket. The pool is the listing's for that mode plus `-channel`.
- YouGame's `go` names a room and gives no secret and no addresses. omc-client joins that room (`/room/<room>` on the
  socket's host, with the socket's ticket) and signals there only: `{omc: "hello", machine, addrs, secret}` until
  both have heard each other (machine 0 makes the secret), then the host's `{omc: "pass", secret}`. After that the game
  plays exactly as after any other go (`-run` gets `OMC_HOST` / `OMC_JOIN`). No relay on this path until YouGame mints
  a relay key (below).

### How the game gets the match

Always: the match is written to `-session` (default `omc-session.json`, path in `OMC_SESSION`): ticket, ticket id,
secret, host flag, machine, connect entries, UDP port, join code, and `results`: the matchmaker's results URL from
its issuer.json, where the game sends each signed receipt (absent when the matchmaker publishes none; also
`OMC_RESULTS` in the environment). The game posts every receipt to this log and to each other log it has (YouGame's),
whatever found the match; both sides post and logs dedupe by receipt id ([INTEGRATE.md](../docs/INTEGRATE.md#where-a-receipt-goes)).

Orca, Brawlback and Brawl Online cannot host on a secret they are given, so the client uses what they take today:

| Game                      | Host                                                                   | Guest                                 |
| ------------------------- | ---------------------------------------------------------------------- | ------------------------------------- |
| Orca, Brawlback (`-run`)  | starts it with `OMC_HOST=<udp port>`, reads `join code X` from its log | starts it with `OMC_JOIN=<code>`      |
| Brawl Online (`-harness`) | `omc_match {code: "", udp_port, results, ticket, ticket_id}` on its harness, reads `result.code` | `omc_match {code, udp_port, results, ticket, ticket_id}` |
| none                      | prints what to start                                                   | prints the code for Play by Join Code |

**The ticket travels with the match.** Every harness `omc_match` carries `ticket` (the matchmaker's signed ticket, hex)
and `ticket_id` (hex), and `-run` games get `OMC_TICKET` and `OMC_TICKET_ID`, besides the session file's `ticket` and
`ticket_id`. Both are empty strings when no matchmaker found the match (a same-network code). A game puts `ticket` in
its identity (`omc_identity` `.ticket`) from the event or environment itself, so its receipt names the ticket even when
it never reads the session file.

The host sends the game's own secret to the matchmaker as `pass {ticket, secret}` (an extension of this reference
matchmaker: only machine 0 may, 10 to 64 bytes); the guest builds the join code from that secret and the host address
the matchmaker saw (secret ‖ address ‖ check, libomc's join code). `OMC_PORT` is set to the machine number. If the game
fails to start, exits within 20 s, logs no code within 60 s, or no secret arrives within `-wait`, the client sends
`didnt-start`.

Slow picks are never a reason: while the other side's packets keep coming, waiting for its picks has no time limit,
and "picks didn't come in" is only for a link gone silent (7 s; SELECT.md, "Waiting for picks"). A game that ends
the match before its first checkpoint without exiting (the player backed out, back to the menu) calls
libomc's `omc_didnt_start(session, why)` on that computer. It writes `why` to the file named by `OMC_DIDNT_START`, which
the launcher sets and watches; the client sends `didnt-start` within 250 ms (or as the game exits), and the matchmaker
puts the other computer back in the queue. omc-client plays one match, so on that `cancelled` it leaves the queue; a
launcher that stays (the YouGame app) searches on. The
client sets it to `<session file>.didnt-start` and puts the path in the session file (`didnt_start`) and in the harness
`omc_match` (`didnt_start`; a harness game writes that file itself). A launcher that holds the matchmaker socket itself
(the YouGame app) does the same: set `OMC_DIDNT_START` when it starts the game, send `didnt-start` when the file
appears. It must arrive within the matchmaker's grace after `go` (90 s here). `MEET_BACK_OUT=<machine>` makes `meet`
back out that way.

Supply the game's current `-fingerprint` (64 hex digits, or `OMC_FINGERPRINT`) before queueing.
Only the fileless toy defaults to 32 zero bytes. The client passes the same value to the game and
never caches a previous run's fingerprint. `-engine-release` (or `OMC_ENGINE_RELEASE`) sets the
optional `pool.engine_release` in both queue protocols. Omit it only for an unknown release.
The reference server proposes compatible lineups first. If only the release prevents a full match,
players keep their place and receive a `waiting` message explaining why in `reason`.
A private join gets HTTP 409 with code `engine_release`. The game checks both keys again in HELLO.

The player's seat goes to the game too, so its receipt names the player the ticket names (`ticket_ours`): the client
makes a new session key for the game, signs seat 0 for it with the player key (which never leaves the client), and
sets `OMC_IDENTITY` to hex of session secret[32] ‖ player[32] ‖ not after[8, big-endian] ‖ delegation[64]. The same
value is the session file's `identity` and the harness `omc_match`'s `identity`. The game calls
`omc_identity_handed(&me, profile)` where it would call `omc_identity_new`: 0 means it plays as that player, 1 means
nothing was handed (a guest key, as before), -1 a bad value or another profile's. Never print or log it: it is the
session key's secret. A launcher that holds the matchmaker socket itself (the YouGame app) hands it the same way.

The player's display name goes along too: `-name` (default `$OMC_PLAYER_NAME`, else "Player") becomes
`OMC_PLAYER_NAME`, the session file's `player_name` and the harness `omc_match`'s `player_name`. HELLO's player name
is never empty: a game without its own account name sends this one (libomc does it when `omc_config.name` is NULL or
empty), and libomc shows a peer that sent none as "Player". The YouGame app passes the account's display name.

A game that does use the matched path (`omc_udp_peers`, `omc_udp_relay`, the go's own secret) runs with
`-matchmade`: both machines start `-run` with `OMC_SECRET`, `OMC_MACHINE`, `OMC_UDP_PORT`, `OMC_TICKET_ID`, `OMC_PEERS`
(the other machine's direct addresses, comma separated), `OMC_RELAY` and `OMC_RELAY_KEY` (hex); no join code, no
`pass`. `-relay-only` leaves `OMC_PEERS` empty, to see the relay carry a match. For a test of a launcher that
isn't omc-client (the YouGame app) or a `-harness` game, set `OMC_TEST_FORCE_RELAY=1` in the environment of the game
(and of omc-client, where it acts as `-relay-only`): libomc's `omc_udp_peers` then keeps no direct entry, so the
match plays over the relay and libomc prints `omc: path relay`. Set it on both machines; games never set it. `examples/meet.c` is such a game: one
toy match, printing the path (`omc_udp_path`) and round trip each second, then `meet: ok`.

### Private matches: a code that works across networks

```sh
omc-client -keys k -host -run '<game>'              # prints "code 4JYF-06WT-F7QY" on stdout, then waits
omc-client -keys k -join 4JYF-06WT-F7QY -run '<game>'
```

A same-network join code carries the host's own addresses, so it fails across networks (two homes, a home and a
cloud box). A private code names a rendezvous instead, and the two players meet there as a matched pair:

- `-host` makes a match id (11 digits of the join-code alphabet and a check digit, shown `XXXX-XXXX-XXXX`) and queues
  at the rendezvous in channel `private:<id>`; `-join <code>` queues in the same channel. The matchmaker pairs them like
  any ticket (same profile, fingerprint, mode and engine release, rule 4) and waives rating gaps and attribute limits, since the two
  chose each other. Nobody else's ticket reaches that channel.
- Both games then start on the matched path above (`-host` and `-join` imply `-matchmade`): the same `OMC_*`
  environment, probes, hole punch, relay fallback, seat handoff and ticket in the receipt. A game that already runs
  matchmade needs no change.
- The code is `ID[@rendezvous]`. Use a full HTTPS URL for the rendezvous. Leave it out for the
  default. `-host` uses `-rendezvous`, else `OMC_RENDEZVOUS`, else the first `-mm`, else the default
  (`https://yg-xplay1.eastus.cloudapp.azure.com:8443`, the reference matchmaker). Any matchmaker that implements this
  contract (signed tickets and `channel`) is a rendezvous.
- `-join` also takes a same-network join code (libomc's, at least 28 characters): the game starts with `OMC_JOIN` as
  before. The two kinds never read as each other.
- A launcher reads the `code` line from `-host`'s stdout and shows it. `-host` prints it once it waits at the
  rendezvous, and waits there until the other player joins, it is stopped, or the code expires.
- **A code exists only while its host waits.** The queue request says `"private": "host"` or `"join"`. The
  rendezvous refuses a join at once:
  - with 404 `{"code": "unknown_code"}` when no host waits with that code (mistyped, stale, already played or
    expired);
  - with 409 `{"code": "engine_release"}` when the engine releases differ.
  - with 409 `{"code": "other_pool"}` when the host plays another profile, fingerprint or mode.
- **Expiry:** a host nobody joins gets `cancelled` `expired` after 30 minutes (`Config.PrivateLife`); in a mode for
  three or more machines it stays while a joiner waits for the rest. A joiner whose host has left gets `cancelled`
  `host-left`.
- **What omc-client does when a code can't be played:**
  - prints `code-error <reason>` on stdout and `private code: <text> (<reason>)` on stderr;
  - sends the harness `omc_code_error {reason, error}` (closed after its answer, 5 s at most);
  - exits 3.
- **Reasons and the text a game shows:**
  - `unknown_code`: "no match with that code" (exactly: games may match on it)
  - `engine_release` gives "the other player is on a different engine release"
  - `other_pool`: "That code is for another game, version or mode"
  - `expired`: "The code expired: nobody joined within 30 minutes"
  - `host-left`: "The player who made that code left"
- A queue request without `private` (an older omc-client) in a private channel waits as before and never expires; a
  new joiner counts it as the code's host, so mixed versions still meet.
- With `-harness 127.0.0.1:N` instead of `-run` (Brawl Online's harness), `-host` also sends `omc_code {code}` for
  the game to show (closed after its answer, 5 s at most), and both sides then get `omc_match {matchmade: true, secret, machine, udp_port, ticket, ticket_id, peers,
  relay, relay_key}` plus the usual `mode`, `fingerprint`, `identity`, `results` and `didnt_start`. The fields carry
  the same values as the `OMC_*` environment above: `secret`, `ticket_id` and `relay_key` in hex, `peers` a comma
  list, `relay` empty when there is none; no `code`, so an older harness never takes it for a host. `-join` with a same-network
  code sends the old `omc_match {code}`.
  `cmd/harness-meet` is a toy harness that starts `meet` from it.
- Receipts: a private-code match is a matched one, so `results` (session file, `OMC_RESULTS`, harness `omc_match`)
  names the rendezvous's log, and the game posts its receipt there as on any matched path. Neither omc-client nor the
  harness posts it for the game: only the game holds the receipt.

## Not done

- Orca, Brawlback and Brawl Online hosting on the matchmaker's `secret` and using the matched UDP path: the `pass` step
  stands in until they do, and gets no relay.
- Hole punch and relay for same-network join codes (`omc_udp_host`, the `pass` path): the host only answers. Across
  networks use a private code (above), which takes the matched path.
- One region, in memory (a restart loses the queue; the results log persists). No parties across computers, no lobbies,
  no `startAfter`, no speed preference, no frame reports or referee.
- A relay on YouGame's room path only through TURN: a go with a `turn` entry ([RELAY.md](../docs/RELAY.md), "A TURN
  entry") is carried over that TURN server when direct can't get through. Without one, two computers that can't reach
  each other directly (a symmetric NAT or carrier-grade NAT on one side) don't meet there. The addresses sent are the
  game port's own, the relayed one, the public one a `-mm` probe saw, and the public one a STUN binding request from
  the game port learns (`-stun`, default `stun.cloudflare.com:3478`, sent only when queueing at
  YouGame; `-stun ""` turns it off). With STUN, `-yougame-site` alone meets across ordinary home and cloud NATs.
