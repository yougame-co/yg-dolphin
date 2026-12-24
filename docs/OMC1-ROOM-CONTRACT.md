# OMC1 private rooms · four machines, one seat each

> This copy of doubles-lead's `OMC1-ROOM-CONTRACT.md` is pinned to rooms PR 6150
> (`e2c8e88708`) for the decoded offer limit and guest reconnect behavior.
> The source revisions below describe the original design.

This is the hosted 2v2 contract for doubles-lead and omc-orca. [Frozen OMC1 §§1–4, 6, 8](https://github.com/yougame-co/omc/blob/7317e7369ac4043c0d8a5e955d20695d7d442f58/docs/OMC1.md) governs all signed bytes and peer controls.
Sources are YouGame `origin/claude/v2@93aa37f013` (PRs 6068, 6086, 6088) and Orca `claude/omc-hosted-omc1-open@af108b640e` (PR 287). This resolves the public-only vote and `readyIds` in `BRIDGE-CONTRACT.md:126–141` and follows the private issuer model in the Lane P notes.
Paths below use `rooms/src/` for room files, `web/src/lib/` for site libraries, `web/src/app/api/multiplayer/` for routes, and `Source/Core/Core/Omc/` for Orca unless qualified.

## Wire notation

JSON `str` is a string, `uint` a safe nonnegative integer, `sec` Unix seconds, `id` a room connection/player ID string (1–128 bytes), `uuid` a lowercase UUID string. `?` marks optional fields. Spread inserts fields, never a wrapper. Common app, UI and HTTP envelopes show the fields used here.
`h[n]` and `b[n]` encode n raw bytes as lowercase hex (2n digits) and standard padded base64 (no whitespace). `H` is SHA-256, `||` concatenates raw bytes, integers in binary are unsigned big-endian. Quoted signing domains are ASCII without terminators, separators or newlines.

```text
C = room code matching ^[a-z0-9]{6,12}$       branch = engine branch uuid       slug = listing str
M = declared ID str ("2v2" here)             pool = raw str matching ^omc-1:[a-z0-9._:-]{1,26}$
B = {version:"X.Y.Z",commit:h[20]}           L = {version:1,minPlayers:4,maxLocalPlayers:1,compatibility:pool}
Mode = {id:M,pool,profile:str,omcProfile?:str,players:4,teams:2,minPeers:4,maxPeers:4,portTeams:u8[4],shareReplay?:bool}
F = Mode.omcProfile ?? Mode.profile          teams = Mode.portTeams (two 0s and two 1s in game port order)
Q = {slug,queue:"private",room:C,mode:M,players:4,local_players:1,lobby:L,orca_branch:branch,orca_build:B}
K = {omc_session:h[32],omc_player:h[32],omc_fingerprint:h[32]}   (session public key, player public key, gameplay fingerprint)
```

For this build F must resolve to `"brawl-pplus@0"` (Orca `Externals/omc/include/omc/brawl_pplus0.h:14–18`). Preserve Mode exactly. Resolve defaults only at use. A hostname is the ASCII site host without scheme or port. A build version has three decimal components of 1–4 digits each.

## Invite through seating

1. **Host page → site** sends `POST /api/multiplayer/invite {slug,mode:M,branch}` without code or recipient. Require `{code:C,url:str,lobby:true}`. Reuse this reservation for all three invitations. A refused reservation stops launch.
2. **Page → app → Orca** relaunches via `orca.play({slug,branch,room:C,omcMode:Mode,join?:true})`. Only guests set `join:true`. App passes `--embed` and string settings `ORCA_SESSION=1 YOUGAME_STDIO=1 YOUGAME_GAME=slug ORCA_ROOM=C OMC_POOL=pool OMC_MODE=M OMC_ENGINE_RELEASE=B.version OMC_K=4 OMC_MIN=4 OMC_MAX_LOCAL=1 OMC_SEATS=1`. Guests set `ORCA_JOIN=1`. Both enter C. Omit `OMC_MESH`, `OMC_TICKET`, `OMC_IDENTITY`.
3. **Orca ↔ app** uses `yg ` + JSON + LF on stdio. Calls are `{id:uint,type:str,...args}` with success `{re:id,ok:true,result:...}`. Send `{"caps":["join","match","online","omc1:0"]}` then `hello {v:"0.1.0",engine:"dolphin"}`.
   App returns `{signedIn:true,netBroker:{version:1},omc1:{...Q,caps:["omc1:0"],teams,issuerName:hostname,keyId:h[8],issuer:h[32]}}`. Pin the site's first active results public key from `GET /.well-known/omc/issuer.json`, `keyId=H(key)[:8]`. Only if `hello.omc1` is absent can a validated launch omit `orca_branch` in the first `mpTicket` and retry `hello {}` after welcome. Page supplies the branch. Resolve the independent declaration before voting.
4. **Orca → app** creates its Ed25519 session and calls `playerSeat {profile:F,session:K.omc_session,localPlayers:1,ask_sign_in:false}`. App returns `{player:K.omc_player,notAfter:sec,delegation:h[64],voucher?:hex}`.
   The app signs `"omc deleg1" || UTF8(F) || sessionPublic[32] || u8(0) || u64(notAfter)` with the player key. Orca retains the delegated session key and seat through renewals and socket replacements. A seat with under 120 s (the 60 s commit wait + 60 s) left when an offer arrives calls `playerSeat` again with the same session and votes only once the new delegation has at least that long; otherwise it leaves. Do not forward vouchers in votes.
5. **Orca → app** calls `mpTicket {...Q,...K,ranked:false,ask_sign_in:false}`. App validates the run and forwards `{type:"mpTicket",players:4,mode:M,ranked:false,queue:"private",room:C,local_players:1,lobby:L,...K}`. Page derives slug, branch and build from trusted launch data.
   **Page → site** sends `POST /api/multiplayer/ticket {...Q,...K,public:false,visibility:"invite",player_id:str,name:str,anonymous:bool}`.
   **Site → page → app → Orca** returns `{url:str,ticket:str,room:C,queue:"private",player:{id,name:str}}`. The 300 s seat ticket is `body+"."+base64url(HMAC-SHA256(siteKey,ASCII(body)))` where `body=base64url(UTF8(JSON))`, both unpadded.
   Every mint and renewal checks the owner reservation, accepted lease/seat or allowed party destination. Site signs K into `os,omcPlayer,fp` and scopes compatibility to `X=pool+":b"+h[8]+":t:yg"` from the validated declaration and fingerprint. Keep the raw pool in Q. See `multiplayer.ts:391–403` and `ticket/route.ts:845–854,1404–1424,2706–2735`.
6. **Orca → app → rooms** calls `netOpen {ticket:str}` → `{conn:uint}`. App opens ticket-bound WSS `/room/<C>`. App pushes `{push:{type:"net",conn,event:"open"}}` then `{push:{type:"net",conn,event:"message",data:str}}`. Each outbound room frame below uses `netSend {conn,data:str}` → `null`. Data is one JSON text per frame.
7. **Rooms → joining Orca** sends `{t:"welcome",me:id,room:{code:C,slug,mode:M,queue:"private",size:4,round:uint,lobby:{...L,compatibility:X},omc:{fps:450,bps:983040,chars:2048}},...State}`. **Rooms → all** sends `{t:"lobby",size:4,round:uint,...State}` on seating and vote changes.

```text
Player = {id,name:str,user:str|null,away?:true}      Seat = {id,connectionId:id,slot:0..3,localIndex:0,name:str,user:str|null,port:slot,team:teams[slot]}
Details = {lifecycle:"game",revision:r,participants:Seat[],matchId:uuid|null,matchParticipants:Seat[],matchConnections:id[]}
State = {...Details,players:Player[],host:id|null,ready:id[],full:bool,playing:bool}     r = uint, Seat.id = Seat.connectionId
```

8. **Orca → app → page** mirrors a confirmed seat and changes via `mpRoom {code:C,me:id,host:id|null,lifecycle:"game",lobby:L,mode:M,queue:"private",size:4,players:Player[],participants:Seat[],revision:r}`. Clear both arrays and host on exit. Host page polls `GET /api/multiplayer/chat?room=C&branch=branch&held=1` → `{room:{host:id|null},members:[{player_id:id,user_id:str|null,away?:bool}]}` until a live member matches the owner account and room host ID.
9. **Host page → site** sends `POST /api/multiplayer/invite {slug,mode:M,branch,code:C,username:str}` per guest → `{code:C,url:str,to:{username:str,display_name:str|null}}`. **Guest page → site** sends `PATCH /api/multiplayer/invites {id:uuid,status:"accepted",code:C}` → `{ok:true,invite:uuid,seated:bool}`. Acceptance opens the lease. Each unseated guest repeats 2–8 with C.

## One immutable offer, four votes, one decision

10. **Playing host Orca → rooms** sends `{t:"omc1-offer",revision:r}` once on a full idle welcome/lobby at r (`me==host`, four distinct live seats, no away, `playing:false`, `matchId:null`). Deduplicate snapshots. Retry a lost request at r. The page and guests never initiate. Rooms rechecks the current roster and replays the same offer on retry.
11. **Rooms → all four** persists one fresh random `claim:h[16]` and one offer per revision before sending `{t:"omc1-offer",claim,revision:r,offer:E}`. `O=UTF8(JSON.stringify(payload))` once, `E=base64(O)`. Save O and relay E verbatim, including padding. No signatures, BOM or trailing newline in O. Enforce the site's evidence limits of 8,192 bytes for decoded O and 4,096 for T (stricter than OMC1's 16 KiB T ceiling).

```text
declaration = {...Mode,major:1,home:str,branch,version:B.version,commit:B.commit,policy:"void_all",queue:0,friends:1,replay:0|1}
Peer = {player:id,session:h[32],playerKey:h[32],fingerprint:h[32]}       Row = {port:u8,peer:u8,seat:0,team:u8}
payload = {claim,issuer:hostname,deadline:sec,game:uuid,code:C,matchId:uuid,revision:r,compatibility:X,mode:M,
           k:4,min:4,maxLocal:1,declaration,peers:Peer[4],rows:Row[4],rosterHash:hex(D),
           pool,release:B,teams,slug,room:C,queue:"private",orca_branch:branch,ids:id[4],rosterDigest:hex(D)}
ids = peers.map(p => p.player)                      peer 0 = playing host, remaining peers by increasing slot
rows = ascending ports 0..3, peer = index in ids, team = teams[port]      mask[i] = 1 << port owned by i
R = 04 04 || mask[0..3] || concat_rows(port || peer || 00 || team)       22 raw bytes, every element u8
D = H(R)     P = 00 00 01 || u8(declaration.replay)     replay = AND of shareReplay permissions, missing means 0
```

12. **Each Orca** checks the envelope against O, the current revision, independent launch and issuer, deadline, policy, aliases, ordered live IDs, rows, D and its own K. Start a 60 s commit wait per new offer. Waiting for seats has no such timer. Duplicate offers reuse bytes and timer. When a guest socket is replaced before commit, the room resends the identical saved `omc1-offer` to that guest immediately after `welcome`. The guest resends its saved vote. A different O at the same r fails admission. Buffer an early offer during the hello refresh, then validate before voting. Orca accepts a deadline from its own `now` to `now` + 21,600 + 900 s: a PC's clock can run behind the room's, which sets offer time + 21,600 s (w5x4d: a seat 1–2 s behind refused every offer). Every refusal, here and at commit, logs one `OMC1 room failed:` line naming the failed check, never keys, claims, tickets or offer bytes.
13. **Each Orca → rooms**, host included, sends the following exact vote. Decode all hex key material before base64 encoding. `session`, `player` and `fingerprint` are the same bytes as K. The one delegation and its expiry come from step 4.

```text
{t:"ready",revision:r,claim,offer:E,identity:{session:b[32],sig:b[64],profile:F,fingerprint:b[32],mode:M,
                                             seats:[{player:b[32],notAfter:sec,delegation:b[64]}]}}
sig = Ed25519_sign(sessionSecret, ASCII("yougame accept1") || unhex(claim)[16])
```

The signed input is exactly 31 bytes. Call `omc_sign(&me.session,"yougame accept1",rawClaim,16,sig)` once. No prehash, hex text, offer digest or extra domain. The random challenge names exactly one saved O. Rooms must never rebind a claim. T field 9 authenticates the original decoded bytes even when semantically equivalent JSON would parse the same way.

14. **Rooms → all** broadcasts the step 7 `lobby` with `ready:id[]` after verifying the socket's peer, r, claim, exact E, session signature, F, M, fingerprint, player, delegation and `now ≤ notAfter ≤ now+86400`. Count each ID once. **Host Orca → rooms** sends `{t:"begin",revision:r,claim}` once when the same revision's `ready` set in a validated welcome or lobby equals `ids`.
15. **Rooms** serializes commit, rechecks host, unchanged live seats/keys, four unexpired votes and deadline, then signs T once. Recheck after signing before publishing. `deadline` is offer time + 21,600 s. A binary list is ascending `tag:u8 || length:u32 || value` per field, repeated only as specified. T has the following fields in order.

```text
1:issuer hostname ASCII    2:keyId[8]    3:fresh ticketId[16]    4:peer0.fingerprint[32] || UTF8(F) || 00 || UTF8(M)
5:peer || seat || team || peers[peer].playerKey[32]      repeated four times in R row order, raw u8 indices and raw key
6:u64(deadline)    7:R    8:P    9:H(O)    15:Ed25519_sign(issuerSecret,"omc1 ticket" || encoded fields 1 through 9)[64]
```

16. **Rooms** creates six independent random, distinct, nonzero 32-byte secrets, one per unordered pair. Persist them privately with the decision before delivery. For each Orca i, send only its three pairs in ascending j order. `G_i={claim,revision:r,offer:E,ticket:hex(T),machine:i,pairs:[{machine:j,secret:h[32]} × 3]}` with `i,j∈0..3`, `j≠i`. Both endpoints receive the same pair bytes. Hosted grants omit UDP fields. Never send a shared grant.
   Rooms → Orca i first sends `{t:"start",players:Player[],host:id,round:uint,seed:u32,...Details,omc1:G_i}` with the offered matchId, r, frozen seats and `matchConnections:ids`. A socket replacement with the same ID, session, player key and fingerprint after welcome or the host retrying the identical begin gets only `{t:"omc1-commit",...G_i}` on that socket. Never rekey, reissue T or run start twice.
17. **Each Orca** requires its saved attempt, `ids[i]==me`, exact r, claim and E, pinned issuer/key ID, strict Ed25519 verification, expiry, `T.field9==H(O)`, mode, profile, fingerprint, R, P, D, all seat mappings, own delegated key and three unique remote pairs. Ignore clearly older grants. Reject conflicting duplicates. `start` authorizes mesh setup only.

## Peer traffic through GO

18. **Each Orca → rooms → peers** advertises `{t:"msg",d:{k:"relay",v:"1",to:id}}` and `{t:"msg",d:{k:"link",v:"no",to:id}}` per remote. Rooms adds `from:id` from the socket. Filter by `d.to` even on broadcast. After all links agree, send `{t:"omc",to:id,d:base64(datagram)}`. Keep the compact `{"t":"omc",` prefix and unescaped base64 for the relay parser. Rooms unicasts `{t:"omc",from:id,d:base64(datagram)}` unchanged apart from addressing.
   Use §3 framing, ≤1200 bytes. `header="OMC1"||minor:u8||type:u8||flags:u8||phase:u8||ticketId[:8]||seq:u32||ack:u32||i:u8||j:u8`. Controls carry `piece:u32||fragment[≤1162]`, last flag 2, otherwise 0. Phase 0 for HELLO, SELECT, PROPOSAL, SYNC and LEAVE, 1 otherwise.
   `Kij=HMAC-SHA256(pair,"omc1 link"||ticketId||i||j)`. Append `HMAC-SHA256(Kij,header||body)[:8]`. Check `from==ids[i]`, local destination j, tag and replay window before state changes. Controls below go to all three remotes as identical reassembled lists.
19. **All Orcas** exchange `HELLO(1) {1:0u8,2:F,3:fingerprint[32]||M,4:"Orca",5:name UTF8[1..32],7:delay u8,8:maxPrediction u8,11:sharedPicks u8,12:width u16||inputSchema,13:picksSchema,14:D,15:H(T),16:identity,17:firstFrame u32||frameUs u32||hashEvery u32,18:P}`.
    Identity is `{1:session[32],2:fresh nonce[16],3:player[32]||u64(notAfter)||delegation[64]}`. Omit field 9, and field 10 (the engine release): a kit seat has none and refuses it, and T binds the offer whose `release` every Orca checked against its own version and commit. Refuse a peer that sends field 10. Orca 0.9.92 and older sent `10:B.version`. Use minor 0, delay 0–15, max prediction 0–32 and independent picks (0). This build uses `12:u16(64)||"brawl-gfpad-v1"`, `13:"brawl-port-picks-v1"` and `17:u32(120)||u32(16683)||u32(30)`. Validate all four, including delegations and negotiated settings, before CONNECTED.
20. **All Orcas** may preview `SELECT(35) = serial:u32 || preview[0..256]` and each commits `PROPOSAL(2) {5:finalPicks[0..256]}` once. Validate picks per mode. `G=H(concat_i(H(HELLO_i)||H(PROPOSAL_i)))` in ascending peer order, hashing reassembled list bytes only.
21. **Host Orca** sends `SETUP(3) {1:R,2:P,3:H(T),4:G,5:initialRecord,16:startSec u64}`. Check time, picks and policy, load and hold. **Guests** send `ACCEPT(10) {1:H(SETUP)}`. **Host** sends `BARRIER(9) {1:S,5:completeRecord}`. Records are 1–524288 bytes. Validate allowed changes and `S=H("omc1 setup"||H(SETUP)||H(completeRecord))`.
22. **All Orcas** send `READY(4) {1:startL1 u64,2:S,3:H(A)}`. `A={1:2u8,2:F,3:M,4:R,5:P,6:H(T),7:G,8:S,9:startSec u64,10:startL1 u64,11:i u8||session[32]||nonce[16]||fingerprint[32] repeated in ID order,12:minor u8}`. `H(A)[:16]` is distinct from the lobby matchId.
23. **Host Orca** sends `GO(5)` once with exactly the unanimous READY list after all four match including self. Guests require all four matching READYs locally and identical GO. Hold early GO. Only at `OMC_START` does Orca tell the app `yg {"match":1}`.

Relay references are `index.ts:8196–8204,8668–8681` and `Mesh.cpp:481–496,518–550,596–646`. Orca currently caps the advertised 450 frames/s at 150 per socket, 50 per link when all three relay. The cap does not change the wire format.

## After the result · the same room, the next match

24. **Rooms → all** records the attempt's `matchReceipt` or `matchVoid` per seat, then sends `{t:"result",...}` and takes the same room back to its lobby: a step 7 `lobby` at r' > r with `playing:false`, `matchId:null` and `ready:[]`. In w5x4e every seat saw `result` and then `lobby` at r+1 in the same batch, after all four receipts.
    **Each Orca** is bound by the committed attempt (step 17's frozen roster, seats and r) only from its admission until the CPU has reported that seat's receipt or `matchVoid` for it. A newer r before that report still voids the attempt, and so does a frozen-seat conflict. When that r' is the room back in its lobby (`playing:false`, `matchId:null`: rooms voided the attempt, e.g. a seat left after the commit, 8b9rwcte), Orca voids it on this seat too (`void_all` for the CPU, or the finder's own `matchVoid` `drop` for a match the CPU never took), uncounted, and stays in the room as below. A newer r that still plays a match, or a welcome for another room or seat, leaves (`room: the revision moved on after the commit`). After the report, r' only ends the attempt. Orca drops its grant, relay and frozen seats, but keeps the socket, seat, ticket and room. It sends no `leave` and mirrors the lobby via `mpRoom` at r' (`matchId:null`, `ready:false`).
    **A hosted seat treats every attempt-level failure as provisional** for up to `ROOM_SETTLE` (10 s), and waits for rooms' lobby. These failures are a peer's `void_all`, a peer that left or never linked, a direct link closed before it finished, and the CPU's own void (`OMC_LEFT`, `OMC_VOID_ALL_V4`). Orca voids the attempt once, uncounted, reported as above. It stays in the room and asks for no offer. A guest who leaves on purpose voids the mesh for every peer (its `void_all`) before rooms broadcasts its `leave` and then the lobby at r' without that guest (8b9rwcte). Rooms' lobby at r' settles it, and Orca carries on as above. Rooms' lobby at the attempt's own r that still plays it, with the leaver gone, can come before or after the leaver's `void_all`. It is that same provisional failure, not a conflict; so are rooms' other frames at that r. A rooms conflict during the wait still fails at once: a newer r that still plays, a welcome for another room or seat, a lobby whose size is not 4, or a malformed player list. An older r is still ignored. Without a lobby by `ROOM_SETTLE`, Orca leaves (`… (no lobby from the room within 10 s)`). A refused admission is not provisional: `OMC_REJECTED`, or a CPU void for an admission reason or `update_required`, would only repeat on the room's next offer. v4 names the peer whose message was refused, never the refused seat itself, so every seat whose CPU meets the refusal leaves the room at its next frame boundary, a friend room's too, and its panel says `The group could not agree on the match setup`. A seat whose finder met rooms' void first settles as above. The CPU never leaves a hosted friend room after a match, whether it ended normally or void; only the player's own quit, or a refused admission, leaves at once. A hosted queue room has no such wait: after a void, however the CPU met it, the CPU leaves the room at its next frame boundary, as before 8b9rwcte, even when rooms voided the attempt first (`room_stays` keeps only a friend room's seat). No close ends a hosted seat's emulator either: its game goes on, out of the fight or the select, for the room's next match (w5x4k). The exception is guest memory that can't be trusted: a rollback state that could not be restored, or a load barrier refused after it began writing, ends that emulator, as a one-shot attempt's void does. The playing host requests an offer only on a full idle lobby. Once two of its seat's attempts in a row end void, it waits `VOID_BACKOFF` (30 s) before its next offer; a counted result, or a lobby with a player from neither attempt, ends that wait. At `ROOM_VOID_LIMIT` (3) voids in a row, a hosted friend room's seat leaves the room instead of offering again, and its panel says `Left the room: 3 matches in a row didn't count.`
    **Playing host Orca → rooms** then requests the next offer once at r' (step 10). Steps 11–23 repeat in the same room with a fresh claim, O, T and pairs. A claim this seat already voted on is refused.
    **Each Orca's game** meanwhile shows its results screen, which waits for every fighter of the match to confirm, while between matches each machine's controller drives only P1. Orca confirms the others on every machine: its second seat each port the match played but P1 as the results appear, and the next offer's way out all of them, before it leaves the select for the Versus exit (w5x4g: P3 and P4 were never confirmed). This is local menu input outside the mesh: no peer sees it, nothing of it is hashed, and the next match starts from its own setup at the barrier.

## Two byte checks for both test suites

- For claim `000102030405060708090a0b0c0d0e0f` the exact Ed25519 message in hex is `796f7567616d652061636365707431000102030405060708090a0b0c0d0e0f`.
- With host on port 2, peer ports `[2,0,1,3]` and teams `[0,0,1,1]`, R in hex is `04040401020800010000010200000200000103030001`. Both roster hashes must equal `6a71a9dd0130b2790fe41a3b023fff79249480b0fffe4df39c4f83b3f5a97bae`.

## Five integration decisions at the pinned revisions

| Gap | Rooms / site today | Orca today | Decision and reason |
|---|---|---|---|
| 1. Code | `orca-rooms.ts:615–659`, `invite/route.ts:169–179` reserve and confirm. `ticket/route.ts:2255–2263`, `room-admission.ts:26–41` gate access with HTTP 409. | `Source/Core/Core/Orca/Session/Online.cpp:390–410`, `YouGameMatch.cpp:739–781` use supplied C. Only a roomless owner generates a fallback. | Page reserves, both join C. Keep PR 6068 authorization. An engine fallback has no standing here. No new API. |
| 2. Initiator | `index.ts:8345–8357` waits for a seated request at r. `index.ts:6429–6444` publishes `ready`. | `YouGameMatch.cpp:2656–2675,2695–2728,2773–2790` only receives offers and waits for `readyIds`. Begin already includes claim. | Host requests once and reads `lobby.ready`. A single initiator avoids duplicate broadcasts and preserves the current schema. |
| 3. Payload | `omc1.ts:84–111` already has mode, counts, claim and revision alongside code, declaration and rosterHash. | `Mesh.cpp:54–66,229–244,267–288`, `YouGameMatch.cpp:241–274` require launch projection, ordered IDs and digest. | Append the nine fields in the last payload line before freezing. Preserve existing fields for `omc1-friends.ts:17–46`. T binds one byte string. |
| 4. Proof | `index.ts:8359–8373`, `omc1.ts:115–123`, `queue-ticket.ts:192–237` verify challenge and delegation. | `YouGameMatch.cpp:277–285,2726` echoes three public values. `Signing.cpp:149–200` has the delegated signer. | Use step 13. Public data is copyable. The existing verifier and `desktop/src/orca-bridge.ts:221–262` already accept this proof. |
| 5. Grant | `index.ts:4128–4130,7953–7954`, `game-lobby.ts:1340–1345` return shared base64 T and E only. | `YouGameMatch.cpp:2543–2566,2729–2769`, `Mesh.cpp:247–355` require hex T, machine and pairs. | Use one per-seat formatter for both deliveries. Only the grant converts T to hex. Preserve base64 T and E for results. This supplies §3 secrets privately. |

## Change list · estimated changed lines including guards

**ROOMS/SITE — doubles-lead**

- `omc1.ts:58–111` and `index.ts:8345–8357` (20–35 lines) pass trusted `meta.slug`, project the nine fields, freeze and bound O. Keep `ticket/route.ts:1404–1424,2255–2263` and `room-admission.ts:26–41` unchanged (0).
- `index.ts:7311–7315,7422–7451,7875–7879,8345–8364,8974–8979` (25–45) check slug and initial owner, enforce host requests, invalidate attempts safely and publish advanced revisions.
- `omc1.ts:166–173`, `game-lobby.ts:1007–1036,1340–1345,1634–1636`, `index.ts:4128–4130,6142–6156,7953–7954,8333–8343,8375–8380` (55–90) persist the pair table privately, use per-seat start and identical retry grants, keep the results allowlist.
- `rooms/test/omc-relay.test.mts:591–610,716–729,807–826` (60–100) cover the byte checks, a nonzero host port, signed votes, stale claims, six symmetric pairs, no disclosure to other seats or results, and exact recovery.

**ORCA — omc-orca**

- `YouGameMatch.cpp:2656–2728,2773–2790` (35–60) request once on the complete live snapshot, retry on loss, read `ready`, handle newer revisions, wait for the pinned declaration.
- `YouGameMatch.cpp:241–285,1907–1946,2726`, `Mesh.cpp:229–244,267–328` (55–90) check the projection and local mapping, sign with `omc_identity.session` and encode the delegated vote. Use `Externals/omc/include/omc/identity.h:22–57,86–99` unchanged.
- `YouGameMatch.cpp:2543–2566,2731–2746` (10–20) require all grant bindings and reject changed pairs on retry. Preserve `TeamSetup.cpp:55–76` and `MeshSession.cpp:50–101` (0).
- `Source/UnitTests/Core/Omc/HostedPoolTest.cpp:1143–1166` (60–100) replace the synthetic nonhex claim, public echo and `readyIds` with one synthetic rooms exchange, verify the signature and mutate one byte of O to assert rejection.

## Failure and security rules

- A code or pending invitation alone never authorizes entry. For this page-reserved flow require the site's signed `lo:1` (`ticket/route.ts:2262,2713`) on fresh OMC1 creation so a stale member ticket cannot create the room as owner. Keep the elected playing host independent. Pin the issuer through `desktop/src/orca-pool-online.ts:23–49`. The player signing key stays in the app (`desktop/src/player-key.ts:187–192`).
- Withdrawal `{t:"ready",revision:r,claim,ready:false}`, expiry or a changed roster, key or host clears votes. Advance r before replacing O. A rematch gets fresh material. Reject stale commands with `{t:"command-error",action:str,code:"omc1_admission",error:"Waiting for the committed roster"}`. Preserve identical retries only.
- Keep pair secrets off shared frames, mirrors, logs, receipts and result outboxes. Delete them at terminal cleanup. Link authentication gives no confidentiality. A real committed drop voids all. Only an authenticated socket replacement can recover a live grant. An authenticated setup mismatch sends `update_required` to everyone, divergent start L1 is desync. Never downgrade. Record private results without ratings.
- On a committed failure Orca emits `yg {"matchVoid":{reason,frame:uint,room:C,rev:r}}` then `yg {"match":0}`. The app sends `{type:"matchVoid",reason,frame:uint,room:C,rev:r}` on its own socket. Allowed reasons are `"drop" | "desync" | "timeout" | "admission"` (`game-lobby.ts:1314–1321`).
- The group receipt ID ends before field 16 (OMC1 §6). Each Orca attaches only its own step-4 `voucher`, so the bytes differ per seat only after the ID. Every Orca checks the all-peer-signed core and sends the receipt bytes unchanged. The site signs vouchers (`omc vouch1`, issuer name and keyId in fields 1 and 2) with the RESULTS key that issues T, so Orca pins the hello.omc1 authority (`issuerName`, `keyId`, `issuer`) as its only voucher key. A voucher attributes its port's account only if it names that port's T player and F and verifies under that key at A's start. One that fails any of these checks attributes nothing, and Orca logs which check failed. It never voids the result: the site checks vouchers independently. Only a malformed tail refuses the receipt: a field other than 16, or vouchers out of port-then-byte order or identical. When Orca leaves a committed room (a void, stop or failure: after a receipt a hosted room stays, step 24), it leaves and closes the room only after it has emitted that attempt's `matchVoid` or receipt, waiting at most 2 s for the CPU's next frame. A new room or shutdown closes it at once.
