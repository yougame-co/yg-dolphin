/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC_LIVE_INTERNAL_H
#define OMC_LIVE_INTERNAL_H
#include "omc/live.h"
struct omc_live {
  omc_live_manifest manifest;
  omc_key key;
  unsigned me;
  char proof[8193];
  uint32_t captured;
  int started;
  omc_live_cursor sent;
  struct live_packet *head, *tail, *replay;
  size_t history_bytes;
};
int omc_live_manifest_valid(const omc_live_manifest*);
int omc_live_same_match(const omc_session*, const uint8_t match[16]);
void omc_live_hex(char*, const uint8_t*, size_t);
#endif
