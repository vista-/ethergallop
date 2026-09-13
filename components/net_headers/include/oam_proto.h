#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OAM_ETHERTYPE        0x8809 // Slow Protocols
#define OAM_SUBTYPE          0x03   // OAM
#define OAM_CODE_LOOPBACK    0x04   // Loopback Control
#define OAM_LOOPBACK_ENABLE  0x01
#define OAM_LOOPBACK_DISABLE 0x02

static const uint8_t OAM_SLOW_PROTOCOLS_MAC[6] = { 0x01, 0x80, 0xC2, 0x00, 0x00, 0x02 };

/* IEEE 802.3 Clause 57 common OAM PDU header, shared by every OAM
 * PDU type (Information, Event Notification, Variable Request/
 * Response, Loopback Control, Organization Specific...) -- only
 * Loopback Control is modeled below since it's the only one this
 * codebase sends. */
typedef struct {
    uint8_t subtype;
    uint16_t flags; // big-endian
    uint8_t code;
} __attribute__((packed)) oam_pdu_hdr_t;

/* Loopback Control PDU (code = OAM_CODE_LOOPBACK) */
typedef struct {
    oam_pdu_hdr_t hdr;
    uint8_t command; // OAM_LOOPBACK_ENABLE / OAM_LOOPBACK_DISABLE
} __attribute__((packed)) oam_loopback_pdu_t;

#ifdef __cplusplus
}
#endif
