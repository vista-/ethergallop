#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * RFC2544 section 26.2, adapted for single-port loopback: sends a
 * stream of frames at throughput_pct (the rate throughput_test()
 * found lossless) and reports round-trip time stats. True RFC2544
 * one-way latency needs synchronized clocks at both ends of the
 * DUT; a single loopback port only gives us RTT, so that's what's
 * reported (RTT/2 is logged as an approximation, not a spec figure).
 */
void rfc2544_latency_test(uint16_t frame_size, uint32_t line_rate_bps, float throughput_pct);

#ifdef __cplusplus
}
#endif