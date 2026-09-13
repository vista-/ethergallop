#pragma once
#include <stdint.h>
#include "rfc2544.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * RFC2544 section 26.1: binary-searches offered load for the
 * highest rate at which zero frames are lost. Returns that rate as
 * a fraction of line rate (0.0-1.0), which latency_test() then
 * reuses as its own send rate. out may be NULL if the caller doesn't
 * want the result recorded.
 */
float rfc2544_throughput_test(uint16_t frame_size, uint32_t line_rate_bps, rfc2544_throughput_result_t *out);

#ifdef __cplusplus
}
#endif
