# The room relay: a match through YouGame's room

The [UDP relay](RELAY.md) serves the matchmaker's go. The room relay serves builds that already talk to a YouGame room
(Orca's Finder, the YouGame online library that Brawl Online and Brawlback use). When the direct link between the two
seats doesn't come up on one side or both (no_direct: a refused sandbox, a stock distro without the helper; or
peer_silent), the match's packets go over the room's socket instead of the match failing. The room passes them on
and keeps nothing, on a per-socket budget of its own. Header: [`omc/room_relay.h`](../include/omc/room_relay.h).

## Who does what

| The host (your build)                                            | libomc (`omc_rr_*`)                                         |
| ---------------------------------------------------------------- | ----------------------------------------------------------- |
| the room socket: opens it, reads frames, sends what it is given  | the "relay" capability message, sent when the peer is known |
| its own LINK answer ("my direct link works") on its usual wire   | whether the pair can relay: welcome `room.omc` + capability |
| its phases, and what a closed room means for a match             | the switch and its why; the omc_link the match gets         |
|                                                                  | the `{"t":"carrier"}` report, the log lines and totals      |
|                                                                  | the other player leaving a relayed match (room's players)   |
|                                                                  | the fail reason: link_no, peer_no, peer_silent              |

## Wire (the same as Orca 0.3.36m's in-tree relay)

- The welcome of a room that relays carries `room.omc` (`{fps, bps, chars}`). Nothing below goes to a room without it.
- Capability: `{"t":"msg","d":{"k":"relay","v":"1"}}`, sent before the host's LINK answer.
- A packet: `{"t":"omc","to":"<peer id>","d":"<base64>"}` out, `{"t":"omc","from":"<peer id>","d":"<base64>"}` in.
  At most 1200 bytes decoded. A frame from anyone but the peer, or not base64, is dropped.
- Carrier: `{"t":"carrier","c":"direct"}` or `{"t":"carrier","c":"relay","why":"no_direct"|"peer_silent"}`.

## Calls, in order

```c
omc_room_host h = {ctx, send_frame, wake, log};
omc_room_relay* rr = omc_rr_new(&h);
/* every room frame */      if (omc_rr_frame(rr, f, n) == OMC_RR_TAKEN) return;   /* PEER_LEFT: end the match */
/* socket closed/opened */  omc_rr_socket(rr, 0 or 1);
/* the peer is known */     omc_rr_peer(rr, peer_id);  /* then send your LINK answer */
/* a link failed */         if (omc_rr_can_relay(rr)) { /* not final: wait for both LINK answers */ }
/* both LINK answers in */  switch (omc_rr_start(rr, mine, theirs, close_code, &link)) {
                              case 0:  /* hand the match your direct link */
                              case 1:  /* hand the match `link` */
                              case -1: /* fail as before; omc_rr_fail_reason(rr) for the words */ }
/* on wake */               omc_rr_pump(rr);
/* match over / reset */    omc_rr_end(rr);
```

## Threads

Every `omc_rr_*` call is the room thread's. The link is the match thread's. They share one short lock inside
`room_relay.c`, never held while a host callback runs. A room socket that stalls fills a 64-packet queue, which then
drops its oldest packets (counted). The match thread never waits on it: in the test, a socket taking 0.4 s per frame,
under 120 packets a second for 60 s, left the match thread's worst send+read at 384 µs.
