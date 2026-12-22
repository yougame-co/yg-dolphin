# Meeting through a matchmaker

For [OMC1](OMC1.md), queue only builds advertising the negotiated minor through
`omc1:<max minor>`. Use the declared peer and seat counts. Commit a single ticket binding the
ordered roster, policy and offer digest. Each of the N peers receives only its own N−1 links.
Record signed private results with friends enabled and ranked disabled, even when replay sharing
is disabled.

For OMC0 a matchmaker pairs two computers and tells each where the other is. This page covers the UDP part: how
a matchmaker learns the address and port a player's router gives the game's socket, and how the two
computers then open a direct path. The queue, the WebSocket and the signed ticket are in the open
matchmaker protocol (draft 4, section 3); its reference matchmaker lives in `matchmaker/`.

## Before queueing

Use HTTPS for the queue and WSS for signalling. The queue issues the probe key and the
socket carries the session and relay secrets. The reference server requires TLS on both,
including when a client reconnects. See the [TLS configuration](../matchmaker/README.md).

Set `engine_release` in `omc_drv_config` or `omc_config`. Send `omc_drv_engine_release()` as
`pool.engine_release` (omit when unknown) and `omc_drv_fingerprint()` as `pool.fingerprint`.
The driver computes the gameplay key once and uses both values again in HELLO. An equivalence
group can bridge gameplay fingerprints only within the same engine release.

## In the library

```c
omc_udp* u = omc_udp_open(0);                    /* the socket you will play on */
/* queued: every 500 ms until seen, or until the matchmaker's socket says it heard you */
omc_udp_probe(u, probe_address, queue_id, probe_key, probe_key_len);
while (omc_udp_read(u, buf, 0)) {}                /* takes in the answer; no session yet */
/* go: */
omc_udp_peers(u, direct_addresses, n);           /* the go's direct entries, as observed */
/* omc_config: secret = the go's secret, send = omc_udp_send, ctx = u, meet_us = OMC_MEET_US */
```

Both games start their session as soon as `go` arrives. Each session sends HELLO at once and again every
50 ms or so until it hears back, to every address it was given: the first packets out open each side's
router for the other's, and the later ones get through. The socket keeps the first address that answers
with a real session packet. By default it accepts only the addresses from the matchmaker.

With `omc_udp_set_migration(u, 1)`, a new direct source can take over during HELLO or play.
A fresh packet with the right session ID, sender role and MAC triggers a return-path challenge.
The old route keeps carrying traffic in both directions until a valid response arrives from
that exact candidate IP and port within two seconds. Each socket tracks one candidate.
Further fresh packets can trigger a retry or replace the candidate after 200 ms. A retry
keeps the nonce and expiry. Confirmation clears the limit immediately.

Each path packet contains `OMU0`, a type byte (1 challenge, 2 response), a sender byte
(0 host, 1 guest), a random 16-byte nonce and the first 8 bytes of HMAC-SHA256 over those
22 bytes with the session key. A peer polling its UDP socket answers a challenge from a
known direct address by copying the nonce and signing the response with its own role.
These packets carry no gameplay, acknowledgements or sequence numbers. A legacy peer
that cannot answer keeps its original route.

Two players behind one router share a public address; the matchmaker then also passes on the private
addresses each probe listed. Players whose routers give a new port for every destination cannot meet
this way: the `go`'s relay entry is for them ([RELAY.md](RELAY.md)).

## The probe packets

All numbers big-endian. Session packets start `OMC0`, so the two never mix on one socket.

| Offset | Size | Field                                                                           |
| ------ | ---- | ------------------------------------------------------------------------------- |
| 0      | 4    | `OMCP`                                                                          |
| 4      | 1    | version: 0                                                                      |
| 5      | 1    | type: 1 probe (game → matchmaker), 2 seen (matchmaker → game)                   |
| 6      | 1    | queue id length, 1 to 64                                                        |
| 7      | n    | queue id, as the queue answer gave it                                           |
|        |      | probe: count (0 to 4), then ip[4] port[2] of each private address of the socket |
|        |      | seen: ip[4] port[2], the address and port the probe came from                   |
| end    | 8    | first 8 bytes of HMAC-SHA256(probe key, everything before)                      |

The queue answer carries `probe: { address: "203.0.113.9:7400", key: <base64, 16 to 64 bytes> }`. The key
travels only over the queue's TLS connection, so someone who watches the UDP traffic cannot make a
probe for another player's queue entry.

A matchmaker:

- takes a probe only with the right MAC for that queue id, and keeps the address it came from as that
  entry's observed address, the latest good probe winning;
- answers each good probe with seen, to the address it came from, and may also say `seen` on the
  WebSocket;
- in `go`, gives each side the other's observed address as a `direct` entry, and the private addresses
  too only when both observed addresses have the same IP.

Entry kinds in `go`'s `connect`: `direct` (required whenever the matchmaker knows an address), and two **optional**
ones: `relay` (an omc-relay, [RELAY.md](RELAY.md)) and `turn` (TURN logins, [RELAY.md](RELAY.md#a-turn-entry-instead-or-as-well)).
A matchmaker may leave either optional kind out. A client skips any entry kind it doesn't know and plays on the rest,
so a new kind never breaks an old client (omc-client: the entry switch in `cmd/omc-client/main.go` takes `direct` and
`relay`, reads `turn` separately, and ignores every other kind).

A game takes a seen answer only from the probe address, for its own queue id, under its own key.

## Equivalence groups

Builds whose fingerprints differ but that a matchmaker proved equal (each replays the other's recordings to the
same states) may share a pool. The `go` then names the group both seats play under:

```json
"equiv": { "group": "<64 hex: the digest>", "tags": ["<64 hex fingerprint>", "..."] }
```

`tags` are the group's fingerprints, lower case, ascending, each once, at most 24; `group` is SHA-256 of them, 32
bytes each, in that order. The launcher turns it into `OMC_EQUIV=<tag>,<tag>,...` (environment or in-process
ticket), and libomc lets the two builds meet ([WIRE.md](WIRE.md#equivalence-groups)). A launcher that has no `equiv`
sets nothing, and the builds meet only with equal fingerprints. Join-code matches carry none.
