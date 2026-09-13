#pragma once
#include <stdint.h>
#include "rfc2544.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * RFC2544 section 26.4: binary-searches burst length (frames sent
 * with interframe_gap_us=0, i.e. no deliberate gap) for the largest
 * burst with zero frame loss. "Back-to-back" here is best-effort --
 * a software write() loop over L2TAP can't hit the true minimum
 * 96-bit-time IFG a hardware generator would, so treat the result as
 * a bound on this device's own bursting ability, not a wire-accurate
 * DUT buffer-depth measurement. No line-rate parameter is needed --
 * burst length is a frame count, not a pacing target. out may be
 * NULL if the caller doesn't want the result recorded.
 */
void rfc2544_backtoback_test(uint16_t frame_size, rfc2544_backtoback_result_t *out);

#ifdef __cplusplus
}
#endif
