/* OMC1, C ABI v4. D0 declarations only. See docs/OMC1.md.
 * Include this header explicitly. Nothing changes the v2/v3 names or layouts.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC_OMC1_H
#define OMC_OMC1_H

#include "omc/driver.h" /* omc_drv_plan, omc_stats, omc_identity, omc_record */

#ifdef __cplusplus
extern "C" {
#endif

/* A build can support both. The legacy entry points always send OMC0.
 * The v4 constructor offers OMC1, highest common minor wins in HELLO. */
#define OMC_WIRE_MAJOR_V4 1
#define OMC_WIRE_MINOR_V4 0
#define OMC_MAX_PEERS 4 /* build capacity only */
#define OMC_NO_PEER 255 /* local or group event */
#define OMC_TEAM_NONE 255
#define OMC_DROP_VOID_ALL 0
#define OMC_QUEUE_UNRANKED 0
#define OMC_QUEUE_RANKED 1

typedef struct {
  uint8_t port, peer_id, local_seat, team_id;
} omc_port_v4;

typedef struct {
  uint8_t drop_policy, queue, friends, share_replay;
} omc_policy_v4;

typedef struct {
  uint32_t struct_size;
  uint8_t n_peers, n_ports;
  uint8_t port_mask[OMC_MAX_PEERS]; /* indexed by peer_id, host = 0 */
  omc_port_v4 ports[OMC_MAX_PORTS]; /* actual declared lineup, ascending */
  omc_policy_v4 policy;
} omc_roster_v4;

typedef struct {
  omc_port_v4 owner;
  uint8_t placement, stocks;
  uint32_t damage_bits;
} omc_port_result_v4;

typedef struct {
  uint32_t struct_size, final_frame;
  uint64_t final_l1, input_hash;
  uint8_t inputs_sha256[32], n_ports;
  omc_port_result_v4 ports[OMC_MAX_PORTS];
} omc_result_v4;

typedef struct {
  uint8_t peer_id, session_key[32], nonce[16], fingerprint[32], signature[64];
} omc_signer_v4;

/* Complete only. Peer and port arrays follow roster order. */
typedef struct {
  uint32_t struct_size;
  uint8_t id[32], match_id[16], roster_hash[32], setup_hash[32], ticket_hash[32];
  char profile[64], mode[64]; /* gameplay mode. Ranked/unranked = roster.policy.queue */
  omc_roster_v4 roster;
  omc_result_v4 result;
  omc_signer_v4 signers[OMC_MAX_PEERS];
  uint8_t players[OMC_MAX_PORTS][32];
} omc_receipt_v4;

/* Additional event codes. The existing omc_event_type values retain their numbers. */
enum {
  OMC_PEER_INPUT_V4 = 64, /* frame = first newly contiguous frame, next_input exclusive */
  OMC_PEER_ACK_V4,        /* acked_input and acked_control exclusive */
  OMC_PEER_LINK_V4,       /* peer's path or link state changed */
  OMC_PEER_READY_V4,      /* checked READY from peer_id */
  OMC_GO_V4,              /* unanimous GO, followed by OMC_START */
  OMC_VOID_ALL_V4         /* terminal. peer_id if known, text = common reason */
};

enum {
  OMC_ADMIT_OK = 0, OMC_ADMIT_VERSION, OMC_ADMIT_TICKET, OMC_ADMIT_ROSTER,
  OMC_ADMIT_POLICY, OMC_ADMIT_PROFILE, OMC_ADMIT_MODE, OMC_ADMIT_FINGERPRINT,
  OMC_ADMIT_RELEASE, OMC_ADMIT_INPUT, OMC_ADMIT_PICKS, OMC_ADMIT_SETUP
};
enum { OMC_LINK_PENDING = 0, OMC_LINK_UP, OMC_LINK_SLOW, OMC_LINK_DOWN };

typedef struct {
  uint32_t struct_size, type; /* omc_event_type or one of the additional codes */
  uint8_t peer_id; /* source or OMC_NO_PEER */
  uint8_t path, link_state, admission_error;
  uint8_t roster_hash[32], setup_hash[32]; /* D and S when known */
  uint32_t frame, next_input, acked_input, acked_control, confirmed;
  int rolling_back;
  uint64_t mine, theirs; /* OMC_DESYNC at frame against peer_id */
  const uint8_t* data; /* ADVANCE pads, SELECT/PROPOSAL picks, SETUP/BARRIER record */
  size_t len;
  const char* text; /* mode or terminal reason */
  const omc_result_v4* result; /* OMC_RESULT only */
} omc_event_v4;

typedef struct {
  uint32_t struct_size;
  uint8_t peer_id, port_mask, connected, proposed, accepted, ready, signed_result;
  uint8_t link_state, path; /* OMC_LINK_* and OMC_PATH_* bits, zero if unknown */
  uint32_t next_input, acked_input, next_control, acked_control;
  uint32_t rtt_us, rtt_median_us, checks_equal;
  float frames_ahead; /* local minus peer */
  uint64_t last_rx_us;
  const char *name, *build;
} omc_peer_status_v4;

typedef struct {
  uint32_t struct_size;
  uint8_t local_peer, max_prediction, shared_picks;
  uint8_t major, minor, admission_error, roster_hash[32], setup_hash[32];
  const char *state, *reason;
  omc_roster_v4 roster;
  omc_stats stats; /* existing layout, group confirmed frontier and rollback totals */
  omc_peer_status_v4 peers[OMC_MAX_PEERS]; /* indexed by peer_id, including self */
} omc_status_v4;

typedef struct {
  uint8_t peer_id;
  const uint8_t* data; /* bare profile bytes */
  size_t len;
} omc_pick_v4;

typedef struct {
  uint8_t peer_id;
  uint8_t pair_secret[32]; /* just this remote, just this commit */
} omc_pair_v4;

/* Zero-initialize. Set every supplied struct_size to sizeof its type.
 * Constructors copy inputs except callback contexts. One commit per instance. */
typedef struct {
  uint32_t struct_size;
  omc_roster_v4 roster;
  uint8_t local_peer;
  const omc_pair_v4* pairs; /* n_peers - 1 distinct remotes */
  size_t n_pairs;
  const void* ticket; /* signed OMC1 commit ticket T */
  size_t ticket_len;
  uint8_t issuer[32], commit_digest[32]; /* trusted issuer key and expected claim binding */
  const omc_identity* me; /* session key, nonce and one delegation per local seat */
  uint64_t unix_time;
  const char *profile, *mode, *build, *name;
  uint8_t fingerprint[32];
  const char *equiv, *engine_release, *input_schema, *picks_schema;
  uint16_t input_bytes;
  uint8_t shared_picks, delay, max_prediction;
  uint32_t first_frame, hash_every, frame_us, meet_us, resim_budget_us, pacing;
} omc_config_v4;

/* Each buffer has an explicit length or capacity. Send must copy before returning.
 * read is nonblocking, driver only. It returns zero when empty and reports source
 * and path separately. A custom session feeds received packets itself. */
typedef struct {
  uint32_t struct_size;
  void* ctx;
  void (*send)(void* ctx, uint8_t to, const void* packet, size_t len);
  size_t (*read)(void* ctx, uint8_t* from, uint8_t* path, void* packet, size_t cap);
  void (*done)(void* ctx); /* after last I/O, once on free */
  void (*clean)(void* ctx, uint8_t port, uint8_t* pad, size_t len);
  int (*check_pick)(void* ctx, const omc_roster_v4*, const omc_pick_v4*, int final);
  int (*check_setup)(void* ctx, const omc_roster_v4*, const omc_pick_v4*, size_t n,
                     const void* record, size_t len, const void* initial, size_t initial_len);
  uint64_t (*frame_clock_us)(void* ctx);
} omc_callbacks_v4;

typedef struct omc_session_v4 omc_session_v4;
int omc_roster_hash_v4(const omc_roster_v4*, uint8_t digest[32]);
int omc_receipt_read_v4(omc_receipt_v4*, const void* bytes, size_t len, const uint8_t issuer[32]);
size_t omc_sizeof_config_v4(void);
size_t omc_sizeof_callbacks_v4(void);
size_t omc_sizeof_status_v4(void);
size_t omc_sizeof_event_v4(void);
omc_session_v4* omc_session_new_v4(const omc_config_v4*, const omc_callbacks_v4*);
void omc_session_free_v4(omc_session_v4*);
int omc_receive_v4(omc_session_v4*, uint8_t from, uint8_t path, const void* packet,
                   size_t len, uint64_t now_us);
const omc_event_v4* omc_update_v4(omc_session_v4*, uint64_t now_us, size_t* n);
int omc_get_status_v4(const omc_session_v4*, omc_status_v4*);
int omc_select_v4(omc_session_v4*, const void* picks, size_t len);
int omc_propose_v4(omc_session_v4*, const void* picks, size_t len);
int omc_setup_v4(omc_session_v4*, const void* record, size_t len);
int omc_barrier_v4(omc_session_v4*, const void* record, size_t len);
int omc_accept_v4(omc_session_v4*);
int omc_ready_v4(omc_session_v4*, uint64_t start_l1);
int omc_add_input_v4(omc_session_v4*, uint8_t port, const void* pad, size_t len);
int omc_add_hash_v4(omc_session_v4*, uint32_t frame, uint64_t l1);
int omc_finish_v4(omc_session_v4*, const omc_result_v4*);
void omc_frame_done_v4(omc_session_v4*, uint32_t frame);
int32_t omc_take_pacing_us_at_v4(omc_session_v4*, uint64_t now_us);
int omc_set_delay_v4(omc_session_v4*, uint8_t frames);
void omc_leave_v4(omc_session_v4*);
const omc_record* omc_session_record_v4(const omc_session_v4*);
const void* omc_session_receipt_v4(const omc_session_v4*, size_t* len);

/* Driver calls are serialized. setup and check_setup see all picks by peer ID.
 * run/save/restore may be omitted together to consume the returned plan instead. */
typedef struct {
  uint32_t struct_size;
  void* ctx;
  int (*picks)(void* ctx, uint8_t* out, size_t cap, size_t* len); /* 1 committed, 0 waiting */
  size_t (*setup)(void* ctx, const omc_roster_v4*, const omc_pick_v4*, size_t n,
                  uint8_t* out, size_t cap);
  int (*load)(void* ctx, const uint8_t* record, size_t len);
  int (*barrier)(void* ctx, uint8_t* out, size_t cap, size_t* len);
  int (*start)(void* ctx, const uint8_t* record, size_t len);
  uint64_t (*hash)(void* ctx);
  int (*over)(void* ctx, uint32_t frame, omc_result_v4* out);
  void (*run)(void* ctx, uint32_t frame, const uint8_t* pads, size_t len, int rolling_back);
  void (*save)(void* ctx, uint32_t frame);
  void (*restore)(void* ctx, uint32_t frame);
  void (*event)(void* ctx, const omc_event_v4*);
  void (*receipt)(void* ctx, const void* bytes, size_t len);
} omc_drv_host_v4;

typedef struct omc_drv_v4 omc_drv_v4;
size_t omc_sizeof_drv_host_v4(void);
omc_drv_v4* omc_drv_new_v4(const omc_config_v4*, const omc_callbacks_v4*, const omc_drv_host_v4*);
void omc_drv_free_v4(omc_drv_v4*);
void omc_drv_poll_v4(omc_drv_v4*, uint64_t now_us);
const omc_drv_plan* omc_drv_frame_v4(omc_drv_v4*, uint64_t now_us, const void* pads, size_t len);
void omc_drv_after_v4(omc_drv_v4*, uint32_t frame);
int omc_drv_get_status_v4(const omc_drv_v4*, omc_status_v4*);
omc_session_v4* omc_drv_session_v4(omc_drv_v4*);

#ifdef __cplusplus
}
#endif
#endif
