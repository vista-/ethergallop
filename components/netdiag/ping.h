#pragma once
#include "netdiag.h"

typedef struct ping_session ping_session_t;

typedef struct {
    uint32_t run_id;
    bool ipv6;
    unsigned slot;
} ping_key_t;

void netdiag_ping_finished(ping_key_t key, const netdiag_ping_result_t *result);

// Collect each started session once, including on early exits.
ping_session_t *ping_start(const char *host, ping_key_t key, uint8_t scope_id, netdiag_status_t *failure);
void ping_collect(ping_session_t *session, netdiag_ping_result_t *out);
