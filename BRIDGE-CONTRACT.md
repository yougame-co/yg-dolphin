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
| `mpRoom` | Allow the bounded room mirror on pooled stdio too. Forward it to the page and overlay, including the emptied roster on leave. |
| `playerSeat` | Delegate the requested `profile` and hex `session` public key on the app's account. |
| `matchReceipt` | Submit the hex `receipt` for the just-finished match (`ended:true`). |

### Switching a hosted room in place

A hosted finder advertising `room-switch` accepts one reservation at a time between matches.
The app sends all seven fields once, in any order. For example, with release 0.9.82:

```text
embed room 4 abc123 pool=omc-1:pplus-2v2 mode=2v2 release=0.9.82 k=4 min=4 maxlocal=1 seats=1
embed room 2 def456 pool=omc-0:pplus mode=1v1 release=0.9.82 k=2 min=2 maxlocal=1 seats=1
```

Orca prints `orca room switching <players> <code>`, leaves at an idle frame after final ACKs,
then refreshes hello and uses the existing seat and ticket flow with the new reservation.
The app need not push an invite. Only the destination welcome with the matching room code and
this seat as host earns `orca room switched <players> <code>`. The deadline is 15 seconds from
acknowledgement. On `orca room failed <code> <reason>` the app can relaunch. Reasons are
`refused`, `timeout`, `unsupported`, `guest` and `busy`. A busy rejection leaves an active
match or earlier switch alone. A malformed code is reported as `-`.

Orca changes SI ports 3 and 4 through the session config layer, waiting for the actual devices
and the one-second unplug timer before admission. A blank controller still answers SI polls.
Dolphin serializes the device type and unplug flag in `SerialInterfaceManager::DoState`.
The bpp0 setup includes the four-byte player-to-pad map, and Orca checks that map at the start.
Singles therefore retain two devices and the map `00 01 ff ff`. A four-device singles boot has
not been established as compatible with older peers. Neither protocol changes its HELLO or
fighter hash layout.

### Launch declarations

For an OMC1 launch the trusted launcher sets `OMC_MODE` (`teams`, `2v2` or `ffa`), `OMC_ENGINE_RELEASE`,
`OMC_K` (port capacity), `OMC_MIN`
(minimum occupied ports), `OMC_MAX_LOCAL` (per-machine limit) and `OMC_SEATS` (this machine's
accepted seat count). Counts are single decimal digits.

OMC1 HELLO field 10 carries the engine release the pool declares (`hello.omc1.release`,
`OMC_ENGINE_RELEASE`), exactly, and never Orca's own version. A declaration with none (unset or
empty, as the kits' pools) sends no field 10, and then admits only peers that send none. Seats whose
declared releases differ refuse each other at HELLO.

A private launch (one with `orca_build`) sends no field 10 either, whatever its version, so a kit
seat can join. Orca seats are held to one version and commit before HELLO: each launch must name
this program's own, and the offer's `release` must be that same `orca_build`. A peer that sends a
field 10 there, Orca 0.9.92 and older included, is refused.

[OMC1 private rooms](docs/OMC1-ROOM-CONTRACT.md) is the wire contract for
hosted `omc-1:` invite-only `2v2`. See steps 2-8 for launch and seating,
10-17 for admission and 18-23 for the mesh. The [frozen OMC1 specification](Externals/omc/docs/OMC1.md)
governs signed bytes and peer controls.

Set `OMC_K` and `OMC_MIN` to 4 and `OMC_MAX_LOCAL` and `OMC_SEATS` to 1.
Omit `OMC_MESH`, `OMC_TICKET` and `OMC_IDENTITY`. The page reserves one code
and supplies `ORCA_ROOM` to all four launches. Only guests set `ORCA_JOIN=1`.
Orca refuses a missing reservation and keeps the same code through reconnects.
The playing host is the seated connection elected by rooms.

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
commands stay with Orca. A hosted match takes a direct link only when the app's hello
advertises `netBroker.direct`. The gate then grants `directAttach`, `directOpen` and
`directClose` and pushes the `direct` events on this bridge: Windows handles, or a Mac's
`posix` `{section, wake, wait}` descriptors, as for natives. Without the advertisement, or when the
link doesn't come up, the match uses the OMC room relay. A refused `directAttach` costs one call.

Keep the matching library beside the executable in **every engine zip**. Separate staging jobs
must copy `yougame_online.dll` alongside the Windows executable, retain
`Contents/MacOS/libyougame_online.dylib` beside `Orca` before signing the Mac bundle, and copy
`libyougame_online.so` alongside the Linux executable.

## Stopping a match

After requesting a stop, keep reading the protocol stream and answering outstanding
`netSend` and `mpRoom` requests. The emulator gives the final packets and notifications one shared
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
{"slug":"pplus","queue":"private","room":"abcdef","mode":"2v2",
 "players":4,"local_players":1,"lobby":{"version":1,"minPlayers":4,
 "maxLocalPlayers":1,"compatibility":"omc-1:pplus"},"orca_branch":"30000000-0000-4000-8000-000000000000",
 "orca_build":{"version":"1.2.3","commit":"0123456789abcdef0123456789abcdef01234567"}}
```

The finder obtains `playerSeat` first and adds 32-byte hex `omc_session`,
`omc_player` and `omc_fingerprint` to every mint and refresh. The session
and seat stay fixed through reconnect. The projected offer uses the raw
compatibility pool, `k = players`, `min = lobby.minPlayers`,
`maxLocal = lobby.maxLocalPlayers` and the complete `orca_build` as
`release`. The wire HELLO carries no release. All peers enforce the local
limit on every machine. The local count must equal the delegated seats.

A hosted declaration must name the reserved room. If `hello.omc1` is
entirely absent, only the validated four-machine, one-seat-per-machine launch can
open or join a lobby with the generic broker. The page supplies `orca_branch`
when minting that ticket. The finder asks `hello` again after the first welcome.
The finder freezes the first matching independent declaration, including teams,
branch and authority, for the search. One offer can wait for the refresh under
its original deadline. The finder sends `ready` only after validating the
declaration and the offer. An invalid initial declaration never enables this fallback.

After the room's `welcome` confirms the local seat, Orca publishes `mpRoom` on
the same channel. The page uses `lifecycle`, `code`, `me`, `host` and the roster
to identify the room. A ticket or a socket opening alone cannot confirm a seat.
For example, a first report with one connection could look like this.

```json
{"id":5,"type":"mpRoom","code":"abcdefgh","host":"0","lifecycle":"game",
 "lobby":{"compatibility":"omc-1:pplus-2v2","maxLocalPlayers":1,"minPlayers":4,"version":1},
 "me":"0","mode":"2v2","participants":[{"connectionId":"0","id":"0","localIndex":0,"slot":0,"port":0,"team":0}],
 "players":[{"id":"0"}],"queue":"private","revision":7,"size":4,
 "doubles":true,"ready":false,"readyIds":[],"matchId":null}
```

The wire line has the usual `yg ` prefix. Orca ignores older snapshots.
After admission, Orca checks the host and all live and frozen seats before
updating the mirror. A conflicting snapshot voids the match. The mirror sets
`ready` when a remote peer announces itself and keeps `readyIds` empty.
Offer votes stay on the room connection.
On leave the same code has empty `players` and `participants`, null `host` and
`matchId`, and `ready` set to false.

A private room can wait for friends indefinitely. Each new offer revision starts a
60-second deadline for the commit. After replacing a guest socket before commit,
the room resends the identical offer immediately after welcome. Duplicate offers
reuse the saved vote and the original deadline. Claims stay bound for the
delegated session, even when the revision changes.
Ignore commits that unambiguously name an older revision.

The playing host requests `omc1-offer` once per full idle revision and retries
a lost request. Each Orca checks the decoded offer is at most 8,192 bytes
before parsing it, validates the ordered seats and launch projection, and
echoes the exact base64 offer, revision and claim in `ready`. Its identity
contains the session signature over ASCII `"yougame accept1"` followed by the
16 raw claim bytes, plus the session, profile, fingerprint, mode and delegated
seat from step 13. Never forward a voucher. The host sends `begin` once when
the validated `welcome.ready` or `lobby.ready` equals the offered ID set
at that revision.

Both `start.omc1` and a flat `omc1-commit` carry the same per-seat grant.
Require the saved revision, claim and offer, the local machine, hex T and
three distinct remote pair secrets. T field 9 binds the decoded original
offer bytes. Verify the authority, deadline, roster, policy and all seat
keys against the attempt. Duplicate grants must preserve T and every pair.
Only mesh GO authorizes play.

Roomless searches retain the proposal and go protocol. Both paths use
`omc1.machine`, `omc1.ticket` (hex T) and `omc1.pairs` with one `machine`
and hex pair `secret` for each remote. Keep grants out of peer messages and logs.

Hosted runs never take a UDP grant. Standalone UDP grants add
`omc1.port` and each pair's `direct` IPv4:port array with optional `relay` and
`seatKey`. Without a UDP grant the broker opens a direct link per remote where
the app's hello advertises `netBroker.direct`, hosted or not. Otherwise every
edge uses the brokered room relay. Room `msg` frames address `d.to` and use
the room-assigned `from`. Two positive `link` answers choose direct. Any
negative requires mutual relay capability. The 150 fps socket budget permits
50 frames/s per edge when all three edges relay. Each INPUT includes
unacknowledged rows.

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
