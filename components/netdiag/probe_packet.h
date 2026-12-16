#pragma once
#include <stddef.h>
#include <sys/socket.h>
#include "route_probe.h"

typedef struct {
    route_probe_status_t status;
    char responder[ROUTE_PROBE_ADDRESS_MAX];
    float rtt_ms;
    uint16_t id;
    uint16_t sequence;
} received_probe_t;

static inline uint16_t read_u16_be(const uint8_t *bytes)
{
    return (uint16_t)((uint16_t)bytes[0] << 8) | bytes[1];
}

bool icmp6_offset(const uint8_t *packet, size_t length, size_t *offset);
bool decode_response(const uint8_t *packet, size_t packet_len,
                     const struct sockaddr_storage *from, int family, received_probe_t *response);
