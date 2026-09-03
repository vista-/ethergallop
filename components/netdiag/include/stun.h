#pragma once
#include "netdiag.h"

#ifdef __cplusplus
extern "C" {
#endif

/** out may be NULL if the caller doesn't want the result recorded. */
void stun_udp_loss_probe(netdiag_stun_result_t *out);

#ifdef __cplusplus
}
#endif