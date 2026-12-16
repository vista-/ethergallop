#pragma once
#include <stdint.h>
#include <stddef.h>
#include "miniz.h"

#define OTA_RAW_BLOCK 16384U
#define OTA_COMPRESSED_BLOCK_MAX 16402U

typedef struct {
    uint8_t header_bytes;
    uint16_t remaining;
    size_t produced;
} ota_block_t;

typedef enum { BLOCK_PARTIAL, BLOCK_READY, BLOCK_INVALID } block_result_t;

// Consume at most one length-prefixed zlib block. The worker owns both buffers.
block_result_t ota_decode_block(ota_block_t *block, tinfl_decompressor *decoder,
                                uint8_t *output, size_t wanted, const uint8_t **data, size_t *len);
