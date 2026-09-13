#pragma once
#include <stdint.h>
#include "rfc2544.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * RFC2544 section 26.3: sweeps offered load across a set of
 * percentages of line rate and logs the loss % at each, building
 * the loss-rate-vs-load picture. Spec calls for steps no coarser
 * than 10% down to the first zero-loss point; this uses a fixed
 * {100,90,80,70,60,50}% sweep instead of adaptive stepping, to keep
 * runtime bounded -- see the ponytail note in rfc2544.h. out may be
 * NULL if the caller doesn't want the result recorded.
 */
void rfc2544_frameloss_test(uint16_t frame_size, uint32_t line_rate_bps, rfc2544_frameloss_result_t *out);

#ifdef __cplusplus
}
#endif
