/* A launcher's ticket (omc/ticket.h), and the variable readers the driver and the session share (launch.h).
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "omc/ticket.h"
#include "omc/mesh.h"
#include "fields.h"
#include <stdio.h>

#include <stdlib.h>
#include <string.h>

#include "crypto.h"
#include "launch.h"
#include "omc/hash.h"
#include "omc/session.h"

int omc_release_read(char* out, const char* configured) {
  const char* key = configured ? configured : getenv("OMC_ENGINE_RELEASE");
  size_t n = 0;
  while (key && key[n]) {
    if (n == OMC_ENGINE_RELEASE_MAX || key[n] < '!' || key[n] > '~') return 1;
    out[n] = key[n];
    n++;
  }
  out[n] = 0;
  return 0;
}

int omc_vars_read(omc_vars* v, const void* bytes, size_t len) {
  const char *p = (const char*)bytes, *stop = p + len;
  v->n = 0;
  while (p < stop) {
    const char *nl = (const char*)memchr(p, '\n', (size_t)(stop - p)), *end = nl ? nl : stop;
    const char* eq = (const char*)memchr(p, '=', (size_t)(end - p));
    size_t nn = eq ? (size_t)(eq - p) : 0, nv = eq ? (size_t)(end - eq - 1) : 0;
    if (nv && eq[nv] == '\r') nv--;
    if (eq && nn > 4 && !strncmp(p, "OMC_", 4)) {
      if (nn >= sizeof v->name[0] || nv >= sizeof v->value[0] || v->n == OMC_VARS)
        return crypto_wipe(v, sizeof *v), 1; /* a line it can't keep: refused whole, never half read */
      memcpy(v->name[v->n], p, nn), v->name[v->n][nn] = 0;
      memcpy(v->value[v->n], eq + 1, nv), v->value[v->n][nv] = 0;
      v->n++;
    }
    p = end + 1;
  }
  return 0;
}

const char* omc_vars_get(const omc_vars* v, const char* name) {
  int i;
  for (i = 0; i < v->n; i++)
    if (!strcmp(v->name[i], name)) return v->value[i][0] ? v->value[i] : NULL;
  return NULL;
}

static int nibble(int c) {
  return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

int omc_hex(const char* in, uint8_t* out, size_t cap, size_t* len) {
  size_t n = in ? strlen(in) : 0, i;
  if (n % 2 || n / 2 > cap) return 1;
  for (i = 0; i < n; i++) {
    int v = nibble(in[i]);
    if (v < 0) return 1;
    if (i % 2) out[i / 2] |= (uint8_t)v; else out[i / 2] = (uint8_t)(v << 4);
  }
  *len = n / 2;
  return 0;
}

int omc_equiv_read(const char* t, uint8_t list[OMC_EQUIV_MAX][32], uint8_t group[32]) {
  int n = 0, i;
  if (!t || !*t) return 0;
  for (;;) {
    if (n == OMC_EQUIV_MAX) return 0;
    for (i = 0; i < 64; i++) {
      int v = nibble(t[i]); /* a zero ends it here: never read past the text */
      if (v < 0) return 0;
      if (i % 2) list[n][i / 2] |= (uint8_t)v; else list[n][i / 2] = (uint8_t)(v << 4);
    }
    if (n && memcmp(list[n - 1], list[n], 32) >= 0) return 0; /* sorted, each once */
    n++, t += 64;
    if (!*t) break;
    if (*t++ != ',') return 0;
  }
  omc_sha256(list, (size_t)n * 32, group);
  return n;
}

int omc_peers_read(const char* list, char peers[4][64]) {
  int n = 0;
  while (list && *list && n < 4) {
    const char* comma = strchr(list, ',');
    size_t len = comma ? (size_t)(comma - list) : strlen(list);
    if (len && len < 64) memcpy(peers[n], list, len), peers[n][len] = 0, n++;
    list = comma ? comma + 1 : NULL;
  }
  return n;
}

int omc_identity_with_voucher(omc_identity* me, const char* identity_hex, const char* voucher_hex,
                              const char* profile, uint8_t* voucher, size_t cap, size_t* voucher_len) {
  *voucher_len = 0;
  if (omc_identity_from_hex(me, identity_hex, profile)) return memset(me, 0, sizeof *me), 1;
  /* One optional voucher per local seat. Empty entries preserve guest positions.
   * Retain the legacy single-seat convention and never transfer a voucher to another seat. */
  if (voucher_hex && *voucher_hex) {
    const char* p = voucher_hex;
    int seat = 0;
    while (p && seat < me->n_seats) {
      const char* comma = strchr(p, ',');
      size_t n = comma ? (size_t)(comma - p) : strlen(p), bytes;
      char text[OMC_TICKET_VALUE + 1];
      if (n <= OMC_TICKET_VALUE && n) {
        memcpy(text, p, n), text[n] = 0;
        if (!omc_hex(text, voucher + *voucher_len, cap - *voucher_len, &bytes)) {
          omc_seat* s = &me->seats[seat];
          s->voucher[0] = voucher + *voucher_len;
          s->voucher_len[0] = bytes;
          s->n_vouchers = 1;
          *voucher_len += bytes;
        }
      }
      seat++;
      p = comma ? comma + 1 : NULL;
    }
  }
  return 0;
}

/* ---- public ---- */

int omc_launch_ticket_read(const void* bytes, size_t len, const char* profile, omc_launch_ticket* t) {
  omc_vars* v;
  const char *machine, *s;
  int r = 1;
  if (!t) return 1;
  memset(t, 0, sizeof *t);
  if (!bytes || !(v = (omc_vars*)malloc(sizeof *v))) return 1;
  if (omc_vars_read(v, bytes, len) || omc_hex(omc_vars_get(v, "OMC_SECRET"), t->secret, sizeof t->secret,
                                             &t->secret_len) || t->secret_len < 10)
    goto out;
  machine = omc_vars_get(v, "OMC_MACHINE");
  t->host = machine && !strcmp(machine, "0");
  if ((s = omc_vars_get(v, "OMC_SEATS")) && atoi(s) >= 1 && atoi(s) <= 4) t->seats = (uint8_t)atoi(s);
  if ((s = omc_vars_get(v, "OMC_UDP_PORT")) && atoi(s) > 0 && atoi(s) < 65536) t->udp_port = (uint16_t)atoi(s);
  if ((s = omc_vars_get(v, "OMC_MODE")) && strlen(s) < sizeof t->mode) memcpy(t->mode, s, strlen(s) + 1);
  {
    size_t n = 0;
    t->has_fingerprint = !omc_hex(omc_vars_get(v, "OMC_FINGERPRINT"), t->fingerprint, 32, &n) && n == 32;
    if (!t->has_fingerprint) memset(t->fingerprint, 0, 32);
  }
  s = omc_vars_get(v, "OMC_EQUIV");
  if ((t->n_equiv = omc_equiv_read(s, t->equiv_list, t->equiv_group)) != 0) memcpy(t->equiv, s, strlen(s) + 1);
  else memset(t->equiv_list, 0, sizeof t->equiv_list);
  if ((s = omc_vars_get(v, "OMC_PLAYER_NAME"))) memcpy(t->player_name, s, strlen(s) + 1);
  if (profile)
    t->has_identity = !omc_identity_with_voucher(&t->identity, omc_vars_get(v, "OMC_IDENTITY"),
                                                 omc_vars_get(v, "OMC_VOUCHER"), profile, t->voucher,
                                                 sizeof t->voucher, &t->voucher_len);
  t->n_peers = omc_peers_read(omc_vars_get(v, "OMC_PEERS"), t->peers);
  if ((s = omc_vars_get(v, "OMC_RELAY"))) memcpy(t->relay, s, strlen(s) + 1);
  if (omc_hex(omc_vars_get(v, "OMC_TICKET_ID"), t->ticket_id, sizeof t->ticket_id, &t->ticket_id_len))
    t->ticket_id_len = 0, memset(t->ticket_id, 0, sizeof t->ticket_id);
  if (omc_hex(omc_vars_get(v, "OMC_RELAY_KEY"), t->relay_key, sizeof t->relay_key, &t->relay_key_len))
    t->relay_key_len = 0, crypto_wipe(t->relay_key, sizeof t->relay_key);
  r = 0;
out:
  crypto_wipe(v, sizeof *v), free(v);
  if (r) omc_launch_ticket_clear(t);
  return r;
}

void omc_launch_ticket_clear(omc_launch_ticket* t) {
  if (t) crypto_wipe(t, sizeof *t);
}

void omc_mesh_launch_clear_v4(omc_mesh_launch_v4* t) {
  if (t) crypto_wipe(t, sizeof *t);
}

static int route_address(char out[22], const uint8_t* b) {
  if (!get32(b) || !get16(b + 4)) return 1;
  snprintf(out, 22, "%u.%u.%u.%u:%u", b[0], b[1], b[2], b[3], get16(b + 4));
  return 0;
}

/* Private routing manifest, independent of the signed ticket. The issuer
 * provides only this machine's incident edges, in peer order. */
static int mesh_routes(omc_mesh_launch_v4* t, const uint8_t* b, size_t n) {
  omc_config_v4* c = &t->config;
  int i, j;
  if (n < 72 || memcmp(b, "OML1", 4) || b[5] < 2 || b[5] > OMC_MAX_PEERS || b[4] >= b[5]) return 1;
  c->local_peer = b[4], c->roster.n_peers = b[5], t->port = get16(b + 6);
  memcpy(c->issuer, b + 8, 32), memcpy(c->commit_digest, b + 40, 32);
  b += 72, n -= 72;
  c->pairs = t->pairs;
  for (i = 0; i < c->roster.n_peers; i++) {
    omc_route_v4* r = &t->routes[i];
    omc_pair_v4* pair;
    if (i == c->local_peer) continue;
    if (n < 35 || b[0] != i || b[33] > 4 || n < 35u + 6u * b[33]) return 1;
    for (j = 0; j < (int)c->n_pairs; j++)
      if (!memcmp(t->pairs[j].pair_secret, b + 1, 32)) return 1;
    pair = &t->pairs[c->n_pairs++];
    pair->peer_id = b[0];
    memcpy(pair->pair_secret, b + 1, 32);
    r->n_direct = b[33];
    b += 34, n -= 34;
    for (j = 0; j < r->n_direct; ++j, b += 6, n -= 6)
      if (route_address(r->direct[j], b)) return 1;
    r->relay_kind = *b++, n--;
    if (!r->relay_kind && !r->n_direct) return 1;
    if (r->relay_kind) {
      if (r->relay_kind > OMC_RELAY_TURN || n < 6 || route_address(r->relay, b)) return 1;
      b += 6, n -= 6;
      if (r->relay_kind == OMC_RELAY_SEAT) {
        if (n < 32) return 1;
        memcpy(r->seat_key, b, 32);
        b += 32, n -= 32;
      }
    }
  }
  return n != 0;
}

static int mesh_lineup(omc_mesh_launch_v4* t, const char* profile) {
  omc_config_v4* c = &t->config;
  omc_roster_v4* r = &c->roster;
  const uint8_t *p = t->ticket, *v;
  size_t n = c->ticket_len;
  uint32_t len;
  int key, i, got = 0;
  uint8_t seats[OMC_MAX_PEERS] = {0}, masks[OMC_MAX_PEERS] = {0};
  omc_ticket ticket;
  if (n < 69 || omc_ticket_read(&ticket, p, n) || strcmp(ticket.profile, profile) ||
      omc_verify(c->issuer, "omc1 ticket", p, n - 69, p + n - 64)) return 1;
  while ((key = next_field(&p, &n, &v, &len))) {
    if (key <= 6) continue;
    if (key == 7) {
      if (len < 2 || v[0] != r->n_peers || v[1] != ticket.n_seats ||
          len != 2u + v[0] + 4u * v[1]) return 1;
      r->n_ports = v[1];
      memcpy(r->port_mask, v + 2, r->n_peers);
      for (i = 0, v += 2 + r->n_peers; i < r->n_ports; i++, v += 4) {
        omc_port_v4* row = &r->ports[i];
        if (v[0] >= OMC_MAX_PORTS || (i && v[0] <= r->ports[i - 1].port) || v[1] >= r->n_peers ||
            v[2] != seats[v[1]]++ || v[1] != ticket.seats[i].machine ||
            v[2] != ticket.seats[i].seat || v[3] != ticket.seats[i].team) return 1;
        row->port = v[0], row->peer_id = v[1], row->local_seat = v[2], row->team_id = v[3];
        masks[v[1]] |= (uint8_t)(1u << v[0]);
        if (v[1] == c->local_peer && memcmp(ticket.seats[i].player, t->identity.seats[v[2]].player, 32)) return 1;
      }
      for (i = 0; i < r->n_peers; i++) if (!masks[i] || masks[i] != r->port_mask[i]) return 1;
      if (seats[c->local_peer] != t->identity.n_seats) return 1;
      got |= 1;
    } else if (key == 8) {
      if (len != 4 || v[0] || v[1] > 1 || v[2] > 1 || v[3] > 1 || (v[1] && v[2])) return 1;
      r->policy.queue = v[1], r->policy.friends = v[2], r->policy.share_replay = v[3];
      got |= 2;
    } else if (key == 9) {
      if (len != 32 || memcmp(v, c->commit_digest, 32)) return 1;
      got |= 4;
    } else if (key == 15 && len == 64 && !n) got |= 8;
    else return 1;
  }
  if (got != 15) return 1;
  strcpy(t->profile, ticket.profile), strcpy(t->mode, ticket.mode);
  c->profile = t->profile, c->mode = t->mode;
  return 0;
}

int omc_mesh_launch_read_v4(const char* mesh, const char* ticket, const char* identity,
                            const char* profile, omc_mesh_launch_v4* t) {
  uint8_t b[72 + (OMC_MAX_PEERS - 1) * (35 + 4 * 6 + 6 + 32)];
  size_t len;
  int bad;
  if (!t) return 1;
  memset(t, 0, sizeof *t);
  t->config.struct_size = sizeof t->config;
  t->config.roster.struct_size = sizeof t->config.roster;
  t->config.ticket = t->ticket, t->config.me = &t->identity;
  bad = !profile || omc_hex(mesh, b, sizeof b, &len) || mesh_routes(t, b, len) ||
        omc_hex(ticket, t->ticket, sizeof t->ticket, &t->config.ticket_len) ||
        omc_identity_from_hex(&t->identity, identity, profile) || mesh_lineup(t, profile);
  crypto_wipe(b, sizeof b);
  if (bad) omc_mesh_launch_clear_v4(t);
  return bad;
}
