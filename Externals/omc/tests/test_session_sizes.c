/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "omc/session.h"

static void discard(void* ctx, const void* data, size_t len) {
  (void)ctx, (void)data, (void)len;
}

int main(void) {
  omc_config c = {sizeof c};
  omc_stats st = {sizeof st}, before;
  omc_session* s;
  size_t i;
  const uint32_t bad_config[] = {0, sizeof(uint32_t), 160, offsetof(omc_config, pacing),
                                 offsetof(omc_config, input_schema), sizeof c + 1};
  const uint32_t bad_stats[] = {0, sizeof(uint32_t), 76, offsetof(omc_stats, pacing_corrections), sizeof st + 1};
  if (sizeof(omc_config) != omc_sizeof_config() || sizeof(omc_stats) != omc_sizeof_stats()) {
    fprintf(stderr, "header/library size mismatch: omc_config %zu/%zu, omc_stats %zu/%zu\n",
            sizeof(omc_config), omc_sizeof_config(), sizeof(omc_stats), omc_sizeof_stats());
    return 1;
  }
  printf("omc_config v2 %zu, v3 %zu, engine_release at %zu, omc_stats %zu\n",
         omc_sizeof_config_v2(), omc_sizeof_config_v3(), offsetof(omc_config, engine_release), sizeof st);
  if (offsetof(omc_config, struct_size) || offsetof(omc_stats, struct_size) ||
      offsetof(omc_stats, pacing_corrections) != 104 ||
      (sizeof(void*) == 8 && (sizeof c != 200 || sizeof st != 136 ||
                              offsetof(omc_config, input_schema) != 192 ||
                              offsetof(omc_config, engine_release) != 152 ||
                              offsetof(omc_config, resim_budget_us) != 160 ||
                              offsetof(omc_config, pacing) != 184 || offsetof(omc_stats, pacing_held_us) != 112)))
    return 1;

  c.secret = "0123456789", c.secret_len = 10, c.profile = "toy@0", c.build = "sizes";
  c.input_bytes = 1, c.hash_every = 30, c.frame_us = 16683, c.send = discard, c.engine_release = "";
  /* Simulate a v2 binding with its original size query and exactly that many bytes. */
#undef omc_sizeof_config
  {
    size_t old_size = omc_sizeof_config();
    omc_config* old;
    if (old_size != omc_sizeof_config_v2() || old_size != offsetof(omc_config, input_schema) ||
        omc_session_new_v2(&c)) return 1;
    old = (omc_config*)malloc(old_size);
    if (!old) return 1;
    c.struct_size = (uint32_t)old_size;
    memcpy(old, &c, old_size);
    s = omc_session_new_v2(old);
    free(old);
    if (!s || omc_get_stats(s, &st) || st.struct_size != sizeof st) return 1;
    omc_session_free(s);
    c.struct_size = sizeof c;
  }
  s = omc_session_new(&c);
  if (!s || omc_get_stats(s, &st) || st.struct_size != sizeof st || omc_get_stats(s, &st)) return 1;
  for (i = 0; i < sizeof bad_config / sizeof *bad_config; i++) {
    c.struct_size = bad_config[i];
    if (omc_session_new(&c)) return 1;
  }
  for (i = 0; i < sizeof bad_stats / sizeof *bad_stats; i++) {
    memset(&st, 0xa5, sizeof st);
    st.struct_size = bad_stats[i];
    before = st;
    if (omc_get_stats(s, &st) != -1 || memcmp(&st, &before, sizeof st)) return 1;
  }
  omc_session_free(s);
  return 0;
}
