/* Loader fixtures advertise an old version with sentinel values beyond its table prefix. */
#include "yougame_online.h"
static void cancel(void) {}
static void hold(int paused) { (void)paused; }
static int next(yg_match_event *ev, void *out) { (void)ev; (void)out; return 17; }
__declspec(dllexport) const yg_match_api *yougame_online_match(int version) {
  static yg_match_api api;
  api.cancel = cancel;
  api.next = next; /* must not be copied from v1 */
  api.hold = hold; /* must not be copied from v1 or v2 */
  return version == LEGACY_VERSION ? &api : NULL;
}
