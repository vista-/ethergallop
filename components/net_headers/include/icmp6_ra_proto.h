#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* RFC 4861 4.2: Router Advertisement message, fixed 16-byte header
 * (options, if any, follow -- not modeled here since nothing in
 * this codebase consumes them yet; walk them with net_tlv_reader_t
 * using a 1-byte-type/1-byte-length-in-8-octet-units format if that
 * changes). */
typedef struct {
    uint8_t type;
    uint8_t code;
    uint16_t checksum;        // big-endian; already verified by the IP stack before we see this
    uint8_t cur_hop_limit;
    uint8_t flags;             // ND_RA_FLAG_* below
    uint16_t router_lifetime; // big-endian, seconds
    uint32_t reachable_time;  // big-endian, ms
    uint32_t retrans_timer;   // big-endian, ms
} __attribute__((packed)) icmp6_ra_hdr_t;

#define ND_RA_FLAG_M 0x80
#define ND_RA_FLAG_O 0x40

#ifdef __cplusplus
}
#endif
