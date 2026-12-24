/* Optional transports for omc_callbacks_v4. SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC_MESH_H
#define OMC_MESH_H
#include "omc/omc1.h"
#include "omc/room_relay.h"
#ifdef __cplusplus
extern "C" {
#endif

/* Index by committed peer ID. IPv4:port. An OMCP seat can serve several links.
 * A remote TURN allocation without a local bridge is a fixed, unseated relay. */
enum { OMC_RELAY_NONE, OMC_RELAY_SEAT, OMC_RELAY_TURN };
typedef struct {
  uint8_t n_direct, relay_kind;
  char direct[4][22], relay[22];
  uint8_t seat_key[32];
} omc_route_v4;

/* omc-client private handoff, from a trusted launcher only. Reads OMC_MESH,
 * OMC_TICKET, OMC_IDENTITY and the game's profile. On success config points
 * into this object. Fill gameplay fields and unix_time before construction.
 * Never substitute a peer's claimed issuer or commitment. */
typedef struct {
  omc_config_v4 config;
  uint16_t port;
  omc_route_v4 routes[OMC_MAX_PEERS];
  omc_pair_v4 pairs[OMC_MAX_PEERS - 1];
  omc_identity identity;
  uint8_t ticket[16384];
  char profile[64], mode[64];
} omc_mesh_launch_v4;
int omc_mesh_launch_read_v4(const char* mesh_hex, const char* ticket_hex, const char* identity_hex,
                            const char* profile, omc_mesh_launch_v4*);
void omc_mesh_launch_clear_v4(omc_mesh_launch_v4*);

/* Supply the same config to the session/driver. The adapter copies its inputs,
 * opens one UDP port and fills ctx/send/read/done in a sized callbacks table.
 * It sends nothing until first I/O. On success the session owns done. */
int omc_udp_mesh_v4(const omc_config_v4*, uint16_t port, const omc_route_v4 routes[OMC_MAX_PEERS],
                    int migrate, omc_callbacks_v4*);

/* Room thread. Bind the trusted connection IDs in peer order before processing
 * capabilities. Pass every room frame to frame, then pump on wake or each tick.
 * Resolve each pair with its two LINK answers (direct link required for two
 * yeses). Start takes ownership of the selected direct links only on success.
 * Free the room after the match, independently of the callbacks' done. */
typedef struct omc_room_mesh_v4 omc_room_mesh_v4;
typedef struct {
  int mine, theirs;
  const char* link_close;
  omc_link direct;
} omc_link_choice_v4;
omc_room_mesh_v4* omc_room_mesh_new_v4(const omc_room_host*, uint8_t local, uint8_t n,
                                        const char* const ids[]);
int omc_room_mesh_frame_v4(omc_room_mesh_v4*, const char* frame, size_t len);
void omc_room_mesh_socket_v4(omc_room_mesh_v4*, int up);
int omc_room_mesh_can_relay_v4(const omc_room_mesh_v4*, uint8_t peer);
int omc_room_mesh_start_v4(omc_room_mesh_v4*, const omc_link_choice_v4 choices[], omc_callbacks_v4*);
void omc_room_mesh_pump_v4(omc_room_mesh_v4*);
void omc_room_mesh_free_v4(omc_room_mesh_v4*);

#ifdef __cplusplus
}
#endif
#endif
