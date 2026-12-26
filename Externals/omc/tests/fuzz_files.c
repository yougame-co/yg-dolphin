/* SPDX-License-Identifier: MIT OR Apache-2.0
 * Everything else that reads a stranger's bytes: records, setup records, join codes, packed inputs.
 * clang -g -fsanitize=fuzzer,address,undefined -Iinclude -Isrc tests/fuzz_files.c src/[a-z]*.c */
#include <stdlib.h>
#include <string.h>

#include "bytes.h"
#include "omc/brawl_pplus0.h"
#include "omc/identity.h"
#include "omc/udp.h"

static volatile uint32_t sink;

static void record(const uint8_t* in, size_t size) {
  omc_record* r = omc_record_load(in, size);
  uint8_t ports[OMC_MAX_PORTS];
  uint32_t first = 0, n = 0, f;
  omc_result result;
  omc_compare c;
  uint16_t bytes;
  uint64_t l1;
  size_t len;
  int np, k;
  if (!r) return;
  if (!omc_record_inputs(r, &first, &n, ports, &np, &bytes))
    for (f = 0; f < n && f < 5000; f++) {
      const uint8_t* row = omc_record_input(r, first + f);
      for (k = 0; k < np * bytes; k++) sink += row[k];
    }
  omc_record_setup(r, &len), omc_record_result(r, &result), omc_record_start_l1(r, &l1);
  omc_record_compare(r, r, &c), omc_record_input_hash(r, first + 10);
  omc_record_free(r);
}

int LLVMFuzzerTestOneInput(const uint8_t* in, size_t size) {
  int what;
  if (!size) return 0;
  what = *in++ % 5, size--;
  if (what == 0) {
    record(in, size);
  } else if (what == 1) {
    uint8_t secret[OMC_SECRET];
    char* code = (char*)calloc(size + 1, 1);
    memcpy(code, in, size);
    omc_code_secret(code, secret);
    free(code);
  } else if (what == 2) {
    omc_bpp0_check(OMC_BPP0_1V1, in, size, NULL, 0, 3);
    omc_bpp0_check(OMC_BPP0_1V1, in, size, in, size, 3);
    omc_bpp0_check(OMC_BPP0_FRIENDS, in, size, NULL, 0, 3);
    omc_bpp0_check(OMC_BPP0_FRIENDS, in, size, in, size, 3);
  } else if (what == 4) {
    omc_identity me;
    omc_voucher o;
    omc_ticket t;
    omc_receipt r;
    const uint8_t* v;
    size_t len;
    int port, i, k;
    if (!omc_identity_read(&me, in, size))
      for (i = 0; i < me.n_seats; i++)
        for (k = 0; k < me.seats[i].n_vouchers; k++)
          omc_voucher_read(&o, me.seats[i].voucher[k], me.seats[i].voucher_len[k]);
    omc_voucher_read(&o, in, size), omc_ticket_read(&t, in, size), omc_receipt_read(&r, in, size);
    for (i = 0; (v = (const uint8_t*)omc_receipt_voucher(in, size, i, &port, &len)); i++)
      while (len--) sink += v[len];
  } else if (what == 3 && size > 2) {
    size_t width = 1 + in[0] % 70, n = in[1];
    uint8_t* rows = (uint8_t*)malloc(width * n + 1);
    omc_unpack(in + 2, size - 2, rows, width, width, n);
    free(rows);
  }
  return 0;
}
