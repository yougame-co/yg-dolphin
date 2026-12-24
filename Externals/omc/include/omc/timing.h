/* Additive timing calls for OMC1. SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC_TIMING_H
#define OMC_TIMING_H
#include "omc/omc1.h"
#ifdef __cplusplus
extern "C" {
#endif

/* One sample per remote frame, including late inputs. Returns -1 without
 * writing for a local or unknown peer. */
int omc_get_slack_v4(const omc_session_v4*, uint8_t peer, omc_slack* out);

/* Sample clock after each read and again at update. A zero clock selects
 * omc_now_us. The separate frame_clock_us measures simulation cost. */
void omc_drv_poll_clock_v4(omc_drv_v4*, omc_clock clock);
const omc_drv_plan* omc_drv_frame_clock_v4(omc_drv_v4*, omc_clock clock,
                                            const void* pads, size_t len);

#ifdef __cplusplus
}
#endif
#endif
