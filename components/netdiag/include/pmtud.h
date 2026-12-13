#pragma once
#include "netdiag.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * RFC 1191 Path MTU Discovery to a fixed target (1.1.1.1, same host
 * ping.c already uses elsewhere in this component): sends ICMP Echo
 * Requests with the Don't-Fragment bit set at increasing sizes and
 * watches for either an Echo Reply (that size made it through
 * intact) or an ICMP Destination Unreachable/Fragmentation Needed
 * response (it didn't -- and that response may hand us the exact
 * next-hop MTU directly, per RFC 1191).
 *
 * Probes are sent through a raw IPv4 PCB bound to ETH_DEF with a
 * complete DF IPv4 header. Only correlated Echo Replies and
 * Fragmentation-Needed quotes count as evidence. A reported next-hop
 * MTU narrows the search as an upper bound; the candidate is still
 * tested against the target. Silence never proves that a size is too
 * large, so an inconclusive probe fails the discovery instead of
 * producing a guessed result. Search is bounded to 68 bytes through
 * min(1500, the active interface MTU).
 *
 * out may be NULL if the caller doesn't want the result recorded.
 */
void pmtud_discover(netdiag_pmtud_result_t *out);
void pmtud_discover_ipv6(netdiag_pmtud_result_t *out);

#ifdef __cplusplus
}
#endif
