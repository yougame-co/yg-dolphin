# The relay: when no direct path opens

Some routers give a socket a new outside port for every address it sends to (common on phone and carrier
networks). Two such players never meet directly: each one's first packets open a port the other can't
guess. A relay carries packets between the two endpoints of a link.

In [OMC1](OMC1.md) each peer has N−1 such links. Choose direct or relayed delivery independently
for each remote. Keep the peer ID on receive, even when several paths use one socket. Give each
link only its own grants. The pair format below describes OMC0.

The relay can read, delay, copy and drop packets. The session MAC lets a receiver detect changes
and forgeries because the relay lacks the match secret. The relay is in
[`relay/`](../relay) (Go, no dependencies); libomc's side is `omc_udp_relay`.

## In go

The matchmaker adds one entry to `connect`:

```json
{ "kind": "relay", "address": "203.0.113.9:7402", "key": "<base64, 32 bytes>" }
```

The game also needs the go's `ticket_id` (16 bytes) and its `machine` (0 or 1).

```c
omc_udp_peers(u, direct_addresses, n);  /* if go has direct entries */
omc_udp_relay(u, relay_address, ticket_id, 16, machine, relay_key, 32);
```

The socket starts with the direct addresses and relay from `go`. With [migration](MATCHMAKER.md)
enabled, a direct address replaces the old one for fallback only after the signed challenge succeeds. The relay
address stays fixed and relay-only matches stay relay-only. Path selection works as follows.

- **Machine 0 picks.** While it has had a real session packet directly in the last 3 s, it sends only
  there. Otherwise it sends on every path: the direct addresses and the relay.
- **Machine 1 answers** on each path it has heard machine 0 on in the last 3 s, and on every path until
  it has heard it at all.

When direct works both ways, both end on direct and the relay goes quiet. When it doesn't, machine 1
never hears machine 0 directly, never sends directly, so machine 0 never does either: both stay on the
relay. If direct stops mid-match, machine 0 is back on every path within 3 s. The socket keeps its relay
seat with a join every 5 s for that.

## The key

The matchmaker and the relay share one secret, 16 to 64 bytes, set up once (`omc-relay -secret-file`).
Nothing passes between them per match:

`relay key = HMAC-SHA256(secret, "omc relay1" ‖ ticket id)`, all 32 bytes.

The secret file is text: the relay trims spaces and line ends around it, so a file written with a
trailing newline works. The matchmaker must read it the same way.

The matchmaker computes it and sends it in go, over the queue's TLS connection. The relay computes it
again from the ticket id in each join. A relay key opens only its own match; the secret never leaves the
two servers. (`relay.Key` in Go.)

## The packets

The probe frame from [MATCHMAKER.md](MATCHMAKER.md), under the relay key, with the ticket id where the
probe has its queue id. All numbers big-endian.

| Offset | Size | Field                                                      |
| ------ | ---- | ---------------------------------------------------------- |
| 0      | 4    | `OMCP`                                                     |
| 4      | 1    | version: 0                                                 |
| 5      | 1    | type: 3 join (game → relay), 4 joined, 5 cookie (relay → game) |
| 6      | 1    | ticket id length, 1 to 64 (16 for a ticket)                |
| 7      | n    | ticket id                                                  |
|        | 1    | machine: 0 or 1                                            |
|        | 8    | cookie: zeros in a first join                              |
| end    | 8    | first 8 bytes of HMAC-SHA256(relay key, everything before) |

All three are the same size. Test data: ticket id `0123456789abcdef` (ASCII), machine 1, no cookie,
relay key 16 bytes of 7: join is
`4f4d43500003103031323334353637383961626364656601000000000000000019480d372fb60fac`.
`tests/test_udp.c` and `relay/relay_test.go` both check it.

The cookie proves a join came from the address it came from: `HMAC-SHA256(secret, "omc cookie1" ‖ ip[4]
‖ port[2] ‖ u8 id length ‖ ticket id ‖ machine ‖ u64 minute)`, first 8 bytes, where minute is Unix
time / 60. Only the relay can make one, and it goes only to that address. A relay's own cookie format is
its business; games only echo it.

A game sends join every 250 ms until joined arrives from the relay's address, then every 5 s, in case
its router moves it to another port. A cookie answer from the relay's address under the relay key
replaces its cookie, and a new one is sent back in a join at once.

## The relay

- A join with the right MAC and no good cookie (none, another address's, or older than the last minute)
  is answered with a cookie for its address, and nothing else happens.
- A join with the right MAC and a good cookie takes that machine's seat for that ticket id from the
  address it came from, and is answered with joined, echoing the cookie. The latest good join wins: a
  moved router keeps playing, and the old address gets nothing more. One address holds one seat. A join
  with last minute's cookie also counts, so a seat never lapses between two joins 5 s apart.
- Anything else from a seated address, up to 1200 bytes, goes to the other machine's address once both
  are seated. Anything from any other address is dropped. Nothing the relay sends is bigger than what
  it got.
- At most 1000 packets a second from each seat, joins included, counted per seat, so taking the seat
  again doesn't reset it (a match at 60 frames a second sends about 120). A match with no packet for
  2 minutes is dropped. At most 100,000 matches at once.

What the key holders can do. Both players of a match hold its relay key. Either could take the other's
seat with it, which only breaks the relay path for a match they are playing; quitting does as much.
Neither can point the relay at a third computer: a seat needs a cookie sent to that computer's address.
A join with a forged source address gets one cookie, the join's size, sent to that address, which the
sender could have sent there directly. Someone who can read traffic on the path to that address can
read the cookie too; that is no more than they could do to that computer already. Without the key,
nobody gets any answer.

## Which path carried it

libomc says on stderr which path carries the match, once the round trip is measured and again on every
switch (`omc_udp_say_path`; `omc_udp_poll` calls it):

```
omc: path direct peer=1 rtt=32
omc: path relay peer=0 rtt=68
```

`peer` is the other machine's seat (`?` when the socket doesn't know it), `rtt` the session's round trip
in milliseconds. Direct carries the match whenever it is open, even while the relay is still heard. A
game's harness status (Brawl Online's `omc_status`) reports the same as `path`, `peer` and `rtt_ms`. Every
cross-play test row records the last path line of each side: which path carried the match, not only that it
played.

To prove the relay row without a firewall rule, set `OMC_TEST_FORCE_RELAY=1` in the game's environment on both
machines (and omc-client's, if it launches the game). `omc_udp_peers` then keeps no direct entry and prints
`omc: OMC_TEST_FORCE_RELAY=1: N direct entries skipped, relay only`, and the match ends with `omc: path relay`. It
is a test switch: games never set it, and a match with no relay entry has no path at all under it.

## A TURN entry instead (or as well)

This entry is **optional**: a matchmaker that has no TURN leaves it out, and a client that doesn't know it skips it.
A matchmaker that runs no omc-relay but can hand out TURN logins (RFC 8656, UDP) puts this in `connect`:

```json
{ "kind": "turn", "urls": ["turn:turn.example:3478?transport=udp"], "username": "...", "credential": "..." }
```

UDP `turn:` URLs only (no `?transport=tcp`, no `turns:`), and a long-term credential that lasts the whole match: the
client refreshes its allocation with the login it started with. The entry names no machine, and either side may use
it to reach every peer. Old clients skip it, as they skip any kind they don't know. YouGame's open-protocol queue
(`POST /api/omc/queue`) sends one: Cloudflare Realtime TURN logins that last 4 hours.

omc-client carries it on the YouGame room path (`cmd/omc-client/turn.go`). Before the room hello it allocates from
its own socket and sends the relayed address in the hello's own `turn` field, never in `addrs`: libomc counts any
packet not from its relay as direct, so a relayed address among the direct ones would win the race and keep a match
on the TURN server's longer round trip when a direct path exists. After the peer's hello it makes a permission for
each of the peer's IPs, its relayed address included (TURN permissions go by IP only, so a router that changes ports
doesn't matter). It then runs a local relay (the protocol above) between the game and the allocation, giving the game
`OMC_RELAY` and `OMC_RELAY_KEY`; that relay sends to the peer's relayed address (bridge to bridge), or to the peer's
addresses when the peer has no allocation. Both games see that path as the relay, and libomc moves to direct whenever
direct answers. A client with no allocation of its own gives the game the peer's relayed address as a last direct
entry. The game needs no TURN code. The TURN server sees MAC'd session packets and their lengths, nothing else.


## OMC1 implementation

[OMC1 §§3 and 7](OMC1.md) define the wire. One socket serves all committed
peers. Each peer has its own link, including when two use the same relay.
The session assigns the sequence, builds the cumulative ACK, runs the
16-piece send window and signs a separate packet for each destination.
The transport copies that packet unchanged when racing paths. A switch
keeps the same session, control deadlines and input history.

The lower ID on each pair chooses and the higher answers, using the
three-second rules above. For example, peer 1 answers peer 0 and chooses
for peers 2 and 3. A relay-only peer has no eligible direct source.
The UDP reader verifies the direction, ticket prefix, tag and 64-packet
window before learning any path. A new direct source can trigger an
OMU1 challenge only on the newest packet. Retry after 200 ms with the
same nonce and original two-second deadline. A replacement gets a new
nonce. Only a signed answer from that peer, IP and port consumes the
challenge. The triggering datagram never enters the session.

### UDP relay

Use Go `relay.SeatKey(secret, ticketID, peer, n)` and `relay.JoinPacketV1`.
OMCP version 1 uses a 16-byte ticket ID and two bytes for peer ID and N.
The cookie starts at byte 25 and the tag at byte 33. Only the local
machine's 32-byte seat key goes to that machine. The server binds N at
the first successful join. It indexes OMC1 by source address and ticket
prefix, refuses a second seat with that same lookup key, and uses the
full ticket for the destination lookup. One source seat shares one
packet budget across its destinations and address changes. A relay can
see the header and plaintext body. It cannot sign a game datagram.

### Private launcher handoff

The following is the reference client's local integration. Ticket
issuance, the authoritative commit and its recovery belong to the issuer.
An engine that advertises `omc1:0` can pass `-engine-cap omc1:0 -omc1`
to omc-client. `-seats N` supplies the local count, with a fresh guest
key per additional seat. The launcher sends the same ordered delegations
in its queue and acceptance, then delegates every seat to one fresh game
session. Ordinary singles retain the legacy launch.

An OMC1 issuer returns `wire: "OMC1"`, `host: 0`, `machine`, the signed
`ticket` (`signedTicket` for YouGame), expected `commit_digest`, and a
private `pairs` array with one `{machine, secret}` per remote. Binary
values use base64. The client checks the configured issuer public key
(`-issuer-public` hex for a pre-opened socket, otherwise issuer discovery),
commit digest, ticket expiry and local lineup. The game rechecks admission.
A direct `connect` entry names the destination machine and IPv4 address.
A relay entry contains the local seat key and can name a destination
machine or serve all links. Each destination retains up to four direct
addresses. No OMC1 failure falls back to a join code.

For room signalling, the issuer also supplies `connections`, an array
of room connection IDs in machine order. The client checks a hello's
sender, machine and ticket ID and waits for acknowledgments from every
peer. Only candidates, the ticket ID and a heard mask travel in these
hellos. One local TURN allocation can have several virtual OMCP seats.
Each remote uses its own TURN target list. A remote allocation without a
local bridge is a fixed relay candidate and cannot become a direct route.

The game receives `OMC_WIRE=OMC1`, `OMC_MACHINE`, `OMC_SEATS`,
`OMC_UDP_PORT`, `OMC_TICKET`, `OMC_IDENTITY` and `OMC_MESH`. The
session JSON and harness also carry the hex `mesh` field. Use these
private values only through the trusted launch channel. Keep them out
of logs. The implementation in [mesh.h](../include/omc/mesh.h) reads
the same data for manual sessions and drivers.

1. Call `omc_mesh_launch_read_v4(mesh, ticket, identity, profile, &launch)`
   with hex strings. In the session JSON the ticket is base64, as before.
   Keep launch in place while constructing the session.
2. Fill the remaining game fields of `launch.config`, including the
   local fingerprint, schemas, timing, release and current Unix time.
   Check the roster and policy against the saved attempt.
3. Initialize a sized `omc_callbacks_v4 cb` with the game validators.
   Call `omc_udp_mesh_v4(&launch.config, launch.port, launch.routes,
   migrate, &cb)`. It fills ctx, send, read and done. For game callbacks
   that need their own context, wrap those four fields in the game's
   context. No session packets are sent by the constructor.
4. Pass the config and callbacks to the v4 driver or session, then call
   `omc_mesh_launch_clear_v4(&launch)`. On construction failure release
   the transport with `cb.done(cb.ctx)`. With a manual session pass the
   ID and path from each read to `omc_receive_v4`. The session calls
   done on free.
