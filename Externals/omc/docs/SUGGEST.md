# Between-frame input and arrival timing

## OMC0

The game can send a pad change between two frame reads so the other side can
make a better prediction. Keep submitting real pads with `omc_add_input`.
Only real inputs count toward confirmation, recorded rows and results.

The Dolphin kit advertises bit 0 in HELLO field 19 independently of the engine
release. It uses suggestions only with a peer advertising the same bit there
(including Orca 0.9.69+ with time sync v2 offered). It never requests time sync v2.
Profiles can implement `PreviewPads` to encode changes at CPU-thread SI reads.
The kit sends only changed ports, without advancing the frame or hold counters.
Devices updated only at the frame read provide no advance warning.

To exercise the published Orca peer in memory, configure the library tests
with `-DOMC_TEST_ORCA_OMC0=/path/to/orca/Source/Core/Core/Omc/OMC0` and run
`ctest -R '^suggest$'`. This compiles that directory's session.c and headers.
It covers both host orders, baseline fallback and equal checkpoints.

Use the sized opt-in in `omc/session.h`. Existing v2 and v3 layouts and
constructors stay the same. For a fully populated v3 config named `base`,

```c
omc_config_omc0_v4 cfg = {0};
cfg.struct_size = sizeof cfg;
cfg.base = base;
cfg.base.struct_size = sizeof cfg.base;
cfg.suggest = 1;
omc_session* session = omc_session_new_omc0_v4(&cfg);
```

Both flags accept 0 or 1. Set `external_pacing = 1` only if the game already
trims its frame interval from `frames_ahead`, as Orca does. This keeps the
two-frame emergency wait even when suggestions are off. It requires
`base.pacing = 0`. Otherwise leave it zero for normal libomc pacing behavior.

**The legacy v4 opt-in uses HELLO field 10.** A configured engine release
always takes precedence. It stays visible ASCII, must match exactly and
disables suggestions. Keep the release check enabled for games that use it.
With an unknown release, libomc sends `00 00 00 01` to offer suggestions.
It accepts one nonzero big-endian four-byte feature mask starting with
`00`, which cannot be a visible ASCII release. Only bit 0 offers suggestions.
Orca 0.9.67 added time sync v2 (bit 1), so `00 00 00 02` offers no
suggestions and `00 00 00 03` offers both. Ignore unsupported bits.
Both sides must offer suggestions to use them. A lone offer leaves ordinary prediction in place
on implementations that understand or skip the field. An older build that
only knows release checking can reject this offer as a mismatch.

1. Zero one `omc_suggest_ctx` per match. Under a caller-owned lock, run
   `omc_suggest_prepare(session, &ctx)` after each update on the session
   thread. It preserves the change serial and packet count.
2. Poll pads on the game's own sampler thread (Orca uses 1 kHz). For each
   meaningful change, under the same lock call
   `omc_suggest_build(&ctx, port, input, packet, sizeof packet)`. Use a
   1200-byte buffer and a thread-safe input cleaner. Send a nonzero result
   once. Serialize transport sends and address changes. The sampler never
   accesses the session. Stop it before teardown and clear the context,
   which contains session key material.
3. Alternatively, use just `omc_suggest_packet` on the session thread.
   `omc_get_suggest` reports negotiation and prediction outcomes. For the
   separate sampler read the sent count from `ctx.sent` under the lock.

Type 36 uses the OMC0 header and MAC with packet number and ACK both zero.
Its body is a big-endian u32 target frame, a big-endian u32 change serial
starting at one, a u8 game port and one cleaned pad. Each side uses one
serial across its ports. A suggestion cannot acknowledge a control, keep a
connection alive or establish a route. `omc_receive` returns zero for it.
After 120 suggested predictions, if more hurt than helped, the receiver
ignores suggestions for 600 frames.

## Timing on both wires

Use one monotonic microsecond clock for the whole session. Pass each packet's
arrival time to `omc_receive` or `omc_receive_v4`, even if a later update has
already run. Slack measures the first simulation time minus the arrival time
of the remote input for that frame. Late arrivals are negative. Replays and
repeated inputs add no samples. Use `omc_get_slack` or, for each OMC1 remote,
`omc_get_slack_v4(session, peer_id, &hist)` and `omc_slack_pct(&hist, 50)`.
Percentiles use 500 µs bins and saturate at ±100 ms.

* For queued OMC0 UDP, use one reader calling `omc_udp_recv`. Queue the
  sender, bytes and arrival stamp together. On the session thread call
  `omc_udp_take`, skip lengths 0 and 1, then call `omc_receive` with the
  stamp and `omc_udp_accept` only for a positive return. Stop the reader
  before closing the socket. Address migration requires `omc_udp_poll`
  or `omc_udp_poll_at` instead of raw reads.
* For a supplied link, `omc_drv_link_clock` binds an `omc_clock` for arrivals,
  updates and timeouts. Direct sessions can use `omc_link_poll_clock`.
* Include `omc/timing.h` for OMC1. `omc_drv_poll_clock_v4` and
  `omc_drv_frame_clock_v4` read the clock after each packet and again for
  the update. The original explicit-time calls use one timestamp per call.
  Simulation cost still uses the separate frame clock.

OMC1 minor 0 has no in-play payload for a pad suggestion. An optional HELLO
field alone cannot carry it. OMC1 sends no suggestion offer or type 36.
