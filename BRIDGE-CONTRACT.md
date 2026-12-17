# Hosted OMC handoff for desktop-release-lead

The desktop bridge and page need the following changes to YouGame `e31c075058`.

## Launch and ownership

Pass `--embed`, `ORCA_SESSION=1`, `YOUGAME_STDIO=1`, `YOUGAME_GAME=<listing slug>` and
`OMC_POOL=<listing's unranked pool>`. Only `^omc-0:[a-zA-Z0-9._:-]{1,58}$` opts in.
There is no per-build pool allowlist. The finder sends that exact text as
`lobby.compatibility` with mode `unranked`, two players and `ranked:false`.
An absent or invalid pool leaves hosted ownership unchanged, even beside a native manifest.

## Online relay over stdio

In a hosted pool run, Orca sends `yg {"caps":["join","match","online"]}` before its first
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

## Engine to desktop and page

Read newline-delimited stdout. `orca caps ... omc-pool ...` identifies a finder-owned run.
Keep the normal overlay, controller and shortcut handling. Do not require `host` or start a
page queue. The engine omits `host` and `queue2` and suppresses `orca menu online casual local`
for this search. That menu line would select the page's “coming soon” response.

| Line | Action |
| --- | --- |
| `yg {"caps":["join","match","online"]}` | Enable invite and match signals and apply the online gate above. |
| `orca state searching` | Show unranked search, including a wait for hello. A return here after pairing means OMC is searching again. |
| `orca state matched` | Clear search and show opponent found. The game is connecting or at select. |
| `orca menu cancel` | Clear the search or pre-game pairing on cancellation, failure or replacement by a friend join. Do not issue a queue command in response. |
| `yg {"match":1}` | Mark the match live, including a friend match or rematch. Clear any pending pairing. |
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
