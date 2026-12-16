#include "lldp_tlv.h"
#include <string.h>

// IEEE 802.1AB uses a 7-bit type and 9-bit length, in network order.
bool lldp_next(lldp_reader_t *reader, lldp_tlv_t *tlv)
{
    if (reader->remaining < 2) return false;
    const uint8_t *data = reader->data;
    uint16_t length = ((data[0] & 1) << 8) | data[1];
    if (length > reader->remaining - 2) return false;
    *tlv = (lldp_tlv_t){ .type = data[0] >> 1, .length = length, .value = data + 2 };
    reader->data += length + 2;
    reader->remaining -= length + 2;
    return true;
}

void lldp_append(uint8_t *data, size_t *offset, uint16_t type, const uint8_t *value, size_t length)
{
    data[(*offset)++] = (type << 1) | (length >> 8);
    data[(*offset)++] = length;
    if (length) memcpy(data + *offset, value, length);
    *offset += length;
}
