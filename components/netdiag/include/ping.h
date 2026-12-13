#pragma once
#include "netdiag.h"

#ifdef __cplusplus
extern "C" {
#endif

/** out may be NULL if the caller doesn't want the result recorded. */
void ping_host(const char *host, netdiag_ping_result_t *out);
void ping_host_ipv6(const char *host, netdiag_ping_result_t *out);
void ping_host_ipv6_scoped(const char *host, uint8_t scope_id, netdiag_ping_result_t *out);

#ifdef __cplusplus
}
#endif
