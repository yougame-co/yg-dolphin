# The wire

**Frozen at 0.0, 2026-12-03:** `OMC0` with minor version 0 stays as written here. Additions an older
build can skip (a new field or message) raise the minor version; any other change is a new major version.

**0.1** adds [player identity and signed results](IDENTITY.md): field 16 of HELLO, SETUP, HASH and RESULT. A
side without an identity sends exactly 0.0.

**0.2** adds [SELECT](SELECT.md), packet type 35: the other player's pick while they choose. Older builds skip it.

**0.3** adds ACCEPT, message type 10: the guest is past picking, so its load limit starts. Older builds skip it.

**0.4** adds HELLO field 9, an [equivalence group](#equivalence-groups): builds a matchmaker proved equal meet
although their fingerprints differ. Older builds skip it and meet only equal fingerprints, as before. Like 0.2 and
0.3, it leaves the minor version the packets and HELLO field 1 carry as it was (1 with an identity, else 0).

[OMC1](OMC1.md) uses a full mesh of 2–4 peers. Each peer owns one or more of the 2–8 occupied
ports. Take the counts, masks and local seats from the signed roster. The build advertises its
maximum minor with one capability token, currently `omc1:0`. Absence means OMC0 only.

**OMC0** uses two machines, one UDP flow (or any other way to move packets), several players on each. All numbers are big-endian. `vectors/toy.txt` holds every packet of one short match; test C1
checks this library against it, and you can check yours.

## Packet

At most 1200 bytes: 24-byte header, body, 8-byte MAC.

| Offset | Size | Field |
| ------ | ---- | ----- |
| 0      | 4    | `OMC0`: the contract's major version |
| 4      | 1    | minor version |
| 5      | 1    | type |
| 6      | 1    | flags: 1 = sent by the guest, 2 = last piece of a message |
| 7      | 1    | match number: 0 before the first SETUP, then 1, 2, 3… and after 255 again 0 |
| 8      | 8    | session id |
| 16     | 4    | packet number from 1, wrapping to 0 after 0xffffffff. Drop duplicates and packets over 63 behind |
| 20     | 4    | the next message piece this side expects (acknowledges all before it) |
| end    | 8    | first 8 bytes of HMAC-SHA256(key, everything before) |

Both sides hold a secret of 10 bytes or more, from a join code or a matchmaker. **Use a
secret for one session only**: packets of an earlier session with the same secret would be accepted.
Session id = first 8 bytes of HMAC-SHA256(secret, `omc id`). Key = HMAC-SHA256(secret, `omc key`).

Packet numbers use 32-bit serial arithmetic. A forward difference of 1 through 0x7fffffff
is newer. A difference of 0x80000000 is ambiguous and dropped.

Header and MAC stay like this in every version, so "you are on another version" can be trusted.

## Messages: types under 32

Delivered once, in order. Body: piece number u32 (from 0), then up to one packet of the message; the
last piece has flag 2. Resend what isn't acknowledged after 1.5 round trips, 50 ms at least. At most
16 pieces unacknowledged.

A message is a list of fields: key u8, length u32, value. Write them in ascending
key order, so the same message is always the same bytes. Skip keys and
whole messages you don't know.

| Type | Message  | From  | Fields |
| ---- | -------- | ----- | ------ |
| 1    | HELLO    | both  | 1 minor version, 2 profile, 3 a playable mode: fingerprint (32 bytes) then name, repeated, best first; 4 build, 5 player name (never empty: a game without its own account name sends the launcher's, else "Player"), 6 token, 7 input delay at first, 8 most frames it can roll back, 9 (0.4) the equivalence group's digest, 32 bytes, 10 optional engine release, 11 optional shared pick screen (one byte, 1), 12 optional input format |
| 2    | PROPOSAL | both  | 5 picks, in the format the profile defines |
| 3    | SETUP    | host  | 1 host's ports, 2 guest's ports (bit n = port n), 3 match number, 5 the setup record |
| 4    | READY    | both  | 1 L1 of the state before the first frame |
| 5    | GO       | host  | none |
| 6    | HASH     | both  | 1 frame, 2 its L1. Only once no input can change that frame |
| 7    | DESYNC   | both  | 1 frame, 2 sender's L1, 3 receiver's L1, 4 match number |
| 8    | RESULT   | both  | 1 final frame, 2 its L1, 3 input hash ([format](OMR.md)), 6 per port: port u8, placement u8, stocks u8, damage u32 |
| 9    | BARRIER  | host  | 5 the setup record again, complete |
| 10   | ACCEPT   | guest | 3 match number. (0.3) This player is past picking; READY counts as one too |

Both peers check the profile and choose the host's first shared mode with equal or verified equivalent
fingerprints. HELLO field 10 carries the engine release (1 to 64 visible ASCII bytes, case sensitive).
It must match exactly, even within an equivalence group. The build label in field 4 is informational.
Omit field 10 for unknown. Log unknown releases and admit them only together. Older peers skip the field.
On mismatch libomc rejects with "the other player is on a different engine release" and sends LEAVE
`engine-release` so an older peer leaves the lobby too. The packet version stays the same.

For compatibility with Orca, see [the legacy binary field 10 offer and type 36](SUGGEST.md).
That offer requires an unknown release on both sides. A configured release always takes precedence.
A single ASCII digit such as `1` or `3` is a release. Orca 0.9.66–0.9.68 sends four binary bytes.

**OMC0 HELLO field 19 carries engine feature offers.** Keep new flags out of field 10.
The value is one big-endian u32 mask (1 for input suggestions, 2 for time sync v2,
4 for the [P+ shared-queue no-pause rule](INTEGRATE.md#brawl-p-cross-play-pause-rule),
16 for hazards on stage 31 in `brawl-pplus@0` `1v1`).
Features are optional. Use only bits both peers offer in field 19 and ignore unsupported bits.
A peer that skips this field gets baseline behavior. A sender moving to 19 alone must also
stop negotiating from legacy field 10 alone, or the two peers can disagree on enabled features.
The Dolphin kit sends bit 0 and adds bit 2 only for two-player P+ matches from the shared
queue. Missing, duplicate or wrong-sized masks count as zero. In that queue only, Brawl Online
(`BO <version>` in field 4) already implements no-pause, even without bit 2. Never use it
for friends, rooms, invites or codes, including private `1v1`. Under this rule, once a frame
shows the game set, the quit bits are ignored on that frame and later. An earlier quit ends with
no result. Engine release admission and the legacy OMC0 v4 opt-in are unchanged.

**OMC0 HELLO field 20 is reserved for test-only: early end frame (ORCA_TEST_END_AT_FRAME).**
Orca 0.9.79 and the two-seat driver append one big-endian u32 after any field 19
only with `ORCA_TEST_COMMANDS=1` and a positive decimal frame in the playable range.
Only identical offers enable the cutoff. A missing or different offer leaves normal
play intact. At the cutoff both seats use the normal confirmed HASH and RESULT
exchange. For a confirmed test end the kit keeps the signed receipt and replay
locally and skips result reporting and shared replay publication. Use Orca
0.9.80 or later for both seats to suppress reporting. OMC1 is unchanged.

Field 6 carries an opaque application token. The built-in Find archive
uses it for [queue seat declarations](ARCHIVE.md#queue-seat-declarations).
The declaration affects only the archive vote.

Only two HELLOs offering field 11 with value 1 enable a shared screen. Missing, unknown or
repeated values mean independent final picks. Either player can commit first in both modes.
Older peers skip field 11. A host's SETUP still works without a preceding host PROPOSAL.

HELLO field 12 holds the per-port byte width (u16) followed by the case-sensitive schema ID
(1 to 64 visible ASCII bytes). Brawl P+ uses 64 and `brawl-gfpad-v1`. The toy uses 4 and `toy-pad-v1`.
Absence assumes the profile default. Older peers skip field 12. When both declare it, a different
width or ID rejects the match before play with "the other player uses a different controller input format".
The packet version and field 1 stay unchanged.

Other refusals remain `contract`, `profile`, `fingerprint` and `mode`.

### Equivalence groups

A matchmaker that proved builds equal (each replays the other's recordings to the same states) hands both seats the
group: `OMC_EQUIV=<64 hex>,<64 hex>,...`, its fingerprints in lower case, ascending, each once, 1 to 24. The digest is
SHA-256 of those fingerprints, 32 bytes each, in that order. HELLO carries it as field 9 only when the list parses
and holds this build's fingerprint for one of its modes; otherwise field 9 is left out.

A mode then also fits when the two fingerprints differ, if both HELLOs carry field 9 with the same digest and this
side's list holds both fingerprints. The host's-first-mode order is unchanged, and both sides still reach the same
answer alone, since equal digests mean equal lists. A side without field 9 (an older build, no group, or not in
it) meets only equal fingerprints: refused `fingerprint`, as before.

A match that met through a group (not by equal fingerprints) is written down as such: the record's HEAD keeps
`fingerprint` (this build's) and adds `other-fingerprint` (the other's) and `equiv_group` (the digest, hex); the
match part ([IDENTITY.md](IDENTITY.md#in-the-match)) has the host's fingerprint in field 3, the guest's in 14
and the digest in 15.

**A match:** SETUP → both load it and hold at the start → host sends BARRIER, with the values only a
loaded match has (serials, random numbers, start points) → guest applies them → both send READY → equal
L1s: host sends GO → inputs → RESULT. Different start L1s, checkpoints or results: DESYNC, and the match
is void. Then SETUP again for the next one.

**Refuse, with LEAVE `error`:**

- a SETUP while a match is being set up or played: only the previous RESULT or DESYNC makes room for one
- a setup record the mode's rules don't allow, or one whose players aren't exactly the two port masks
- a BARRIER that changes anything the mode doesn't leave to the loaded match. `brawl-pplus@0` `1v1` leaves
  it the start values, the held buttons and `init_block` +5, bit 0x20.

A GO before the host's READY counts for nothing. Rules belong to the mode, so other rules are a new mode
name in the same profile, and older builds still meet in the modes they know. `omc_bpp0_check` has those
of `brawl-pplus@0`.

**Hazards on stage 31** (`brawl-pplus@0`, mode `1v1`): Brawl Online turns them on there and nowhere else. If both
HELLOs offer 16, the host's setup for stage 31 has `hazards_off` 0. In every other case it is 0x20, also on
stage 31 with an older peer, whose check refuses 0. A newer check takes both values on stage 31, so nobody is
refused over it. Both games load the setup's value.

**Make safe before use**, because the other build may have been changed:

- inputs, by the profile's rule (`omc_bpp0_clean`). Clean your own the same way before sending
- names: whole UTF-8 characters, no control characters or text-direction marks, at most 32 bytes of the
  player's name and 64 of the build's

**A result counts once it is agreed:** you have theirs, it equals yours, and they acknowledged yours.
Until then a LEAVE or a timeout means no result. One case is left that no protocol can close: if every
packet after that point is lost, one side has a result and the other doesn't. So whoever keeps score
must hear the same result from **both** players. One report, or two that differ, is never a win for
anybody: the match is void.

## Other packets

Sent once, never resent as such.

| Type | Packet | Body |
| ---- | ------ | ---- |
| 32   | INPUT  | next frame to run u32; first frame of *yours* still missing u32; first frame in this packet u32; frames u8; [packed rows](OMR.md#packed-rows) |
| 33   | SYNC   | my clock in µs u32; your last clock value u32; µs I held it u32 (0xffffffff = none yet); how far ahead of you I run, frames × 1000, i32 |
| 34   | LEAVE  | why, as text (UTF-8, at most 31 bytes): `quit`, `error`, `timeout`, `unreachable`, (0.3) `load` or `picks`. Sent three times, after everything still unacknowledged. [LEAVE reasons](#leave-reasons) |
| 35   | SELECT | (0.2) number u32, from 1, one more per new pick; picks, in the profile's PROPOSAL format. Only while choosing: newest number wins, never binding. [SELECT](SELECT.md) |

- **INPUT** goes out every frame with every input the other side hasn't acknowledged, so a lost packet
  needs no resend. One row = all the sender's ports for one frame, ascending.
- **SYNC** goes out every 166 ms and to acknowledge messages. After GO, if the driver is polled
  but no packet has gone out for 50 ms (e.g. during a local countdown), it retries any due control
  messages or sends a SYNC. This never advances a frame. Whoever is further ahead by more than a
  frame waits one frame, at most every 30 frames.
- Clocks wrap around after 71 minutes: subtract them modulo 2³².
- Accept an authenticated LEAVE even before sending your first HELLO. A LEAVE during a match
  counts half a second after it arrives, so the result that raced it still does.
- Nothing heard for 7 seconds means the other side is gone. With a live link, both players can
  choose freely until either sends PROPOSAL. The other has 60 seconds to commit. SELECT never
  extends that wait. On expiry send LEAVE `picks`, unscored ([Waiting for picks](SELECT.md#waiting-for-picks)).
- **Packets alone don't keep a match alive.** Add up the time you can't run a new frame because you wait
  for the other side, and take 0.1 s off for each new frame of theirs. At 7 s, LEAVE `timeout`. The limit
  is 20 s before their HELLO, 120 s before their first frame (they may still be loading the match), and 120 s
  while they load, then LEAVE `load`. Waiting for their first frame ends with LEAVE `timeout`. The load
  counts only once both are past picking: the host from its SETUP, the guest from its ACCEPT or READY.
  Before that the guest may still be on a select screen. A host already at the start (its READY sent) waits 90 s
  for that, then LEAVE `picks`, unscored (SELECT.md, "The start wait").
- For an opponent never heard from, the driver waits 60 s (`OMC_MEET_US`) for any matchmade
  session, including a ticket link. The other game may still be booting. A code without a ticket
  waits indefinitely. Sessions that set `meet_us` directly can disable the timeout with zero or
  extend it beyond 60 s. Smaller nonzero values are raised to 60 s. The first `omc_update` starts the window.
  Relay and direct paths are tried together from the first packet. The window adds up time between
  `omc_update` calls (at most 0.1 s per call), so a game that stalls or updates rarely waits longer, never less.

### LEAVE reasons

The reason is open text, not a closed set: a build may send one older builds don't know, and a receiver
never refuses a LEAVE for its reason. What the other player sees:

| Reason        | The receiver shows |
| ------------- | ------------------ |
| `quit`        | "<name> left" |
| `timeout`     | "The connection to <name> was lost" |
| `unreachable` | "Couldn't reach <name>. Try again" |
| `error`       | "The match ended because of an error" |
| `load`        | "<name>'s game didn't finish loading" |
| `picks`       | "<name> stopped waiting for your pick" |
| anything else | "<name> left" (or "The other player left"), never an error |
