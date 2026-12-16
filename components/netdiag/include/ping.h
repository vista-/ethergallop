#pragma once
#include "netdiag.h"

typedef struct ping_session ping_session_t;

// Collect each started session once, including on early exits.
ping_session_t *ping_start(const char *host, bool ipv6, uint8_t scope_id);
void ping_collect(ping_session_t *session, netdiag_ping_result_t *out);
