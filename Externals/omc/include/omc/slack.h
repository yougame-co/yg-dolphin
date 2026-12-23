/* Arrival slack: for each of the other side's inputs, how long before this side started the frame it is for
 * it arrived (positive: in time; negative: late, so that frame ran on a prediction). Stamped at arrival
 * (omc_receive's time), so time a packet waited to be read doesn't count. A plain histogram, no session.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC_SLACK_H
#define OMC_SLACK_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define OMC_SLACK_BIN_US 500   /* each bin half a millisecond */
#define OMC_SLACK_BINS 400     /* -100 ms .. +100 ms; outside counts in under/over */
#define OMC_SLACK_LOW_US (-100000)
typedef struct {
  uint32_t n, late, under, over;
  uint32_t bin[OMC_SLACK_BINS];
} omc_slack;

static inline void omc_slack_add(omc_slack* h, int64_t slack_us) {
  int64_t i;
  h->n++;
  if (slack_us < 0) h->late++;
  if (slack_us < OMC_SLACK_LOW_US) h->under++;
  else if (slack_us >= OMC_SLACK_LOW_US + OMC_SLACK_BINS * OMC_SLACK_BIN_US) h->over++;
  else {
    i = (slack_us - OMC_SLACK_LOW_US) / OMC_SLACK_BIN_US;
    h->bin[i]++;
  }
}

/* The pct-th percentile (0..100), in microseconds: a bin's middle; the range's ends for under/over. */
static inline int32_t omc_slack_pct(const omc_slack* h, int pct) {
  uint64_t want, seen;
  int i;
  if (!h->n) return 0;
  want = ((uint64_t)h->n * (uint64_t)(pct < 0 ? 0 : pct > 100 ? 100 : pct) + 99) / 100;
  if (!want) want = 1;
  seen = h->under;
  if (seen >= want) return OMC_SLACK_LOW_US;
  for (i = 0; i < OMC_SLACK_BINS; i++) {
    seen += h->bin[i];
    if (seen >= want) return OMC_SLACK_LOW_US + i * OMC_SLACK_BIN_US + OMC_SLACK_BIN_US / 2;
  }
  return OMC_SLACK_LOW_US + OMC_SLACK_BINS * OMC_SLACK_BIN_US;
}
#ifdef __cplusplus
}
#endif
#endif
