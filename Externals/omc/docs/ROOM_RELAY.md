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

## OMC1 rooms

The [mesh adapter](../include/omc/mesh.h) uses one existing room queue
per relayed pair. Bind the committed connection IDs in peer order with
`omc_room_mesh_new_v4` before feeding the welcome. IDs must be distinct.
The adapter copies them. A new commit uses a new adapter.

- Pass frames to `omc_room_mesh_frame_v4`, socket changes to
  `omc_room_mesh_socket_v4` and wakes to `omc_room_mesh_pump_v4`.
  The welcome triggers one capability per pair. A broadcast capability
  carries the intended connection ID in `d.to`, for example
  `{"t":"msg","d":{"k":"relay","v":"1","to":"bb"}}`.
  A recipient checks both that target and the room's trusted `from`.
- Keep LINK answers indexed by committed peer ID. Pass one
  `omc_link_choice_v4` per peer to `omc_room_mesh_start_v4`. Two
  affirmative answers select the supplied direct link. A negative
  answer selects the room when that pair has exchanged capabilities.
  A missing answer or missing route fails the start. The caller keeps
  unused direct links. On success the callbacks own selected links.
- The session sends one signed datagram per destination. The adapter
  maps byte 25 to the corresponding connection. An incoming room packet
  must come from the mapped connection for byte 24 and name the local
  machine at byte 25. Direct links use the same checks. The session
  verifies the tag and replay window. The reader visits links in turn
  so one busy peer cannot starve the rest.
- Keep the room thread running as long as relayed traffic is needed.
  Free the adapter with `omc_room_mesh_free_v4` and release the session
  normally. Either order is safe. Keep the host callback context alive
  until both have finished.
