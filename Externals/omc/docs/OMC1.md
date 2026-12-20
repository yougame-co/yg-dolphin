# OMC1 · one game across N machines

**D0 wire freeze, version 1.0.** This is the normative contract for the
[ABI v4 declarations](../include/omc/omc1.h) and [goldens](../vectors/omc1/).
Runtime support follows separately. [OMC0](WIRE.md), its compatibility key,
v2/v3 entry points, tickets and recordings remain frozen.

## 1. Selection and identity with OMC0

A peer is one computer. A port is one controller in the simulated game.
Ordinary singles use OMC0, including when both builds support OMC1. For
more than two peers, or an explicit OMC1 mode (including a two-machine
team match or conformance run), use a distinct pool compatibility component
`OMC1`. Preserve the gameplay fingerprint. The mode and committed lineup
select which HELLO to offer. An OMC0 HELLO uses exactly [WIRE](WIRE.md),
including its minor byte, fields and header. An OMC1 HELLO uses §§3–4.
**Only unanimous matching HELLOs select the version.** Never mix versions
on different links, send extensions to old singles builds, retry on a
lower version, or interpret the absence of a packet as a version offer.
An incompatible offer at admission fails the group with `update_required`.
Unauthenticated traffic cannot cause that decision.

**Pool version rule.** A pool is defined by the major version of its
shared agreement. Changing match rules, result format or join requirements
incompatibly creates a new major and pool. Additions existing members can
ignore are minor releases in the same pool. Every peer supports minors
0 through its advertised maximum. The HELLO magic must match and field 1
offers that maximum. Negotiate the **highest common minor**, the minimum
of all N maxima. HELLO headers always use minor 0. After admission send
the selected minor, never a per-pair value. Before learning the minor,
send SYNC and LEAVE at 0. A receiver must tolerate these crossing
admission. Retain complete HELLOs for G even when skipping a future
optional field. A new minor may add ignorable HELLO fields at keys 128..255.
Skip such fields, in order, without dropping them from hashed bytes.
Never require a new field from an older member. Buffer a later control
that crossed another link's HELLO until the group minor is known, then
verify its header. A retransmitted HELLO always keeps its original
minor-0 header and maximum offer.

| HELLO offers | Outcome |
|---|---|
| 1.0, 1.2, 1.1 | OMC1 minor 0 on all links |
| 1.3, 1.2, 1.3, 1.2 | OMC1 minor 2 on all links |
| 1.0, 0.1 | Different major pools, update_required on a forced mismatch |

**Engine capability (errata 12-18, no wire change).** A build advertises OMC1 to its host or library through its existing capability list, as the single token `omc1:<max minor>` (for example `"omc1:0"`; in the yg caps line, `yg {"caps":[...,"omc1:0"]}`). The number is the same maximum minor its HELLO offers. An absent token means OMC0 only. Never infer OMC1 support from an engine name or version. A host or library offers OMC1 pools and tickets only to a build that advertises the token, and only within the advertised minor.

For N=2, hold the profile, mode, complete setup, frame numbering, cleaned
per-port inputs (including delay) and initial state fixed. In an uncapped
virtual-clock replay, require identical canonical game state bytes at the
start and after **every confirmed frame**, including corrected frames.
Compare the complete setup bytes, start L1, each frame's concatenated pad
bytes, proof columns when present, checkpoint frames and L1s, final frame,
final L1, XXH3 input hash and every common result field bit for bit.
With complete results the [OMR0](OMR.md) SETP, STRT, INPT, HASH and RSLT
payloads match after projecting away ownership. A sparse legacy result
only supplies the rows it names. Ignore transport, timing, speculative
frames, HEAD metadata, receipt envelopes and signatures in this comparison.
The unchanged OMC0 packet trace is a separate byte-for-byte requirement.

## 2. Committed roster and policy

Integers are big-endian and unsigned unless marked signed. A bare byte is
u8. `|` means concatenation, quoted strings are ASCII without a terminator,
`H` is SHA-256, `mac(k,x)` is HMAC-SHA256, `[:n]` takes the first n bytes.
A *list* is a sequence of `key:u8 | length:u32 | value[length]`, keys
ascending, present exactly once unless optional or repeated as specified.
Except for §1 extensions, reject missing, extra, duplicate, out-of-order or ill-sized
fields, overflow and trailing bytes. IDs (profile and mode) are 1–63
printable ASCII bytes. Release and schema IDs are 1–64 visible ASCII
bytes (0x21–0x7e). Compare exact bytes. All digests are 32 raw bytes.

Use the pool's saved **committed** decision. Recover a lost reply by claim
ID, checking the identical ordered offer, immutable entry versions,
declarations and unanimous votes. A listing, hold, local timeout or
partial vote cannot start play. The host of the pool never reorders or
fills seats. The playing host is peer 0, independent of the proposer,
room owner and pool service. One commit, one ticket, one game. Deduplicate
retries and recover the same decision before reusing a seat. A rematch
takes a fresh commit. The [poolhost proof](../matchmaker/poolhost/README.md)
models the decision only. Ticket issuance and delivery are separate work.

```
R = N:u8 | M:u8 | port_mask[N] | M * (port | peer_id | local_seat | team_id)
P = drop_policy | queue | friends | share_replay
D = H(R)
```

* N is the actual peer count, 2..OMC_MAX_PEERS (build capacity currently
  4). M is the actual occupied port count, N..OMC_MAX_PORTS (8). Take
  both from the committed setup within the mode's declared ranges.
  Never infer two, pad to capacity or serialize a C struct.
* IDs are dense 0..N−1. Rows are strictly ascending by game port 0..7,
  gaps allowed. Each peer owns at least one. Local seats start at zero
  and count only earlier rows of that peer. Each mask is exactly the OR
  of 1 shifted by each of its ports. No overlap, spare bits or truncation.
  Team IDs 0..254 are match-local. 255 means individual play. Validate
  the team layout against the mode, independent of which seats share a
  computer. Number ports and seats once at commit.
* Drop 0 = `void_all`. Other values are reserved. Queue 0 = unranked,
  1 = ranked. Friends and share_replay are each 0 or 1. Private rooms
  use friends=1 and queue=0 and **record results** without ratings.
  share_replay is the AND of the participating modes' permissions. A zero
  suppresses public replay sharing while preserving result recording.
  Reject unknown policy values and friends+ranked. A ranked encoding
  does not by itself make a match eligible for a ladder.

The commit issuer signs **T**, a list. Fields 1–6 use [ticket layouts](IDENTITY.md#ticket)
(issuer, key ID, fresh 16-byte ticket ID, fingerprint/profile/mode,
repeated machine/seat/team/player public key, expiry). Field 4 names
peer 0's selected fingerprint. Field 5 occurs M times in **R row order**,
machine = peer ID. Field 7 is R, 8 is P, 9 is the 32-byte commit digest
provided by the issuer (H of the immutable signed-offer payload bytes,
excluding signatures). It binds the pool, claim, ordered entries with
versions and declarations, settings, mode, policies, issuer and deadline.
Use the original bytes from the commit service, never reserialize its
JSON. Field 15 is the 64-byte Ed25519 signature over
`"omc1 ticket" | all preceding fields`. T is at most 16 KiB. Verify issuer,
signature, expiry at admission, commit digest, lineup, policies, player
keys and declared mode locally. Do not use a legacy ticket as T. The
transport of commit evidence and the native launch format are out of scope.

**Private rooms.** The trusted room service is the commit issuer for
the room attempt. It freezes the ordered lineup after unanimous acceptance
and signs T under its own issuer and key ID with the same ticket purpose.
Field 9 is H of the **exact room attempt offer payload bytes** accepted
by the participants, without signatures, re-encoding or added newline.
Compare against the saved attempt and verify the service's signing key.
T, SETUP and A must all carry friends=1, queue=0 and the agreed replay
choice. A private result goes to friends history with no rating. See
[the room example](../vectors/omc1/receipt-cases.txt).

## 3. Datagrams and link state

One datagram is 26 header bytes, 0..1166 body bytes and an 8-byte tag.
At most 1200 bytes total. Numeric offsets start at zero.

| Offset | Bytes | Meaning |
|---|---|---|
| 0 | 4 | `OMC1` |
| 4 | 1 | minor per §1 |
| 5 | 1 | type |
| 6 | 1 | 2 on the last control piece, otherwise 0 |
| 7 | 1 | phase 0 for HELLO, PROPOSAL, SELECT, SYNC and LEAVE, 1 for all others |
| 8 | 8 | first eight bytes of T's ticket ID |
| 16 | 4 | packet sequence from 1 |
| 20 | 4 | next control piece expected **from this destination**, from 0 |
| 24 | 1 | source peer ID |
| 25 | 1 | destination peer ID |
| end | 8 | `mac(K(src,dst), header \| body)[:8]` |

The private handoff supplies a fresh independent 32-byte secret to each
unordered pair, known only to the endpoints and issuer. For direction
i→j derive `K(i,j) = mac(pair_secret, "omc1 link" | ticket_id[16] | i | j)`.
Check size, session, distinct in-range IDs, expected source and local
destination, then tag in constant time before changing state. Authentication
does not encrypt a datagram. Keep addresses, grants and vouchers off this wire.

Maintain separate send and receive state per pair across all paths.
Use [OMC0 serial arithmetic](WIRE.md#packet) and a 64-packet replay window
per source. A new transmission, including a resend, gets a fresh number.
Copies on two routes use the same bytes and count once. Drop bad tags,
wrong routes, duplicates, stale packets and the half-range ambiguity
without touching ACKs, clocks or game state.

Types 1–11 are reliable controls. Body = `piece:u32 | fragment`, with
up to 1162 fragment bytes. Split a list into consecutive full fragments
then a last fragment (flag 2). Keep type and phase fixed through a message.
Reassemble at most 1 MiB per link. Accept only the next piece, advance
the cumulative ACK after retaining it, re-ACK duplicates and gaps. Dispatch
only complete lists once in order. A message whose length is a multiple
of 1162 ends on its last full piece. Send at most 16 outstanding pieces per
link. Ignore regressing ACKs and ACKs beyond sent pieces. Resend from the
first unacknowledged piece after max(50 ms, 1.5 × link RTT), initially
50 ms. Piggyback the ACK or send SYNC on the next update. Control indices
and game frames never wrap in a commit. End before exhaustion. No packet
or ACK on one link advances another. Unknown types, flags or incompatible
control formats fail version admission (§8).

## 4. HELLO through GO

Send each control to **every** other peer, identical list bytes in
separately addressed packets. Host-only means only 0 can originate it.
Include self exactly once in each equality check. Buffer valid early
messages behind their prerequisites across links, subject to the same
size and time limits. A conflicting second value from one peer fails the
group. A retransmitted piece has no second effect.

| Type | Control | List fields |
|---|---|---|
| 1 | HELLO | 1 maximum minor u8, 2 profile, 3 fingerprint[32] then mode, 4 display build, 5 display name, 7 delay u8, 8 max prediction u8, optional 9 group digest, optional 10 engine_release, 11 shared picks u8, 12 width u16 then input schema, 13 picks schema, 14 D, 15 H(T), 16 identity, 17 first_frame, frame_us, hash_every (three u32), 18 P |
| 2 | PROPOSAL | 5 final picks, bare profile bytes, 0..256 |
| 3 | SETUP (host) | 1 R, 2 P, 3 H(T), 4 G, 5 initial profile record, 16 start Unix seconds u64 |
| 9 | BARRIER (host) | 1 S, 5 complete profile record |
| 10 | ACCEPT (guest) | 1 H(SETUP) |
| 4 | READY | 1 start L1 u64, 2 S, 3 H(A) |
| 5 | GO (host) | exactly the unanimous READY list |

1. **Admit.** Compare all N HELLOs before CONNECTED. The selected mode
   is the host's first common mode permitted by the commit, already pinned
   in T, so field 3 occurs once. Require equal fingerprints or the same
   verified [equivalence group](WIRE.md#equivalence-groups) containing
   all of them. Omit 9 when no group was committed. Require identical
   profile, mode, major, release (all absent also matches), shared
   picks (0 independent, 1 unanimous shared), effective input width and
   schema, picks schema, D, H(T), timing and P. Resolve profile defaults
   before encoding. Never bridge a release difference through equivalence.
   Frame time and checkpoint interval are nonzero. Width is positive and
   each peer's width × local seats fits 1024 bytes. Delay is 0..15 and
   prediction 0..32, negotiated as in §5. Sanitize display text as in
   WIRE (build ≤64, name 1..32 UTF-8 bytes). It plays no role in matching.
   Field 16 uses [identity fields 1, 2, 3](IDENTITY.md#in-the-match) only,
   a distinct session public key, fresh 16-byte nonce and one 104-byte
   delegated seat per owned port in local order. Validate each delegation
   with the profile, peer's session key, local seat, ticket player key and
   time. A guest can use a fresh player key. No unsigned fallback.
2. **Choose.** SELECT (35) = serial u32 from 1 then up to 256 bare pick
   bytes. Follow [SELECT](SELECT.md) per source, newest valid only, never
   binding, never overriding a commitment. Drop malformed previews. Each
   peer commits once independently, including an empty proposal for a
   no-picks mode. Validate the declared format, exact seats and mode rules
   on every machine. Never take ownership from a pick. Check all final
   picks before accepting SETUP. Different players can pick differently.
3. **Freeze.** With i in ascending peer order, let
   `G = H(concat_i(H(HELLO_i) | H(PROPOSAL_i)))`. Hash reassembled list
   bytes only, excluding piece and packet headers. Host sends SETUP
   after all proposals. Check R and P against T, G, start time against
   T and delegation validity, and the initial record against the mode and
   picks. Refuse a second SETUP. Load and hold before the first frame.
   Each guest sends ACCEPT when committed to loading (READY implies it).
   Host fills only profile-authorized loaded values and sends BARRIER.
   Each record is 1..524288 bytes. All peers recheck the complete record
   against the initial one before applying it.
4. **Start.** Compute `S = H("omc1 setup" | H(SETUP) | H(complete record))`
   and the match part A (§6). At the held start, send READY. The host
   sends GO exactly once after N identical READYs. Each guest additionally
   requires all N matching READYs locally and identical GO before START.
   Hold an early GO behind missing READYs. Ignore speculative play until
   START. A release, schema, pick, version, roster, policy, setup or
   transcript mismatch sends `update_required` to **everyone**, even if
   it arrived before their HELLO. Different start L1s are a desync (§6).

## 5. Per-peer play

**INPUT (32)** uses the [OMC0 body](WIRE.md#other-packets). The header
addresses the stream. Only its owner can supply frames for it.

```
head:u32 | ack:u32 | first:u32 | count:u8 | packed rows
```

* Head is the next new simulation frame, stable during split replay.
  ACK is the first frame from the destination still missing here.
  First is the first sender frame in this packet, count is 1..255.
  An **ACK-only** packet uses the same type, count zero, first equal
  to the sender's next unsampled input frame and no packed bytes.
* One row is the sender's occupied ports in ascending order, each
  exactly the agreed width. Clean each pad identically on send and
  receive. Use [packed rows](OMR.md#packed-rows) starting anew in
  each packet. Require exactly count × row width decoded bytes. Check
  bounds, arithmetic and the whole packet before accepting its ACK.
* Start each `next[i]` and remote `acked[i]` at first_frame. Here
  `next[self]` is the exclusive local input tail. A remote next advances
  only over a contiguous prefix. Trim identical overlaps, discard gaps
  for resend, reject conflicting retained inputs as desync. Never write
  outside the live ring window. Ignore a regressing ACK or one beyond
  the local sent tail for that destination. Only source i changes
  acked[i]. Retain local rows down to min(acked[i]) over remotes.
* On every update during play (including waits and pending finish), send
  separately to each remote from its ACK, oldest first. Fit whole rows
  into the MTU, up to four packets per destination per update. Send an
  ACK-only packet if there are no rows. A lost packet is covered by the
  next send. Use the OMC0 256-row ring and half-ring send/receive window
  per stream. Backpressure before overwriting needed rows. During a wait
  for remote input still publish local input, including with window zero.
* **Confirmed** = min(next[i]) over all N, exclusive. Finalize only below
  min(confirmed, actually simulated cursor, earliest pending correction,
  disputed finish + 1 if any). A sender's ACK of local rows proves
  delivery only. It cannot confirm other peers' inputs. Record and hash
  the cleaned, unpacked, confirmed stream by **frame then game port**.
* Prediction depth W = minimum of all advertised maxima. Frame f may run
  only with every local pad and f < next[i] + W for every remote, using
  widened arithmetic. Predict each missing stream independently from
  its last contiguous row, initially zeros. At W=0 require real inputs.
  Keep OMC0 delay semantics, repeating on a rise and skipping on a fall.
* Compare corrections to the pads actually simulated. Restore the single
  shared state before the **earliest** wrong frame across all peers.
  Invalidate speculative hashes and finishes from there. Coalesce changes
  before replay and rerun each affected frame once per pass, in game-port
  order. New corrections during a split can move the rewind earlier.
  No new frame until caught up. Never finalize through an unfinished replay.
* One budget per update covers **all** re-simulation work, including
  repeated corrections from N streams. Use OMC0's measured ADVANCE cost,
  max(EWMA,p95) over the last 32 samples within two seconds. AUTO reserves
  one normal frame and 5% of frame_us, zero disables budgeting. Split
  when the remaining budget cannot pay for the next replay, allowing one
  indivisible frame for progress. Preserve the original head. Charge
  actual work once, never allocate W frames or a time budget per remote.

**SYNC (33)** has [OMC0's 16 bytes](WIRE.md#other-packets), per link,
every 166 ms and for control ACKs. Maintain independent echoes, RTT and
signed lead estimates. Apply OMC0's plausibility filter per remote,
discard samples older than three SYNC periods. Use **one** limiter with
the maximum local-minus-remote lead, the slowest live peer. Do not speed
up on incomplete samples. At most one paced adjustment after a new frame, none
during replay, recovery or a wait. Never stack a kit limiter on top.
Automatic input delay uses the largest fresh RTT, with the existing
one-way rounding and no decrease in play.

## 6. Checkpoints, results and receipts

**A**, the match part, is a list. This names the exact signing context.

| Key | Value |
|---|---|
| 1 | format 2 u8 |
| 2, 3 | profile, gameplay mode |
| 4, 5 | R, P |
| 6, 7, 8 | H(T), G, S |
| 9, 10 | SETUP start seconds u64, start L1 u64 |
| 11 | repeated N times in ID order, peer ID then session public key[32], nonce[16], selected fingerprint[32] |
| 12 | negotiated minor u8 |
| 13 | optional group digest, exactly when HELLO used it |

Match ID = H(A)[:16]. All signatures use strict Ed25519 verification as
in [IDENTITY](IDENTITY.md#encoding). Use distinct purposes exactly as
written. State and result bytes have no field framing inside them.

```
state = frame:u32 | L1:u64 | SHA-256 of cleaned input stream through frame
B     = final state | XXH3-64 of that stream:u64 | M:u8 | M * result_row
result_row = port | peer_id | local_seat | team_id | placement | stocks | damage_bits:u32
```

| Type | Control | List fields |
|---|---|---|
| 6 | HASH | 1 state[44], 16 signature over `"omc1 hash" \| H(A) \| state` |
| 7 | DESYNC | 1 frame u32, 2 reporting L1 u64, 3 compared L1 u64, 4 compared peer ID |
| 8 | RESULT | 1 B |
| 11 | RECEIPT | 1 H(A), 2 H(B), 16 signature over `"omc1 result" \| H(A) \| B` |

For each finalized frame with frame % hash_every = 0 send HASH. Store
by (peer, frame). Compare only like frames as they become available.
A later frame never fills a gap. Do not evict an unresolved checkpoint
to make room for another. Stall or time out when storage is exhausted.
Increment checks_equal once per frame after **all N** verify and agree.
An invalid signature, conflicting input, unequal state (including the
input digest) or result disagreement sends DESYNC to all and voids the
match. The first detector reports the peer and frame even if the L1s
match. Preserve signed evidence per peer. No pair can outvote a mismatch.

Propose RESULT only after the end frame is final and all checkpoints
through it have been sent. Cover each R row exactly once in order with
the same first four bytes. Placements are 1..M, ties allowed. A team
ladder mode gives teammates the same placement and groups by team ID.
Stocks and raw damage bits follow OMR. Compare the complete B byte for
byte. A different end frame or a confirmed non-ending frame where
another game ended is a mismatch too.

Only after all required checkpoints compare equal, N identical results
are present, and every remote ACK covers the sender's last RESULT piece,
send RECEIPT to each remote. Verify under the session key of the source.
Continue control ACKs and retries through completion. Require N valid
signatures on the same result and ACKs of the local RECEIPT from **every**
remote before emitting OMC_RESULT. Neither a transport ACK alone nor
a partial signature set is a result.

The portable receipt is a single canonical list, assembled locally from
the packets. The signed roster and policy are embedded in A.

| Key | Value |
|---|---|
| 1, 2 | A, B |
| 3 | repeated M times in port order, port then delegation expiry u64 and delegation signature[64] |
| 4 | T, including issuer signature |
| 5 | repeated N times in peer order, peer ID then RECEIPT signature[64] |
| 16 | optional repeated voucher, port then voucher bytes, sorted by port then voucher bytes, no duplicates |

Receipt ID = H(all fields before 16). Verify the entire structure, T
against the trusted issuer at the recorded start, A against T and the
group, B against R and the mode, every delegation against its ticket
player and session key, and every peer signature. Enforce exact counts
and uniqueness. Verify voucher issuer, subject, player, profile and
dates separately before account attribution. No voucher is needed for
guest history. Keep identity mappings private for streamer display.
Store the result for private games too. Ladder eligibility is separate
and can require a trusted commit, shared fingerprint and verified accounts.
Keep OMR0 game chunks per §1. Save T and the receipt alongside the record,
outside the gameplay hash.

## 7. Mesh, relay and migration

Each unordered pair has its own candidate set, route election, relay
capability, timers, packet window and path status. Start direct and
relay together. Apply [relay election](RELAY.md#in-go) per pair with
the lower ID choosing and the higher answering. Reprobe after 3 s
without direct traffic. A route change preserves link state, roster,
ACKs and deadlines. No host forwarding, even on fallback.

* Fan out one addressed packet per destination. A room maps the
  committed peer IDs to its own connection IDs and passes each copy
  with the [room envelope](ROOM_RELAY.md). Check the connection-bound
  source against header byte 24 and local ID against byte 25. Scope
  capabilities and LINK answers per pair. Use direct only on two yeses.
* For UDP relay seating use [RELAY](RELAY.md#the-packets) with OMCP
  version 1, ticket ID length 16, and `peer_id | N` in place of machine.
  Derive the seat key as
  `mac(relay_secret, "omc1 relay" | ticket_id | peer_id | N)`.
  Provision only that peer's seat key privately. Cookie input is
  `"omc1 cookie" | ip[4] | port:u16 | ticket_id | peer_id | N | minute:u64`
  under the relay secret, truncated to eight bytes. Keep the join,
  cookie, joined and refresh timing, expiry and per-seat limits in RELAY.
  Require 0 ≤ peer_id < N and consistent N throughout the reservation.
  Forward only OMC1 from the seated address with matching ticket prefix
  and source to the single seated destination on that ticket. Never
  broadcast one MAC or deliver back to its sender. Refuse ambiguous
  session prefixes at a shared address. Endpoints verify every copy.
* For direct migration use
  `"OMU1" | kind | src | dst | ticket_id[16] | nonce[16] | tag[8]`.
  Kind 1 challenges, 2 answers with the IDs reversed and same nonce.
  Tag is mac(K(src,dst), all preceding bytes)[:8]. Trigger only on a
  fresh, newest authenticated session packet from a candidate direct
  address. Maintain one random challenge per remote, bound to the exact
  candidate IP and port. Keep the old route active. Ignore the candidate
  packet for delivery, ACKs and clock updates until proven. Answer only
  on known direct routes. Require a valid matching response from that
  candidate within 2 s. Consume the nonce once. Throttle retries or
  replacement to 200 ms, retries retain nonce and expiry, replacements
  use a fresh nonce. Never migrate a relay address or consume another
  peer's pending challenge. Path packets carry no game or ACK state.

## 8. Departure and the common decision

LEAVE (34) is exactly one byte. 1 = `void_all` for any departure, 2 =
`desync`, 3 = `update_required`. Map intentional leave, host loss,
load failure, link timeout and failure to complete signatures to 1.
A DESYNC control also implies 2. An admission failure implies 3.
Report local detail separately. A peer never becomes a replacement
host, leaves an empty pad or continues with a smaller roster.

Track silence and blocked progress per peer using [WIRE timers](WIRE.md#other-packets).
Start at first update, meet at least 60 s, HELLO within 20 s of first
contact. Allow 60 s from first proposal to last, 180 s from all proposals
to SETUP, 90 s from host READY to ACCEPT, 120 s for load and first input.
Warn after 2 s silence, void after 7 s. After first input apply the
7 s stall budget, repaying 100 ms per new contiguous frame from that
peer. Bound an outstanding final checkpoint, RESULT or RECEIPT wait
by 7 s without progress per link. Keep ACKing final retries for 7 s
after local completion, even when the game has already closed its view.
SYNC and unrelated peers cannot pay a stalled peer's debt.

On local failure or authenticated LEAVE stop advancing and signing,
relay the same reason in fresh LEAVEs on all links three times, report
it to the commit service and end unscored. Process even before HELLO
and irrespective of missing pieces. Deduplicate by ticket and reason.
For simultaneous causes use 3 before 2 before 1. Emit one terminal
event, OMC_REJECTED for 3 and OMC_VOID_ALL_V4 otherwise. Preserve
OMC_DESYNC details before the terminal event for 2.

A partition can hide the last packet. Local completion is provisional
for scoring. The recorder closes the ticket once, on identical complete
receipt IDs submitted by **every peer**, or void on any failure report,
conflict or missing report by the commit service's reporting deadline.
The deadline must allow the game to finish after admission. Ticket
expiry limits new starts. Submissions are idempotent.
A closed decision is immutable. Disconnected peers recover that same
reason by ticket ID. An isolated peer can only show an unscored outcome
pending recovery. No subset can score, even with a complete receipt.

## 9. C ABI v4

Include [omc/omc1.h](../include/omc/omc1.h) explicitly. The session and
driver have distinct opaque v4 handles. All symbols here are declarations
for implementers. Legacy names, size queries, macros, callbacks and
omc_stats stay unchanged. Never cast between versions.

**External-plan restore range (errata 12-18, no ABI or wire change).** `omc_drv_plan.load` stays `int32_t`: `-1` means no restore and any other negative value is invalid. An external-plan driver therefore supports frames 0 through 2^31−1 (over 414 days at 60 Hz). A session reaching frame 2^31 while driven by an external plan ends with the common decision as a protocol failure, never wraps. Sessions driven through the host `run` callback use the full non-wrapping u32 frame range.

* Zero-initialize and set each caller-supplied struct_size to the current
  sizeof, including config.roster and callback tables. Check for exact
  sizes before reading past the size or touching output. On failure
  constructors return NULL and sized reads return −1 without writing.
  Fill nested output sizes in the library. Compare size queries before
  using foreign bindings. Limits in arrays are local capacity only.
* Supply the trusted issuer, T, commitment, actual roster, one pair
  secret per remote, and delegated local identity at construction.
  Copy inputs, retain callback contexts through free. Validate before
  sending. Session send and driver read are required for the driver.
  Manual sessions feed omc_receive_v4 (1 accepted, 0 dropped). Serialize
  calls, use monotonic microseconds and keep polling during loading.
* As in [session.h](../include/omc/session.h), action calls return zero
  on success. check_pick and check_setup return zero on acceptance and
  must enforce the mode, with initial=NULL for the initial setup.
  A complete receipt read checks its issuer and signatures. The caller
  checks the returned match and policy against the saved commit before
  recording a result.
  A profile taking arbitrary pads may omit clean. Session update returns
  borrowed events until the next update. PEER_INPUT and PEER_ACK may
  coalesce by peer per update. They report exclusive indices. Read
  stats.confirmed for the group frontier. ADVANCE carries every pad in
  port order. Call frame_done after every ADVANCE, including replays.
  READY and GO events carry D and S. SETUP carries D, S becomes available
  at BARRIER. Admission failures report the local detail code and common
  text `update_required`. Status strings and records are borrowed until
  the next update or free.
* Driver callbacks follow [driver.h](../include/omc/driver.h) with
  lengths and peer-indexed picks. Supply load, hash, over and host setup.
  If picks is NULL, commit an empty proposal. The driver supplies frame, L1
  and input digests. The over callback fills the rows. Without run, consume the plan
  before the next frame call and call after once per ADVANCE. Callbacks
  borrow bytes only for the call. Copy any retained receipt. Free drains
  I/O and calls done once. Use the borrowed driver session for SELECT,
  delay, pacing and leave, never update or free it separately.

## 10. Conformance vectors

[The five text files](../vectors/omc1/) each contain one example in
delivery order, one label, space, lowercase hex and LF per line.
TICKET is T. HELLO through RECEIPT and ACK are full datagrams including
the MAC, with source and destination at offsets 24 and 25. COMPLETE is
the assembled receipt. RECEIPT_ID is its digest. OMC0_INPUTS and OMC0_L1
are reference gameplay bytes for the two-machine cases, unpacked pads
then (on the next line) start L1 followed by each post-frame L1 as u64s.

| File | Owner IDs by port | Teams | Queue | Friends | Share replay |
|---|---|---|---|---|---|
| [1+1](../vectors/omc1/1+1.txt) | 01 | individual | unranked | 0 | 1 |
| [2+1](../vectors/omc1/2+1.txt) | 010 | individual | unranked | 1 | 0 |
| [2+2](../vectors/omc1/2+2.txt) | 0101 | 0101 | unranked | 1 | 1 |
| [2+1+1](../vectors/omc1/2+1+1.txt) | 0120 | 0011 | unranked | 0 | 0 |
| [4x1](../vectors/omc1/4x1.txt) | 0123 | 0101 | ranked | 0 | 1 |

The [fixture encoder and checker](../tests/test_omc1.c) uses public
synthetic data exclusively. For independent readers, use the row number
1..5 repeated 16 times as ticket ID, file stem as the opaque offer,
and H(mode) as fingerprint. For a pair i < j repeat 16i+j for 32 bytes
as the test pair material. Ed25519 test seeds repeat a single byte
32 times, 90 for issuer, 10+port for player, 40+peer for session.
Nonce repeats 60+peer. All these numbers are decimal. Start time is
1800000000. Ticket and delegations expire 3600 seconds later.

Each case plays frames 120..122 with zero delay and prediction, takes
a checkpoint every frame and uses the same initial and complete record
(seed 7 and length 3, both u32). For port p and zero-based frame index f
the four pad bytes are 1+p+f, (p−f) modulo 256, (p+f) modulo 3 and 0.
Singles use [the toy game](../examples/toy.h). In the synthetic
ports-test@1 profile the state is the complete setup followed by all
rows run so far, L1 = XXH3-64 of those bytes. The ranked case exercises
encoding only.

Run `ctest -R 'omc1_vectors|wire|identity|session_sizes'` in the build
directory. The D0 test checks every example against its expected bytes
and replays the N=2 cases through live v3 sessions. It does not exercise
a v4 runtime. When available, run the same cases against v4, including
uncapped rollback with late corrections, mixed minor offers, asymmetric
relay, admission failure, missing ACKs, desync and partition recovery.


### Site verifier cases

[receipt-cases.txt](../vectors/omc1/receipt-cases.txt) is separate from
the five packet traces. Each line is three space-separated tokens, a
class, case name and lowercase hex bytes. OFFER gives the raw offer
payload, all other lines give the **portable receipt**. ACCEPT must
verify. **Reject both PARTIAL and INVALID** for recording or scoring.
Check canonical order as received. Never sort, deduplicate or complete
an object on the reader's behalf. These case names describe expected
failures for tests. A verifier may expose a single signature error for
all invalid signatures.

Use OFFER private_room for every case except friends_ranked, which has
its own OFFER. Verify each case independently against that attempt,
without recording a prior case as a duplicate match. The test room
uses four separate machines, the same gameplay as 4x1, ticket ID byte
6 repeated 16 times and policy bytes 00 00 01 00. Trust rooms.example
with test seed byte 91 only, key ID the first eight bytes of its public
key. This service also issues the two example vouchers. Use the start
time in the vector, independent of today's date. The synthetic offers
are opaque fixture bytes and impose no JSON format on room handoff.

| Class and expected reason | Check |
|---|---|
| ACCEPT private_room | Room ticket, four signatures and vouchers for ports 0 then 1. Record as friends, no rating or replay sharing. |
| PARTIAL missing_peer_signature | Peer 3 has no field 5. Three signatures cannot finish. |
| INVALID peer_signature_order | Signers 0,2,1,3 violate ascending ID order. |
| INVALID duplicate_peer | Signers 0,1,1,3 repeat peer 1 even though there are N fields. |
| INVALID wrong_signature_domain | Peer 1 signed the correct payload under the legacy purpose `omc result1`. |
| INVALID voucher_order | Valid vouchers appear for ports 1 then 0. |
| INVALID duplicate_voucher | The identical port-0 voucher occurs twice. |
| INVALID friends_ranked | P has friends=1 and queue=1 throughout, including the signed ticket. |
| INVALID result_coverage | B has three rows, missing port 3, with all four signatures over that B. |
| INVALID untrusted_issuer | T has a valid signature by an untrusted key (test seed byte 92) for the claimed service. |
| INVALID expired_delegation | Port 0's valid delegation expired one second before the recorded start. |
