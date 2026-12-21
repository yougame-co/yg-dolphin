/* The complete, portable OMC1 receipt. No incomplete or unsigned fallback.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "receipt_v4.h"
#include "omc/hash.h"
#include "omc/ticket.h"

typedef struct {
  const uint8_t* p;
  size_t n;
} span;

/* Consume the exact grammar, including repeated fields, in wire order. */
static int take(span* list, int key, size_t width, span* value) {
  uint32_t n;
  if (next_field(&list->p, &list->n, &value->p, &n) != key || (width && n != width)) return 0;
  value->n = n;
  return 1;
}

static int read_id(span* list, int key, char out[64]) {
  span s;
  size_t i;
  if (!take(list, key, 0, &s) || !s.n || s.n >= 64) return 0;
  for (i = 0; i < s.n; i++) if (s.p[i] < 32 || s.p[i] > 126) return 0;
  memcpy(out, s.p, s.n);
  return 1;
}

static int compare(span a, span b) {
  int c = memcmp(a.p, b.p, a.n < b.n ? a.n : b.n);
  return c ? c : (a.n > b.n) - (a.n < b.n);
}

/* Attach only the caller's vouchers. They never go to other peers. Sort within
 * each port and preserve their exact bytes for separate issuer verification. */
int omc_local_vouchers_v4(body* out, const omc_identity* me, const omc_roster_v4* r, uint8_t peer) {
  int i, j, k;
  for (i = 0; i < r->n_ports; ++i) {
    const omc_port_v4* o = &r->ports[i];
    const omc_seat* seat;
    span rows[OMC_MAX_VOUCHERS];
    if (o->peer_id != peer) continue;
    if (o->local_seat >= me->n_seats) return 1;
    seat = &me->seats[o->local_seat];
    if (seat->n_vouchers < 0 || seat->n_vouchers > OMC_MAX_VOUCHERS) return 1;
    for (j = 0; j < seat->n_vouchers; ++j) {
      span v = {seat->voucher[j], seat->voucher_len[j]};
      if (!v.p || !v.n || v.n >= UINT32_MAX) return 1;
      for (k = j; k && compare(rows[k-1], v) > 0; --k) rows[k] = rows[k-1];
      if (k && !compare(rows[k-1], v)) return 1;
      rows[k] = v;
    }
    for (j = 0; j < seat->n_vouchers; ++j) {
      uint8_t* data = (uint8_t*)malloc(rows[j].n + 1);
      if (!data) return 1;
      data[0] = o->port;
      memcpy(data + 1, rows[j].p, rows[j].n);
      field(out, 16, data, rows[j].n + 1);
      free(data);
      if (out->bad) return 1;
    }
  }
  return 0;
}

void omc_append_vouchers_v4(body* receipt, const body* attachments) {
  span list = {attachments->p, attachments->n}, s;
  while (list.n) {
    if (!take(&list, 16, 0, &s)) {
      receipt->bad = 1;
      return;
    }
    field(receipt, 16, s.p, s.n);
  }
}

typedef struct {
  span roster, policy, group;
  uint64_t start;
  uint8_t hash[32];
} context;

static const char* read_match(omc_receipt_v4* r, context* c, span a) {
  omc_roster_v4* ro = &r->roster;
  const uint8_t* p;
  span s;
  int i, j, teams = 0;
  omc_sha256(a.p, a.n, c->hash);
  memcpy(r->match_id, c->hash, 16);
  if (!take(&a, 1, 1, &s) || s.p[0] != 2 || !read_id(&a, 2, r->profile) ||
      !read_id(&a, 3, r->mode) || !take(&a, 4, 0, &c->roster) || c->roster.n < 2 ||
      !take(&a, 5, 4, &c->policy)) return "match";
  p = c->policy.p;
  if (p[0] || p[1] > 1 || p[2] > 1 || p[3] > 1) return "policy";
  if (p[1] && p[2]) return "friends_ranked";
  ro->policy = (omc_policy_v4){p[0], p[1], p[2], p[3]};
  ro->struct_size = sizeof *ro;
  p = c->roster.p;
  ro->n_peers = p[0], ro->n_ports = p[1];
  if (p[0] < 2 || p[0] > OMC_MAX_PEERS || p[1] < p[0] || p[1] > OMC_MAX_PORTS ||
      c->roster.n != 2u + p[0] + 4u * p[1]) return "roster";
  memcpy(ro->port_mask, p + 2, ro->n_peers);
  p += 2 + ro->n_peers;
  for (i = 0; i < ro->n_ports; i++, p += 4) {
    ro->ports[i] = (omc_port_v4){p[0], p[1], p[2], p[3]};
    teams += p[3] != OMC_TEAM_NONE;
  }
  if (omc_roster_hash_v4(ro, r->roster_hash)) return "roster";
  if ((!strcmp(r->mode, "teams") && teams != ro->n_ports) ||
      (!strcmp(r->mode, "ffa") && teams) ||
      (!strcmp(r->mode, "1v1") && (teams || ro->n_ports != 2))) return "mode";
  if (!take(&a, 6, 32, &s)) return "ticket_hash";
  memcpy(r->ticket_hash, s.p, 32);
  if (!take(&a, 7, 32, &s) || !take(&a, 8, 32, &s)) return "setup";
  memcpy(r->setup_hash, s.p, 32);
  if (!take(&a, 9, 8, &s) || !(c->start = get64(s.p)) || !take(&a, 10, 8, &s)) return "start";
  for (i = 0; i < ro->n_peers; i++) {
    omc_signer_v4* peer = &r->signers[i];
    if (!take(&a, 11, 81, &s) || s.p[0] != i) return "peer_order";
    peer->peer_id = s.p[0];
    memcpy(peer->session_key, s.p + 1, 32);
    memcpy(peer->nonce, s.p + 33, 16);
    memcpy(peer->fingerprint, s.p + 49, 32);
    for (j = 0; j < i; j++)
      if (!memcmp(peer->session_key, r->signers[j].session_key, 32)) return "duplicate_session";
  }
  if (!take(&a, 12, 1, &s) || (a.n && !take(&a, 13, 32, &c->group)) || a.n) return "match";
  return NULL;
}

static int group_matches(const omc_receipt_v4* r, const context* c, const omc_attempt_v4* expected) {
  size_t i, j;
  uint8_t hash[32];
  if (!c->group.n) {
    for (i = 1; i < r->roster.n_peers; i++)
      if (memcmp(r->signers[i].fingerprint, r->signers[0].fingerprint, 32)) return 0;
    return !expected || !expected->group_count;
  }
  /* The digest does not disclose the full set. A site must supply its saved list. */
  if (!expected) return 0;
  if (!expected->group || !expected->group_count || expected->group_count > OMC_EQUIV_MAX) return 0;
  omc_sha256(expected->group, expected->group_count * 32, hash);
  if (memcmp(hash, c->group.p, 32)) return 0;
  for (i = 1; i < expected->group_count; i++)
    if (memcmp(expected->group + 32*(i-1), expected->group + 32*i, 32) >= 0) return 0;
  for (i = 0; i < r->roster.n_peers; i++) {
    for (j = 0; j < expected->group_count; j++)
      if (!memcmp(r->signers[i].fingerprint, expected->group + 32*j, 32)) break;
    if (j == expected->group_count) return 0;
  }
  return 1;
}

static const char* check_ticket(omc_receipt_v4* r, const context* c, span raw,
                                const uint8_t issuer[32], const omc_attempt_v4* expected) {
  span t = raw, s;
  omc_ticket ticket;
  uint8_t hash[32];
  int i, j;
  if (raw.n > 16384 || omc_ticket_read(&ticket, raw.p, raw.n) ||
      !take(&t, 1, 0, &s) || !take(&t, 2, 8, &s) || !take(&t, 3, 16, &s) ||
      !take(&t, 4, 0, &s) || ticket.n_seats != r->roster.n_ports) return "ticket";
  for (i = 0; i < ticket.n_seats; i++) {
    const omc_port_v4* o = &r->roster.ports[i];
    if (!take(&t, 5, 35, &s) || s.p[0] != o->peer_id || s.p[1] != o->local_seat ||
        s.p[2] != o->team_id) return "ticket_lineup";
    memcpy(r->players[i], s.p + 3, 32);
    for (j = 0; j < i; j++)
      if (!memcmp(r->players[j], r->players[i], 32)) return "duplicate_player";
  }
  if (!take(&t, 6, 8, &s) || !take(&t, 7, c->roster.n, &s) || compare(s, c->roster) ||
      !take(&t, 8, 4, &s) || compare(s, c->policy) || !take(&t, 9, 32, &s)) return "ticket";
  if (expected && expected->commit_digest && memcmp(expected->commit_digest, s.p, 32)) return "commit";
  if (!take(&t, 15, 64, &s) || t.n) return "ticket";
  if ((expected && expected->issuer && strcmp(expected->issuer, ticket.matchmaker)) ||
      (expected && expected->key_id && memcmp(expected->key_id, ticket.key_id, 8)) ||
      omc_verify(issuer, "omc1 ticket", raw.p, raw.n - 69, s.p)) return "untrusted_issuer";
  omc_sha256(raw.p, raw.n, hash);
  if (memcmp(hash, r->ticket_hash, 32) || ticket.not_after < c->start ||
      strcmp(r->profile, ticket.profile) || strcmp(r->mode, ticket.mode) ||
      memcmp(ticket.fingerprint, r->signers[0].fingerprint, 32)) return "ticket_mismatch";
  return NULL;
}

static const char* read_result(omc_receipt_v4* r, span b) {
  omc_result_v4* result = &r->result;
  int i, j;
  if (b.n != 53u + 10u * r->roster.n_ports || b.p[52] != r->roster.n_ports)
    return "result_coverage";
  result->struct_size = sizeof *result;
  result->final_frame = get32(b.p);
  result->final_l1 = get64(b.p + 4);
  memcpy(result->inputs_sha256, b.p + 12, 32);
  result->input_hash = get64(b.p + 44);
  result->n_ports = b.p[52];
  for (i = 0; i < result->n_ports; i++) {
    const uint8_t* p = b.p + 53 + 10*i;
    omc_port_result_v4* q = &result->ports[i];
    q->owner = r->roster.ports[i];
    if (p[0] != q->owner.port || p[1] != q->owner.peer_id || p[2] != q->owner.local_seat ||
        p[3] != q->owner.team_id) return "result_coverage";
    q->placement = p[4], q->stocks = p[5], q->damage_bits = get32(p + 6);
    if (!q->placement || q->placement > result->n_ports) return "placement";
    if (q->owner.team_id != OMC_TEAM_NONE)
      for (j = 0; j < i; j++)
        if (result->ports[j].owner.team_id == q->owner.team_id &&
            result->ports[j].placement != q->placement) return "team_placement";
  }
  return NULL;
}

const char* omc_receipt_check_v4(omc_receipt_v4* out, const void* bytes, size_t len,
                                 const uint8_t issuer[32], const omc_attempt_v4* expected) {
  span list = {(const uint8_t*)bytes, len}, a, b, s, d[OMC_MAX_PORTS], prev = {0};
  omc_receipt_v4 r = {0};
  context c = {0};
  const char* error;
  uint8_t msg[32 + 53 + 10 * OMC_MAX_PORTS];
  int i, seen = 0, row = 0;
  if (!out || out->struct_size != sizeof *out || !bytes || !issuer ||
      !take(&list, 1, 0, &a) || !take(&list, 2, 0, &b)) return "receipt";
  if ((error = read_match(&r, &c, a)) || (error = read_result(&r, b))) return error;
  if (!group_matches(&r, &c, expected)) return "group";
  for (i = 0; i < r.roster.n_ports; i++)
    if (!take(&list, 3, 73, &d[i]) || d[i].p[0] != r.roster.ports[i].port) return "delegation_order";
  if (!take(&list, 4, 0, &s)) return "ticket";
  if ((error = check_ticket(&r, &c, s, issuer, expected))) return error;
  for (i = 0; i < r.roster.n_ports; i++) {
    const omc_port_v4* o = &r.roster.ports[i];
    omc_seat seat = {0};
    memcpy(seat.player, r.players[i], 32);
    seat.not_after = get64(d[i].p + 1);
    memcpy(seat.delegation, d[i].p + 9, 64);
    if (seat.not_after < c.start || seat.not_after - c.start > OMC_DAY) return "expired_delegation";
    if (omc_seat_check(&seat, r.profile, r.signers[o->peer_id].session_key, o->local_seat, c.start))
      return "delegation";
  }
  memcpy(msg, c.hash, 32);
  memcpy(msg + 32, b.p, b.n);
  for (i = 0; i < r.roster.n_peers; i++) {
    omc_signer_v4* peer = &r.signers[i];
    if (!take(&list, 5, 65, &s)) return "missing_peer_signature";
    if (s.p[0] >= r.roster.n_peers) return "peer_signature_order";
    if (seen & (1 << s.p[0])) return "duplicate_peer";
    if (s.p[0] != i) return "peer_signature_order";
    if (omc_verify(peer->session_key, "omc1 result", msg, 32 + b.n, s.p + 1)) return "signature";
    memcpy(peer->signature, s.p + 1, 64);
    seen |= 1 << i;
  }
  if (!omc_signatures_cover(r.roster.n_peers, seen, 0)) return "missing_peer_signature";
  omc_sha256(bytes, len - list.n, r.id);
  while (list.n) {
    int order;
    if (!take(&list, 16, 0, &s) || s.n < 2) return "voucher";
    while (row < r.roster.n_ports && r.roster.ports[row].port < s.p[0]) row++;
    if (row == r.roster.n_ports || r.roster.ports[row].port != s.p[0]) return "voucher_order";
    if (prev.n && (order = compare(prev, s)) >= 0)
      return order ? "voucher_order" : "duplicate_voucher";
    prev = s;
  }
  r.struct_size = sizeof r;
  *out = r;
  return NULL;
}

int omc_receipt_read_v4(omc_receipt_v4* out, const void* bytes, size_t len, const uint8_t issuer[32]) {
  return omc_receipt_check_v4(out, bytes, len, issuer, NULL) ? -1 : 0;
}
