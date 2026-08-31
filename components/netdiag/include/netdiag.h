#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Runs a one-shot diagnostic pass: ping to the interface's default
 * gateway, ping to 1.1.1.1, ping to google.com, and a TCP connect
 * test to google.com:80. Logs latency/results for each.
 *
 * Call after connect_wait_for_ip() succeeds, so the gateway address
 * and DNS resolution are actually available.
 */
void netdiag_run(void);

#ifdef __cplusplus
}
#endif
