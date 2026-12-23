/* The one thing toy2 can't reach through a shared library on every system: a data symbol (Windows DLLs
 * export functions only). SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "omc/brawl_pplus0.h"

#ifdef _WIN32
__declspec(dllexport)
#endif
const char* toy2_fp_rules(void) { return omc_bpp0_fp_rules; }
