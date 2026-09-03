#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * RFC2544 section 26.1: binary-searches offered load for the
 * highest rate at which zero frames are lost. Returns that rate as
 * a fraction of line rate (0.0-1.0), which latency_test() then
 * reuses as its own send rate.
 */
float rfc2544_throughput_test(uint16_t frame_size, uint32_t line_rate_bps);

#ifdef __cplusplus
}
#endif