/* A launcher's ticket (omc/ticket.h), and the variable readers the driver and the session share (launch.h).
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "omc/ticket.h"

#include <stdlib.h>
#include <string.h>

#include "crypto.h"
#include "launch.h"
#include "omc/hash.h"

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
  if (!omc_hex(voucher_hex, voucher, cap, voucher_len) && *voucher_len) {
    me->seats[0].voucher[0] = voucher, me->seats[0].voucher_len[0] = *voucher_len; /* the site says */
    me->seats[0].n_vouchers = 1;                                                    /* whose key it is */
  } else {
    *voucher_len = 0;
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
