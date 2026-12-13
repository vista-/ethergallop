#pragma once
#include "netdiag.h"

#ifdef __cplusplus
extern "C" {
#endif

/** out may be NULL if the caller doesn't want the result recorded. */
void tcp_connect_test(const char *host, int port, netdiag_tcp_result_t *out);
void tcp_connect_test_ipv6(const char *host, int port, netdiag_tcp_result_t *out);

#ifdef __cplusplus
}
#endif
