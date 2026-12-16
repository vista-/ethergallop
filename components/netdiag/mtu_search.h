#pragma once
#include <stdbool.h>
#include <stdint.h>

#define PMTUD_MIN_MTU 68U
typedef enum {
    PROBE_OK,
    PROBE_TOO_BIG,
    PROBE_IGNORE,
    PROBE_TIMEOUT,
    PROBE_SEND_ERROR,
} probe_result_t;

typedef probe_result_t (*probe_fn_t)(void *ctx, uint16_t size, uint16_t *hint);

bool discover_with_probe(probe_fn_t probe, void *ctx, uint16_t max_mtu, uint16_t *found_mtu);
