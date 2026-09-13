#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* RFC 791 5: minimal IPv4 header. Only exists here because raw
 * AF_INET/SOCK_RAW sockets deliver the IP header along with the
 * payload on receive (unlike UDP/TCP, and unlike IPv6 raw sockets,
 * which don't) -- ihl_words() is what pmtud.c uses to find where the
 * ICMP part actually starts. Not a general-purpose IPv4 struct; if
 * something else needs one, promote this out to its own file. */
typedef struct {
    uint8_t ver_ihl; // upper nibble = version, lower nibble = IHL in 32-bit words
    uint8_t tos;
    uint16_t total_len;   // big-endian
    uint16_t id;           // big-endian
    uint16_t flags_frag;   // big-endian; bit 14 (0x4000) = Don't Fragment
    uint8_t ttl;
    uint8_t protocol;
    uint16_t checksum;
    uint32_t src_addr;
    uint32_t dst_addr;
} __attribute__((packed)) ipv4_hdr_t;

static inline int ipv4_hdr_len(const ipv4_hdr_t *h)
{
    return (h->ver_ihl & 0x0F) * 4;
}

/* RFC 792: ICMP Echo Request/Reply header (Type 0/8) */
#define ICMP_TYPE_ECHO_REPLY   0
#define ICMP_TYPE_DEST_UNREACH 3
#define ICMP_TYPE_ECHO_REQUEST 8
#define ICMP_CODE_FRAG_NEEDED  4 // with ICMP_TYPE_DEST_UNREACH -- RFC 1191's PMTUD signal

typedef struct {
    uint8_t type;
    uint8_t code;
    uint16_t checksum; // NOT byte-swapped like this component's other wire fields -- see the
                        // comment on icmp_checksum() in pmtud.c for why that's deliberate here
    uint16_t id;    // big-endian
    uint16_t seq;   // big-endian
} __attribute__((packed)) icmp_echo_hdr_t;

/* RFC 1191: ICMP Destination Unreachable, Fragmentation Needed
 * (Type 3, Code 4). Followed by the original IP header + first 8
 * bytes of the datagram that triggered it -- not modeled as a
 * struct here since pmtud.c only needs to skip past the embedded IP
 * header via ipv4_hdr_len(), not parse the embedded datagram. */
typedef struct {
    uint8_t type;   // ICMP_TYPE_DEST_UNREACH
    uint8_t code;   // ICMP_CODE_FRAG_NEEDED
    uint16_t checksum;
    uint16_t unused;        // RFC 792 -- must be zero
    uint16_t next_hop_mtu;  // big-endian, RFC 1191 -- 0 if the router doesn't support this extension
} __attribute__((packed)) icmp_frag_needed_hdr_t;

#ifdef __cplusplus
}
#endif
