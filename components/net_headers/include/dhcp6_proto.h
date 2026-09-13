#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DHCP6_CLIENT_PORT 546
#define DHCP6_SERVER_PORT 547

#define DHCP6_SOLICIT      1
#define DHCP6_REPLY        7
#define DHCP6_INFO_REQUEST 11

#define DHCP6_OPT_CLIENTID     1
#define DHCP6_OPT_IA_NA        3
#define DHCP6_OPT_ORO          6
#define DHCP6_OPT_ELAPSED_TIME 8
#define DHCP6_OPT_RAPID_COMMIT 14
#define DHCP6_OPT_DNS_SERVERS  23

/* RFC 8415 8.1: message header, 1-byte msg-type + 3-byte transaction-id */
typedef struct {
    uint8_t msg_type;
    uint8_t transaction_id[3];
} __attribute__((packed)) dhcp6_msg_hdr_t;

/* DUID-LL (RFC 8415 11.3): type=3, hardware type=1 (Ethernet) */
typedef struct {
    uint16_t duid_type; // big-endian, 3
    uint16_t hw_type;   // big-endian, 1
    uint8_t mac[6];
} __attribute__((packed)) dhcp6_duid_ll_t;

/* IA_NA option body (RFC 8415 21.4), before any nested sub-options */
typedef struct {
    uint32_t iaid; // big-endian
    uint32_t t1;   // big-endian
    uint32_t t2;   // big-endian
} __attribute__((packed)) dhcp6_ia_na_t;

/* Options themselves (CLIENTID/ORO/IA_NA/etc.) are read and written
 * via net_tlv_reader_t / net_tlv_writer_append() with
 * NET_TLV_FORMAT_TYPE16_LEN16 -- see net_tlv.h. */

#ifdef __cplusplus
}
#endif
