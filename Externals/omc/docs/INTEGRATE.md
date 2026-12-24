# Adding libomc to your build

**A Dolphin fork?** Follow [the kit's boot, HLE and pad steps](../kits/dolphin/README.md).
`OmcKit::Attach` gives delay-based play. For rollback use `Install` with an existing ring
or [stock savestates](KIT-STATE-RING.md#stock-dolphin-no-state-ring). Store whole-machine
buffers synchronously and use a JIT-safe restore inside HLE. For direct use of
`omc/session.h`, see [Library setup](#library-setup).

## Dolphin search and picks

The shared Qt menu polls every 16 ms. With a custom menu, call `OmcKitFind::Poll()`
from one UI timer. Start with `Find(OmcKitFind::QUEUE)`, stop with `Cancel()`.
`State()` goes from Idle through Searching, Matched, Linking and Playing to Ended, then Idle.
Start works immediately after a leave. A silent queue (60 seconds) or transient failure retries
after 1, 2, 4, 8, 16, 32 and 60 seconds, each randomized by up to 25% in either direction.
The queue timer stops during sign-in and once a peer is found. Cancelling the friend picker
ends the invite search without an error.

Send `YG_MATCH_FAILED` with phase `transient` for a temporary outage. For a required update,
send phase `update_required` and include `{"current_version":"0.2.52","minimum_version":"0.2.53"}`
in the status JSON or failure text. The kit compares numeric major.minor[.patch] versions,
using the local build label when possible and `current_version` otherwise. Only a higher
minimum produces `OmcKitFind::OMC_UPDATE_REQUIRED` in `LastResult().result`.
On the UI thread show `LastResult().text`. In a CPU hook use `OmcKitMenu::State().text`.
The kit shows the update message automatically and never retries.
Other terminal failures return `OMC_SEARCH_FAILED` with their reason.

Return your own final pick immediately. Shared screens require both peers to opt in.
See [Waiting for picks](SELECT.md#waiting-for-picks) for the session, driver and profile calls.

## Library setup

Copy this folder into your tree (or use a submodule), then:

```cmake
add_subdirectory(Externals/omc)
target_link_libraries(your_target PRIVATE omc)
```

C99, C++-safe headers, no dependencies outside this folder. It builds with MSVC 2022, clang and gcc. Not using
CMake? Compile `src/*.c` with `include/` on the path. Nothing here opens a
window or a thread, only `omc/udp.h` opens a connection, and no server is involved.

Each header stands alone. Take only what you need:

| Header                | For |
| --------------------- | --- |
| `omc/record.h`        | reading and writing match records ([format](OMR.md)) |
| `omc/brawl_pplus0.h`  | the Brawl P+ profile: setup record, start values, L1 hash, RNG seeds |
| `omc-bpp0-ram` (GPL)  | the P+ guest-memory readers (`omc_bpp0_*_from_ram`, `start_to_ram`): a separate GPL-2.0-or-later library, ported from Brawl Online; link it only from a GPL program such as a Dolphin fork |
| `omc/fingerprint.h`   | the gameplay fingerprint of a game folder. Text gameplay files are hashed as stored: keep one line-ending style across OSes, or a Windows-built pack lands in a different pool |
| `omc/hash.h`          | XXH3-64, SHA-256, `std::seed_seq` in C |
| `omc/session.h`       | playing a match over the network |
| `omc/identity.h`      | optional: player keys and signed results ([what they mean](IDENTITY.md)) |
| `omc/udp.h`           | optional: a UDP socket and join codes for it |

## Play a match over the network

`omc/session.h` works like GGPO or GekkoNet: you give it inputs, it tells you to save, load and run
frames. `examples/toy.c` (`join`) is a whole integration in 60 lines. Once per frame, in menus too:

```c
omc_udp_poll(udp, s, 0);
if (playing) omc_add_input(s, port, pad);            /* your controller, this frame */
for (e = omc_update(s, omc_now_us(), &n); n--; e++) switch (e->type) {
  case OMC_SETUP:   /* load the match in e->data and hold it at its start. Host, once there: omc_barrier
                       with the completed record, omc_ready with the start's L1 */
  case OMC_BARRIER: /* guest: keep e->data. Once at the start too, apply its start values, omc_ready */
  case OMC_START:   /* let it go. Play your countdown, then begin calling omc_add_input */
  case OMC_SAVE:    /* keep the state, under e->frame */
  case OMC_LOAD:    /* go back to the state kept under e->frame */
  case OMC_ADVANCE: /* run one frame with e->inputs; if (e->frame % 30 == 0) omc_add_hash(...) */
  case OMC_DESYNC:  /* the match is void */
  ...
}
```

Set `struct_size` with `omc_config c = {sizeof c};` and `omc_stats st = {sizeof st};`.
The header selects `omc_session_new_v3` and `omc_sizeof_config_v3` (200 bytes on 64-bit).
Existing binaries keep `omc_session_new_v2` and the original `omc_sizeof_config` symbol
(192 bytes on 64-bit), with no input schema. Bindings can also query that size explicitly
with `omc_sizeof_config_v2`. Stats stay at v2 (136 bytes on 64-bit). Unknown sizes return
NULL on creation or -1 on a stats read without writing the buffer.

Set `input_schema` in the driver or session config to the profile's wire format ID. HELLO uses
`pad_bytes` (driver) or `input_bytes` (session) for its width. NULL keeps the old HELLO.
For P+ the kit declares `OMC_BPP0_INPUT_SCHEMA` after converting controller reports to 64-byte pads.

Set `check` to your game's rules or your player can be sent any match at all. For Brawl P+:

```c
c.check = omc_bpp0_check;               /* both sides */
c.clean = omc_bpp0_clean;               /* both sides: their pads, before your game gets them */
c.meet_us = matchmade ? OMC_MEET_US : 0; /* OMC_LEFT "unreachable" after 60 s: couldn't reach them */
c.equiv = NULL; /* reads $OMC_EQUIV; from a ticket pass its OMC_EQUIV ("Find on YouGame"): the equivalence group */
...
omc_bpp0_rules(setup);                  /* host: before encoding, for omc_setup and again for omc_barrier */
if (standard_1v1 && omc_stage_hazards(session)) /* mode 1v1, and both offered it: hazards on stage 31 */
  omc_bpp0_stage_hazards(setup);
```

`omc_bpp0_rules` writes the rules of mode `1v1` so players' own Code Menu settings
don't get in. Load the match with them too. Stage, characters, costumes and controls are the players'
choice, so compare those with what yours agreed to.

**Hazards on stage 31** (decimal, `init_block` 0x12) are off unless both sides offer them. If your game
loads the setup's `hazards_off`, call `omc_offer_stage_hazards(session)` right after creating the session
and before its first update, on both sides and for every way a match starts: a queue ticket, a join
code you host or enter, a room. Not 0 means it came too late. After `OMC_CONNECTED`, `omc_stage_hazards` is
true only when both offered it. Then the host calls `omc_bpp0_stage_hazards` as above, which changes stage 31
only. The Dolphin kit does all of this for Brawl P+.

The exception is mode `1v1-friends`, a match under the host's own rules: never call `omc_bpp0_stage_hazards`
there. The host's Rules menu decides about hazards, also when both sides made the offer.

The host makes a join code with `omc_udp_host` and shares it however they like; the guest passes it to
`omc_udp_join`. It works on one network, or when the host's port is open. For players behind home
routers, someone has to supply a connection (a relay, NAT punching): take it as an `omc_link`, give
`omc_config` its `send` and `ctx`, and call `omc_link_poll` in place of `omc_udp_poll`. Then use the link
only: a join code's addresses come from the other player, so don't send to them (`omc_code_secret`).

To follow router or VPN address changes, set `.migrate_udp = true` in Dolphin's `OmcKit::Options`
or `omc_drv_config.migrate_udp = 1`. With a socket, call `omc_udp_set_migration(u, 1)` and use
`omc_udp_poll` or `omc_udp_poll_at`. Both peers must poll to complete the [return-path check](MATCHMAKER.md).
Use HTTPS/WSS for matchmaking and share join codes privately. Raw reads keep the original
address. External links own routing.

### One pacing authority

Set `omc_drv_config.pacing = 1` and turn off fork CatchUp, TimeTrim and adaptive speed control.
After the last `omc_drv_after` (or `omc_drv_frame` with `host.run`), add `omc_drv_take_pacing_us(d)`
once to the normal frame interval. Positive holds, negative shortens sleep, zero runs normally.
Direct sessions set `c.pacing = 1` or call `omc_set_pacing(s, 1)` before play, then consume
`omc_take_pacing_us_at(s, now_us)` once after frame work, sampling the update clock again
at consumption. Zero initialization keeps the old whole-frame sync wait for loops that don't
consume instructions. The driver uses `omc_now_us` for packets, updates and adjustments unless
a paced host supplies `session_clock_us`. The separate `frame_clock_us` callback measures
frame costs only when the replay budget is enabled.

For Dolphin, bypass CPU and presentation waits and catch-up hooks while `OmcKit::OwnsPacing()`,
then set `.honours_pacing = true` in `Attach` or `Install`. Otherwise the fork keeps its limiter.
The kit sleeps outside the driver lock only for new live frames. After a restore, keep
CoreTiming's throttle reset on read or supply the ring's `reset_pacing` if it lacks one.

Both seats use half the difference of their SYNC estimates (1/8 EWMA). After a stall, each
uses its local estimate until the peer's estimate is plausible again. Correction starts at
0.65 frame and stops at 0.30. Each step is at most 2 ms or a quarter frame, at least 10 new
frames and 200 ms apart (10 ms total per rolling second). Reversals require twice that gap.
The replay budget wins. Split updates, overruns and the temporary delay hold contribute no
pacing samples or steps. `omc_drv_get_stats` reports instructions taken, positive microseconds,
dead-band frames out of eligible samples, and sign changes overall and in the last 60 seconds.

### Rollback budget

The driver reserves 5% of each frame plus the measured normal frame cost. It uses the larger
of the replay EWMA and recent p95 to limit prediction and split long rollbacks across updates.
It keeps sending inputs and confirms only frames already replayed. Under pressure it adds one
input frame (15 total at most). It returns to the configured delay after three seconds with
20% headroom for one more replay. Cost estimates use up to 32 replays from the last two seconds.
One replay can always run alone, so a slow individual frame or a cost spike can still overrun.

Direct sessions default to 0, which skips timing and preserves the original schedule.
To opt in, set `c.resim_budget_us = OMC_RESIM_AUTO;` (or a fixed allowance in microseconds),
supply a monotonic `frame_clock_us` with `frame_clock_ctx` and call `omc_frame_done` after every ADVANCE.
The driver handles timing automatically. Use `omc_set_resim_budget(omc_drv_session(d), us)`
between updates on an open session to override it. Read costs with `omc_drv_get_stats` or
`omc_get_stats`. The smaller stats embedded in driver status retain their original layout.

### Find on YouGame

For Dolphin, [Find a match](../kits/dolphin/README.md#find-a-match-prerequisites)
needs the YouGame online library and a published listing slug. Attach the menu to
the fork's Qt executable target. Without the library omit `SLUG`, `.receipt` and
`.app_pad`. Long UDP codes still work. Short room codes and Find require YouGame.

Set `.engine_release` in `OmcKit::Options`, `omc_config` or `omc_drv_config` to the
same netcode release across compatible builds. YouGame groups tickets by compatibility
version and ignores engine release. If a new release can't complete HELLO with the
previous one, bump `netplay_key` in `yougame-native.json`. HELLO rejects different
releases on every path, including codes. An unknown matches only another unknown.

A match found on YouGame reaches your game as a **ticket** (the `NAME=value` lines `omc_drv_ticket` takes)
and, for players behind home routers, a **link** (`omc_link`, a direct connection or relay the platform
owns). Where they come from today:

- **The YouGame plugin's match API** (`yougame.h`, the `yougame_online` match calls, yougame PR 4764): its
  take-match call returns the ticket bytes, and its link call the `omc_link`. A game on the driver passes
  them on, `omc_drv_link(d, &link)` then `omc_drv_ticket(d, bytes, len)`: about 20 lines with the plugin's
  setup. This is the path for a standalone game.
- **A launcher that sets `OMC_*`** in the game's environment (the driver reads it when no ticket was
  given). omc-client is the only launcher that does so today; **the YouGame desktop app passes no `OMC_*`
  to native games**, so don't rely on it.

A join code (a menu item) needs neither.

**The equivalence group** (WIRE.md, HELLO field 9: builds proven equal by their replays meet in one pool)
travels in the ticket as an `OMC_EQUIV` line. On the driver, `omc_drv_ticket` reads it with the rest. On
your own session, pass `c.equiv = k.equiv` from `omc_launch_ticket_read` (below). Nothing puts it in the
process environment on a Find, so leaving `c.equiv = NULL` (which reads `$OMC_EQUIV`) only helps under a
launcher that sets `OMC_*`. A ticket without the line is ungrouped: the build meets its own fingerprint only.
(12-08: the YouGame library's ticket doesn't carry `OMC_EQUIV` yet; it arrives with the matchmaker's group.)

### A launcher's ticket, on your own session

A game not on the driver reads the launcher's in-process ticket (the `NAME=value` lines `omc_drv_ticket` takes)
with `omc_launch_ticket_read` (`omc/ticket.h`), under the same rules:

```c
omc_launch_ticket k;                       /* don't copy it: its identity points at its voucher */
if (omc_launch_ticket_read(text, len, c.profile, &k)) return;   /* refused whole */
c.host = k.host, c.secret = k.secret, c.secret_len = k.secret_len, c.meet_us = OMC_MEET_US;
c.name = k.player_name, c.equiv = k.equiv, c.me = k.has_identity ? &k.identity : NULL; /* else a guest key */
/* k.peers / k.n_peers: omc_udp_peers; k.relay, k.ticket_id, k.relay_key: omc_udp_relay; k.mode, k.fingerprint */
omc_launch_ticket_clear(&k);               /* after omc_session_new: it copies what it keeps */
```

## Signed results

Optional. Keep one `omc_key` per player and game on their computer, made once with `omc_key_new` (store its
`secret` as you would a password). Then, for each session:

```c
omc_identity me;
omc_identity_new(&me, NULL);
omc_seat_sign(&me.seats[0], &player, c.profile, me.session.id, 0, now + 4 * 3600);   /* now: Unix seconds */
me.n_seats = 1;
c.me = &me, c.unix_time = now;                                                       /* then omc_session_new */
```

After `OMC_RESULT`, `OMC_DESYNC` or `OMC_LEFT`, `omc_session_receipt` gives the signed receipt, if there is
one. Keep it or send it to whoever keeps score. Someone who shows a false identity can still play, but leaves
no receipt. So when a match counts for something, check theirs at `OMC_CONNECTED`:

```c
omc_peer_info who;
omc_identity them;
int known = !omc_peer(s, &who) && who.identity && !omc_identity_read(&them, who.identity, who.identity_len) &&
            them.n_seats == 1 && !omc_seat_check(&them.seats[0], c.profile, them.session.id, 0, now);
```

An identity can be copied, and that passes this check. Only the receipt proves who played, so count a match by
its receipt, never by `OMC_RESULT` alone.

### Where a receipt goes

Every build posts each signed receipt (`POST <results>/receipts`, the raw bytes) to **every results log it has
configured**: YouGame's, and the results log of the matchmaker that found the match. This holds whatever found the
match: a queue, a matchmaker, a private code or a same-network (LAN) code. Both sides post. Logs keep one copy per
receipt id (the SHA-256 of the receipt before its vouchers), so posting twice, or both sides posting the same complete
receipt, is harmless.

- **A matchmaker's log:** from omc-client it is `results` in the session file (`OMC_SESSION`), `OMC_RESULTS` in the
  environment, and `results` in the harness `omc_match`. A private code takes the matched path, so it carries the
  rendezvous's log too. A LAN code has no matchmaker, so only the game's own logs apply.
- **The ticket:** the receipt names the match's ticket only if the game put it in its identity. Take it from the match
  itself: the harness `omc_match` `ticket` (hex; `ticket_id` too), or `OMC_TICKET` / `OMC_TICKET_ID`, both empty with
  no matchmaker. Don't depend on the session file being found.
- **Who posts:** the game, since only it holds the receipt. omc-client never sees it and posts nothing.

## Live Watch across members

Use the same signed sessions to [publish and watch live matches](LIVE.md)
including games made on another member’s servers. Only the designated peer
sends confirmed input batches. Either side can withdraw.

## Local match evidence

Each seat saves `Matches/<id>/<host-or-guest>/match.log`, plus `match.omr` once set up and
`match.receipt` when signed. The root is the driver's `data_dir`, then `OMC_DATA_DIR`. Dolphin
defaults to `Online/`. When the root is unset or the journal cannot be opened, the worker tries
`%LOCALAPPDATA%/omc` on Windows, `~/Library/Application Support/omc` on macOS, or
`$XDG_DATA_HOME/omc` (normally `~/.local/share/omc`) elsewhere. The ID is the hex ticket ID,
signed match ID or a random 128-bit ID, in that order. Reusing a seat adds a random suffix.
Keep the root private. OMC refuses linked match directories and never uploads the journal.

A worker flushes journal entries as play proceeds. At 64 queued entries the oldest entry is
dropped and counted in `journal dropped=`. The final result has a reserved slot. The worker
attempts to publish the receipt first, then invokes the thread-safe upload hook with the same
bytes even on failure, before writing the record and final journal. Keep the callback context
alive until `omc_drv_free` returns. Path and `evidence-error` notes arrive during poll, frame or
teardown. A failed save or interrupted run can leave a partial `.tmp` journal under `Matches/`.

`OMC_EVIDENCE_MAX_BYTES` sets a soft byte limit for local match and search files. The default
is 1 GiB with sweeps at most once a minute per active root. Cleanup starts with the oldest
completed journals and their records. A receipt stays pending until the uploader places a
regular file named `match.uploaded` beside it after confirming delivery. Returning from the
upload hook alone does not confirm delivery. Pending receipts can exceed the limit.

Dolphin includes each search retry number and delay in the seat journal at handoff. If a search
ends after retries or requires an update before a seat exists, `Matches/search-<random-id>.log`
holds the retries and final outcome (`failed`, `cancelled` or `update_required`). Search text and
options are omitted. `picks` gives the negotiated mode (`shared` or `independent`) and local offer.

Read the space-separated `key=value` lines in order. Compare `version`, `build`, `engine_release`,
`compat_key` (optional `OMC_NETPLAY_KEY`, otherwise the group or gameplay fingerprint) and `frame0`.
Redact `peer_addr` before sharing. It is the active UDP endpoint, or `unknown` on opaque links.
The last `stats` line gives equal/total checkpoints, first mismatch (-1 means none), rollback count
and max depth, resimulation, budget, delay and pacing actions. The journal keeps up to 24 earlier
samples and 32 path changes plus the last path. `end` gives the reason, peer report and signature status.
With UDP migration enabled, each seat logs up to 32 `migration` events (`candidate`,
`challenge_sent` and `confirmed`) and the first `rejected` event per reason (`spoof` or
`replay`). Only confirmed addresses appear in the peer log. No nonces or packet bytes are saved.
Run `ctest -C Release -R F6_long_match -V` in the build directory to check both seats over 7,200 frames.

## Brawl P+ cross-play pause rule

Only two-player matches from the shared queue qualify. Use the admission source
(`MatchSource::Queue` in Dolphin). A friend, room, invite or code may play the same `1v1`
mode through ordinary Versus. Keep its current pause behavior, even against Brawl Online.

For a qualifying match, call `omc_offer_no_pause(session)` before the first update. This adds
bit 2 (`0x04`) to [HELLO field 19](WIRE.md), meaning “I implement the shared-queue P+ rule.”
After CONNECTED, apply the rule if `omc_no_pause(session)` is true (both offered it) or if
the peer's HELLO build is `BO <version>` (any Brawl Online version). Otherwise keep the
existing Start and hold behavior. Never advertise or act on this bit in private or group play.

Run these steps once per simulated frame, including every frame replayed during rollback.
Use the agreed input row for that frame. Keep Start in the input sent to the other player
and in the recording. The setup still carries
`set_rule[0x0A] = 1` because older builds reject any other value. This byte does not decide pausing.

1. Disable P+'s hold-to-pause. Clear the word at `0x80584084` and write 50 to each of the four
   words at `0x80584080 + 8 * pad`.
2. If either player's held buttons include the quit buttons, mark `StOperatorInfoMelee + 0x11B`
   with `0x30`. Take the mask from Brawl's table at `0x80408C28`, indexed by the controller type in
   that input row (`+0x3C`). `omc_bpp0_clean` zeroes the type, so in cross-play it is L+R+A+Start
   (`0x1160`) for everyone. Don't take the type from the setup's `countdown_pad`: the two sides
   would disagree. Wait until rollback can no longer undo the quit before ending the session and
   stopping play (`0x40`).
3. Remove Start/Plus (`0x1000`) from all six button words of every pad the game reads. This includes
   the slots at `0x805BAD00` and the arrays in `gfPadSystem` (pointer at `0x805A0040`, offsets
   `0x44` through `0x904` inclusive, stride `0x40`). A local quit hint may appear only on the
   presser's screen. A tap or hold must never pause play or move the camera.

When the match has ended, however it ended, and no rollback can follow, write 0 to all five words of
step 1 once, then leave them alone. P+ sets its own pause rule again for the next match.

**A KO and a quit.** Once a frame shows the game set, ignore the quit bits on that frame and every
later one. The KO result stands, with its normal final hash. A quit on an earlier frame ends the
match with no result, even if a KO follows before the quit is confirmed. A rollback that removes
the game set or the quit removes its effect too, so decide again from the frames as replayed.

Write `no_pause` in the recording at the start of the match, `1` with this rule and `0` without it, and
follow it when playing one back ([OMR.md](OMR.md)). Otherwise the replay pauses at the first Start tap.

Brawl Online's Unranked plugin already does this. Give it the unmodified inputs so it can detect
the quit itself.

## Brawl P+: record a match

```c
static int read_guest(void* ctx, uint32_t addr, void* out, uint32_t len);  /* you write this */

/* at the start barrier */
omc_bpp0_setup_from_ram(setup, read_guest, ctx);       /* setup is a static or heap struct: 70 kB */
setup->session_seed = seed; setup->match_index = n;
omc_bpp0_start_from_ram(setup, read_guest, ctx);       /* serial, frame counters, start points, rng */
size_t len = omc_bpp0_setup_encode(setup, buf, sizeof buf);

omc_record* r = omc_record_new();
omc_record_set(r, "contract", "omc-0");
omc_record_set(r, "profile", OMC_BPP0_PROFILE);
omc_record_set(r, "mode", OMC_BPP0_1V1);
omc_record_set(r, "build", "your build name");
omc_record_set_setup(r, buf, len);
uint8_t ports[2] = {0, 1};
omc_record_input_format(r, setup->start_frame, ports, 2, OMC_BPP0_PAD_BYTES);

/* every frame f, once every input for it is known */
omc_record_add_input(r, f, pads);                      /* 2 x 64 bytes, port order */
if (f % OMC_BPP0_EVERY == 0) {
  omc_bpp0_l1 l1;
  omc_bpp0_l1_from_ram(&l1, setup, read_guest, ctx);   /* at FRAME_END, 0x80017504 */
  omc_record_add_hash(r, f, omc_bpp0_l1_hash(&l1));
}

omc_record_save_file(r, "match.omr");
```

Rolling back? Writing a frame again replaces it and drops everything after it.

To find why two builds differ, add `omc_record_proof_format(r, first, omc_bpp0_proof_columns,
OMC_BPP0_PROOF_COLUMNS)` and one `omc_bpp0_proof_row` per frame, plus any columns of your own.

## Replay a record

`omc_record_load_file`, then `omc_bpp0_setup_decode` on its setup, `omc_bpp0_start_to_ram` at the
barrier, and `omc_record_input(r, f)` each frame. [HARNESS.md](HARNESS.md) says what to write back.
On the match driver, `OMC_REPLAY=<in.omr> OMC_OUT=<out.omr>` (or `omc_drv_replay`) does all of it; give
`host.proof` to add proof rows when `OMC_PROOF=1`.

Once your build replays, `omc kit <adapter> --playback <folder>` replays a folder of other builds'
recordings and writes `playback.json`: the proof that your build plays their game ([PLAYBACK.md](PLAYBACK.md)).
