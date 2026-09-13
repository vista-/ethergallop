#include <string.h>
#include "lwip/def.h" // htons/ntohs
#include "net_tlv.h"

// IEEE 802.1AB TLV type/length field: one big-endian uint16_t, top 7
// bits type, bottom 9 bits length. Not representable as portable C
// bitfields across a byte boundary, so it's handled as a plain
// uint16_t member with explicit shift/mask below -- the struct cast
// still replaces raw buf[i]/buf[i+1] indexing at the call site.
typedef struct {
    uint16_t type_len;
} __attribute__((packed)) lldp_tlv_wire_hdr_t;

// DHCPv6-style: separate 16-bit code + 16-bit length, both big-endian.
typedef struct {
    uint16_t code;
    uint16_t length;
} __attribute__((packed)) type16_len16_wire_hdr_t;

void net_tlv_reader_init(net_tlv_reader_t *r, const uint8_t *buf, int len, net_tlv_format_t format)
{
    r->buf = buf;
    r->len = len;
    r->offset = 0;
    r->format = format;
}

bool net_tlv_reader_next(net_tlv_reader_t *r, net_tlv_t *out)
{
    if (r->format == NET_TLV_FORMAT_LLDP) {
        if (r->offset + (int)sizeof(lldp_tlv_wire_hdr_t) > r->len) return false;
        const lldp_tlv_wire_hdr_t *h = (const lldp_tlv_wire_hdr_t *)(r->buf + r->offset);
        uint16_t type_len = ntohs(h->type_len);
        out->type = type_len >> 9;
        out->length = type_len & 0x01FF;

        int hdr_size = sizeof(*h);
        if (r->offset + hdr_size + out->length > r->len) return false;
        out->value = r->buf + r->offset + hdr_size;
        r->offset += hdr_size + out->length;
        return true;
    }

    if (r->format == NET_TLV_FORMAT_TYPE16_LEN16) {
        if (r->offset + (int)sizeof(type16_len16_wire_hdr_t) > r->len) return false;
        const type16_len16_wire_hdr_t *h = (const type16_len16_wire_hdr_t *)(r->buf + r->offset);
        out->type = ntohs(h->code);
        out->length = ntohs(h->length);

        int hdr_size = sizeof(*h);
        if (r->offset + hdr_size + out->length > r->len) return false;
        out->value = r->buf + r->offset + hdr_size;
        r->offset += hdr_size + out->length;
        return true;
    }

    return false;
}

void net_tlv_writer_append(uint8_t *buf, int *offset, net_tlv_format_t format,
                            uint16_t type, const uint8_t *value, uint16_t value_len)
{
    if (format == NET_TLV_FORMAT_LLDP) {
        lldp_tlv_wire_hdr_t *h = (lldp_tlv_wire_hdr_t *)(buf + *offset);
        h->type_len = htons((uint16_t)((type << 9) | (value_len & 0x01FF)));
        *offset += sizeof(*h);
    } else { // NET_TLV_FORMAT_TYPE16_LEN16
        type16_len16_wire_hdr_t *h = (type16_len16_wire_hdr_t *)(buf + *offset);
        h->code = htons(type);
        h->length = htons(value_len);
        *offset += sizeof(*h);
    }
    if (value_len) memcpy(buf + *offset, value, value_len);
    *offset += value_len;
}
