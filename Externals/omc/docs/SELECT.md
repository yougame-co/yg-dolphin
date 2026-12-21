# SELECT: the other player's pick while they choose (0.2)

**2026-12-05, in libomc.** Adds one packet. Builds on 0.0 and 0.1 skip it, so it is a minor version, 0.2.
The header's minor version still says only what the receiver must understand (1 with an identity, else 0):
nobody has to understand SELECT.

Before SELECT, HELLO checks both gameplay compatibility and the engine release (field 10).
Queue, friend, invite and direct-code matches use the same check. A missing release matches only
another missing release. A mismatch ends the match before the lobby opens.

## Why

By default each player picks on their own screen. Menus are never rolled back. Only the
choices travel, as messages. Today the other side learns your picks
only from PROPOSAL, which a game sends when you lock in. SELECT lets a game show the opponent's cursor
choice as it changes: the character they are on, the costume, the stage they lean to.

## The packet

An "other packet", like INPUT and SYNC: sent as is, never resent as such, never acknowledged.

| Type | Packet | Body                                                                                                        |
| ---- | ------ | ----------------------------------------------------------------------------------------------------------- |
| 35   | SELECT | number u32 (from 1, one more for each new pick of this side); picks, in the profile's PROPOSAL picks format |

- **When:** between HELLO and the next SETUP, and again after each RESULT or DESYNC until the next SETUP:
  wherever a player is choosing. Never during a match.
- **How often:** when the pick changes, at most once every 50 ms (a newer pick replaces one not yet
  sent), and the latest one again with every SYNC, so a lost packet costs at most 166 ms.
- **Stop** once the sender sends SETUP or has a SETUP (a match is loading) or leaves.
- The header's match number is the current one; a receiver does not compare it for SELECT.
- `brawl-pplus@0`: the picks encoding as in its PROPOSAL (`u8 version, u8 ready, u8 n_ports, per port …,
u16 stage_wish, optional rules_wish`), with `ready` 0. Size at most 85 bytes.

**Receiving:** keep the highest number seen; a SELECT with a number at or below it is dropped. Outside the
times above it is dropped. The picks go through the same checks a PROPOSAL's do (their build may have been
changed): a SELECT that does not parse as the profile's picks is dropped, never a reason to LEAVE.

## What it is not

- **Not a promise.** PROPOSAL stays the only pick a side commits to, and the host's SETUP stays final. A
  game must not start, refuse or score anything on a SELECT.
- **Not recorded.** No record field, no receipt, no signature: it says nothing about the match.
- **Not required.** A build may never send it, and may ignore what it gets. A game shows "choosing" until
  a SELECT or PROPOSAL arrives. Nothing in HELLO announces it: the first SELECT is the announcement.
- **Blind picks:** a mode that wants them says so in its profile ("SELECT: none"). Builds then neither
  send nor show it; a SELECT that arrives anyway is dropped and never shown. Nothing on the wire can stop a
  changed build from showing what it got, so a mode that needs blind picks for fairness must not have
  them leave the computer: picks then travel only in PROPOSAL, sent once both are ready (the profile's
  rule, not the wire's).

## Waiting for picks

Each side commits its own final pick immediately. For a shared screen call `omc_offer_shared_picks(s)`
before the first update and check `omc_shared_picks(s)` after CONNECTED. Driver users call
`omc_drv_offer_shared_picks(d)` once before the first frame and check `omc_drv_shared_picks(d)`.
Dolphin profiles override `OfferSharedPicks()` and check `kit->SharedPicks()`. A false result,
including against older peers, means independent screens. Never wait for their pick in `Picks()`.

With a live link there is no timer until either side commits. Then the other has 60 seconds,
even if the cursor keeps moving. On expiry libomc sends LEAVE `picks`, unscored. Show
`omc_left_text(event.text)` for OMC_LEFT. The waiting side gets `pick-timeout` and the other
gets `picks`. After both commits, a missing SETUP still has the 180-second lobby limit,
restarted by a changed SELECT. A rejected host setup ends sooner. After 3 seconds of refusals
the driver reports `refused:setup` with the reason and the guest sees `left:refused`.

The pick timer stops at SETUP. While the guest's player is still choosing (a game that sets up from
early picks, then lets the guest finish on the stage screen), the 120 s load limit (`LOAD_US`) starts only
once both sides have committed: the host by its SETUP, the guest by `omc_accept` (call it when the player
leaves the select screens) or by `omc_ready`. It guards a load that never finishes and ends with
`OMC_LEFT` `load` ("the other player's game didn't finish loading") on the side that waited and `load-here`
on the slow one; a game never shows it as a lost connection.

## The start wait (2026-12-11)

A host that is at the start (its `omc_ready` went) while the guest still hasn't committed (no ACCEPT, no READY)
waits at most 90 s (`PICK_US`), counted from its own READY. Then libomc ends the match as no contest: the host
sends LEAVE `picks` and gets `OMC_LEFT` `start` ("The other player didn't get to the start in time"); the guest
gets `OMC_LEFT` `picks` ("<name> stopped waiting for your pick"). Both leave through their normal peer-left path.
Nothing is signed or scored, for either side.

- The clock starts only at this side's own READY: a guest still in menus while the host is too starts nothing.
- A guest that commits within the 90 s gets the 120 s load limit, counted from its ACCEPT or READY.
- 90 s, not 60: a human still browsing stages shouldn't lose the match, and 120 s would stack with the load
  limit into four minutes (crossplay-design, 2026-12-11). Revisit with how long players really take there.
- Picks changing on the guest's screen don't restart it (a SELECT only counts in the lobby): a guest still
  browsing stages 90 s after the host is at the start is cut too, the same as one that stopped.
- The guest's own side needs no such limit: it can only be at the start after the host's BARRIER, so the host is
  past picking and loading, and the load limit covers it.
- Why: Brawl Online with a forced stage went straight to the start while Orca's player sat on its stage screen;
  the link stayed live for 17 minutes with nothing ending it (gst2, 2026-12-11).
- A guest that never sends ACCEPT (an older build) and takes over 90 s to load to its READY is cut the same way.

## Locking in (2026-12-08)

- **Both sides** send PROPOSAL as their player locks in, the host too: a guest's screen may wait for the host's
  committed pick (Orca holds its stage screen for it). Either player's PROPOSAL starts the pick wait.
- The host's SETUP stays final: a guest that has it starts, even if it never saw the host's PROPOSAL.
- A host sends its SETUP in a later moment than its PROPOSAL, never in the same breath (libomc: 300 ms). Released
  Orca (.36g, .36h) clears the host's pick when SETUP comes, so both in one update would stall it.
- libomc's driver does all of this (`tests/test_driver.c` `host_proposes`: both lock orders, both picks formats).

## In the library

```c
int omc_select(omc_session*, const void* picks, size_t len); /* 0 = taken. Call it on every change */
/* event OMC_SELECT: data, len = the other side's newest picks, in the profile's format */
```

`omc_select` is taken before HELLO is answered and in the lobby, and refused (1) while a match is set up
or played; a pick made before a match is forgotten when it starts. At most one OMC_SELECT waits in the
event list: a newer one replaces it. The game parses `data` as it would a PROPOSAL's picks and drops what
doesn't parse. Test: `selects()` in tests/test_session.c (30% loss, 30% repeats, 80 ms jitter, a flood
the receiver doesn't read, a match in between). Checked in 0.1's `omc_receive`: a packet of an unknown
type at 32 or above passes the MAC check and is then skipped.

## Settled

1. Only seated peers send SELECT. In OMC0 there are two computers. In [OMC1](OMC1.md)
   keep the newest preview and committed proposal separately for each peer ID. A preview
   cannot replace a committed proposal. Build SETUP from all N proposals and the signed
   roster, including every local seat in ascending game-port order.
2. No separate "hover only" encoding: SELECT reuses PROPOSAL's, so a profile defines picks once.
