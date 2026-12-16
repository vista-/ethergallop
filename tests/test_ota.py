"""Run ota_decode_block on host zlib. ESP ROM miniz and flash need a board."""
from pathlib import Path
import tempfile
import subprocess

adapter = r"""
#include <zlib.h>
#include <assert.h>
#include <string.h>
typedef z_stream tinfl_decompressor;
typedef int tinfl_status;
#define TINFL_FLAG_PARSE_ZLIB_HEADER 1
#define TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF 2
#define TINFL_FLAG_HAS_MORE_INPUT 4
#define TINFL_STATUS_NEEDS_MORE_INPUT 1
#define TINFL_STATUS_DONE 0

static inline void tinfl_init(z_stream *decoder)
{
    *decoder = (z_stream){0};
    assert(inflateInit(decoder) == Z_OK);
}

static inline int tinfl_decompress(z_stream *d, const uint8_t *data, size_t *n,
                                  uint8_t *base, uint8_t *out, size_t *m, uint32_t flags)
{
    assert(flags & TINFL_FLAG_PARSE_ZLIB_HEADER);
    assert(flags & TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
    d->next_in = (Bytef *)data;
    d->next_out = out;
    d->avail_in = *n;
    d->avail_out = *m;
    int rc = inflate(d, Z_NO_FLUSH);
    *n -= d->avail_in;
    *m -= d->avail_out;
    if (rc == Z_STREAM_END) return TINFL_STATUS_DONE;
    return rc == Z_OK && (flags & TINFL_FLAG_HAS_MORE_INPUT) ? TINFL_STATUS_NEEDS_MORE_INPUT : -1;
}
"""
test = r"""
#include "ota_block.h"

static void check(size_t raw_size)
{
    uint8_t raw[OTA_RAW_BLOCK] = {0}, out[OTA_RAW_BLOCK], wire[OTA_COMPRESSED_BLOCK_MAX+2];
    uLongf compressed = sizeof(wire)-2;
    assert(compress(wire+2, &compressed, raw, raw_size) == Z_OK);
    wire[0] = compressed;
    wire[1] = compressed >> 8;
    for (unsigned cut=1; cut<=3; ++cut) {
        ota_block_t block = {0};
        tinfl_decompressor decoder;
        const uint8_t *src = wire;
        size_t n = cut;
        assert(ota_decode_block(&block, &decoder, out, raw_size, &src, &n) == BLOCK_PARTIAL && !n);
        n = compressed + 2 - cut;
        assert(ota_decode_block(&block, &decoder, out, raw_size, &src, &n) == BLOCK_READY && !n);
        assert(!memcmp(raw, out, raw_size) && src == wire + compressed + 2);
        inflateEnd(&decoder);
    }
    wire[compressed+1] ^= 1;
    const uint8_t *src = wire;
    size_t n = compressed+2;
    ota_block_t block = {0};
    tinfl_decompressor decoder;
    assert(ota_decode_block(&block, &decoder, out, raw_size, &src, &n) == BLOCK_INVALID);
    inflateEnd(&decoder);
}

int main(void)
{
    check(1);
    check(OTA_RAW_BLOCK);
    for (unsigned value=0; value<=255; value+=255) {
        uint8_t invalid[2] = {value, value};
        const uint8_t *src = invalid;
        size_t n = 2;
        ota_block_t block = {0};
        assert(ota_decode_block(&block, NULL, NULL, 1, &src, &n) == BLOCK_INVALID);
    }
}
"""
with tempfile.TemporaryDirectory() as tmp:
    exe = tmp+'/ota'
    Path(tmp,'miniz.h').write_text(adapter)
    subprocess.run(['cc', '-std=c11', '-I'+tmp, '-Icomponents/ble_ota', 'components/ble_ota/ota_block.c',
                    '-x', 'c', '-', '-lz', '-o', exe], input=test, text=True, check=True)
    subprocess.run([exe], check=True)
