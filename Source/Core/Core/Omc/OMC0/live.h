/* Cup viewing for Orca's private 1v1 session. SPDX-License-Identifier: MIT OR Apache-2.0 */
#pragma once
#include "session.h"
#include "omc/live.h"

#ifdef __cplusplus
extern "C" {
#endif

omc_live* omc0_live_open(omc0_session*, const omc_live_policy*, uint8_t watch_ports,
                         int (*safe)(const uint8_t*, size_t));

#ifdef __cplusplus
}
#endif
