#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OAM_ETHERTYPE             0x8809
#define OAM_SUBTYPE               0x03

#define OAM_CODE_INFORMATION      0x00
#define OAM_CODE_LOOPBACK         0x04

#define OAM_LOOPBACK_ENABLE       0x01
#define OAM_LOOPBACK_DISABLE      0x02

static const uint8_t OAM_SLOW_PROTOCOLS_MAC[6] = {
    0x01, 0x80, 0xC2, 0x00, 0x00, 0x02
};

/* OAMPDU Flags */
#define OAM_FLAG_LOCAL_EVALUATING 0x0008
#define OAM_FLAG_LOCAL_STABLE     0x0010
#define OAM_FLAG_REMOTE_EVALUATING 0x0020
#define OAM_FLAG_REMOTE_STABLE     0x0040

/* OAM Configuration */
#define OAM_CONFIG_ACTIVE          0x01
#define OAM_CONFIG_UNIDIRECTIONAL  0x02
#define OAM_CONFIG_LOOPBACK        0x04
#define OAM_CONFIG_EVENTS          0x08
#define OAM_CONFIG_VARIABLE        0x10

#define OAM_INFO_TLV_LOCAL         0x01
#define OAM_INFO_TLV_REMOTE        0x02
#define OAM_INFO_TLV_LENGTH        0x10

#define OAM_VERSION                0x01

typedef struct {
    uint8_t  subtype;
    uint16_t flags;
    uint8_t  code;
} __attribute__((packed)) oam_pdu_hdr_t;

/*
 * Information TLV.
 *
 * The TLV's "length" field is 16, while the complete TLV on the wire
 * is 18 bytes including type + length.
 */
typedef struct {
    uint8_t  type;
    uint8_t  length;
    uint8_t  version;
    uint16_t revision;
    uint8_t  state;
    uint8_t  oam_configuration;
    uint16_t oampdu_configuration;
    uint8_t  oui[3];
    uint8_t  vendor_specific[4];
} __attribute__((packed)) oam_information_tlv_t;

typedef struct {
    oam_pdu_hdr_t hdr;
    oam_information_tlv_t local;
    oam_information_tlv_t remote;
} __attribute__((packed)) oam_information_pdu_t;

typedef struct {
    oam_pdu_hdr_t hdr;
    uint8_t command;
} __attribute__((packed)) oam_loopback_pdu_t;

#ifdef __cplusplus
}
#endif