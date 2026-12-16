#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

typedef struct {
    const uint8_t *data;
    size_t remaining;
} lldp_reader_t;

typedef struct {
    uint16_t type, length;
    const uint8_t *value;
} lldp_tlv_t;

bool lldp_next(lldp_reader_t *reader, lldp_tlv_t *tlv);
// Only used for the fixed, statically bounded local advertisement.
void lldp_append(uint8_t *data, size_t *offset, uint16_t type, const uint8_t *value, size_t length);
