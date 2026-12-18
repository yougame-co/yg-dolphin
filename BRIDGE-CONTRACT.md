# Hosted OMC handoff for desktop-release-lead

The desktop bridge and page need the following changes to YouGame `e31c075058`.

## Launch and ownership

Pass `--embed`, `ORCA_SESSION=1`, `YOUGAME_STDIO=1`, `YOUGAME_GAME=<listing slug>` and
`OMC_POOL=<listing's unranked pool>`. Only `^omc-[01]:[a-zA-Z0-9._:-]{1,58}$` opts in.
There is no per-build pool allowlist. For OMC0 the finder sends that exact text as
`lobby.compatibility` with mode `unranked`, two players and `ranked:false`.
An absent or invalid pool leaves hosted ownership unchanged, even beside a native manifest.

## Online relay over stdio

In a hosted pool run, Orca sends `yg {"caps":["join","match","online","omc1:0"]}` before its first
`hello`. Require **both** a valid launch pool and the `online` cap. Only then route the following
requests through the app's native StdioBridge handler, with its normal validation and limits.
Keep the existing Orca gate when either condition is missing.

| Request | App responsibility |
| --- | --- |
| `hello` | Return the app's player state and `netBroker`. |
| `netOpen`, `netSend`, `netClose` | Use the app's broker and account. Deliver connection events as app-owned `net` pushes. |
| `mpTicket` | Accept a roomless pool search or a friend room. |
| `playerSeat` | Delegate the requested `profile` and hex `session` public key on the app's account. |
| `matchReceipt` | Submit the hex `receipt` for the just-finished match (`ended:true`). |

For an OMC1 launch the trusted launcher sets `OMC_MODE` (`teams`, `2v2` or `ffa`), `OMC_ENGINE_RELEASE`,
`OMC_K` (port capacity), `OMC_MIN`
(minimum occupied ports), `OMC_MAX_LOCAL` (per-machine limit) and `OMC_SEATS` (this machine's
accepted seat count). Counts are single decimal digits.

For a hosted `omc-1:` pool, omit `OMC_MESH`, `OMC_TICKET` and `OMC_IDENTITY`. The finder
checks the declaration against `hello.omc1` and waits for the signed room grant. The owner
also enters the private room, even with `ORCA_JOIN=0`. The launch code in `ORCA_ROOM`
(or `OMC_ROOM` if absent) must match the private declaration, which supplies the code
when neither is set.

For a committed direct mesh, forward all three handoff fields. For a private direct
attempt also forward `OMC_ROOM` and `OMC_REV` from that same frozen launch.
An incomplete handoff fails admission.

For OMC1 the hex receipt carries the complete portable bytes, including the signed roster,
policy, port results, all peer signatures and any vouchers. Preserve these bytes exactly.
Friends results go to private history without ratings. Respect the signed replay-sharing choice.

Refuse other online requests. The native finder owns the search. The app never starts a second
queue. A signed-in app supplies the account without a sign-in prompt. With `ask_sign_in:false`,
a signed-out app refuses quietly. Orca must never start browser sign-in in this mode.

One channel carries the entire run. Orca's SDK uses the existing `yg ` reader and writer,
with the online library's version 3 relay. The library sees app replies first. No local channel,
independent login or fallback is allowed, even if the relay fails. A missing or incompatible
library leaves hosted online play unavailable. Controller snapshots and listing-scoped page
commands stay with Orca. Hosted matches use the OMC room relay. The gate never grants
`directAttach`, `directOpen` or `directClose`.

Keep the matching library beside the executable in **every engine zip**. Separate staging jobs
must copy `yougame_online.dll` alongside the Windows executable, retain
`Contents/MacOS/libyougame_online.dylib` beside `Orca` before signing the Mac bundle, and copy
`libyougame_online.so` alongside the Linux executable.

## Stopping a match

After requesting a stop, keep reading the protocol stream and answering outstanding
`netSend` requests. The emulator gives the final packets and notifications one shared
150 ms budget. Each relayed mesh peer can have one pending LEAVE until its pacing
interval and sliding limit allow a send. Delivery is best effort if the desktop stops
reading or the next permitted send falls outside that budget.

For direct OMC0 join codes, the host can learn the guest's return address from an
authenticated HELLO queued while it fingerprints the game. If no authenticated guest
packet has arrived, the host has no destination for LEAVE. The guest will time out.

## OMC1 handoff

Only builds with the v4 mesh runtime append `omc1:<maximum HELLO minor>` to their caps. Without that capability offer
only OMC0. Keep 1v1 on `omc-0:`. An engine version never enables a wire format.

The broker supplies the launch declaration in `hello.omc1`, alongside its
`caps`, port-indexed `teams` and independently pinned ticket authority
(`issuerName`, 8-byte hex `keyId` and 32-byte hex public `issuer`).
For a private room the declaration contains these fields.

```json
{"slug":"pplus","queue":"private","room":"abcdef","mode":"teams",
 "players":4,"local_players":1,"lobby":{"version":1,"minPlayers":4,
 "maxLocalPlayers":1,"compatibility":"omc-1:pplus"},"orca_branch":"stable",
 "orca_build":{"version":"1.2.3","commit":"0123456789abcdef0123456789abcdef01234567"}}
```

The finder obtains `playerSeat` first and adds 32-byte hex `omc_session`,
`omc_player` and `omc_fingerprint` to every mint and refresh. The session
and seat stay fixed through reconnect. The projected offer uses the raw
compatibility pool, `k = players`, `min = lobby.minPlayers`,
`maxLocal = lobby.maxLocalPlayers` and the complete `orca_build` as
`release`. The wire HELLO uses the version. All peers enforce the local
limit on every machine. The local count must equal the delegated seats.

A private room can wait for friends indefinitely. Each new offer revision starts a
60-second deadline for the commit. Duplicate offers keep the original deadline.
Ignore commits that unambiguously name an older revision.

Save the `omc1-offer` revision, claim and exact base64 offer. Return them
in `ready` with the three public identity fields in `identity`. The room
host sends `begin` after the revision's `readyIds` cover the offered IDs.
Verify `start.omc1` or the reconnect `omc1-commit` against the saved
attempt. Field 9 of T hashes the decoded original bytes. Binding includes
the claim, revision, room, mode, pool, build, teams, ordered connection
`ids` and `rosterDigest` (hex SHA-256 of bare R). A duplicate commit must
name the same ticket and local machine. Match void uses this room and revision.

Roomless searches retain the proposal and go protocol. Both paths use
`omc1.machine`, `omc1.ticket` (hex T) and `omc1.pairs` with one `machine`
and hex pair `secret` for each remote. Keep grants out of peer messages and logs.

Hosted runs use the existing brokered room relay. Standalone UDP grants add
`omc1.port` and each pair's `direct` IPv4:port array with optional `relay` and
`seatKey`. Without a UDP grant the standalone broker opens a direct link per
remote. Room `msg` frames address `d.to` and use the room-assigned `from`.
Two positive `link` answers choose direct. Any negative requires mutual relay
capability. The 150 fps socket budget permits 50 frames/s per edge when all
three edges relay. Each INPUT includes unacknowledged rows.

On the CPU thread `MeshMatch::Open` transfers the selected callbacks to
`MeshSession` exactly once. It owns SETUP, the transport, result verification
and the single `LiveResults` instance. Finder loss and session termination
close that same attempt, producing one matchVoid followed by match-off.

## Engine to desktop and page

Read newline-delimited stdout. `orca caps ... omc-pool ...` identifies a finder-owned run.
Keep the normal overlay, controller and shortcut handling. Do not require `host` or start a
page queue. The engine omits `host` and `queue2` and suppresses `orca menu online casual local`
for this search. That menu line would select the page's “coming soon” response.

| Line | Action |
| --- | --- |
| `yg {"caps":["join","match","online","omc1:0"]}` | Enable invite and match signals and apply the online gate above. |
| `orca state searching` | Show unranked search, including a wait for hello. A return here after pairing means OMC is searching again. |
| `orca state matched` | Clear search and show opponent found. The game is connecting or at select. |
| `orca menu cancel` | Clear the search or pre-game pairing on cancellation, failure or replacement by a friend join. Do not issue a queue command in response. |
| `yg {"match":1}` | Mark the match live, including a friend match or rematch. Clear any pending pairing. |
| `yg {"matchVoid":{"reason":"drop","frame":120,"room":"room23","rev":7}}` | Void the frozen private attempt. Accept only `drop`, `desync`, `timeout` or `admission`, a `^[a-z0-9]{6,12}$` room code and non-negative integer frame and revision. The next signal is match-off, even before match-on. |
| `yg {"match":0}` | Clear match live on result or session close. A rematch can send 1 again. |
| `orca state left` | Acknowledge overlay leave. Clear search, pairing and live indicators. A cancel or match-off line may also arrive. |

In `orca-bridge.ts`, route the single-key `match` object through the existing native signal
validator and rate limits alongside `caps`, `chat` and `overlay`. Accept only numeric 0 or 1.
These are signals with no request ID and no reply. Forward the two new `orca state` values
through the existing Orca status path. On the page, handle them as display-only transitions
for `omc-pool`, outside `orcaMenuPlan`. Reset indicators on process exit.

## Desktop to engine

- Use stdin `leave` to cancel search or leave a room or live match. The scoped page push
  `yg {"push":{"slug":"<listing slug>","cmd":"leave"}}` also works. A leave cancels a
  pending join even before the app answers hello.
- For an invite, use `ORCA_JOIN=1` and `ORCA_ROOM=<code>` at launch, or `join <code>` while
  running. An app-owned `yg {"push":{"type":"join","room":"<code>"}}` also works. Room codes
  use `^[a-z0-9]{6,12}$`. Do not rely on desktop `hello.room` or send `host` or `queue-cancel`.
- Include `delay` in the app's `caps` response. Send the selected profile as `delay N`
  (1–6 frames) or `delay auto`, including changes during play. Auto restores the RTT pick
  held for this match. Without a negotiated choice the engine uses `OMC_DELAY` or that RTT pick.
