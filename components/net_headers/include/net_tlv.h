#pragma once
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Result of reading one TLV/option, regardless of which wire format
 * produced it -- callers only ever touch this struct's members
 * (tlv.type / tlv.length / tlv.value), never raw buffer offsets.
 * `value` points into the original buffer; it isn't owned or
 * NUL-terminated.
 */
typedef struct {
    uint16_t type;
    uint16_t length;
    const uint8_t *value;
} net_tlv_t;

typedef enum {
    // IEEE 802.1AB LLDP: one big-endian 16-bit field, 7-bit type << 9 | 9-bit length
    NET_TLV_FORMAT_LLDP,
    // DHCPv6 (RFC 8415) options: separate big-endian 16-bit code, 16-bit length
    NET_TLV_FORMAT_TYPE16_LEN16,
} net_tlv_format_t;

typedef struct {
    const uint8_t *buf;
    int len;
    int offset;
    net_tlv_format_t format;
} net_tlv_reader_t;

void net_tlv_reader_init(net_tlv_reader_t *r, const uint8_t *buf, int len, net_tlv_format_t format);

/**
 * Fills *out with the next TLV and advances the reader past it.
 * Returns false once the buffer is exhausted or the next header
 * would run past the end (truncated/malformed) -- callers should
 * stop iterating either way, not just on truncation.
 */
bool net_tlv_reader_next(net_tlv_reader_t *r, net_tlv_t *out);

/**
 * Appends one TLV to buf at *offset in the given wire format,
 * advancing *offset past it. Callers own bounds-checking -- this is
 * for building small, known-size PDUs into a pre-sized stack buffer,
 * not a general bounds-checked stream writer.
 */
void net_tlv_writer_append(uint8_t *buf, int *offset, net_tlv_format_t format,
                            uint16_t type, const uint8_t *value, uint16_t value_len);

#ifdef __cplusplus
}
#endif
