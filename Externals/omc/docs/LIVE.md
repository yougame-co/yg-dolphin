# Signed live Watch v1

Staging and dev · Not tested yet

A match made on your servers needs no YouGame account, room or pool ticket.
Discover the absolute `live` collection in staging `/.well-known/omc/issuer.json`.
Use document major 1 and negotiated agreement major 0, minor 1–4. Ignore unknown
optional fields. An absent service means unavailable. Watching never affects play.

## Publish

Use the same per-game [identity and seat delegations](IDENTITY.md) as for results.
At admission both members verify the ordered mode declarations and the game's
audience, including any private room or invitation-only cup. Agree on one session
publisher, the profile-safe setup, cup digest and invite keys. Resolve every local
player's watch choice. A missing permission means no vote. A replay opt-out is
separate. Never put names, paths, network addresses, chat or private state in setup.

A Dolphin fork already using libcurl can include [OmcKitLive.h](../kits/dolphin/OmcKitLive.h).
Run this on each side with the same frozen `omc_live_policy`. Set bit n in
`watch_ports` only when local port n permits this audience. The profile callback
must check the complete setup. Keep libcurl initialized through teardown.

```cpp
// At OMC_START
auto live = std::make_unique<OmcKit::LivePublisher>(session, policy, watch_ports, SafeSetup);
// After session updates, before the next match replaces this one
live->Capture(session);
// On an opt-out, an audience change or match end
live->Stop();
```

Destroy the publisher off the play thread after the last Capture. Destruction joins
the worker. The default transport uses staging. Supply a POST callback and context
to use another discovered host. The worker refreshes every 20 seconds, signs and
retries batches, and withdraws on stop. Only confirmed rows go to the queue.
For C, use [live.h](../include/omc/live.h) directly. On the session thread call
`omc_live_open`, then `omc_live_capture`. On one worker call `omc_live_publish`,
then `omc_live_forward` in order. Free each batch and finally the publisher.
Retry identical bytes after a lost reply. Withdraw with expiry zero on either side.

### While somebody else decides

A room that knows whether anyone is watching can hold the feed. Pass one `OmcKit::LivePermit` as the
last argument of `LivePublisher`. `Allow` opens it for at most 60 seconds from now. When the time runs
out the feed pauses: no inputs, no listing and no withdrawal. The next `Allow` sends what is missing.
`Withdraw` closes the match for every viewer, for good. A match that ends while paused sends nothing
more and its listing runs out. The transport follows no redirect.

## Listing and reads

POST JSON `{manifest,proof,signer,expires,signature}` to the live base. Proof is
lowercase hex of receipt fields 1 and 3 in canonical order, one current delegation
per port. Do not include a result, voucher or ticket. Signer 0 is host, 1 guest.
Use this exact JCS projection with no whitespace, lower-case hex and integer times.

```json
{"agreement":0,"audience":"public","cup":"","declarations":["<host hash>","<guest hash>"],"game":"toy@0","match":"<32 hex>","minor":4,"mode":"duel","peers":["<host session>","<guest session>"],"publisher":"<one session>","setup":"<setup hash>","v":1,"viewers":[]}
```

Match is the first 16 bytes of SHA-256 of the match part. Both session keys, the
profile, mode and setup hash come from that part. Cup is empty or the 32-byte
digest of the issuer-scoped cup ID. Cup links and declaration hashes are peer
attestations. OMC0 lacks organizer assignments and independently signed policies.
Private permits roster keys alone. Invite adds 1–32 viewer keys in agreed order.
All other audiences have empty viewer arrays. An outside server may relay votes.

Each session signs ASCII `omc live1` followed by the raw SHA-256 of the projection
and the Unix expiry in eight big-endian bytes. Use 60 seconds ahead, at most 90,
within all seat delegations. A 202 waits for the other side. A 200 means both are
current or the withdrawal was accepted. A 409 means conflicting or stale data.
A single signed zero expiry closes this match, including on delayed retries.

- `liveList` uses GET with optional `game`, `mode`, `cup`, `limit` (1–100, default
  25) and `after`. Read `{live,next}` and pass next as after until null. Only public
  matches appear. Each row gives `manifest,deadlines,signatures,expires`. Verify both
  signatures in peer order with `omc_live_check`. Respect the earlier deadline.
- `liveWatch {match}` POSTs to `/{match}/watch`. Send `{}` for public, otherwise
  `{key,expires,signature}` with a roster key or invite key signing ASCII
  `omc watch1`, the 16 match bytes and u64 BE expiry up to 30 seconds ahead
  (`omc_live_watch_sign`). A refusal returns 404. Keep proofs and tickets private.
- Verify the returned `listing` and expected match. Use the ordinary read-only
  `{url,ticket,room,watch,player}` socket, with no player seat or cookies. Refresh
  the signed listing before expiry. Close immediately when it disappears.

## Verified input batches

POST octet-stream to `/{match}/frames`. One packet of up to 65536 bytes is one
Watch file chunk. Append a 64-byte Ed25519 signature by the nominated session
over ASCII `omc frame1` and the SHA-256 of the following bytes (big endian).

```
OML1 | match[16] | sequence:u32 | first:u32 | count:u32 | previous[32] | payload
```

Sequence 0 has count 0, zero previous digest, first gameplay frame and payload
start L1 u64 followed by the safe setup (at most 65400 bytes). Later batches
contain contiguous confirmed input rows in ascending port order. Previous is the
preceding unsigned digest. A duplicate last packet returns 200. A gap returns 409
with `X-OMC-Live-Next` and JSON `nextSequence` giving the first missing sequence
(zero for setup). On this response a custom POST callback returns
`omc_live_gap(nextSequence)`. Keep passing the pending batch to `omc_live_forward`
on 202. Each call resends at most one signed packet from the bounded segment
history. Only 200 acknowledges the pending batch. A conflict without a usable
cursor cannot skip data. The Dolphin adapter handles these retries internally.

Reassemble base64 `rs` bytes across arbitrary cuts. Read the normal little-endian
YGRS file header (`live.oml`), then one OML1 packet per YGRC payload. Start an
empty `omc_live_cursor`. Call `omc_live_verify` on every packet before applying
any bytes to Watch. Verify the profile's input width, setup and simulated start L1.
The room sends backlog from the start, then live bytes. Refetch from zero on reset
or gap. This version has one segment and the room's 8 MiB limit. Stop on end.
Treat playback as provisional until a complete receipt. No live stream is archived.
