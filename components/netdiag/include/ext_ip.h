#pragma once
#include "netdiag.h"

#ifdef __cplusplus
extern "C" {
#endif

/** out may be NULL if the caller doesn't want the result recorded. */
void get_ext_ip(netdiag_ext_ip_result_t *out);
void get_ext_ip_ipv6(netdiag_ext_ip_result_t *out);

#ifdef __cplusplus
}
#endif
