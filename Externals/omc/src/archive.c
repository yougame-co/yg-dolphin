/* Shared input-only OMR0. SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "omc/archive.h"
#include "omc/hash.h"
#include "fields.h"

#include <stdio.h>

#define PURPOSE "omc replay1"
#define MAX_FILE (8u << 20)
#define MAX_INPUT (16u << 20)

typedef struct {
  omc_receipt receipt;
  uint8_t sessions[2][32], digest[32];
  char manifest[1024];
} replay;

static void hex(char* dst, const uint8_t* src, size_t n) {
  static const char digits[] = "0123456789abcdef";
  while (n--) {
    *dst++ = digits[*src >> 4];
    *dst++ = digits[*src++ & 15];
  }
  *dst = 0;
}

/* Both layouts. handoff is read only from the current one. */
static int sized(const omc_archive* a) {
  return a && (a->size == sizeof *a || a->size == OMC_ARCHIVE_SIZE_V1);
}

static int allowed(const omc_archive* a, const void* bytes, size_t n, replay* r) {
  const uint8_t *p = (const uint8_t*)bytes, *part, *value;
  uint32_t len;
  int k, seen = 0;
  size_t left;
  static const uint8_t zero[32] = {0};
  if (!sized(a) || !a->safe_setup || a->public_audience != 1 ||
      a->share_replay[0] != 1 || a->share_replay[1] != 1 || a->minor < 1 || a->minor > 4 ||
      !memcmp(a->declarations[0], zero, 32) || !memcmp(a->declarations[1], zero, 32) ||
      !bytes || n > 32768 || omc_receipt_read(&r->receipt, bytes, n) || r->receipt.kind != OMC_COMPLETE ||
      strncmp(a->profile, r->receipt.profile, sizeof a->profile) ||
      strncmp(a->mode, r->receipt.mode, sizeof a->mode))
    return 0;
  if (next_field(&p, &n, &part, &len) != 1) return 0;
  left = len;
  while ((k = next_field(&part, &left, &value, &len)))
    if ((k == 5 || k == 6) && len == 32) {
      memcpy(r->sessions[k - 5], value, 32);
      seen++;
    }
  return seen == 2;
}

/* Restrict public labels to identifiers. No display names, URLs, paths or free text. */
static int label(const char* s, int profile) {
  const char* chars = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_+.-";
  size_t n = strspn(s, chars);
  if (profile && n && s[n] == '@' && s[n + 1]) n += 1 + strspn(s + n + 1, "0123456789");
  return n > 0 && n <= 64 && !s[n];
}

static int manifest(replay* r, const omc_archive* a, const char* release, const uint8_t* file, size_t bytes) {
  char match[33], receipt[65], hash[65], host[65], guest[65];
  uint8_t digest[32];
  int n;
  if (bytes > MAX_FILE || (*release && !label(release, 0))) return 1;
  omc_sha256(file, bytes, digest);
  hex(match, r->receipt.match, 16), hex(receipt, r->receipt.id, 32), hex(hash, digest, 32);
  hex(host, a->declarations[0], 32), hex(guest, a->declarations[1], 32);
  n = snprintf(r->manifest, sizeof r->manifest,
               "{\"agreement\":0,\"audience\":\"public\",\"bytes\":%u,\"declarations\":[\"%s\",\"%s\"],"
               "\"engineRelease\":\"%s\",\"match\":\"%s\",\"minor\":%u,\"receipt\":\"%s\","
               "\"setupSafe\":true,\"sha256\":\"%s\",\"shareReplay\":[true,true],\"v\":1}",
               (unsigned)bytes, host, guest, release, match, (unsigned)a->minor, receipt, hash);
  if (n < 0 || (size_t)n >= sizeof r->manifest) return 1;
  omc_sha256(r->manifest, (size_t)n, r->digest);
  return 0;
}

static int project(const omc_archive* a, replay* r, const omc_record* src, uint8_t** file, size_t* bytes) {
  const omc_receipt* rec = &r->receipt;
  const char* release = omc_record_get(src, "engine_release");
  uint8_t digest[32], ports[OMC_MAX_PORTS];
  char fp[65];
  uint32_t first, count, i, last = rec->result.final_frame, prev = 0;
  uint64_t start;
  uint16_t width;
  int np, bad = 1;
  size_t len;
  const uint8_t* setup = omc_record_setup(src, &len);
  omc_record* dst;
  omc_result result;
  omc_sha256_ctx hash;
  if (!setup || !len || len > 524288 || !label(rec->profile, 1) || !label(rec->mode, 0) ||
      omc_record_start_l1(src, &start) || omc_record_inputs(src, &first, &count, ports, &np, &width) ||
      np != rec->n_ports || !width || width > 1024 || !count || count > MAX_INPUT / width / np ||
      first > last || last - first != count - 1 || omc_record_result(src, &result) ||
      result.final_frame != last || result.final_l1 != rec->result.final_l1 ||
      result.n_ports != rec->result.n_ports)
    return 1;
  for (i = 0; i < (unsigned)np; ++i)
    if (ports[i] != rec->ports[i].port) return 1;
  for (i = 0; i < result.n_ports; ++i) {
    const omc_port_result *x = &result.ports[i], *y = &rec->result.ports[i];
    if (x->port != y->port || x->placement != y->placement || x->stocks != y->stocks ||
        x->damage_bits != y->damage_bits) return 1;
  }
  omc_sha256(setup, len, digest);
  if (memcmp(digest, rec->setup, 32) || a->safe_setup(a->ctx, setup, len) != 1) return 1;
  if (!(dst = omc_record_new())) return 1;
  hex(fp, rec->fingerprint, 32);
  if (omc_record_set(dst, "contract", "omc-0") || omc_record_set(dst, "profile", rec->profile) ||
      omc_record_set(dst, "mode", rec->mode) || omc_record_set(dst, "fingerprint", fp) ||
      omc_record_set(dst, "build", "shared") ||
      (release && omc_record_set(dst, "engine_release", release)) ||
      omc_record_set_setup(dst, setup, len) || omc_record_input_format(dst, first, ports, np, width))
    goto done;
  omc_record_set_start_l1(dst, start);
  omc_sha256_init(&hash);
  for (i = 0; i < count; ++i) {
    const uint8_t* row = omc_record_input(src, first + i);
    if (!row || omc_record_add_input(dst, first + i, row)) goto done;
    omc_sha256_update(&hash, row, (size_t)width * np);
  }
  omc_sha256_final(&hash, digest);
  if (memcmp(digest, rec->inputs, 32)) goto done;
  for (i = 0; i < omc_record_hash_count(src); ++i) {
    uint32_t frame;
    uint64_t state;
    if (omc_record_hash_at(src, i, &frame, &state) || frame < first || frame > last ||
        (i && frame <= prev) || (frame == last && state != result.final_l1) ||
        omc_record_add_hash(dst, frame, state)) goto done;
    prev = frame;
  }
  result.input_hash = omc_record_input_hash(dst, last);
  if (omc_record_set_result(dst, &result) || omc_record_save(dst, file, bytes)) goto done;
  bad = manifest(r, a, release ? release : "", *file, *bytes);
done:
  omc_record_free(dst);
  return bad;
}

/* The length-prefixed {manifest,signatures} header with this peer's signature and, when
 * other is set, the other's. The caller frees it. */
static uint8_t* envelope(const replay* r, int mine, const uint8_t* sig, const uint8_t* other,
                         size_t extra, size_t* len) {
  char signatures[2][131] = {"null", "null"};
  uint8_t* packet = (uint8_t*)malloc(4100 + extra);
  int n;
  if (!packet) return NULL;
  signatures[mine][0] = '"';
  hex(signatures[mine] + 1, sig, 64);
  strcpy(signatures[mine] + 129, "\"");
  if (other) {
    signatures[!mine][0] = '"';
    hex(signatures[!mine] + 1, other, 64);
    strcpy(signatures[!mine] + 129, "\"");
  }
  n = snprintf((char*)packet + 4, 4096, "{\"manifest\":%s,\"signatures\":[%s,%s]}",
               r->manifest, signatures[0], signatures[1]);
  if (n <= 0 || n >= 4096) {
    free(packet);
    return NULL;
  }
  put32(packet, (uint32_t)n);
  *len = 4 + (size_t)n;
  return packet;
}

static int post(const omc_archive* a, const replay* r, int mine, const uint8_t* sig,
                uint8_t* other, const uint8_t* file, size_t bytes) {
  size_t n;
  uint8_t* packet = envelope(r, mine, sig, file ? other : NULL, bytes, &n);
  int status = 0;
  if (!packet) return 0;
  if (file) memcpy(packet + n, file, bytes);
  status = a->post(a->ctx, file ? "" : "/votes", packet, n + (file ? bytes : 0), other);
  free(packet);
  return status;
}

int omc_archive_publish(const omc_archive* a, const omc_record* src, const void* receipt, size_t len,
                        const omc_key* session) {
  replay r;
  uint8_t *file = NULL, *vote, sig[64], peer[64] = {0};
  size_t bytes = 0, n;
  int me, status, out = OMC_ARCHIVE_FAILED;
  int (*handoff)(void*, const uint8_t*, size_t, const uint8_t*, size_t) =
      a && a->size == sizeof *a ? a->handoff : NULL;
  if (!src || !session || !allowed(a, receipt, len, &r) || (!a->post && !handoff))
    return OMC_ARCHIVE_SKIPPED;
  me = memcmp(session->id, r.sessions[0], 32) != 0;
  if (memcmp(session->id, r.sessions[me], 32) || project(a, &r, src, &file, &bytes)) goto done;
  if (omc_sign(session, PURPOSE, r.digest, 32, sig)) goto done;
  if (handoff) {
    if ((vote = envelope(&r, me, sig, NULL, 0, &n))) {
      if (handoff(a->ctx, vote, n, file, bytes) == 1) out = OMC_ARCHIVE_PENDING;
      free(vote);
    }
    goto done;
  }
  status = post(a, &r, me, sig, peer, NULL, 0);
  if (status == 202 || status == 404) out = OMC_ARCHIVE_PENDING;
  if (status != 200 || omc_verify(r.sessions[!me], PURPOSE, r.digest, 32, peer)) goto done;
  status = post(a, &r, me, sig, peer, file, bytes);
  if (status == 200 || status == 201) out = OMC_ARCHIVED;
done:
  omc_free(file);
  return out;
}

/* Bound expansion before the general-purpose local OMR reader sees an Internet file.
 * In particular never allocate a proof table, or process unbounded duplicate HEAD keys. */
static int preflight(const uint8_t* p, size_t left) {
  static const char tags[][5] = {"HEAD", "SETP", "STRT", "INPT", "HASH", "RSLT", "ENDS"};
  size_t i;
  if (left < 4 || memcmp(p, "OMR0", 4)) return 1;
  p += 4, left -= 4;
  for (i = 0; i < sizeof tags / sizeof *tags; ++i) {
    uint32_t n;
    if (left < 8) return 1;
    if (i == 4 && memcmp(p, "HASH", 4)) continue;
    if (memcmp(p, tags[i], 4)) return 1;
    n = get32(p + 4), p += 8, left -= 8;
    if (n > left || (i == 0 && n > 512) || (i == 1 && n > 524288) ||
        (i == 3 && (n < 11 || (uint64_t)get32(p + 4) * get16(p + 8) * p[10] > MAX_INPUT)))
      return 1;
    left -= n, p += n;
  }
  return left != 0;
}

int omc_archive_verify(const omc_archive* a, const void* receipt, size_t len, const uint8_t* file,
                       size_t bytes, const uint8_t signatures[2][64]) {
  replay r;
  omc_record* src;
  uint8_t* canonical = NULL;
  size_t n = 0;
  int bad;
  if (!file || !signatures || bytes > MAX_FILE || !allowed(a, receipt, len, &r) ||
      preflight(file, bytes) || !(src = omc_record_load(file, bytes))) return 1;
  bad = project(a, &r, src, &canonical, &n) || n != bytes || memcmp(file, canonical, n) ||
        omc_verify(r.sessions[0], PURPOSE, r.digest, 32, signatures[0]) ||
        omc_verify(r.sessions[1], PURPOSE, r.digest, 32, signatures[1]);
  omc_free(canonical);
  omc_record_free(src);
  return bad;
}
