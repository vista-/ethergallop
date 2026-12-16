#pragma once
#include "netdiag.h"

void tcp_connect_test(const char *host, uint16_t port, bool ipv6, netdiag_tcp_result_t *out);
