/* Dolphin kit hooks, serialized with every other driver call.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC_DRIVER_INTERNAL_H
#define OMC_DRIVER_INTERNAL_H
#include "omc/driver.h"
#ifdef __cplusplus
extern "C" {
#endif

void omc_drv_offer_suggestions(omc_drv*);
int omc_drv_test_end_confirmed(const omc_drv*);
typedef const void* (*omc_sample_pads)(void*);
const omc_drv_plan* omc_drv_sample_frame(omc_drv*, omc_sample_pads sample, void* ctx);

#ifdef __cplusplus
}
#endif
#endif
