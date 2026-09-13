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
 * Sequence: a floor probe at 68 bytes (RFC 791's guaranteed-minimum
 * MTU) first -- if even that gets no response at all, the target is
 * unreachable or ICMP is blackholed somewhere on the path, and this
 * reports failure rather than guessing. Otherwise, one probe at 1500
 * bytes (standard Ethernet, this module's search ceiling -- jumbo
 * frames aren't covered): success there means the full path supports
 * 1500, and a Fragmentation-Needed reply with a nonzero next-hop MTU
 * gives the answer immediately. Only if that's inconclusive (an
 * older router reports Fragmentation Needed without including the
 * next-hop MTU, or the probe is silently dropped) does this fall
 * back to a bounded binary search between the two.
 *
 * out may be NULL if the caller doesn't want the result recorded.
 */
void pmtud_discover(netdiag_pmtud_result_t *out);

#ifdef __cplusplus
}
#endif
