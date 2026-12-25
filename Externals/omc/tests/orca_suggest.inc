/* Optional second endpoint for test_suggest.c. Compile the peer's own
 * session.c with its own session.h and slack.h, without a game or network.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "session.h"

static void mixed_orca(int host, int mask) {
  static const uint8_t fp[32] = {1, 2, 3}, setup[8] = {0,0,0,7,0,0,0,99};
  seat pair[2] = {{0}}, *kit = pair + !host, *other = pair + host;
  omc_config c = {0};
  omc0_config o = {0};
  omc0_session* peer;
  omc0_suggest_stats hints;
  omc0_stats stats;
  omc_sha256_ctx trace;
  int tick, enabled = 0;
#ifdef OMC0_HELLO_FEATURES
  /* .69 and .70 send field 19 only when offering time sync v2. */
  CHECK(OMC0_HELLO_FEATURES == 19 && OMC0_FEAT_SUGGEST == 1 && OMC0_FEAT_TIMESYNC2 == 2);
#ifdef OMC0_HELLO_TEST_END
  enabled = mask & 1; /* .79 also sends field 19 for suggestions alone. */
#else
  enabled = mask == 3;
#endif
#endif
  omc_sha256_init(&trace);
  kit->kit = 1, kit->remote = other, other->remote = kit;
  kit->port = !host, other->port = host, kit->trace = other->trace = &trace;
  c.struct_size = sizeof c, c.host = host, o.host = !host;
  c.profile = o.profile = "brawl-pplus@0", c.build = o.build = "test";
  c.name = o.name = "Player", c.equiv = o.equiv = "", c.engine_release = "";
  c.secret = o.secret = "suggest test", c.secret_len = o.secret_len = 12;
  c.input_bytes = o.input_bytes = 4, c.first_frame = o.first_frame = FIRST;
  c.hash_every = o.hash_every = EVERY, c.frame_us = o.frame_us = STEP;
  c.delay = o.delay = 1, c.max_prediction = o.max_prediction = 7;
  c.send = o.send = send_packet, c.ctx = kit, o.ctx = other;
  o.suggest = mask & 1;
#ifdef OMC0_TS2_SAMPLES
  o.timesync2 = (mask >> 1) & 1;
#endif
  kit->session = omc_session_new(&c);
  CHECK(kit->session && !omc_offer_mode(kit->session, "1v1", fp));
  omc_session_offer_suggestions(kit->session);
  peer = omc0_session_new(&o);
  CHECK(peer && !omc0_offer_mode(peer, "1v1", fp));
  kit->stats.struct_size = sizeof kit->stats;
  for (tick = 0; tick < 2000 && !(kit->finished && other->finished); ++tick) {
    const omc0_event* e;
    uint8_t pad[4] = {value(other, tick)}, buf[1200];
    int n;
    kit->tick = other->tick = tick;
    /* As in play(), let the guest catch up after GO crosses the link. */
    CHECK(!omc_get_stats(kit->session, &kit->stats));
    omc0_get_stats(peer, &stats);
    kit->stood = !kit->stood && !kit->finished && kit->stats.frames_ahead > 0.75f;
    other->stood = !other->stood && !other->finished && stats.frames_ahead > 0.75f;
    if (!kit->stood) frame(kit);
    suggest(kit, 0);
    if (other->stood) continue;
    while (other->count && other->box[0].due <= tick) {
      packet* p = other->box;
      omc0_receive(peer, p->bytes, p->len, (uint64_t)p->due * STEP);
      memmove(p, p + 1, (size_t)--other->count * sizeof *p);
    }
    omc0_add_input(peer, other->port, pad);
    for (e = omc0_update(peer, (uint64_t)tick * STEP, &n); n--; ++e) {
      switch (e->type) {
      case OMC0_CONNECTED:
        if (o.host) CHECK(!omc0_setup(peer, setup, sizeof setup, 1, 2));
        break;
      case OMC0_SETUP:
        if (!o.host) break;
        CHECK(!omc0_barrier(peer, e->data, e->len));
        /* fall through */
      case OMC0_BARRIER:
        other->state = 7;
        CHECK(!omc0_ready(peer, other->state));
        break;
      case OMC0_SAVE: other->saved[e->frame % 64] = other->state; break;
      case OMC0_LOAD: other->state = other->saved[e->frame % 64]; break;
      case OMC0_ADVANCE:
        other->state = other->state * 31 + e->inputs[0] + 7 * e->inputs[4];
        if (!(e->frame % EVERY)) CHECK(!omc0_add_hash(peer, e->frame, other->state));
        if (e->frame == LAST) {
          omc_result r = {0};
          r.final_frame = LAST, r.final_l1 = other->state, r.n_ports = 2;
          r.ports[0].placement = 1, r.ports[1].port = 1, r.ports[1].placement = 2;
          CHECK(!omc0_finish(peer, &r));
        }
        break;
      case OMC0_RESULT: other->finished = 1; break;
      case OMC0_DESYNC: case OMC0_LEFT: case OMC0_REJECTED: CHECK(0); break;
      default: break;
      }
    }
    if (pad[0] != value(other, tick + 1)) {
      size_t len;
      pad[0] = value(other, tick + 1);
      len = omc0_suggest_packet(peer, other->port, pad, buf, sizeof buf);
      if (len) enqueue(other, buf, len, 1);
    }
  }
  CHECK(kit->finished && other->finished && kit->state == other->state);
  CHECK(omc_record_input_hash(omc_session_record(kit->session), LAST) ==
        omc_record_input_hash(omc0_session_record(peer), LAST));
  CHECK(!omc_get_stats(kit->session, &kit->stats));
  omc0_get_stats(peer, &stats);
  CHECK(kit->stats.checks_equal == (LAST - FIRST) / EVERY + 1 && stats.checks_equal == kit->stats.checks_equal);
  omc_get_suggest(kit->session, &kit->hints);
  omc0_get_suggest(peer, &hints);
  printf("kit host=%d Orca mask=%d equal=%u negotiated=%d/%d used=%u/%u helped=%u/%u\n",
         host, mask, stats.checks_equal, kit->hints.negotiated, hints.negotiated,
         kit->hints.used, hints.used, kit->hints.helped, hints.helped);
  /* With TS2 manually disabled .69-.71 omit 19 but still count our
   * offer locally. The kit must neither send nor act on those hints. */
  CHECK(kit->hints.negotiated == enabled);
  if (enabled || mask != 1) CHECK(hints.negotiated == enabled);
  if (!enabled) CHECK(!kit->hints.sent && !kit->hints.received);
  CHECK(!!kit->hints.used == enabled && !!hints.used == enabled);
  CHECK(!!kit->hints.helped == enabled && !!hints.helped == enabled);
  omc0_session_free(peer);
  omc_session_free(kit->session);
}
