/* Local match evidence. Private to the session, its transports and the driver.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC_EVIDENCE_H
#define OMC_EVIDENCE_H
#include <stdio.h>
#include "omc/session.h"
#include "omc/archive.h"
#ifdef __cplusplus
extern "C" {
#endif

typedef struct omc_writer omc_writer;
typedef struct {
  char root[512], ticket[129], compat[129];
  char address[22];
  const char* path;
  int host, export_replays;
  void (*upload)(void*, const uint8_t*, size_t);
  void* ctx;
  omc_archive archive;
  int queue_declaration; /* built-in Find archive only, before the first HELLO */
  const char* hello; /* local verdict, never peer text */
  const omc_key* publisher; /* borrowed only until the snapshot */
  /* Reset for each match on a connection. */
  omc_writer* writer;
  char id[33];
  int begun, done;
  unsigned paths, samples, migrations, migration_rejections;
  int agreement, mismatch, peer_end;
  int test_end; /* confirmed OMC0 cutoff: keep signed evidence local */
  uint32_t compared, first_bad;
  const char *reason, *peer_reason;
  omc_receipt_kind kind;
} omc_evidence;

typedef struct {
  char dir[768];
  int failed, saved_record, saved_receipt, saved_log;
  unsigned dropped;
} omc_saved;

omc_record* omc_record_snapshot(const omc_record*);
void omc_evidence_line(omc_evidence*, const char* line);
/* A completed writer can outlive its session. Only teardown and tests wait. */
void omc_evidence_retire(omc_evidence*, omc_writer**);
int omc_evidence_collect(omc_writer**, omc_saved*, int wait);
int omc_real_directory(const char* path);
void omc_evidence_trim(const char* folder, uint64_t cap);
int omc_data_root(char out[512], const char* configured);
/* Test builds can inject write/publication errors before starting a session. */
enum { OMC_IO_NORMAL, OMC_IO_FULL, OMC_IO_NO_LINK, OMC_IO_PAUSE };
void omc_test_evidence_io(int fault);
int omc_save_exclusive(const char* path, const void* bytes, size_t len);
/* Private, atomically replaced recovery record, separate from match evidence. */
int omc_save_replace(const char* path, const void* bytes, size_t len);
int omc_random_id(char out[33]);
omc_evidence* omc_session_evidence(const omc_session*);
void omc_evidence_configure(omc_evidence*, const char* root, const char* ticket, const char* compat);
void omc_evidence_begin(omc_evidence*, const char* build, const char* release, const uint8_t* fp);
void omc_evidence_peer(omc_evidence*, const char* path, const char* address);
void omc_evidence_ready(omc_evidence*, const uint8_t* match, const char* fingerprint, const char* group);
void omc_evidence_sample(omc_evidence*, const omc_session*);
void omc_evidence_save(omc_evidence*, omc_session*, const omc_stats*);
void omc_session_save(omc_session*);
/* Only locally formatted retry delays and outcomes, never online status text. */
void omc_session_search_log(omc_session*, const char* lines);
int omc_save_search_log(const char* root, const char* lines);
#ifdef __cplusplus
}
#endif
#endif
