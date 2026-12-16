#include "ota_block.h"

block_result_t ota_decode_block(ota_block_t *block, tinfl_decompressor *decoder,
                                uint8_t *output, size_t wanted, const uint8_t **data, size_t *len)
{
    while (block->header_bytes < 2 && *len) {
        block->remaining |= (uint16_t)*(*data)++ << (8 * block->header_bytes);
        ++block->header_bytes;
        --*len;
        if (block->header_bytes == 2) {
            if (!block->remaining || block->remaining > OTA_COMPRESSED_BLOCK_MAX)
                return BLOCK_INVALID;
            tinfl_init(decoder);
        }
    }
    if (!*len) return BLOCK_PARTIAL;

    size_t offered = *len < block->remaining ? *len : block->remaining;
    size_t consumed = offered;
    size_t produced = wanted - block->produced;
    uint32_t flags = TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF;
    if (offered < block->remaining) flags |= TINFL_FLAG_HAS_MORE_INPUT;
    tinfl_status status = tinfl_decompress(decoder, *data, &consumed, output,
                                          output + block->produced, &produced, flags);
    if (consumed != offered) return BLOCK_INVALID;
    block->remaining -= consumed;
    block->produced += produced;
    *data += consumed;
    *len -= consumed;
    if (status == TINFL_STATUS_NEEDS_MORE_INPUT && block->remaining) return BLOCK_PARTIAL;
    if (status != TINFL_STATUS_DONE || block->remaining || block->produced != wanted)
        return BLOCK_INVALID;
    return BLOCK_READY;
}
