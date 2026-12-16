#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LLDP_ETHERTYPE 0x88CC
static const uint8_t LLDP_MULTICAST_MAC[6] = { 0x01, 0x80, 0xC2, 0x00, 0x00, 0x0E };

/* IEEE 802.1AB TLV types */
#define LLDP_TLV_END          0
#define LLDP_TLV_CHASSIS_ID   1
#define LLDP_TLV_PORT_ID      2
#define LLDP_TLV_TTL          3
#define LLDP_TLV_PORT_DESC    4
#define LLDP_TLV_SYSTEM_NAME  5
#define LLDP_TLV_SYSTEM_DESC  6
#define LLDP_TLV_SYSTEM_CAP   7
#define LLDP_TLV_MGMT_ADDR    8
#define LLDP_TLV_ORG_SPECIFIC 127

/* IEEE 802.1 org-specific TLVs (OUI 00-80-C2) carry VLAN info */
#define IEEE8021_SUBTYPE_PORT_VLAN_ID 1 // native/untagged VLAN (PVID)
#define IEEE8021_SUBTYPE_VLAN_NAME    3 // one instance per VLAN on the port

/* Chassis ID TLV value, subtype 4 = MAC address */
typedef struct {
    uint8_t subtype;
    uint8_t mac[6];
} __attribute__((packed)) lldp_chassis_id_mac_t;

/* Port ID TLV value, subtype 7 = locally assigned (single-char ID here) */
typedef struct {
    uint8_t subtype;
    uint8_t id[1];
} __attribute__((packed)) lldp_port_id_local_t;

/* TTL TLV value */
typedef struct {
    uint16_t ttl_seconds; // big-endian
} __attribute__((packed)) lldp_ttl_t;

/* Org-specific TLV value: lldp_tlv_t already strips the outer TLV
 * header, this is the OUI+subtype header of the *body* that follows. */
typedef struct {
    uint8_t oui[3]; // 00:80:C2 for IEEE 802.1
    uint8_t subtype;
    uint8_t data[]; // subtype-specific -- see the structs below
} __attribute__((packed)) lldp_org_specific_hdr_t;

/* IEEE8021_SUBTYPE_PORT_VLAN_ID body */
typedef struct {
    uint16_t pvid; // big-endian
} __attribute__((packed)) ieee8021_port_vlan_id_t;

/* IEEE8021_SUBTYPE_VLAN_NAME body */
typedef struct {
    uint16_t vid; // big-endian
    uint8_t name_len;
    uint8_t name[]; // name_len bytes, not NUL-terminated on the wire
} __attribute__((packed)) ieee8021_vlan_name_t;

#ifdef __cplusplus
}
#endif
